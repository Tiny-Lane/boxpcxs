#pragma once

#include "../memory/coalescing_free_list.h"

#ifndef PC_COMPAT_SCARLETT_SRV_BACKING_CLASS_DEFINED
#include "../scarlett_srv_backing.h"
#else

#include "srv_backing_xcrdapi_notify.h"
#include "srv_backing_resident_mips.h"
#include "srv_backing_texture_store.h"
#include "../uma_upload/uma_auxiliary_queue_wait.h"
#include <algorithm>
#include <array>
#include <span>

namespace pc_compat {

namespace srv_backing {

inline constexpr UINT64 kPlacedUmaPoolHeapBytes = 64ull * 1024ull * 1024ull;
inline constexpr UINT64 kPlacedUmaSmallPoolHeapBytes = 16ull * 1024ull * 1024ull;
inline constexpr UINT64 kPlacedUmaPoolAlignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
inline constexpr UINT64 kPlacedUmaSmallPoolAlignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
inline constexpr UINT64 kPlacedUmaSmallEligibleMaxDefaultBytes = 128ull * 1024ull;
inline constexpr UINT64 kMaxPlacedUmaTextureBytes = 64ull * 1024ull * 1024ull;

inline constexpr GUID kPlacedUmaHeapLeaseGuid = {
    0x4e7c2a19u, 0x8b35u, 0x4d6eu, {0x91u, 0x3cu, 0x72u, 0xa8u, 0x5fu, 0x04u, 0xd9u, 0x62u}};

inline constexpr GUID kUmaTextureSidecarGuid = {
    0x9b64e317u, 0x2c41u, 0x4a8eu, {0x8du, 0x52u, 0x19u, 0xf0u, 0x63u, 0xb7u, 0x41u, 0xacu}};

struct UmaTextureLookupKey {
    const void* owner = nullptr;
    UINT64 address = 0;
    UINT dimension = 0;
    UINT width = 0;
    UINT height = 0;
    UINT16 depthOrArray = 1;
    UINT16 mipLevels = 1;
    UINT createFormat = 0;
    UINT scarlettFormat = 0;
    UINT layout = 0;
    bool operator==(const UmaTextureLookupKey& o) const noexcept = default;
};

struct UmaTextureLookupKeyHash {
    size_t operator()(const UmaTextureLookupKey& k) const noexcept;
};

inline std::atomic<UINT64> g_umaSidecarAttachFailures{0ull};
inline std::atomic<UINT64> g_umaInlineMipUpgradesOk{0ull};

// Shared 64-way SRWLOCK-sharded open-addressed flat hash table with
// tombstone-free backward-shift deletion (used by UmaTextureShardedReadCache
// and UmaTextureMetaByNativeCache to avoid duplicating table mechanics).
template <typename Key, typename Value, typename KeyHash, size_t kShardCount = 64u>
class ShardedOpenAddressedTable final {
public:
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    bool Lookup(const Key& key, Value& out) noexcept
    {
        const size_t h = NonZeroHash(key);
        auto& shard = shards_[h & (kShardCount - 1u)];
        // Copy under the shared lock, assign outside it: assigning to `out`
        // may release the caller's previous value, whose destructor must not
        // run (and potentially re-enter this shard) while the lock is held.
        Value copy{};
        {
            SharedSrwLockGuard guard(shard.lock);
            if (shard.count == 0u || shard.slots.empty()) {
                return false;
            }
            const size_t mask = shard.slots.size() - 1u;
            size_t idx = (h >> 6u) & mask;
            for (;;) {
                const auto& slot = shard.slots[idx];
                if (slot.hash == 0u) {
                    return false;
                }
                if (slot.hash == h && slot.key == key) {
                    copy = slot.value;
                    break;
                }
                idx = (idx + 1u) & mask;
            }
        }
        out = std::move(copy);
        return true;
    }

    void Insert(const Key& key, const Value& value) noexcept
    {
        const size_t h = NonZeroHash(key);
        auto& shard = shards_[h & (kShardCount - 1u)];
        // A replaced value is destroyed after the shard lock is released:
        // releasing a ComPtr under the lock can run the resource destructor,
        // whose sidecar hook re-enters this same shard.
        Value displaced{};
        {
            ExclusiveSrwLockGuard guard(shard.lock);
            try {
                if (shard.slots.empty()) {
                    shard.slots.resize(16u);
                } else if ((shard.count + 1u) * 10u >= shard.slots.size() * 6u) {
                    RehashShardLocked(shard, shard.slots.size() * 2u);
                }
                const size_t mask = shard.slots.size() - 1u;
                size_t idx = (h >> 6u) & mask;
                for (;;) {
                    auto& slot = shard.slots[idx];
                    if (slot.hash == 0u) {
                        slot.hash = h;
                        slot.key = key;
                        slot.value = value;
                        ++shard.count;
                        return;
                    }
                    if (slot.hash == h && slot.key == key) {
                        displaced = std::move(slot.value);
                        slot.value = value;
                        return;
                    }
                    idx = (idx + 1u) & mask;
                }
            } catch (...) {
                g_umaSidecarAttachFailures.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    }

    template <typename ValuePred>
    void EraseIf(const Key& key, ValuePred&& pred) noexcept
    {
        const size_t h = NonZeroHash(key);
        auto& shard = shards_[h & (kShardCount - 1u)];
        // Erased value is destroyed after the shard lock is released (see
        // Insert): its destructor may re-enter this shard via the sidecar hook.
        Value erased{};
        {
            ExclusiveSrwLockGuard guard(shard.lock);
            if (shard.count == 0u || shard.slots.empty()) {
                return;
            }
            const size_t mask = shard.slots.size() - 1u;
            size_t idx = (h >> 6u) & mask;
            for (;;) {
                const auto& slot = shard.slots[idx];
                if (slot.hash == 0u) {
                    return;
                }
                if (slot.hash == h && slot.key == key) {
                    if (pred(slot.value)) {
                        erased = BackwardShiftEraseLocked(shard, idx, mask);
                    }
                    return;
                }
                idx = (idx + 1u) & mask;
            }
        }
    }

    template <typename KeyPred>
    size_t EraseWhere(KeyPred&& pred) noexcept
    {
        size_t erased = 0u;
        for (auto& shard : shards_) {
            // Erase one entry per lock acquisition so each erased value is
            // destroyed after its shard lock is released (see EraseIf).
            for (;;) {
                Value erasedValue{};
                bool found = false;
                {
                    ExclusiveSrwLockGuard guard(shard.lock);
                    if (shard.count == 0u || shard.slots.empty()) {
                        break;
                    }
                    const size_t mask = shard.slots.size() - 1u;
                    for (size_t i = 0u; i < shard.slots.size(); ++i) {
                        const auto& slot = shard.slots[i];
                        if (slot.hash != 0u && pred(slot.key)) {
                            erasedValue = BackwardShiftEraseLocked(shard, i, mask);
                            found = true;
                            break;
                        }
                    }
                }
                if (!found) {
                    break;
                }
                ++erased;
            }
        }
        return erased;
    }

private:
    struct Slot {
        size_t hash = 0u;
        Key key{};
        Value value{};
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional cache-line alignment for SRWLOCK shards
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        size_t count = 0u;
        std::vector<Slot> slots;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    static size_t NonZeroHash(const Key& key) noexcept
    {
        const size_t h = KeyHash{}(key);
        return h ? h : 1u;
    }

    // Removes the entry at `hole` and returns its value; the caller destroys
    // the returned value after releasing the shard lock.
    static Value BackwardShiftEraseLocked(Shard& shard, size_t hole, size_t mask) noexcept
    {
        Value erasedValue = std::move(shard.slots[hole].value);
        size_t cur = (hole + 1u) & mask;
        while (shard.slots[cur].hash != 0u) {
            const size_t home = (shard.slots[cur].hash >> 6u) & mask;
            const bool curWraps = (cur < home);
            const bool moveCur = curWraps
                ? (hole >= home || hole < cur)
                : (hole >= home && hole < cur);
            if (moveCur) {
                shard.slots[hole] = shard.slots[cur];
                hole = cur;
            }
            cur = (cur + 1u) & mask;
        }
        shard.slots[hole] = Slot{};
        --shard.count;
        return erasedValue;
    }

    static void RehashShardLocked(Shard& shard, size_t newCap)
    {
        std::vector<Slot> next(newCap);
        const size_t mask = newCap - 1u;
        for (const auto& s : shard.slots) {
            if (s.hash == 0u) {
                continue;
            }
            size_t idx = (s.hash >> 6u) & mask;
            while (next[idx].hash != 0u) {
                idx = (idx + 1u) & mask;
            }
            next[idx] = s;
        }
        shard.slots.swap(next);
    }

    std::array<Shard, kShardCount> shards_;
};

// 64-way SRWLOCK-sharded flat open-addressed read cache mirroring umaTextures_.
// Entries hold strong COM references so Lookup copies the ComPtr (AddRef) under the
// shard SRWLOCK; evictions erase under shard exclusive lock before dropping other refs.
class UmaTextureShardedReadCache final {
public:
    static constexpr size_t kShardCount = 64u;

    static UmaTextureShardedReadCache& Instance() noexcept;

    bool Lookup(const UmaTextureLookupKey& key,
                Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;
    void Insert(const UmaTextureLookupKey& key,
                const Microsoft::WRL::ComPtr<ID3D12Resource>& resource) noexcept;
    void EraseIfMatch(const UmaTextureLookupKey& key, ID3D12Resource* expectedResource) noexcept;
    size_t EraseByAddress(const void* owner, UINT64 addr) noexcept;

private:
    UmaTextureShardedReadCache() noexcept = default;
    ShardedOpenAddressedTable<UmaTextureLookupKey, Microsoft::WRL::ComPtr<ID3D12Resource>, UmaTextureLookupKeyHash, kShardCount> table_;
};

// 64-way SRWLOCK-sharded flat open-addressed read cache mirroring umaTexturesByNative_
// so ResolveUmaTextureByNative on 3D material / UMA sync / UI hot paths never acquires mutex_.
class UmaTextureMetaByNativeCache final {
public:
    static constexpr size_t kShardCount = 64u;

    static UmaTextureMetaByNativeCache& Instance() noexcept;

    bool Lookup(UINT64 ownerEpoch, const ID3D12Resource* native,
                ScarlettSrvBackingResolver::UmaTextureMeta& out) noexcept;
    void Insert(UINT64 ownerEpoch, const ID3D12Resource* native,
                const ScarlettSrvBackingResolver::UmaTextureMeta& meta) noexcept;
    void EraseIfMatch(UINT64 ownerEpoch, const ID3D12Resource* native) noexcept;

private:
    struct Key {
        UINT64 ownerEpoch = 0ull;
        const ID3D12Resource* native = nullptr;
        bool operator==(const Key& o) const noexcept = default;
    };
    struct KeyHash {
        size_t operator()(const Key& k) const noexcept;
    };

    UmaTextureMetaByNativeCache() noexcept = default;
    ShardedOpenAddressedTable<Key, ScarlettSrvBackingResolver::UmaTextureMeta, KeyHash, kShardCount> table_;
};

// 64-way SRWLOCK-sharded content-coherency tracker for materialized UMA textures.
// Tracks the last uploaded CPU content digest and minimum uploaded mip level so:
//   - dynamic CPU-updated textures (Bink2 YUV planes, Scaleform font/glyph atlases, HUD)
//     detect overwritten CPU bytes and re-upload asynchronously;
//   - MEM_RESERVE or mip-clamped streaming textures upgrade automatically once mip 0
//     becomes committed and resident.
struct UmaTextureCoherencyEntry {
    UINT64 titleAddr = 0ull;
    UINT64 totalBytes = 0ull;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
    UINT minUploadedMip = UINT_MAX;
    bool uploaded = false;
    bool hasDigest = false;
    bool isPinned = false;
    D3D12_RESOURCE_DESC resolvedScarlettDesc{};
    UINT64 lastCheckedFrame = 0ull;
    UINT allocatedBaseMip = 0u;
    uint64_t xcrdapiWriteEpoch = 0ull;
    UINT64 lastCheckedXmemGen = 0ull;
    UINT wantedBaseMip = 0u;
    UINT64 heldBytes = 0ull;
    UINT64 digestBytes = 0ull;
    bool fromRegistry = false;
    DXGI_FORMAT neutralHintFmt = DXGI_FORMAT_UNKNOWN;
};

bool ShouldUseFullUmaTextureDigest(
    UINT64 totalBytes, DXGI_FORMAT scarlettFmt, bool isPinned) noexcept;

class UmaTextureCoherencyCache final {
public:
    static constexpr size_t kShardCount = 64u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    static UmaTextureCoherencyCache& Instance() noexcept;

    bool Lookup(ID3D12Resource* res, UmaTextureCoherencyEntry& out) noexcept;
    void Upsert(ID3D12Resource* res, const UmaTextureCoherencyEntry& entry) noexcept;
    void UpdateIfPresent(ID3D12Resource* res,
                         bool hasDigest, uint64_t digestLo, uint64_t digestHi,
                         UINT minUploadedMip, bool uploaded,
                         UINT64 lastCheckedFrame = 0ull,
                         uint64_t xcrdapiWriteEpoch = UINT64_MAX) noexcept;
    void NoteCheckedFrame(ID3D12Resource* res, UINT64 frame,
                          uint64_t xcrdapiWriteEpoch = UINT64_MAX,
                          UINT64 xmemGen = UINT64_MAX) noexcept;
    void LowerWantedBaseMip(ID3D12Resource* res, UINT wantedBaseMip) noexcept;
    void MoveSource(ID3D12Resource* res, UINT64 oldVa, UINT64 newVa) noexcept;
    void Erase(ID3D12Resource* res) noexcept;

    // Updates digest/upload fields of an existing entry in place without touching
    // srv_backing-owned mip/pin/heldBytes metadata.
    void UpdateDigestIfPresent(ID3D12Resource* res,
                               UINT64 digestBytes,
                               bool hasDigest,
                               uint64_t digestLo,
                               uint64_t digestHi,
                               bool uploaded,
                               UINT minUploadedMip) noexcept
    {
        if (!res) return;
        TextureContentStore::Instance().UnindexResource(res);
        auto& shard = shards_[ShardIndex(res)];
        ExclusiveSrwLockGuard guard(shard.lock);
        if (const auto it = shard.entries.find(res); it != shard.entries.end()) {
            ApplyDigestLocked(it->second, digestBytes, hasDigest, digestLo, digestHi, uploaded, minUploadedMip);
        }
    }

    // Updates digest/upload fields in place if present (preserving srv_backing metadata
    // for synthetic textures), or inserts a new entry for title-registered textures.
    void UpdateDigestOrInsert(ID3D12Resource* res,
                              UINT64 titleAddr,
                              UINT64 fullBytes,
                              UINT64 digestBytes,
                              const D3D12_RESOURCE_DESC& scarlettDesc,
                              uint64_t digestLo,
                              uint64_t digestHi,
                              bool uploaded) noexcept
    {
        if (!res) return;
        TextureContentStore::Instance().UnindexResource(res);
        if (ScarlettResourceAddressRegistry::GetNativeUnregisterHook() != &EraseFromRegistryHook) {
            ScarlettResourceAddressRegistry::SetNativeUnregisterHook(&EraseFromRegistryHook);
        }
        auto& shard = shards_[ShardIndex(res)];
        ExclusiveSrwLockGuard guard(shard.lock);
        if (const auto it = shard.entries.find(res); it != shard.entries.end()) {
            auto& entry = it->second;
            ApplyDigestLocked(entry, digestBytes, true, digestLo, digestHi, uploaded, 0u);
            if (entry.fromRegistry) {
                entry.titleAddr = titleAddr;
                entry.totalBytes = (fullBytes != 0ull) ? fullBytes : digestBytes;
                entry.resolvedScarlettDesc = scarlettDesc;
            }
            return;
        }
        try {
            UmaTextureCoherencyEntry created{};
            created.titleAddr = titleAddr;
            created.totalBytes = (fullBytes != 0ull) ? fullBytes : digestBytes;
            created.digestLo = digestLo;
            created.digestHi = digestHi;
            created.minUploadedMip = uploaded ? 0u : UINT_MAX;
            created.uploaded = uploaded;
            created.hasDigest = true;
            // Registry textures are title-owned (not in srv_backing's LRU); mark pinned
            // and fromRegistry with zero heldBytes so they never enter synthetic trimming.
            created.isPinned = true;
            created.resolvedScarlettDesc = scarlettDesc;
            created.digestBytes = digestBytes;
            created.fromRegistry = true;
            shard.entries.emplace(res, created);
        } catch (...) {
        }
    }

private:
    UmaTextureCoherencyCache() noexcept = default;

    static void ApplyDigestLocked(UmaTextureCoherencyEntry& entry,
                                  UINT64 digestBytes, bool hasDigest,
                                  uint64_t digestLo, uint64_t digestHi,
                                  bool uploaded, UINT minUploadedMip) noexcept
    {
        entry.hasDigest = hasDigest;
        entry.digestLo = digestLo;
        entry.digestHi = digestHi;
        entry.digestBytes = digestBytes;
        if (uploaded) {
            entry.uploaded = true;
            if (minUploadedMip < entry.minUploadedMip) entry.minUploadedMip = minUploadedMip;
        }
    }

    static void EraseFromRegistryHook(ID3D12Resource* res) noexcept
    {
        Instance().Erase(res);
    }

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional cache-line padding per shard
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::unordered_map<ID3D12Resource*, UmaTextureCoherencyEntry> entries;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    static size_t ShardIndex(ID3D12Resource* res) noexcept;

    std::array<Shard, kShardCount> shards_{};
};

UINT64 QueryXMemMappingGenerationSrv() noexcept;

// A source notification bypasses these idle deadlines. They only limit speculative
// scans for bytes written without an XMem or XCRDAPI notification.
inline UINT64 StreamingRecheckDelayMs(UINT8 noProgressProbes) noexcept
{
    constexpr UINT64 delays[] = {50ull, 50ull, 100ull, 200ull, 500ull};
    return delays[(std::min)(static_cast<size_t>(noProgressProbes), std::size(delays) - 1u)];
}

inline UINT8 NextStreamingRecheckBackoff(UINT8 noProgressProbes, bool sourceChanged, bool progressed) noexcept
{
    if (progressed) return 0u;
    return sourceChanged ? 1u : (std::min)(static_cast<UINT8>(noProgressProbes + 1u), UINT8{4u});
}

struct StreamingRecheckEntry {
    void* owner = nullptr;
    ID3D12Resource* resource = nullptr;
    UINT64 titleAddr = 0ull;
    UINT64 aliasAddr = 0ull;
    UINT64 totalBytes = 0ull;
    UmaTextureLookupKey lookupKey{};
    UINT minResidentMip = 0u;
    UINT allocatedBaseMip = 0u;
    uint64_t lastProbedXcrdapiEpoch = 0ull;
    UINT64 lastProbedXmemGen = 0ull;
    UINT64 lastProbedTickMs = 0ull;
    bool isBcCreateFmt = false;
    UINT64 heldBytes = 0ull;
    UINT8 recheckLooks = 0u;
    UINT64 nextRecheckFrame = 0ull;
    bool postUploadWatch = false;
    UINT8 noProgressProbes = 0u;
    UINT64 bindingToken = 0ull;
    bool sharedWriteWatch = false;
};

// Phase-1 A05 instrumentation: outcome of one StreamingRecheckCursor::Collect call.
struct StreamingRecheckCollectOutcome {
    UINT64 scannedItems = 0ull;
    UINT64 matchedItems = 0ull;
    bool emptyRegistry = false;
    bool aborted = false;
};

// Phase-1 A05 instrumentation: exclusive-section hold histogram split by section kind.
// Bucket upper bounds are defined with the recording code in the pools implementation.
struct StreamingRecheckHoldStats final {
    static constexpr size_t kBucketCount = 22u;
    std::atomic<UINT64> scanTotalTicks{0ull};
    std::atomic<UINT64> mutationTotalTicks{0ull};
    std::atomic<UINT64> scanSamples{0ull};
    std::atomic<UINT64> mutationSamples{0ull};
    std::atomic<UINT64> scanMaxUs{0ull};
    std::atomic<UINT64> mutationMaxUs{0ull};
    std::array<std::atomic<UINT64>, kBucketCount> scanBuckets{};
    std::array<std::atomic<UINT64>, kBucketCount> mutationBuckets{};

    void Record(bool scanSection, UINT64 ticks) noexcept;
    UINT64 TotalTicks(bool scanSection) const noexcept;
    UINT64 Samples(bool scanSection) const noexcept;
    UINT64 MaxUs(bool scanSection) const noexcept;
    UINT64 PercentileUs(bool scanSection, UINT64 pct) const noexcept;
};

struct StreamingRecheckRegistryStats {
    UINT64 collectCalls = 0ull;
    UINT64 scannedItems = 0ull;
    UINT64 matchedItems = 0ull;
    UINT64 zeroMatchCalls = 0ull;
    UINT64 emptyFastSkips = 0ull;
    UINT64 abortedBatches = 0ull;
    UINT64 resumeCalls = 0ull;
    UINT64 resumeRepositions = 0ull;
    UINT64 scanHoldSamples = 0ull;
    double scanHoldTotalMs = 0.0;
    UINT64 scanHoldP50Us = 0ull;
    UINT64 scanHoldP95Us = 0ull;
    UINT64 scanHoldP99Us = 0ull;
    UINT64 scanHoldMaxUs = 0ull;
    UINT64 mutationHoldSamples = 0ull;
    double mutationHoldTotalMs = 0.0;
    UINT64 mutationHoldP50Us = 0ull;
    UINT64 mutationHoldP95Us = 0ull;
    UINT64 mutationHoldP99Us = 0ull;
    UINT64 mutationHoldMaxUs = 0ull;
};

// Phase-1 A05 instrumentation: per-registry counters. Each registry owns one instance.
struct StreamingRecheckRegistryCounters final {
    std::atomic<UINT64> collectCalls{0ull};
    std::atomic<UINT64> scannedItems{0ull};
    std::atomic<UINT64> matchedItems{0ull};
    std::atomic<UINT64> zeroMatchCalls{0ull};
    std::atomic<UINT64> emptyFastSkips{0ull};
    std::atomic<UINT64> abortedBatches{0ull};
    std::atomic<UINT64> resumeCalls{0ull};
    std::atomic<UINT64> resumeRepositions{0ull};
    StreamingRecheckHoldStats holdStats;

    StreamingRecheckRegistryStats Snapshot() const noexcept;
};

// The registry lock protects each owner's scan separately from capacity eviction.
class StreamingRecheckCursor final {
public:
    template <typename Entry>
    UINT64 Collect(const std::vector<Entry>& entries, void* owner, size_t maxCount,
                   std::vector<Entry>& out,
                   StreamingRecheckCollectOutcome* outcome = nullptr) noexcept
    {
        if (outcome) *outcome = StreamingRecheckCollectOutcome{};
        out.clear();
        if (!owner || maxCount == 0u || entries.empty()) {
            if (outcome) outcome->emptyRegistry = entries.empty();
            return 0ull;
        }
        const size_t total = entries.size();
        const size_t limit = (std::min)(maxCount, total);
        size_t scannedCount = 0u;
        try {
            out.reserve(limit);
            auto& scan = scans_[owner];
            size_t idx = scan.next % total;
            for (; scannedCount < total && out.size() < limit; ++scannedCount) {
                if (entries[idx].owner == owner) out.push_back(entries[idx]);
                idx = (idx + 1u) % total;
            }
            if (outcome) {
                outcome->scannedItems = static_cast<UINT64>(scannedCount);
                outcome->matchedItems = static_cast<UINT64>(out.size());
            }
            scan.next = idx;
            scan.ticket = ++ticket_;
            return scan.ticket;
        } catch (...) {
            out.clear();
            if (outcome) {
                outcome->scannedItems = static_cast<UINT64>(scannedCount);
                outcome->matchedItems = 0ull;
                outcome->aborted = true;
            }
            return 0ull;
        }
    }

    template <typename Entry, typename Index>
    void Resume(void* owner, UINT64 ticket, std::span<const Entry> unvisited,
                const std::vector<Entry>& entries,
                const Index& indexByRes,
                bool* repositioned = nullptr) noexcept
    {
        if (repositioned) *repositioned = false;
        const auto scan = scans_.find(owner);
        if (scan == scans_.end() || scan->second.ticket != ticket) return;
        // Eviction can swap vector slots while the batch is processed outside the lock.
        for (const auto& entry : unvisited) {
            const auto [first, last] = indexByRes.equal_range(entry.resource);
            for (auto found = first; found != last; ++found) {
                const auto& live = entries[found->second];
                if (live.owner != owner || live.titleAddr != entry.titleAddr) continue;
                if constexpr (requires { entry.lookupKey; entry.bindingToken; }) {
                    if (live.lookupKey != entry.lookupKey || live.bindingToken != entry.bindingToken) continue;
                }
                scan->second.next = found->second;
                if (repositioned) *repositioned = true;
                return;
            }
        }
    }

    void Forget(void* owner) noexcept { scans_.erase(owner); }

private:
    struct Scan {
        size_t next = 0u;
        UINT64 ticket = 0ull;
    };
    std::unordered_map<void*, Scan> scans_;
    UINT64 ticket_ = 0ull;
};

class UmaStreamingRecheckRegistry final {
public:
    static constexpr size_t kMaxTrackedEntries = 8192u;

    static UmaStreamingRecheckRegistry& Instance() noexcept;

    void RegisterOrUpdate(const StreamingRecheckEntry& entry) noexcept;
    void UpdateProbedState(
        const StreamingRecheckEntry& entry,
        uint64_t xcrdapiEpoch,
        UINT64 xmemGen,
        UINT64 tickMs,
        UINT8 noProgressProbes) noexcept;
    void AdvancePostUploadWatch(
        const StreamingRecheckEntry& entry,
        UINT8 nextLooks,
        UINT64 nextFrame,
        uint64_t xcrdapiEpoch,
        UINT64 xmemGen,
        UINT64 tickMs) noexcept;
    void EnqueuePendingRebindVa(void* owner, UINT64 titleVa, UINT64 aliasVa = 0ull) noexcept;
    void DrainPendingRebindVas(void* owner, std::vector<UINT64>& outRebindVas) noexcept;
    void EraseByResource(ID3D12Resource* resource, const UmaTextureLookupKey* expectedKey = nullptr,
                         UINT64 bindingToken = UINT64_MAX) noexcept;
    void EraseByOwner(void* owner) noexcept;
    UINT64 CollectBatch(void* owner, size_t maxCount, std::vector<StreamingRecheckEntry>& out) noexcept;
    void ResumeBatch(void* owner, UINT64 ticket, std::span<const StreamingRecheckEntry> unvisited) noexcept;
    StreamingRecheckRegistryStats SnapshotStats() noexcept;

private:
    struct PendingRebindVa {
        void* owner = nullptr;
        UINT64 va = 0ull;
    };
    using ResourceIndex = std::unordered_multimap<ID3D12Resource*, size_t>;
    ResourceIndex::iterator FindBindingLocked(ID3D12Resource* resource, const UmaTextureLookupKey& key) noexcept;
    void SwapEntriesLocked(size_t first, size_t second) noexcept;
    void EraseEntryLocked(ResourceIndex::iterator found) noexcept;
    UmaStreamingRecheckRegistry() noexcept = default;
    SRWLOCK lock_ = SRWLOCK_INIT;
    // Transient rechecks occupy the prefix. Live shared bindings in the tail
    // are removed by their owning binding and do not compete for this quota.
    std::vector<StreamingRecheckEntry> entries_;
    ResourceIndex indexByRes_;
    size_t transientCount_ = 0u;
    std::vector<PendingRebindVa> pendingRebindVas_;
    StreamingRecheckCursor scan_;
    StreamingRecheckRegistryCounters counters_;
    size_t evictionCursor_ = 0u;
};

// Uploads mips [startMip .. endMipExclusive) across all slices of a placed texture.
HRESULT UploadPlacedTextureMipRangeNow(
    ScarlettUmaUploader& uploader,
    ID3D12Resource& dstTex,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const ScarlettTextureLayout& layout,
    UINT64 srcBaseVa,
    UINT startMip,
    UINT endMipExclusive,
    bool skipIfAllZero = true) noexcept;

// Uploads readable non-zero subresources, leaving never-published zero slices/mips neutral.
// A full-range refresh may also pass the title VA to republish a verified zero on the same
// CPU-owned native backing and physical mapping where that subresource was already uploaded.
HRESULT UploadNonZeroSubresourcesOnly(
    ScarlettUmaUploader& uploader,
    ID3D12Resource& dstTex,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const ScarlettTextureLayout& layout,
    UINT64 srcBaseVa,
    UINT startMip,
    UINT endMipExclusive,
    UINT& outMinUploadedMip,
    bool& outUploadedAny,
    UINT64 refreshTitleVa = 0ull) noexcept;

struct PlacedUmaTextureRecheckEntry {
    void* owner = nullptr;
    ID3D12Resource* resource = nullptr;
    UINT64 titleAddr = 0ull;
    UINT64 aliasAddr = 0ull;
    UINT64 totalBytes = 0ull;
    D3D12_RESOURCE_DESC scarlettDesc{};
    std::weak_ptr<ScarlettResourceAddressRegistry> registryWeak;
    std::weak_ptr<ScarlettUmaUploader> uploaderWeak;
    uint64_t lastProbedXcrdapiEpoch = 0ull;
    UINT64 lastProbedXmemGen = 0ull;
    UINT64 lastProbedTickMs = 0ull;
    UINT uploadedMinMip = UINT_MAX;
    bool uploaded = false;
    UINT8 postUploadLooks = 0u;
    UINT64 nextWatchFrame = 0ull;
    UINT8 noProgressProbes = 0u;
};

struct StreamingRecheckTelemetry;

// Tracks non-RT/DS/UAV placed UMA textures (including direct-bindless textures that
// never pass through bound root descriptor tables) so async XCRDAPI/XMem arrivals
// seamlessly upgrade neutral-gray or partial-mip textures in place on Present.
class PlacedUmaTextureRecheckRegistry final {
public:
    static constexpr size_t kMaxTrackedEntries = 4096u;

    static PlacedUmaTextureRecheckRegistry& Instance() noexcept;

    void RegisterOrUpdate(const PlacedUmaTextureRecheckEntry& entry) noexcept;
    void UpdateState(
        ID3D12Resource* resource,
        UINT uploadedMinMip,
        bool uploaded,
        UINT8 postUploadLooks,
        UINT64 nextWatchFrame,
        uint64_t xcrdapiEpoch,
        UINT64 xmemGen,
        UINT64 tickMs,
        UINT8 noProgressProbes = 0u) noexcept;
    void EraseByResource(ID3D12Resource* resource) noexcept;
    void EraseByOwner(void* owner) noexcept;
    void RunForOwner(
        void* owner,
        UINT64 curFrameIndex,
        UINT64 curXmemGen,
        UINT64 nowMs,
        StreamingRecheckTelemetry& outTelemetry) noexcept;
    StreamingRecheckRegistryStats SnapshotStats() noexcept;

private:
    PlacedUmaTextureRecheckRegistry() noexcept = default;
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::atomic<size_t> count_{0u};
    std::vector<PlacedUmaTextureRecheckEntry> entries_;
    std::unordered_map<ID3D12Resource*, size_t> indexByRes_;
    StreamingRecheckCursor scan_;
    StreamingRecheckRegistryCounters counters_;
    size_t evictionCursor_ = 0u;
};

} // namespace srv_backing
} // namespace pc_compat

namespace pc_compat {
namespace srv_backing {

// CRTP IUnknown base for SetPrivateDataInterface sidecars/leases (zero extra vtable slots).
template <typename Derived>
class PrivateDataIUnknownBase : public IUnknown {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown)) {
            *ppvObject = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) delete static_cast<Derived*>(this);
        return remaining;
    }

private:
    std::atomic<ULONG> refs_{1u};
};

// Attached via SetPrivateDataInterface to every cached UMA texture so that when the
// resource is destroyed it removes its entry from UmaTextureShardedReadCache.
class UmaTextureSidecarHook final : public PrivateDataIUnknownBase<UmaTextureSidecarHook> {
public:
    UmaTextureSidecarHook(const UmaTextureLookupKey& key, UINT64 ownerEpoch, ID3D12Resource* res) noexcept;

private:
    friend class PrivateDataIUnknownBase<UmaTextureSidecarHook>;
    ~UmaTextureSidecarHook() noexcept;

    UmaTextureLookupKey key_{};
    UINT64 ownerEpoch_ = 0ull;
    ID3D12Resource* resourcePtr_ = nullptr;
};

// Per-key single-flight coordinator eliminating concurrent duplicate D3D12 resource
// creations when multiple worker threads miss the same deferred UMA texture simultaneously.
class UmaTextureInFlightTable final {
public:
    static constexpr size_t kShardCount = 64u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    struct Entry {
        UmaTextureLookupKey key{};
        size_t shardIdx = 0u;
        bool done = false;
        HRESULT hr = E_FAIL;
        Microsoft::WRL::ComPtr<ID3D12Resource> result;
    };

    static UmaTextureInFlightTable& Instance() noexcept;

    // Returns true if the caller owns creation of 'key' (and MUST call Complete on outEntry).
    // Returns false if a peer thread already created 'key' and outWaitHr/outWaitRes hold its result.
    bool AcquireOrWait(const UmaTextureLookupKey& key,
                       HRESULT& outWaitHr,
                       Microsoft::WRL::ComPtr<ID3D12Resource>& outWaitRes,
                       std::shared_ptr<Entry>& outEntry) noexcept;

    void Complete(const std::shared_ptr<Entry>& entry,
                  HRESULT hr,
                  const Microsoft::WRL::ComPtr<ID3D12Resource>& res) noexcept;

private:
    UmaTextureInFlightTable() noexcept = default;

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional cache-line alignment for SRWLOCK shards
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
        std::vector<std::shared_ptr<Entry>> entries;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    std::array<Shard, kShardCount> shards_;
};

inline constexpr UINT64 kPlacedHeapOomCooldownMs = 2000ull;
inline constexpr UINT64 kL1CommittedOomCooldownMs = 1500ull;
inline constexpr UINT64 kUmaOomPanicTrimCooldownMs = 1000ull;
inline constexpr UINT64 kOomCooldownResetFreedBytes = 16ull * 1024ull * 1024ull;

inline bool IsDeviceRemovedHr(HRESULT hr) noexcept
{
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

bool IsDepthStencilOrPlanarOrVideoFormat(DXGI_FORMAT fmt) noexcept;
bool IsValidUmaTextureNativeDesc(const D3D12_RESOURCE_DESC& desc) noexcept;

struct PlacedPoolHeap {
    ID3D12Device* device = nullptr; // Non-owning identity tag.
    Microsoft::WRL::ComPtr<ID3D12Heap> heap;
    UINT64 capacity = kPlacedUmaPoolHeapBytes;
    SRWLOCK lock = SRWLOCK_INIT;
    // Retained across whole-heap frees (unlike the list high-water mark,
    // which resets) so recycled classification for zero-clear is stable.
    UINT64 highWaterOffset = 0ull;
    std::atomic<UINT64> usedBytes{0ull};
    std::atomic<UINT64> maxContiguousFreeBytes{kPlacedUmaPoolHeapBytes};
    pc_compat::memory::CoalescingFreeList freeList;
    // Set once before publishing this heap, only if its native parent was tagged.
    std::shared_ptr<PhysicalMemoryAccount> streamedAccount;

    bool CanPossiblyFit(UINT64 alignedSize) const noexcept;
    void UpdateMaxFreeBytesLocked() noexcept;
    bool Allocate(UINT64 alignedSize, UINT64& outOffset, bool& outIsRecycled) noexcept;
    bool TryAllocate(UINT64 alignedSize, UINT64& outOffset, bool& outIsRecycled) noexcept;
    bool AllocateLocked(UINT64 alignedSize, UINT64& outOffset, bool& outIsRecycled) noexcept;
    void Free(UINT64 offset, UINT64 alignedSize) noexcept;
    ~PlacedPoolHeap() noexcept;
};

// Attached via SetPrivateDataInterface to every placed UMA texture so the backing
// ID3D12Heap stays alive for the exact lifetime of the placed ID3D12Resource (including
// retired-ring and in-flight command-list keepAlive references) and returns its slot
// only after the last COM reference drops to zero (zero aliasing hazard).
class PlacedHeapLeaseObject final : public PrivateDataIUnknownBase<PlacedHeapLeaseObject> {
public:
    PlacedHeapLeaseObject(std::shared_ptr<PlacedPoolHeap> poolHeap, UINT64 offset, UINT64 size) noexcept;

private:
    friend class PrivateDataIUnknownBase<PlacedHeapLeaseObject>;
    ~PlacedHeapLeaseObject() noexcept;

    std::shared_ptr<PlacedPoolHeap> poolHeap_;
    UINT64 offset_ = 0ull;
    UINT64 size_ = 0ull;
};

class PlacedUmaTextureHeapPool final {
public:
    static PlacedUmaTextureHeapPool& Instance() noexcept;

    bool IsDeviceRemoved(ID3D12Device* device) noexcept;
    void MarkDeviceRemoved(ID3D12Device* device) noexcept;
    bool IsL1CommittedOomCooldownActive(ID3D12Device* device) noexcept;
    void NoteL1CommittedOom(ID3D12Device* device) noexcept;
    void ClearOomCooldownsOnFreedBytes(ID3D12Device* device, UINT64 freedBytes) noexcept;
    bool TryAcquirePanicTrimSlot(ID3D12Device* device) noexcept;
    static bool IsEligibleForPlacedHeap(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& nativeDesc,
        UINT64& outAlignedSize,
        const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo = nullptr,
        UINT64* outPlacementAlignment = nullptr,
        bool allowSmall4k = true) noexcept;

    // Returns:
    //   S_OK       : created placed texture with lifetime lease attached
    //   S_FALSE    : resource is not eligible for the placed heap pool (or heap-create cooldown active)
    //   FAILED(hr) : CreateHeap / CreatePlacedResource / lease attachment failed
    HRESULT TryCreatePlacedTexture(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& nativeDesc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
        const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo = nullptr,
        bool* outNeedsZeroClear = nullptr,
        UINT64* outPlacedBytes = nullptr) noexcept;

    void PruneExpired(ID3D12Device* device) noexcept;
    void TrimEmptySpares(ID3D12Device* device) noexcept;
    void ReleaseForDevice(ID3D12Device* device) noexcept;

    struct ActiveHeapCapacity {
        UINT64 small4kBytes = 0ull;
        UINT64 standard64kBytes = 0ull;
        [[nodiscard]] UINT64 TotalBytes() const noexcept { return small4kBytes + standard64kBytes; }
    };

    // Process-wide allocator entries. A tagged native heap can outlive its
    // registry entry, so this is not the physical budget's COM lifetime total.
    [[nodiscard]] ActiveHeapCapacity SnapshotActiveHeapCapacity() noexcept;
    [[nodiscard]] UINT64 LiveHeapCapacityBytes() noexcept
    {
        return SnapshotActiveHeapCapacity().TotalBytes();
    }
    // Scoped variant: nullptr device/account matches any. Account filtering
    // uses the parent heap's tagged streamedAccount (untagged heaps only
    // match a null account filter).
    UINT64 LiveHeapFreeBytesFor(
        ID3D12Device* device,
        const std::shared_ptr<PhysicalMemoryAccount>& account) noexcept;

    struct PlacementCounters {
        UINT64 placements = 0ull;
        UINT64 newHeaps = 0ull;
    };

    [[nodiscard]] PlacementCounters SnapshotPlacementCounters() noexcept
    {
        return {
            placements_.load(std::memory_order_relaxed),
            newHeaps_.load(std::memory_order_relaxed)};
    }

private:
    enum class PoolKind : size_t {
        Std64K = 0u,
        Small4K = 1u,
        Count = 2u,
    };

    using HeapList = std::vector<std::weak_ptr<PlacedPoolHeap>>;

    struct DevicePoolEntry {
        std::array<HeapList, static_cast<size_t>(PoolKind::Count)> pools;
        std::array<std::shared_ptr<PlacedPoolHeap>, static_cast<size_t>(PoolKind::Count)> warmSpares;
        std::atomic<UINT64> heapCreateOomCooldownUntilMs{0ull};
        std::atomic<UINT64> l1CommittedOomCooldownUntilMs{0ull};
        std::atomic<UINT64> lastPanicTrimMs{0ull};
        std::atomic<bool> small4kRejected{false};
        std::array<std::atomic<UINT64>, 4> rejectedPlacedFormats{};

        bool IsFormatRejected(DXGI_FORMAT fmt) const noexcept;
        void MarkFormatRejected(DXGI_FORMAT fmt) noexcept;
    };

    std::shared_ptr<DevicePoolEntry> FindDeviceEntry(ID3D12Device* device) noexcept;
    std::shared_ptr<DevicePoolEntry> GetOrCreateDeviceEntry(ID3D12Device* device) noexcept;

    PlacedUmaTextureHeapPool() noexcept = default;
    ~PlacedUmaTextureHeapPool() noexcept = default;

    SRWLOCK lock_ = SRWLOCK_INIT;
    std::atomic<ID3D12Device*> lastRemovedDevice_{nullptr};
    std::atomic<UINT64> placements_{0ull};
    std::atomic<UINT64> newHeaps_{0ull};
    std::unordered_map<ID3D12Device*, std::shared_ptr<DevicePoolEntry>> devices_;
};

// Lock-free 2-way set-associative texture recency tracker (zero heap allocs, zero locks).
// Protects textures touched within the last 16 frames from premature soft-trim eviction
// (essential at 2-5 FPS, during UI/3D frame alternation, and for multi-frame passes).
class UmaTextureRecencyTracker final {
public:
    static constexpr UINT64 kDefaultRecencyWindowFrames = 16ull;
    static constexpr size_t kSets = 32768u;
    static constexpr size_t kWays = 2u;

    static UmaTextureRecencyTracker& Instance() noexcept;

    void UpdateCurrentFrame(UINT64 frame) noexcept;

    UINT64 CurrentFrame() const noexcept
    {
        return currentFrame_.load(std::memory_order_acquire);
    }

    void NoteTouched(const ID3D12Resource* res, UINT64 frame = 0ull) noexcept;
    bool IsRecentlyTouched(
        const ID3D12Resource* res,
        UINT64 curFrame,
        UINT64 windowFrames = kDefaultRecencyWindowFrames) const noexcept;

private:
    UmaTextureRecencyTracker() noexcept = default;

    static UINT64 HashPtr(const ID3D12Resource* res) noexcept;

    std::atomic<UINT64> currentFrame_{0ull};
    std::array<std::atomic<UINT64>, kSets * kWays> entries_{};
};

// Counters for the live allocation-side maintenance path.

// Returns the D3D12 typeless family for a DXGI_FORMAT, or DXGI_FORMAT_UNKNOWN if none.
// Used to prevent invalid cross-codec block-compressed casts (e.g. BC1 <-> BC4 or BC3 <-> BC5/BC7)
// and to allow linear/sRGB or UNORM/SNORM views of the same UMA texture to share one typeless resource.
DXGI_FORMAT TypelessFamilyForFormat(DXGI_FORMAT fmt) noexcept;

// Packs optional deferred Cube/Array subset view (firstSlice, sliceCount) into the
// upper 32 bits of DeferredUmaTextureDesc::scarlettDesc.Alignment while preserving
// lower 32 bits of the original Scarlett alignment.
inline constexpr UINT64 kDeferredSubsetViewSentinelBit = 0x8000000000000000ull;
inline constexpr UINT64 kDeferredSubsetSliceMask = 0x7FFFull;

inline constexpr UINT64 PackDeferredSubsetViewAlignment(
    UINT64 baseAlignment, UINT firstSlice, UINT sliceCount) noexcept
{
    const UINT64 low32 = baseAlignment & 0xFFFFFFFFull;
    const UINT64 hiFirst = (static_cast<UINT64>(firstSlice) & kDeferredSubsetSliceMask) << 47u;
    const UINT64 hiCount = (static_cast<UINT64>(sliceCount) & kDeferredSubsetSliceMask) << 32u;
    return kDeferredSubsetViewSentinelBit | hiFirst | hiCount | low32;
}

inline constexpr bool UnpackDeferredSubsetViewAlignment(
    UINT64 encodedAlignment, UINT& outFirstSlice, UINT& outSliceCount) noexcept
{
    if ((encodedAlignment & kDeferredSubsetViewSentinelBit) == 0ull) {
        outFirstSlice = 0u;
        outSliceCount = 0u;
        return false;
    }
    outFirstSlice = static_cast<UINT>((encodedAlignment >> 47u) & kDeferredSubsetSliceMask);
    outSliceCount = static_cast<UINT>((encodedAlignment >> 32u) & kDeferredSubsetSliceMask);
    return true;
}

inline constexpr UINT64 StripDeferredSubsetViewAlignment(UINT64 encodedAlignment) noexcept
{
    return (encodedAlignment & kDeferredSubsetViewSentinelBit) != 0ull
        ? (encodedAlignment & 0xFFFFFFFFull)
        : encodedAlignment;
}

// Safely rounds small (< 4x4) or non-multiple-of-4 BC texture dimensions up to a multiple
// of 4 when every mip level preserves identical 4x4 block dimensions.
bool TryNormalizeSmallBcDimensions(
    D3D12_RESOURCE_DIMENSION dim,
    DXGI_FORMAT createFmt,
    UINT64& ioWidth,
    UINT& ioHeight,
    UINT effectiveMips,
    UINT maxDimExtent) noexcept;

struct CpuUmaPurgePostWork {
    void (*evictionFn)(void*, ID3D12Resource*) = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<PhysicalMemoryAccount> budget;
    UINT64 droppedTexBytes = 0ull;
    UINT64 droppedBufBytes = 0ull;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    ID3D12Device* pruneDevice = nullptr;
};

template <typename Fn>
class OwnerCallbackRegistry final {
public:
    struct Entry {
        void* owner = nullptr;
        Fn fn = nullptr;
    };

    void Register(void* owner, Fn fn) noexcept
    {
        if (!owner || !fn) return;
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : entries_) {
            if (entry.owner == owner) return;
        }
        try {
            entries_.push_back(Entry{owner, fn});
        } catch (...) {
        }
    }

    void Unregister(void* owner) noexcept
    {
        if (!owner) return;
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0u; i < entries_.size(); ++i) {
            if (entries_[i].owner == owner) {
                entries_[i] = entries_.back();
                entries_.pop_back();
                return;
            }
        }
    }

    Fn Find(void* owner) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : entries_) {
            if (entry.owner == owner) return entry.fn;
        }
        return nullptr;
    }

    template <typename Visitor>
    void ForEachLocked(Visitor&& visitor) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : entries_) visitor(entry);
    }

private:
    std::mutex mutex_;
    std::vector<Entry> entries_;
};

class CpuUmaPurgeRegistry final {
public:
    using PurgeLockedFn = size_t (*)(
        void* owner, UINT64 addr, UINT64 secondaryAddr, CpuUmaPurgePostWork& outWork) noexcept;

    static CpuUmaPurgeRegistry& Instance() noexcept;

    void Register(void* owner, PurgeLockedFn fn) noexcept { registry_.Register(owner, fn); }
    void Unregister(void* owner) noexcept { registry_.Unregister(owner); }
    size_t PurgeAtVa(UINT64 titleAddr) noexcept;

private:
    CpuUmaPurgeRegistry() noexcept = default;
    OwnerCallbackRegistry<PurgeLockedFn> registry_;
};

size_t PurgeCpuUmaTextureAtVa(UINT64 titleAddr) noexcept;

struct StreamingRecheckTelemetry {
    UINT64 checks = 0ull;
    UINT64 upgrades = 0ull;
};

class StreamingRecheckResolverRegistry final {
public:
    using RecheckFn = void (*)(
        void* owner,
        UINT64 curFrameIndex,
        UINT64 curXmemGen,
        UINT64 nowMs,
        std::vector<UINT64>& outRebindTitleVas,
        StreamingRecheckTelemetry& outTelemetry) noexcept;

    static StreamingRecheckResolverRegistry& Instance() noexcept;

    void Register(void* owner, RecheckFn fn) noexcept { registry_.Register(owner, fn); }
    void Unregister(void* owner) noexcept { registry_.Unregister(owner); }
    void RunForOwner(
        void* owner,
        UINT64 curFrameIndex,
        UINT64 curXmemGen,
        UINT64 nowMs,
        std::vector<UINT64>& outRebindTitleVas,
        StreamingRecheckTelemetry& outTelemetry) noexcept;

private:
    StreamingRecheckResolverRegistry() noexcept = default;
    OwnerCallbackRegistry<RecheckFn> registry_;
};

struct PreparedDeferredUmaRequest {
    D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    UINT64 resWidth = 0ull;
    UINT resHeight = 0u;
    UINT16 resDepthOrArray = 1u;
    UINT16 effectiveMips = 1u;
    D3D12_RESOURCE_DESC resolvedScarlettDesc{};
    UmaTextureLookupKey lookupKey{};
};

HRESULT PrepareDeferredUmaTextureRequest(
    const void* owner,
    const DeferredUmaTextureDesc& desc,
    UINT maxTexDim,
    UINT max3dDim,
    UINT maxDepthOrArray,
    PreparedDeferredUmaRequest& out) noexcept;

void ResolveUmaProbeAddressWithAlias(
    UINT64 titleAddr, size_t probeBytes, UINT64& outProbeVa, bool& outReadable) noexcept;

bool ProbeInitialUmaResidencyWithAlias(
    UINT64 titleAddr,
    size_t minResidentBytes,
    UINT64& outReadableAddr,
    bool& outIsReservedStreaming) noexcept;

void RefreshFullRangeUmaTextureCoherency(
    ID3D12Device& device,
    ID3D12Resource& tex,
    const UmaTextureCoherencyEntry& cohEntry,
    UINT64 probeVa,
    UINT minResidentMip,
    bool fullDigest,
    bool forceReuploadOnDirty,
    UINT64 curCohFrame,
    uint64_t curXcrdapiEpoch,
    HRESULT (*reuploadFn)(void*, ID3D12Device&, ID3D12Resource&, const D3D12_RESOURCE_DESC&, const void*) noexcept,
    void* reuploadCtx,
    bool* outReuploaded = nullptr) noexcept;

void UploadPartialResidentUmaMipsCoherency(
    ID3D12Resource& tex,
    const UmaTextureCoherencyEntry& cohEntry,
    const ScarlettTextureLayout& cohLayout,
    UINT64 minProbeVa,
    UINT minResidentMip,
    UINT newMinUploadedMip,
    bool fullDigest,
    bool allowZeroWhenPreviouslyUploaded,
    bool requireDigestChangeCheck,
    UINT64 curCohFrame,
    uint64_t curXcrdapiEpoch,
    HRESULT (*reuploadFn)(void*, ID3D12Device&, ID3D12Resource&, const D3D12_RESOURCE_DESC&, const void*) noexcept,
    void* reuploadCtx,
    bool* outReuploaded = nullptr) noexcept;

void RecordTex1dTraceSample(
    bool placed,
    bool ok,
    const char* stage,
    UINT resDim,
    UINT64 width,
    UINT height,
    UINT16 slices,
    UINT16 mips,
    UINT resFmt,
    UINT viewFmt,
    UINT rawLayout,
    UINT resolvedLayout,
    HRESULT hr) noexcept;

// One-shot test seam for the clamped-upgrade overlap copy. When armed, the next
// eligible TryUpgradeClampedTexture decision reports S_FALSE instead of queueing
// CopyOverlappingTextureMips, so the existing full-upload fallback runs unchanged.
// The arm is consumed by that single decision, is inert by default in production,
// and Disarm clears a still-pending arm without any other effect.
void ArmNextClampedUpgradeOverlapCopyFalseForTest() noexcept;
void DisarmClampedUpgradeOverlapCopyFalseForTest() noexcept;

// Queue overlapping subresources asynchronously. An Execute followed by a
// failed Signal still sets queued; the destination cannot be overwritten as a fallback.
HRESULT CopyOverlappingTextureMips(
    const ScarlettSrvBackingResolver& ownerResolver,
    ID3D12Device* device,
    ID3D12Resource* srcTex,
    UINT srcBaseMip,
    ID3D12Resource* dstTex,
    UINT dstBaseMip,
    UINT fullMipLevels,
    UINT slices,
    bool isVolume,
    bool* queued = nullptr) noexcept;

// Computes a full 128-bit content digest across all subresources in [startMip .. endMipExclusive).
// Returns true iff every subresource in the range is readable and non-zero (safe for content sharing).
bool HashResidentMipRange128(
    const ScarlettTextureLayout& layout,
    UINT64 srcBaseVa,
    UINT startMip,
    UINT endMipExclusive,
    uint64_t& outDigestLo,
    uint64_t& outDigestHi) noexcept;

void AppendTex1dTelemetrySummary(std::string& out) noexcept;

} // namespace srv_backing

} // namespace pc_compat
#endif
