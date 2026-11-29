#pragma once

#ifndef PC_COMPAT_SCARLETT_SRV_BACKING_CLASS_DEFINED
#include "../scarlett_srv_backing.h"
#else

#include "srv_backing_xcrdapi_notify.h"

namespace pc_compat {

namespace srv_backing {

inline constexpr UINT64 kPlacedUmaPoolHeapBytes = 32ull * 1024ull * 1024ull;
inline constexpr UINT64 kPlacedUmaPoolAlignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
inline constexpr UINT64 kMaxPlacedUmaTextureBytes = 4ull * 1024ull * 1024ull;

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
    size_t operator()(const UmaTextureLookupKey& k) const noexcept
    {
        UINT64 h = k.address ^ (static_cast<UINT64>(reinterpret_cast<uintptr_t>(k.owner)) * 0x9E3779B185EBCA87ull);
        const UINT64 d0 = (static_cast<UINT64>(k.width) << 32u) | static_cast<UINT64>(k.height);
        const UINT64 d1 = (static_cast<UINT64>(k.dimension) << 32u) |
                          (static_cast<UINT64>(k.depthOrArray) << 16u) |
                          static_cast<UINT64>(k.mipLevels);
        const UINT64 d2 = (static_cast<UINT64>(k.createFormat) << 32u) |
                          static_cast<UINT64>(k.scarlettFormat) ^
                          (static_cast<UINT64>(k.layout) * 0xC2B2AE3D27D4EB4Full);
        h = std::rotl(h ^ d0, 27) * 0xBF58476D1CE4E5B9ull;
        h = std::rotl(h ^ d1, 31) * 0x94D049BB133111EBull;
        h ^= d2;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return static_cast<size_t>(h ? h : 1ull);
    }
};

inline std::atomic<UINT64> g_umaSidecarAttachFailures{0ull};
inline std::atomic<UINT64> g_umaInlineMipUpgradesOk{0ull};

// 64-way SRWLOCK-sharded flat open-addressed read cache mirroring umaTextures_ without
// holding strong COM references. Computes key hash once and probes a contiguous slot array
// with zero linked-list indirection. Evictions erase under shard exclusive lock before
// dropping the resource; Clear()/destructor clean up via UmaTextureSidecarHook.
class UmaTextureShardedReadCache final {
public:
    static constexpr size_t kShardCount = 64u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    static UmaTextureShardedReadCache& Instance() noexcept
    {
        static auto* s_instance = new UmaTextureShardedReadCache();
        return *s_instance;
    }

    bool Lookup(const UmaTextureLookupKey& key,
                Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
    {
        const size_t h = UmaTextureLookupKeyHash{}(key);
        auto& shard = shards_[h & (kShardCount - 1u)];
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
            if (slot.hash == h && slot.key == key && slot.resource) {
                out = slot.resource;
                return true;
            }
            idx = (idx + 1u) & mask;
        }
    }

    void Insert(const UmaTextureLookupKey& key, ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return;
        }
        const size_t h = UmaTextureLookupKeyHash{}(key);
        auto& shard = shards_[h & (kShardCount - 1u)];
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
                    slot.resource = resource;
                    slot.key = key;
                    ++shard.count;
                    return;
                }
                if (slot.hash == h && slot.key == key) {
                    slot.resource = resource;
                    return;
                }
                idx = (idx + 1u) & mask;
            }
        } catch (...) {
            g_umaSidecarAttachFailures.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    void EraseIfMatch(const UmaTextureLookupKey& key, ID3D12Resource* expectedResource) noexcept
    {
        if (!expectedResource) {
            return;
        }
        const size_t h = UmaTextureLookupKeyHash{}(key);
        auto& shard = shards_[h & (kShardCount - 1u)];
        ExclusiveSrwLockGuard guard(shard.lock);
        if (shard.count == 0u || shard.slots.empty()) {
            return;
        }
        const size_t mask = shard.slots.size() - 1u;
        size_t idx = (h >> 6u) & mask;
        for (;;) {
            auto& slot = shard.slots[idx];
            if (slot.hash == 0u) {
                return;
            }
            if (slot.hash == h && slot.key == key) {
                if (slot.resource != expectedResource) {
                    return;
                }
                // Backward-shift deletion preserves open-addressing probe invariants without tombstones.
                size_t hole = idx;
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
                return;
            }
            idx = (idx + 1u) & mask;
        }
    }

    size_t EraseByAddress(const void* owner, UINT64 addr) noexcept
    {
        if (addr == 0ull) {
            return 0u;
        }
        size_t erased = 0u;
        for (auto& shard : shards_) {
            ExclusiveSrwLockGuard guard(shard.lock);
            if (shard.count == 0u || shard.slots.empty()) {
                continue;
            }
            const size_t mask = shard.slots.size() - 1u;
            for (size_t i = 0u; i < shard.slots.size();) {
                const auto& slot = shard.slots[i];
                if (slot.hash != 0u && slot.key.address == addr &&
                    (owner == nullptr || slot.key.owner == owner)) {
                    size_t hole = i;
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
                    ++erased;
                    continue;
                }
                ++i;
            }
        }
        return erased;
    }

private:
    UmaTextureShardedReadCache() noexcept = default;

    struct Slot {
        size_t hash = 0u;
        ID3D12Resource* resource = nullptr;
        UmaTextureLookupKey key{};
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

// 64-way SRWLOCK-sharded flat open-addressed read cache mirroring umaTexturesByNative_
// so ResolveUmaTextureByNative on 3D material / UMA sync / UI hot paths never acquires mutex_.
class UmaTextureMetaByNativeCache final {
public:
    static constexpr size_t kShardCount = 64u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    static UmaTextureMetaByNativeCache& Instance() noexcept
    {
        static auto* s_instance = new UmaTextureMetaByNativeCache();
        return *s_instance;
    }

    bool Lookup(UINT64 ownerEpoch, const ID3D12Resource* native,
                ScarlettSrvBackingResolver::UmaTextureMeta& out) noexcept
    {
        if (ownerEpoch == 0ull || !native) {
            return false;
        }
        const size_t h = HashKey(ownerEpoch, native);
        auto& shard = shards_[h & (kShardCount - 1u)];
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
            if (slot.hash == h && slot.ownerEpoch == ownerEpoch && slot.native == native) {
                out = slot.meta;
                return true;
            }
            idx = (idx + 1u) & mask;
        }
    }

    void Insert(UINT64 ownerEpoch, const ID3D12Resource* native,
                const ScarlettSrvBackingResolver::UmaTextureMeta& meta) noexcept
    {
        if (ownerEpoch == 0ull || !native) {
            return;
        }
        const size_t h = HashKey(ownerEpoch, native);
        auto& shard = shards_[h & (kShardCount - 1u)];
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
                    slot.ownerEpoch = ownerEpoch;
                    slot.native = native;
                    slot.meta = meta;
                    ++shard.count;
                    return;
                }
                if (slot.hash == h && slot.ownerEpoch == ownerEpoch && slot.native == native) {
                    slot.meta = meta;
                    return;
                }
                idx = (idx + 1u) & mask;
            }
        } catch (...) {
            g_umaSidecarAttachFailures.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    void EraseIfMatch(UINT64 ownerEpoch, const ID3D12Resource* native) noexcept
    {
        if (ownerEpoch == 0ull || !native) {
            return;
        }
        const size_t h = HashKey(ownerEpoch, native);
        auto& shard = shards_[h & (kShardCount - 1u)];
        ExclusiveSrwLockGuard guard(shard.lock);
        if (shard.count == 0u || shard.slots.empty()) {
            return;
        }
        const size_t mask = shard.slots.size() - 1u;
        size_t idx = (h >> 6u) & mask;
        for (;;) {
            auto& slot = shard.slots[idx];
            if (slot.hash == 0u) {
                return;
            }
            if (slot.hash == h && slot.ownerEpoch == ownerEpoch && slot.native == native) {
                size_t hole = idx;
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
                return;
            }
            idx = (idx + 1u) & mask;
        }
    }

private:
    UmaTextureMetaByNativeCache() noexcept = default;

    static size_t HashKey(UINT64 ownerEpoch, const ID3D12Resource* native) noexcept
    {
        UINT64 x = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native)) ^
                   (ownerEpoch * 0x9E3779B185EBCA87ull);
        x += 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
        x ^= (x >> 31u);
        return static_cast<size_t>(x ? x : 1ull);
    }

    struct Slot {
        size_t hash = 0u;
        UINT64 ownerEpoch = 0ull;
        const ID3D12Resource* native = nullptr;
        ScarlettSrvBackingResolver::UmaTextureMeta meta{};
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
};

inline bool ShouldUseFullUmaTextureDigest(
    UINT64 totalBytes, DXGI_FORMAT scarlettFmt, bool isPinned, bool alreadyUploaded) noexcept
{
    static_cast<void>(alreadyUploaded);
    if (totalBytes <= 256ull * 1024ull) {
        return true;
    }
    if (isPinned && totalBytes <= 1024ull * 1024ull && scarlettFmt == DXGI_FORMAT_A8_UNORM) {
        return true;
    }
    return false;
}

class UmaTextureCoherencyCache final {
public:
    static constexpr size_t kShardCount = 64u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    static UmaTextureCoherencyCache& Instance() noexcept
    {
        static auto* s_instance = new UmaTextureCoherencyCache();
        return *s_instance;
    }

    bool Lookup(ID3D12Resource* res, UmaTextureCoherencyEntry& out) noexcept
    {
        if (!res) {
            return false;
        }
        auto& shard = shards_[ShardIndex(res)];
        SharedSrwLockGuard guard(shard.lock);
        const auto it = shard.entries.find(res);
        if (it == shard.entries.end()) {
            return false;
        }
        out = it->second;
        return true;
    }

    void Upsert(ID3D12Resource* res, const UmaTextureCoherencyEntry& entry) noexcept
    {
        if (!res) {
            return;
        }
        auto& shard = shards_[ShardIndex(res)];
        ExclusiveSrwLockGuard guard(shard.lock);
        try {
            shard.entries[res] = entry;
        } catch (...) {
            shard.entries.erase(res);
        }
    }

    void UpdateIfPresent(ID3D12Resource* res,
                         bool hasDigest, uint64_t digestLo, uint64_t digestHi,
                         UINT minUploadedMip, bool uploaded,
                         UINT64 lastCheckedFrame = 0ull,
                         uint64_t xcrdapiWriteEpoch = UINT64_MAX) noexcept
    {
        if (!res) {
            return;
        }
        auto& shard = shards_[ShardIndex(res)];
        ExclusiveSrwLockGuard guard(shard.lock);
        const auto it = shard.entries.find(res);
        if (it == shard.entries.end()) {
            return;
        }
        it->second.hasDigest = hasDigest;
        it->second.digestLo = digestLo;
        it->second.digestHi = digestHi;
        it->second.minUploadedMip = minUploadedMip;
        it->second.uploaded = uploaded;
        if (lastCheckedFrame != 0ull) {
            it->second.lastCheckedFrame = lastCheckedFrame;
        }
        if (xcrdapiWriteEpoch != UINT64_MAX) {
            it->second.xcrdapiWriteEpoch = xcrdapiWriteEpoch;
        }
    }

    void NoteCheckedFrame(ID3D12Resource* res, UINT64 frame,
                          uint64_t xcrdapiWriteEpoch = UINT64_MAX) noexcept
    {
        if (!res || (frame == 0ull && xcrdapiWriteEpoch == UINT64_MAX)) {
            return;
        }
        auto& shard = shards_[ShardIndex(res)];
        ExclusiveSrwLockGuard guard(shard.lock);
        const auto it = shard.entries.find(res);
        if (it != shard.entries.end()) {
            if (frame != 0ull) {
                it->second.lastCheckedFrame = frame;
            }
            if (xcrdapiWriteEpoch != UINT64_MAX) {
                it->second.xcrdapiWriteEpoch = xcrdapiWriteEpoch;
            }
        }
    }

    void LowerWantedBaseMip(ID3D12Resource* res, UINT wantedBaseMip) noexcept
    {
        if (!res) {
            return;
        }
        auto& shard = shards_[ShardIndex(res)];
        ExclusiveSrwLockGuard guard(shard.lock);
        const auto it = shard.entries.find(res);
        if (it != shard.entries.end() && wantedBaseMip < it->second.wantedBaseMip) {
            it->second.wantedBaseMip = wantedBaseMip;
        }
    }

    void Erase(ID3D12Resource* res) noexcept
    {
        if (!res) {
            return;
        }
        auto& shard = shards_[ShardIndex(res)];
        ExclusiveSrwLockGuard guard(shard.lock);
        shard.entries.erase(res);
    }

private:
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

    static size_t ShardIndex(ID3D12Resource* res) noexcept
    {
        const uintptr_t p = reinterpret_cast<uintptr_t>(res);
        return static_cast<size_t>((p >> 6u) ^ (p >> 14u)) & (kShardCount - 1u);
    }

    std::array<Shard, kShardCount> shards_{};
};

inline UINT64 QueryXMemMappingGenerationSrv() noexcept
{
    using GetMappingGenFn = UINT64(WINAPI*)();
    static std::atomic<GetMappingGenFn> s_fn{nullptr};
    static std::atomic<HMODULE> s_checkedModule{nullptr};
    GetMappingGenFn fn = s_fn.load(std::memory_order_acquire);
    if (!fn) {
        HMODULE hXmem = ::GetModuleHandleW(L"xmem.dll");
        if (hXmem && hXmem != s_checkedModule.load(std::memory_order_acquire)) {
            fn = reinterpret_cast<GetMappingGenFn>(
                ::GetProcAddress(hXmem, "XMemCompatGetMappingGeneration"));
            if (fn) {
                s_fn.store(fn, std::memory_order_release);
            }
            s_checkedModule.store(hXmem, std::memory_order_release);
        }
    }
    return fn ? fn() : 0ull;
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
};

class UmaStreamingRecheckRegistry final {
public:
    static constexpr size_t kMaxTrackedEntries = 8192u;

    static UmaStreamingRecheckRegistry& Instance() noexcept
    {
        static auto* s_instance = new UmaStreamingRecheckRegistry();
        return *s_instance;
    }

    void RegisterOrUpdate(const StreamingRecheckEntry& entry) noexcept
    {
        if (!entry.owner || !entry.resource || entry.titleAddr == 0ull || entry.totalBytes == 0ull) {
            return;
        }
        ExclusiveSrwLockGuard guard(lock_);
        const auto it = indexByRes_.find(entry.resource);
        if (it != indexByRes_.end()) {
            StreamingRecheckEntry& dst = entries_[it->second];
            dst.owner = entry.owner;
            dst.titleAddr = entry.titleAddr;
            dst.aliasAddr = entry.aliasAddr;
            dst.totalBytes = entry.totalBytes;
            dst.lookupKey = entry.lookupKey;
            dst.minResidentMip = (std::min)(dst.minResidentMip, entry.minResidentMip);
            dst.allocatedBaseMip = entry.allocatedBaseMip;
            dst.isBcCreateFmt = entry.isBcCreateFmt;
            if (entry.heldBytes > dst.heldBytes) {
                dst.heldBytes = entry.heldBytes;
            }
            if (!entry.postUploadWatch) {
                dst.postUploadWatch = false;
                dst.recheckLooks = 0u;
                dst.nextRecheckFrame = 0ull;
            }
            return;
        }
        if (entries_.size() >= kMaxTrackedEntries) {
            const size_t replaceIdx = cursor_ % entries_.size();
            cursor_ = (replaceIdx + 1u) % entries_.size();
            indexByRes_.erase(entries_[replaceIdx].resource);
            entries_[replaceIdx] = entry;
            try {
                indexByRes_[entry.resource] = replaceIdx;
            } catch (...) {
                entries_[replaceIdx] = entries_.back();
                if (replaceIdx < entries_.size() - 1u) {
                    indexByRes_[entries_[replaceIdx].resource] = replaceIdx;
                }
                entries_.pop_back();
            }
            return;
        }
        try {
            const size_t idx = entries_.size();
            entries_.push_back(entry);
            indexByRes_.emplace(entry.resource, idx);
        } catch (...) {
            if (entries_.size() > indexByRes_.size()) {
                entries_.pop_back();
            }
        }
    }

    void UpdateProbedState(
        ID3D12Resource* resource,
        uint64_t xcrdapiEpoch,
        UINT64 xmemGen,
        UINT64 tickMs) noexcept
    {
        if (!resource) {
            return;
        }
        ExclusiveSrwLockGuard guard(lock_);
        const auto it = indexByRes_.find(resource);
        if (it != indexByRes_.end()) {
            StreamingRecheckEntry& e = entries_[it->second];
            e.lastProbedXcrdapiEpoch = xcrdapiEpoch;
            e.lastProbedXmemGen = xmemGen;
            e.lastProbedTickMs = tickMs;
        }
    }

    void AdvancePostUploadWatch(
        ID3D12Resource* resource,
        UINT8 nextLooks,
        UINT64 nextFrame,
        uint64_t xcrdapiEpoch,
        UINT64 xmemGen,
        UINT64 tickMs) noexcept
    {
        if (!resource) {
            return;
        }
        ExclusiveSrwLockGuard guard(lock_);
        const auto it = indexByRes_.find(resource);
        if (it != indexByRes_.end()) {
            StreamingRecheckEntry& e = entries_[it->second];
            e.postUploadWatch = true;
            e.recheckLooks = nextLooks;
            e.nextRecheckFrame = nextFrame;
            e.lastProbedXcrdapiEpoch = xcrdapiEpoch;
            e.lastProbedXmemGen = xmemGen;
            e.lastProbedTickMs = tickMs;
        }
    }

    void EnqueuePendingRebindVa(void* owner, UINT64 titleVa, UINT64 aliasVa = 0ull) noexcept
    {
        if (!owner || titleVa == 0ull) {
            return;
        }
        ExclusiveSrwLockGuard guard(lock_);
        constexpr size_t kMaxPendingRebinds = 4096u;
        try {
            if (pendingRebindVas_.size() < kMaxPendingRebinds) {
                pendingRebindVas_.push_back(PendingRebindVa{owner, titleVa});
            }
            if (aliasVa != 0ull && aliasVa != titleVa && pendingRebindVas_.size() < kMaxPendingRebinds) {
                pendingRebindVas_.push_back(PendingRebindVa{owner, aliasVa});
            }
        } catch (...) {
        }
    }

    void DrainPendingRebindVas(void* owner, std::vector<UINT64>& outRebindVas) noexcept
    {
        if (!owner) {
            return;
        }
        ExclusiveSrwLockGuard guard(lock_);
        if (pendingRebindVas_.empty()) {
            return;
        }
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < pendingRebindVas_.size(); ++i) {
            if (pendingRebindVas_[i].owner == owner) {
                try {
                    outRebindVas.push_back(pendingRebindVas_[i].va);
                } catch (...) {
                }
            } else {
                if (writeIdx != i) {
                    pendingRebindVas_[writeIdx] = pendingRebindVas_[i];
                }
                ++writeIdx;
            }
        }
        pendingRebindVas_.resize(writeIdx);
    }

    void EraseByResource(ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return;
        }
        ExclusiveSrwLockGuard guard(lock_);
        const auto it = indexByRes_.find(resource);
        if (it == indexByRes_.end()) {
            return;
        }
        const size_t idx = it->second;
        indexByRes_.erase(it);
        const size_t lastIdx = entries_.size() - 1u;
        if (idx != lastIdx) {
            entries_[idx] = entries_[lastIdx];
            indexByRes_[entries_[idx].resource] = idx;
        }
        entries_.pop_back();
        if (entries_.empty()) {
            cursor_ = 0u;
        } else if (cursor_ >= entries_.size()) {
            cursor_ %= entries_.size();
        }
    }

    void EraseByOwner(void* owner) noexcept
    {
        if (!owner) {
            return;
        }
        ExclusiveSrwLockGuard guard(lock_);
        for (size_t i = 0u; i < entries_.size();) {
            if (entries_[i].owner == owner) {
                indexByRes_.erase(entries_[i].resource);
                const size_t lastIdx = entries_.size() - 1u;
                if (i != lastIdx) {
                    entries_[i] = entries_[lastIdx];
                    indexByRes_[entries_[i].resource] = i;
                }
                entries_.pop_back();
                continue;
            }
            ++i;
        }
        if (entries_.empty()) {
            cursor_ = 0u;
        } else if (cursor_ >= entries_.size()) {
            cursor_ %= entries_.size();
        }
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < pendingRebindVas_.size(); ++i) {
            if (pendingRebindVas_[i].owner != owner) {
                if (writeIdx != i) {
                    pendingRebindVas_[writeIdx] = pendingRebindVas_[i];
                }
                ++writeIdx;
            }
        }
        pendingRebindVas_.resize(writeIdx);
    }

    void CollectBatch(void* owner, size_t maxCount, std::vector<StreamingRecheckEntry>& out) noexcept
    {
        out.clear();
        if (!owner || maxCount == 0u) {
            return;
        }
        ExclusiveSrwLockGuard guard(lock_);
        if (entries_.empty()) {
            return;
        }
        const size_t total = entries_.size();
        const size_t limit = (std::min)(maxCount, total);
        try {
            out.reserve(limit);
        } catch (...) {
            return;
        }
        size_t scanned = 0u;
        size_t idx = cursor_ % total;
        while (scanned < total && out.size() < limit) {
            if (entries_[idx].owner == owner) {
                out.push_back(entries_[idx]);
            }
            idx = (idx + 1u) % total;
            ++scanned;
        }
        cursor_ = idx;
    }

private:
    struct PendingRebindVa {
        void* owner = nullptr;
        UINT64 va = 0ull;
    };
    UmaStreamingRecheckRegistry() noexcept = default;
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<StreamingRecheckEntry> entries_;
    std::unordered_map<ID3D12Resource*, size_t> indexByRes_;
    std::vector<PendingRebindVa> pendingRebindVas_;
    size_t cursor_ = 0u;
};

} // namespace srv_backing
} // namespace pc_compat

#include "srv_backing_reclaim_pool.h"

namespace pc_compat {
namespace srv_backing {

// Safely copies only committed mips [minMip .. layout.mipLevels - 1] into a zero-padded
// buffer of layout.totalBytes without touching mips < minMip (preserving PAGE_GUARD on mip 0).
inline bool ReadResidentMipsIntoBuffer(
    const TextureLayout& layout,
    UINT64 titleAddr,
    UINT minMip,
    std::vector<std::byte>& outBuf,
    bool& outAnyNonZero) noexcept
{
    outAnyNonZero = false;
    if (titleAddr == 0ull || layout.totalBytes == 0u || minMip >= layout.mipLevels) {
        return false;
    }
    // Fast O(1) lock-free pre-probe: avoid allocating multi-MB zero buffers when no
    // mip in [minMip, layout.mipLevels) is committed/readable yet (MEM_RESERVE pools).
    bool anyReadable = false;
    for (UINT slice = 0u; slice < layout.slices && !anyReadable; ++slice) {
        const size_t sliceBase = static_cast<size_t>(slice) * layout.arrayStrideBytes;
        for (UINT mip = minMip; mip < layout.mipLevels; ++mip) {
            const auto& m = layout.mips[mip];
            if (m.sizeBytes == 0u || m.offsetBytes > layout.totalBytes - sliceBase) {
                continue;
            }
            const size_t dstOff = sliceBase + m.offsetBytes;
            if (dstOff >= layout.totalBytes) {
                continue;
            }
            const size_t copyLen = (std::min)(m.sizeBytes, layout.totalBytes - dstOff);
            if (copyLen == 0u || static_cast<UINT64>(dstOff) > UINT64_MAX - titleAddr) {
                continue;
            }
            if (pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                    titleAddr + static_cast<UINT64>(dstOff), copyLen).readable) {
                anyReadable = true;
                break;
            }
        }
    }
    if (!anyReadable) {
        return false;
    }
    try {
        outBuf.assign(layout.totalBytes, std::byte{0});
    } catch (...) {
        return false;
    }
    bool anyCopied = false;
    for (UINT slice = 0u; slice < layout.slices; ++slice) {
        const size_t sliceBase = static_cast<size_t>(slice) * layout.arrayStrideBytes;
        for (UINT mip = minMip; mip < layout.mipLevels; ++mip) {
            const auto& m = layout.mips[mip];
            if (m.sizeBytes == 0u || m.offsetBytes > layout.totalBytes - sliceBase) {
                continue;
            }
            const size_t dstOff = sliceBase + m.offsetBytes;
            if (dstOff >= layout.totalBytes) {
                continue;
            }
            const size_t copyLen = (std::min)(m.sizeBytes, layout.totalBytes - dstOff);
            if (copyLen == 0u || static_cast<UINT64>(dstOff) > UINT64_MAX - titleAddr) {
                continue;
            }
            const UINT64 mipVa = titleAddr + static_cast<UINT64>(dstOff);
            const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(mipVa, copyLen);
            if (!probe.readable) {
                continue;
            }
            const UINT64 srcVa = probe.cpuVa ? probe.cpuVa : mipVa;
            if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(srcVa, outBuf.data() + dstOff, copyLen)) {
                anyCopied = true;
                if (!outAnyNonZero) {
                    bool spanNonZero = false;
                    if (uma_upload_detail::ScanUmaBytesGuarded(outBuf.data() + dstOff, copyLen, spanNonZero) &&
                        spanNonZero) {
                        outAnyNonZero = true;
                    }
                }
            }
        }
    }
    return anyCopied;
}

// Attached via SetPrivateDataInterface to every cached UMA texture so Clear() or
// resolver destruction automatically removes its non-owning entry from UmaTextureShardedReadCache.
class UmaTextureSidecarHook final : public IUnknown {
public:
    UmaTextureSidecarHook(const UmaTextureLookupKey& key, UINT64 ownerEpoch, ID3D12Resource* res) noexcept
        : key_(key), ownerEpoch_(ownerEpoch), resourcePtr_(res)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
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
        if (remaining == 0u) {
            delete this;
        }
        return remaining;
    }

private:
    ~UmaTextureSidecarHook() noexcept
    {
        UmaTextureShardedReadCache::Instance().EraseIfMatch(key_, resourcePtr_);
        UmaTextureMetaByNativeCache::Instance().EraseIfMatch(ownerEpoch_, resourcePtr_);
        UmaTextureCoherencyCache::Instance().Erase(resourcePtr_);
        UmaStreamingRecheckRegistry::Instance().EraseByResource(resourcePtr_);
    }

    UmaTextureLookupKey key_{};
    UINT64 ownerEpoch_ = 0ull;
    ID3D12Resource* resourcePtr_ = nullptr;
    std::atomic<ULONG> refs_{1u};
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

    static UmaTextureInFlightTable& Instance() noexcept
    {
        static auto* s_instance = new UmaTextureInFlightTable();
        return *s_instance;
    }

    // Returns true if the caller owns creation of 'key' (and MUST call Complete on outEntry).
    // Returns false if a peer thread already created 'key' and outWaitHr/outWaitRes hold its result.
    bool AcquireOrWait(const UmaTextureLookupKey& key,
                       HRESULT& outWaitHr,
                       Microsoft::WRL::ComPtr<ID3D12Resource>& outWaitRes,
                       std::shared_ptr<Entry>& outEntry) noexcept
    {
        outWaitHr = E_FAIL;
        outWaitRes.Reset();
        outEntry.reset();
        const size_t shardIdx = UmaTextureLookupKeyHash{}(key) & (kShardCount - 1u);
        auto& shard = shards_[shardIdx];
        ExclusiveSrwLockGuard guard(shard.lock);
        for (const auto& existing : shard.entries) {
            if (existing && existing->key == key) {
                std::shared_ptr<Entry> waitEntry = existing;
                while (!waitEntry->done) {
                    SleepConditionVariableSRW(&shard.cv, &shard.lock, INFINITE, 0u);
                }
                outWaitHr = waitEntry->hr;
                outWaitRes = waitEntry->result;
                return false;
            }
        }
        try {
            auto created = std::make_shared<Entry>();
            created->key = key;
            created->shardIdx = shardIdx;
            shard.entries.push_back(created);
            outEntry = std::move(created);
        } catch (...) {
            // On OOM allocating coordinator entry, fall through as uncoordinated creator.
            outEntry.reset();
        }
        return true;
    }

    void Complete(const std::shared_ptr<Entry>& entry,
                  HRESULT hr,
                  const Microsoft::WRL::ComPtr<ID3D12Resource>& res) noexcept
    {
        if (!entry) {
            return;
        }
        auto& shard = shards_[entry->shardIdx];
        {
            ExclusiveSrwLockGuard guard(shard.lock);
            entry->hr = hr;
            entry->result = res;
            entry->done = true;
            for (size_t i = 0u; i < shard.entries.size(); ++i) {
                if (shard.entries[i].get() == entry.get()) {
                    shard.entries[i] = std::move(shard.entries.back());
                    shard.entries.pop_back();
                    break;
                }
            }
        }
        WakeAllConditionVariable(&shard.cv);
    }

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
inline constexpr UINT64 kUmaColdTrimCooldownMs = 250ull;
inline constexpr UINT64 kOomCooldownResetFreedBytes = 16ull * 1024ull * 1024ull;

inline bool IsDeviceRemovedHr(HRESULT hr) noexcept
{
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

inline bool IsDepthStencilOrPlanarOrVideoFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_AYUV:
    case DXGI_FORMAT_Y410:
    case DXGI_FORMAT_Y416:
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
    case DXGI_FORMAT_420_OPAQUE:
    case DXGI_FORMAT_YUY2:
    case DXGI_FORMAT_Y210:
    case DXGI_FORMAT_Y216:
    case DXGI_FORMAT_NV11:
    case DXGI_FORMAT_AI44:
    case DXGI_FORMAT_IA44:
    case DXGI_FORMAT_P8:
    case DXGI_FORMAT_A8P8:
    case DXGI_FORMAT_P208:
    case DXGI_FORMAT_V208:
    case DXGI_FORMAT_V408:
        return true;
    default:
        return false;
    }
}

inline bool IsValidUmaTextureNativeDesc(const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (desc.Format == DXGI_FORMAT_UNKNOWN ||
        IsDepthStencilOrPlanarOrVideoFormat(desc.Format) ||
        desc.SampleDesc.Count != 1u ||
        desc.SampleDesc.Quality != 0u ||
        desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        desc.Flags != D3D12_RESOURCE_FLAG_NONE) {
        return false;
    }
    if (desc.Alignment != 0ull && desc.Alignment != kPlacedUmaPoolAlignment) {
        return false;
    }
    UINT maxExtent = 0u;
    switch (desc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (desc.Width == 0ull || desc.Width > D3D12_REQ_TEXTURE1D_U_DIMENSION ||
            desc.Height != 1u ||
            desc.DepthOrArraySize == 0u ||
            desc.DepthOrArraySize > D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION ||
            IsBlockCompressedFormat(desc.Format)) {
            return false;
        }
        maxExtent = static_cast<UINT>(desc.Width);
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (desc.Width == 0ull || desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            desc.Height == 0u || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            desc.DepthOrArraySize == 0u ||
            desc.DepthOrArraySize > D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) {
            return false;
        }
        if (IsBlockCompressedFormat(desc.Format) &&
            (desc.Width < 4ull || desc.Height < 4u ||
             (desc.Width & 3ull) != 0ull || (desc.Height & 3u) != 0u)) {
            return false;
        }
        maxExtent = (std::max)(static_cast<UINT>(desc.Width), desc.Height);
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        if (desc.Width == 0ull || desc.Width > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
            desc.Height == 0u || desc.Height > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
            desc.DepthOrArraySize == 0u ||
            desc.DepthOrArraySize > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION) {
            return false;
        }
        if (IsBlockCompressedFormat(desc.Format) &&
            (desc.Width < 4ull || desc.Height < 4u ||
             (desc.Width & 3ull) != 0ull || (desc.Height & 3u) != 0u)) {
            return false;
        }
        maxExtent = (std::max)({
            static_cast<UINT>(desc.Width),
            desc.Height,
            static_cast<UINT>(desc.DepthOrArraySize)});
        break;
    default:
        return false;
    }
    if (desc.MipLevels != 0u) {
        const UINT maxMips = (std::min)(
            static_cast<UINT>(std::bit_width(maxExtent)),
            static_cast<UINT>(D3D12_REQ_MIP_LEVELS));
        if (static_cast<UINT>(desc.MipLevels) > maxMips) {
            return false;
        }
    }
    return true;
}

struct PlacedPoolHeap {
    struct FreeSpan {
        UINT64 offset = 0ull;
        UINT64 size = 0ull;
    };

    ID3D12Device* device = nullptr; // Non-owning identity tag.
    Microsoft::WRL::ComPtr<ID3D12Heap> heap;
    UINT64 capacity = kPlacedUmaPoolHeapBytes;
    SRWLOCK lock = SRWLOCK_INIT;
    UINT64 bumpOffset = 0ull;
    UINT64 highWaterOffset = 0ull;
    std::atomic<UINT64> maxContiguousFreeBytes{kPlacedUmaPoolHeapBytes};
    std::vector<FreeSpan> freeSpans;

    bool CanPossiblyFit(UINT64 alignedSize) const noexcept
    {
        return alignedSize > 0ull &&
               maxContiguousFreeBytes.load(std::memory_order_acquire) >= alignedSize;
    }

    void UpdateMaxFreeBytesLocked() noexcept
    {
        UINT64 maxFree = (bumpOffset <= capacity) ? (capacity - bumpOffset) : 0ull;
        for (const auto& span : freeSpans) {
            if (span.size > maxFree) {
                maxFree = span.size;
            }
        }
        maxContiguousFreeBytes.store(maxFree, std::memory_order_release);
    }

    bool Allocate(UINT64 alignedSize, UINT64& outOffset, bool& outIsRecycled) noexcept
    {
        outOffset = 0ull;
        outIsRecycled = true;
        if (alignedSize == 0ull || alignedSize > capacity || !CanPossiblyFit(alignedSize)) {
            return false;
        }
        ExclusiveSrwLockGuard guard(lock);
        return AllocateLocked(alignedSize, outOffset, outIsRecycled);
    }

    bool TryAllocate(UINT64 alignedSize, UINT64& outOffset, bool& outIsRecycled) noexcept
    {
        outOffset = 0ull;
        outIsRecycled = true;
        if (alignedSize == 0ull || alignedSize > capacity || !CanPossiblyFit(alignedSize)) {
            return false;
        }
        if (!TryAcquireSRWLockExclusive(&lock)) {
            return false;
        }
        const bool ok = AllocateLocked(alignedSize, outOffset, outIsRecycled);
        ReleaseSRWLockExclusive(&lock);
        return ok;
    }

    bool AllocateLocked(UINT64 alignedSize, UINT64& outOffset, bool& outIsRecycled) noexcept
    {
        // Best-fit search in coalesced free spans first.
        size_t bestIdx = freeSpans.size();
        UINT64 bestSize = UINT64_MAX;
        for (size_t i = 0u; i < freeSpans.size(); ++i) {
            if (freeSpans[i].size >= alignedSize && freeSpans[i].size < bestSize) {
                bestSize = freeSpans[i].size;
                bestIdx = i;
                if (bestSize == alignedSize) {
                    break;
                }
            }
        }
        if (bestIdx < freeSpans.size()) {
            outOffset = freeSpans[bestIdx].offset;
            outIsRecycled = true;
            if (freeSpans[bestIdx].size == alignedSize) {
                freeSpans.erase(freeSpans.begin() + static_cast<std::ptrdiff_t>(bestIdx));
            } else {
                freeSpans[bestIdx].offset += alignedSize;
                freeSpans[bestIdx].size -= alignedSize;
            }
            UpdateMaxFreeBytesLocked();
            return true;
        }
        if (bumpOffset <= capacity && alignedSize <= capacity - bumpOffset) {
            outOffset = bumpOffset;
            outIsRecycled = (outOffset < highWaterOffset);
            bumpOffset += alignedSize;
            if (bumpOffset > highWaterOffset) {
                highWaterOffset = bumpOffset;
            }
            UpdateMaxFreeBytesLocked();
            return true;
        }
        UpdateMaxFreeBytesLocked();
        return false;
    }

    void Free(UINT64 offset, UINT64 alignedSize) noexcept
    {
        if (alignedSize == 0ull || offset >= capacity || alignedSize > capacity - offset) {
            return;
        }
        ExclusiveSrwLockGuard guard(lock);
        try {
            auto it = std::lower_bound(
                freeSpans.begin(), freeSpans.end(), offset,
                [](const FreeSpan& span, UINT64 val) noexcept { return span.offset < val; });
            it = freeSpans.insert(it, FreeSpan{offset, alignedSize});
            if (it != freeSpans.begin()) {
                auto prev = it - 1;
                if (prev->offset + prev->size == it->offset) {
                    prev->size += it->size;
                    it = freeSpans.erase(it);
                    --it;
                }
            }
            auto next = it + 1;
            if (next != freeSpans.end() && it->offset + it->size == next->offset) {
                it->size += next->size;
                freeSpans.erase(next);
            }
            while (!freeSpans.empty() &&
                   freeSpans.back().offset + freeSpans.back().size == bumpOffset) {
                bumpOffset = freeSpans.back().offset;
                freeSpans.pop_back();
            }
        } catch (...) {
            // If free-list growth OOMs, leave span unused until the whole heap retires.
        }
        UpdateMaxFreeBytesLocked();
    }
};

// Attached via SetPrivateDataInterface to every placed UMA texture so the backing
// ID3D12Heap stays alive for the exact lifetime of the placed ID3D12Resource (including
// retired-ring and in-flight command-list keepAlive references) and returns its slot
// only after the last COM reference drops to zero (zero aliasing hazard).
class PlacedHeapLeaseObject final : public IUnknown {
public:
    PlacedHeapLeaseObject(std::shared_ptr<PlacedPoolHeap> poolHeap, UINT64 offset, UINT64 size) noexcept
        : poolHeap_(std::move(poolHeap)), offset_(offset), size_(size)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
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
        if (remaining == 0u) {
            delete this;
        }
        return remaining;
    }

private:
    ~PlacedHeapLeaseObject() noexcept
    {
        if (poolHeap_) {
            poolHeap_->Free(offset_, size_);
            poolHeap_.reset();
        }
    }

    std::shared_ptr<PlacedPoolHeap> poolHeap_;
    UINT64 offset_ = 0ull;
    UINT64 size_ = 0ull;
    std::atomic<ULONG> refs_{1u};
};

class PlacedUmaTextureHeapPool final {
public:
    static PlacedUmaTextureHeapPool& Instance() noexcept
    {
        static PlacedUmaTextureHeapPool pool;
        return pool;
    }

    bool IsDeviceRemoved(ID3D12Device* device) noexcept
    {
        if (!device) {
            return false;
        }
        if (lastRemovedDevice_.load(std::memory_order_acquire) != device) {
            return false;
        }
        if (FAILED(device->GetDeviceRemovedReason())) {
            return true;
        }
        // Address reused by a fresh live device (e.g. unit tests): clear stale latch.
        ID3D12Device* expected = device;
        lastRemovedDevice_.compare_exchange_strong(
            expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);
        return false;
    }

    void MarkDeviceRemoved(ID3D12Device* device) noexcept
    {
        if (device) {
            lastRemovedDevice_.store(device, std::memory_order_release);
        }
    }

    bool IsL1CommittedOomCooldownActive(ID3D12Device* device) noexcept
    {
        const auto entry = FindDeviceEntry(device);
        if (!entry) {
            return false;
        }
        const UINT64 untilMs = entry->l1CommittedOomCooldownUntilMs.load(std::memory_order_acquire);
        return untilMs != 0ull && ::GetTickCount64() < untilMs;
    }

    void NoteL1CommittedOom(ID3D12Device* device) noexcept
    {
        const auto entry = GetOrCreateDeviceEntry(device);
        if (!entry) {
            return;
        }
        const UINT64 nowMs = ::GetTickCount64();
        entry->l1CommittedOomCooldownUntilMs.store(
            nowMs + kL1CommittedOomCooldownMs, std::memory_order_release);
        entry->heapCreateOomCooldownUntilMs.store(
            nowMs + kPlacedHeapOomCooldownMs, std::memory_order_release);
    }

    void ClearOomCooldownsOnFreedBytes(ID3D12Device* device, UINT64 freedBytes) noexcept
    {
        if (freedBytes < kOomCooldownResetFreedBytes) {
            return;
        }
        const auto entry = FindDeviceEntry(device);
        if (!entry) {
            return;
        }
        entry->l1CommittedOomCooldownUntilMs.store(0ull, std::memory_order_release);
        entry->heapCreateOomCooldownUntilMs.store(0ull, std::memory_order_release);
    }

    bool TryAcquirePanicTrimSlot(ID3D12Device* device) noexcept
    {
        const auto entry = GetOrCreateDeviceEntry(device);
        return entry && TryAcquireTrimSlot(entry->lastPanicTrimMs, kUmaOomPanicTrimCooldownMs);
    }

    bool TryAcquireColdTrimSlot(ID3D12Device* device) noexcept
    {
        const auto entry = GetOrCreateDeviceEntry(device);
        return entry && TryAcquireTrimSlot(entry->lastColdTrimMs, kUmaColdTrimCooldownMs);
    }

    static bool TryAcquireTrimSlot(std::atomic<UINT64>& lastTrimMs, UINT64 cooldownMs) noexcept
    {
        const UINT64 nowMs = (std::max)(1ull, ::GetTickCount64());
        UINT64 prevMs = lastTrimMs.load(std::memory_order_relaxed);
        while (nowMs >= prevMs && (prevMs == 0ull || nowMs - prevMs >= cooldownMs)) {
            if (lastTrimMs.compare_exchange_weak(
                    prevMs, nowMs, std::memory_order_relaxed, std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    static bool IsEligibleForPlacedHeap(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& nativeDesc,
        UINT64& outAlignedSize,
        const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo = nullptr) noexcept
    {
        outAlignedSize = 0ull;
        if (!device ||
            nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            !IsValidUmaTextureNativeDesc(nativeDesc)) {
            return false;
        }
        const D3D12_RESOURCE_ALLOCATION_INFO allocInfo = precomputedAllocInfo
            ? *precomputedAllocInfo
            : device->GetResourceAllocationInfo(0u, 1u, &nativeDesc);
        if (allocInfo.SizeInBytes == 0ull ||
            allocInfo.SizeInBytes == UINT64_MAX ||
            allocInfo.SizeInBytes > kMaxPlacedUmaTextureBytes ||
            allocInfo.Alignment == 0ull ||
            allocInfo.Alignment > kPlacedUmaPoolAlignment ||
            (allocInfo.Alignment & (allocInfo.Alignment - 1ull)) != 0ull ||
            (kPlacedUmaPoolAlignment % allocInfo.Alignment) != 0ull) {
            return false;
        }
        const UINT64 alignedSize =
            (allocInfo.SizeInBytes + kPlacedUmaPoolAlignment - 1ull) & ~(kPlacedUmaPoolAlignment - 1ull);
        if (alignedSize < allocInfo.SizeInBytes ||
            alignedSize == 0ull ||
            alignedSize > kMaxPlacedUmaTextureBytes ||
            alignedSize > kPlacedUmaPoolHeapBytes) {
            return false;
        }
        outAlignedSize = alignedSize;
        return true;
    }

    // Returns:
    //   S_OK       : created placed texture with lifetime lease attached
    //   S_FALSE    : resource is not eligible for the 32 MiB placed heap pool (or heap-create cooldown active)
    //   FAILED(hr) : CreateHeap / CreatePlacedResource / lease attachment failed
    HRESULT TryCreatePlacedTexture(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& nativeDesc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
        const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo = nullptr,
        bool* outNeedsZeroClear = nullptr) noexcept
    {
        outCreated.Reset();
        if (outNeedsZeroClear) {
            *outNeedsZeroClear = false;
        }
        if (IsDeviceRemoved(device)) {
            return DXGI_ERROR_DEVICE_REMOVED;
        }
        UINT64 alignedSize = 0ull;
        if (!IsEligibleForPlacedHeap(device, nativeDesc, alignedSize, precomputedAllocInfo)) {
            return S_FALSE;
        }

        std::shared_ptr<DevicePoolEntry> deviceEntry = FindDeviceEntry(device);
        if (deviceEntry && deviceEntry->IsFormatRejected(nativeDesc.Format)) {
            return S_FALSE;
        }

        // A8 atlases can be pinned outside the world texture LRU. Separate their
        // heaps so the last surviving atlas cannot pin evicted world texture space.
        const size_t poolIndex = nativeDesc.Format == DXGI_FORMAT_A8_UNORM ? 1u : 0u;

        // Snapshot live pool heaps for this device without holding the global mutex
        // across per-heap allocation or D3D12 CreateHeap / CreatePlacedResource calls.
        // Skip full/fragmented heaps lock-free via maxContiguousFreeBytes before cloning.
        constexpr size_t kInlineCandidateCap = 64u;
        std::array<std::shared_ptr<PlacedPoolHeap>, kInlineCandidateCap> inlineCandidates;
        size_t inlineCount = 0u;
        std::vector<std::shared_ptr<PlacedPoolHeap>> overflowCandidates;
        bool needsPrune = false;
        if (deviceEntry) {
            SharedSrwLockGuard lock(lock_);
            const auto& weakList = deviceEntry->pools[poolIndex];
            for (size_t i = 0u; i < weakList.size(); ++i) {
                if (auto locked = weakList[i].lock()) {
                    if (locked->device == device && locked->heap) {
                        if (!locked->CanPossiblyFit(alignedSize)) {
                            continue;
                        }
                        if (inlineCount < kInlineCandidateCap) {
                            inlineCandidates[inlineCount++] = std::move(locked);
                        } else {
                            try {
                                overflowCandidates.push_back(std::move(locked));
                            } catch (...) {
                            }
                        }
                    } else {
                        needsPrune = true;
                    }
                } else {
                    needsPrune = true;
                }
            }
        }
        if (needsPrune && deviceEntry) {
            bool prunedAny = false;
            ExclusiveSrwLockGuard lock(lock_);
            auto& weakList = deviceEntry->pools[poolIndex];
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < weakList.size(); ++i) {
                if (auto locked = weakList[i].lock()) {
                    if (locked->device == device && locked->heap) {
                        if (writeIdx != i) {
                            weakList[writeIdx] = std::move(weakList[i]);
                        }
                        ++writeIdx;
                        continue;
                    }
                }
                prunedAny = true;
            }
            weakList.resize(writeIdx);
            if (prunedAny) {
                deviceEntry->heapCreateOomCooldownUntilMs.store(0ull, std::memory_order_release);
                deviceEntry->l1CommittedOomCooldownUntilMs.store(0ull, std::memory_order_release);
            }
        }

        std::shared_ptr<PlacedPoolHeap> chosenHeap;
        UINT64 chosenOffset = 0ull;
        bool isRecycledSlot = true;
        if (inlineCount > 0u) {
            static std::atomic<size_t> s_nextHeapStart{0u};
            static thread_local const size_t tlHeapStart =
                s_nextHeapStart.fetch_add(1u, std::memory_order_relaxed);
            const size_t start = tlHeapStart % inlineCount;
            // Pass 1: non-blocking try_lock probe spread across heaps to avoid convoying on heap 0.
            if (inlineCount > 1u) {
                for (size_t k = 0u; k < inlineCount; ++k) {
                    const size_t idx = (start + k) % inlineCount;
                    if (inlineCandidates[idx] &&
                        inlineCandidates[idx]->TryAllocate(alignedSize, chosenOffset, isRecycledSlot)) {
                        chosenHeap = std::move(inlineCandidates[idx]);
                        break;
                    }
                }
            }
            // Pass 2: blocking fallback.
            if (!chosenHeap) {
                for (size_t k = 0u; k < inlineCount; ++k) {
                    const size_t idx = (start + k) % inlineCount;
                    if (inlineCandidates[idx] &&
                        inlineCandidates[idx]->Allocate(alignedSize, chosenOffset, isRecycledSlot)) {
                        chosenHeap = std::move(inlineCandidates[idx]);
                        break;
                    }
                }
            }
        }
        if (!chosenHeap) {
            for (auto& cand : overflowCandidates) {
                if (cand && cand->Allocate(alignedSize, chosenOffset, isRecycledSlot)) {
                    chosenHeap = std::move(cand);
                    break;
                }
            }
        }
        for (size_t i = 0u; i < inlineCount; ++i) {
            inlineCandidates[i].reset();
        }
        overflowCandidates.clear();

        if (!chosenHeap) {
            const UINT64 nowMs = ::GetTickCount64();
            if (deviceEntry) {
                const UINT64 heapCooldownUntil =
                    deviceEntry->heapCreateOomCooldownUntilMs.load(std::memory_order_acquire);
                if (heapCooldownUntil != 0ull && nowMs < heapCooldownUntil) {
                    return S_FALSE;
                }
            }

            D3D12_HEAP_DESC heapDesc{};
            heapDesc.SizeInBytes = kPlacedUmaPoolHeapBytes;
            heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            heapDesc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            heapDesc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            heapDesc.Properties.CreationNodeMask = 1u;
            heapDesc.Properties.VisibleNodeMask = 1u;
            heapDesc.Alignment = kPlacedUmaPoolAlignment;
            heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;

            Microsoft::WRL::ComPtr<ID3D12Heap> newHeap;
            const HRESULT heapHr = device->CreateHeap(&heapDesc, IID_PPV_ARGS(newHeap.GetAddressOf()));
            if (FAILED(heapHr) || !newHeap) {
                if (IsDeviceRemovedHr(heapHr)) {
                    MarkDeviceRemoved(device);
                } else if (heapHr == E_OUTOFMEMORY) {
                    if (!deviceEntry) {
                        deviceEntry = GetOrCreateDeviceEntry(device);
                    }
                    if (deviceEntry) {
                        deviceEntry->heapCreateOomCooldownUntilMs.store(
                            nowMs + kPlacedHeapOomCooldownMs, std::memory_order_release);
                    }
                }
                return FAILED(heapHr) ? heapHr : E_FAIL;
            }

            try {
                chosenHeap = std::make_shared<PlacedPoolHeap>();
            } catch (...) {
                return E_OUTOFMEMORY;
            }
            chosenHeap->device = device;
            chosenHeap->heap = std::move(newHeap);
            chosenHeap->capacity = kPlacedUmaPoolHeapBytes;
            chosenHeap->maxContiguousFreeBytes.store(kPlacedUmaPoolHeapBytes, std::memory_order_relaxed);
            if (!chosenHeap->Allocate(alignedSize, chosenOffset, isRecycledSlot)) {
                return E_OUTOFMEMORY;
            }

            if (!deviceEntry) {
                deviceEntry = GetOrCreateDeviceEntry(device);
            }
            if (deviceEntry) {
                ExclusiveSrwLockGuard lock(lock_);
                try {
                    deviceEntry->pools[poolIndex].push_back(chosenHeap);
                } catch (...) {
                    // Still valid for this texture even if registry push OOMs.
                }
            }
        }

        if (chosenOffset > chosenHeap->capacity ||
            alignedSize > chosenHeap->capacity - chosenOffset ||
            (chosenOffset & (kPlacedUmaPoolAlignment - 1ull)) != 0ull) {
            chosenHeap->Free(chosenOffset, alignedSize);
            return S_FALSE;
        }

        D3D12_RESOURCE_DESC placedDesc = nativeDesc;
        placedDesc.Alignment = 0ull;

        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT resHr = device->CreatePlacedResource(
            chosenHeap->heap.Get(),
            chosenOffset,
            &placedDesc,
            D3D12_RESOURCE_STATE_COMMON,
            nullptr,
            IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(resHr) || !created) {
            chosenHeap->Free(chosenOffset, alignedSize);
            if (IsDeviceRemovedHr(resHr)) {
                MarkDeviceRemoved(device);
            } else if (resHr == E_INVALIDARG) {
                if (!deviceEntry) {
                    deviceEntry = GetOrCreateDeviceEntry(device);
                }
                if (deviceEntry) {
                    deviceEntry->MarkFormatRejected(nativeDesc.Format);
                }
            } else if (resHr == E_OUTOFMEMORY) {
                if (!deviceEntry) {
                    deviceEntry = GetOrCreateDeviceEntry(device);
                }
                if (deviceEntry) {
                    deviceEntry->heapCreateOomCooldownUntilMs.store(
                        ::GetTickCount64() + kPlacedHeapOomCooldownMs, std::memory_order_release);
                }
            }
            return FAILED(resHr) ? resHr : E_FAIL;
        }

        Microsoft::WRL::ComPtr<PlacedHeapLeaseObject> lease;
        lease.Attach(new (std::nothrow) PlacedHeapLeaseObject(chosenHeap, chosenOffset, alignedSize));
        if (!lease) {
            created.Reset();
            chosenHeap->Free(chosenOffset, alignedSize);
            return E_OUTOFMEMORY;
        }

        const HRESULT privHr = created->SetPrivateDataInterface(kPlacedUmaHeapLeaseGuid, lease.Get());
        if (FAILED(privHr)) {
            // Lease destructor will return [chosenOffset, alignedSize) to chosenHeap.
            created.Reset();
            return privHr;
        }

        outCreated = std::move(created);
        if (outNeedsZeroClear) {
            *outNeedsZeroClear = isRecycledSlot;
        }
        return S_OK;
    }

    void PruneExpired(ID3D12Device* device) noexcept
    {
        if (!device) {
            return;
        }
        ExclusiveSrwLockGuard lock(lock_);
        auto it = devices_.find(device);
        if (it == devices_.end() || !it->second) {
            return;
        }
        bool prunedAny = false;
        for (auto& weakList : it->second->pools) {
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < weakList.size(); ++i) {
                if (!weakList[i].expired()) {
                    if (writeIdx != i) {
                        weakList[writeIdx] = std::move(weakList[i]);
                    }
                    ++writeIdx;
                } else {
                    prunedAny = true;
                }
            }
            weakList.resize(writeIdx);
        }
        if (prunedAny) {
            it->second->heapCreateOomCooldownUntilMs.store(0ull, std::memory_order_release);
            it->second->l1CommittedOomCooldownUntilMs.store(0ull, std::memory_order_release);
        }
        const UINT64 nowMs = ::GetTickCount64();
        const bool cooldownActive =
            it->second->heapCreateOomCooldownUntilMs.load(std::memory_order_relaxed) > nowMs ||
            it->second->l1CommittedOomCooldownUntilMs.load(std::memory_order_relaxed) > nowMs;
        if (it->second->pools[0].empty() && it->second->pools[1].empty() && !cooldownActive) {
            devices_.erase(it);
        }
    }

    UINT64 LiveHeapCapacityBytes() noexcept
    {
        SharedSrwLockGuard lock(lock_);
        UINT64 bytes = 0ull;
        for (const auto& entry : devices_) {
            if (!entry.second) {
                continue;
            }
            for (const auto& pool : entry.second->pools) {
                for (const auto& weakHeap : pool) {
                    if (const auto heap = weakHeap.lock()) {
                        bytes += heap->capacity;
                    }
                }
            }
        }
        return bytes;
    }

private:
    using HeapList = std::vector<std::weak_ptr<PlacedPoolHeap>>;

    struct DevicePoolEntry {
        std::array<HeapList, 2> pools;
        std::atomic<UINT64> heapCreateOomCooldownUntilMs{0ull};
        std::atomic<UINT64> l1CommittedOomCooldownUntilMs{0ull};
        std::atomic<UINT64> lastPanicTrimMs{0ull};
        std::atomic<UINT64> lastColdTrimMs{0ull};
        std::array<std::atomic<UINT64>, 4> rejectedPlacedFormats{};

        bool IsFormatRejected(DXGI_FORMAT fmt) const noexcept
        {
            const UINT v = static_cast<UINT>(fmt);
            if (v >= 256u) {
                return false;
            }
            const UINT64 mask = 1ull << (v & 63u);
            return (rejectedPlacedFormats[v >> 6u].load(std::memory_order_acquire) & mask) != 0ull;
        }

        void MarkFormatRejected(DXGI_FORMAT fmt) noexcept
        {
            const UINT v = static_cast<UINT>(fmt);
            if (v >= 256u) {
                return;
            }
            const UINT64 mask = 1ull << (v & 63u);
            rejectedPlacedFormats[v >> 6u].fetch_or(mask, std::memory_order_release);
        }
    };

    std::shared_ptr<DevicePoolEntry> FindDeviceEntry(ID3D12Device* device) noexcept
    {
        if (!device) {
            return nullptr;
        }
        SharedSrwLockGuard lock(lock_);
        const auto it = devices_.find(device);
        return (it != devices_.end()) ? it->second : nullptr;
    }

    std::shared_ptr<DevicePoolEntry> GetOrCreateDeviceEntry(ID3D12Device* device) noexcept
    {
        if (!device) {
            return nullptr;
        }
        if (auto existing = FindDeviceEntry(device)) {
            return existing;
        }
        ExclusiveSrwLockGuard lock(lock_);
        const auto it = devices_.find(device);
        if (it != devices_.end() && it->second) {
            return it->second;
        }
        try {
            auto created = std::make_shared<DevicePoolEntry>();
            devices_[device] = created;
            return created;
        } catch (...) {
            return nullptr;
        }
    }

    PlacedUmaTextureHeapPool() noexcept = default;
    ~PlacedUmaTextureHeapPool() noexcept = default;

    SRWLOCK lock_ = SRWLOCK_INIT;
    std::atomic<ID3D12Device*> lastRemovedDevice_{nullptr};
    std::unordered_map<ID3D12Device*, std::shared_ptr<DevicePoolEntry>> devices_;
};

// Zero-exception residency probe backed by Tier-1 xmem lock-free bitmap + Tier-2 interval cache.
inline bool FastSehProbeReadableRange(UINT64 addr, UINT64 bytes) noexcept
{
    if (!addr || !bytes) {
        return false;
    }
    if (bytes > static_cast<UINT64>((std::numeric_limits<size_t>::max)())) {
        return false;
    }
    return pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
        static_cast<uint64_t>(addr),
        static_cast<size_t>(bytes)).readable;
}

// Lock-free 2-way set-associative texture recency tracker (zero heap allocs, zero locks).
// Protects textures touched within the last 16 frames from premature soft-trim eviction
// (essential at 2-5 FPS, during UI/3D frame alternation, and for multi-frame passes).
class UmaTextureRecencyTracker final {
public:
    static constexpr UINT64 kDefaultRecencyWindowFrames = 16ull;
    static constexpr size_t kSets = 32768u;
    static constexpr size_t kWays = 2u;

    static UmaTextureRecencyTracker& Instance() noexcept
    {
        static UmaTextureRecencyTracker tracker;
        return tracker;
    }

    void UpdateCurrentFrame(UINT64 frame) noexcept
    {
        if (frame == 0ull) {
            return;
        }
        UINT64 cur = currentFrame_.load(std::memory_order_relaxed);
        while (frame > cur) {
            if (currentFrame_.compare_exchange_weak(
                    cur, frame, std::memory_order_release, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    void SetCurrentFrameForTesting(UINT64 frame) noexcept
    {
        currentFrame_.store(frame, std::memory_order_release);
    }

    UINT64 CurrentFrame() const noexcept
    {
        return currentFrame_.load(std::memory_order_acquire);
    }

    void NoteTouched(const ID3D12Resource* res, UINT64 frame = 0ull) noexcept
    {
        if (!res) {
            return;
        }
        const UINT64 curFrame = CurrentFrame();
        const UINT64 effectiveFrame =
            (frame != 0ull) ? frame : ((curFrame != 0ull) ? curFrame : 1ull);
        const UINT64 h = HashPtr(res);
        const size_t baseIdx = static_cast<size_t>(h & (kSets - 1u)) * kWays;
        const UINT64 tag = h >> 24u;
        const UINT64 frame24 = effectiveFrame & 0xFFFFFFull;
        const UINT64 packed = (tag << 24u) | frame24;
        const UINT64 v0 = entries_[baseIdx].load(std::memory_order_relaxed);
        if (v0 == packed) {
            return;
        }
        const UINT64 v1 = entries_[baseIdx + 1u].load(std::memory_order_relaxed);
        if (v1 == packed) {
            return;
        }
        if ((v0 >> 24u) == tag) {
            entries_[baseIdx].store(packed, std::memory_order_relaxed);
            return;
        }
        if ((v1 >> 24u) == tag) {
            entries_[baseIdx + 1u].store(packed, std::memory_order_relaxed);
            return;
        }
        if (v0 == 0ull) {
            entries_[baseIdx].store(packed, std::memory_order_relaxed);
            return;
        }
        if (v1 == 0ull) {
            entries_[baseIdx + 1u].store(packed, std::memory_order_relaxed);
            return;
        }
        const UINT64 age0 = (frame24 - (v0 & 0xFFFFFFull)) & 0xFFFFFFull;
        const UINT64 age1 = (frame24 - (v1 & 0xFFFFFFull)) & 0xFFFFFFull;
        entries_[baseIdx + ((age0 >= age1) ? 0u : 1u)].store(packed, std::memory_order_relaxed);
    }

    bool IsRecentlyTouched(
        const ID3D12Resource* res,
        UINT64 curFrame,
        UINT64 windowFrames = kDefaultRecencyWindowFrames) const noexcept
    {
        if (!res || curFrame == 0ull) {
            return false;
        }
        const UINT64 h = HashPtr(res);
        const size_t baseIdx = static_cast<size_t>(h & (kSets - 1u)) * kWays;
        const UINT64 tag = h >> 24u;
        const UINT64 curFrame24 = curFrame & 0xFFFFFFull;
        for (size_t w = 0u; w < kWays; ++w) {
            const UINT64 val = entries_[baseIdx + w].load(std::memory_order_relaxed);
            if (val != 0ull && (val >> 24u) == tag) {
                const UINT64 age = (curFrame24 - (val & 0xFFFFFFull)) & 0xFFFFFFull;
                if (age <= windowFrames) {
                    return true;
                }
            }
        }
        return false;
    }

private:
    UmaTextureRecencyTracker() noexcept = default;

    static UINT64 HashPtr(const ID3D12Resource* res) noexcept
    {
        UINT64 x = static_cast<UINT64>(reinterpret_cast<uintptr_t>(res));
        x += 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31u);
    }

    std::atomic<UINT64> currentFrame_{0ull};
    std::array<std::atomic<UINT64>, kSets * kWays> entries_{};
};

// Counters for the live allocation-side maintenance path.
inline std::atomic<UINT64> g_allocationSmoothTrimCount{0ull};
inline std::atomic<UINT64> g_allocationSmoothTrimBytes{0ull};

// Returns the D3D12 typeless family for a DXGI_FORMAT, or DXGI_FORMAT_UNKNOWN if none.
// Used to prevent invalid cross-codec block-compressed casts (e.g. BC1 <-> BC4 or BC3 <-> BC5/BC7)
// and to allow linear/sRGB or UNORM/SNORM views of the same UMA texture to share one typeless resource.
inline DXGI_FORMAT TypelessFamilyForFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
        return DXGI_FORMAT_BC1_TYPELESS;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
        return DXGI_FORMAT_BC2_TYPELESS;
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
        return DXGI_FORMAT_BC3_TYPELESS;
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        return DXGI_FORMAT_BC4_TYPELESS;
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
        return DXGI_FORMAT_BC5_TYPELESS;
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
        return DXGI_FORMAT_BC6H_TYPELESS;
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return DXGI_FORMAT_BC7_TYPELESS;
    default: {
        const DXGI_FORMAT fam = CrossFormatAliasFamily(fmt);
        return (fam == DXGI_FORMAT_R11G11B10_FLOAT || fam == DXGI_FORMAT_R9G9B9E5_SHAREDEXP)
            ? DXGI_FORMAT_UNKNOWN
            : fam;
    }
    }
}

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
inline bool TryNormalizeSmallBcDimensions(
    D3D12_RESOURCE_DIMENSION dim,
    DXGI_FORMAT createFmt,
    UINT64& ioWidth,
    UINT& ioHeight,
    UINT effectiveMips,
    UINT maxDimExtent) noexcept
{
    if (!IsBlockCompressedFormat(createFmt)) {
        return true;
    }
    if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        return false;
    }
    if (ioWidth >= 4ull && ioHeight >= 4u && (ioWidth & 3ull) == 0ull && (ioHeight & 3u) == 0u) {
        return true;
    }
    const UINT64 alignedW = (ioWidth + 3ull) & ~3ull;
    const UINT alignedH = (ioHeight + 3u) & ~3u;
    if (alignedW == 0ull || alignedW > maxDimExtent || alignedH == 0u || alignedH > maxDimExtent) {
        return false;
    }
    for (UINT m = 0u; m < effectiveMips; ++m) {
        const UINT64 origMipW = (std::max)(1ull, ioWidth >> m);
        const UINT origMipH = (std::max)(1u, ioHeight >> m);
        const UINT64 alnMipW = (std::max)(1ull, alignedW >> m);
        const UINT alnMipH = (std::max)(1u, alignedH >> m);
        if (((origMipW + 3ull) >> 2u) != ((alnMipW + 3ull) >> 2u) ||
            ((origMipH + 3u) >> 2u) != ((alnMipH + 3u) >> 2u)) {
            return false;
        }
    }
    ioWidth = alignedW;
    ioHeight = alignedH;
    return true;
}

struct CpuUmaPurgePostWork {
    void (*evictionFn)(void*, ID3D12Resource*) = nullptr;
    void* evictionCtx = nullptr;
    void (*bytesChangedFn)(void*, UINT64) = nullptr;
    void* bytesChangedCtx = nullptr;
    UINT64 newLiveBytes = 0ull;
    std::shared_ptr<ScarlettVramBudget> budget;
    UINT64 droppedTexBytes = 0ull;
    UINT64 droppedBufBytes = 0ull;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    ID3D12Device* pruneDevice = nullptr;
};

class CpuUmaPurgeRegistry final {
public:
    using PurgeLockedFn = size_t (*)(
        void* owner, UINT64 addr, UINT64 secondaryAddr, CpuUmaPurgePostWork& outWork) noexcept;

    static CpuUmaPurgeRegistry& Instance() noexcept
    {
        static auto* s_instance = new CpuUmaPurgeRegistry();
        return *s_instance;
    }

    void Register(void* owner, PurgeLockedFn fn) noexcept
    {
        if (!owner || !fn) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : entries_) {
            if (entry.owner == owner) {
                return;
            }
        }
        try {
            entries_.push_back(Entry{owner, fn});
        } catch (...) {
        }
    }

    void Unregister(void* owner) noexcept
    {
        if (!owner) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0u; i < entries_.size(); ++i) {
            if (entries_[i].owner == owner) {
                entries_[i] = entries_.back();
                entries_.pop_back();
                return;
            }
        }
    }

    size_t PurgeAtVa(UINT64 titleAddr) noexcept
    {
        if (titleAddr == 0ull) {
            return 0u;
        }
        const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
        const UINT64 secondaryAddr = (aliasedAddr != 0ull && aliasedAddr != titleAddr) ? aliasedAddr : 0ull;
        std::vector<CpuUmaPurgePostWork> postWork;
        size_t totalPurged = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& entry : entries_) {
                CpuUmaPurgePostWork work{};
                const size_t purged = entry.fn(entry.owner, titleAddr, secondaryAddr, work);
                if (purged > 0u) {
                    totalPurged += purged;
                    try {
                        postWork.push_back(std::move(work));
                    } catch (...) {
                    }
                }
            }
        }
        for (auto& work : postWork) {
            if (work.evictionFn) {
                for (const auto& res : work.evictedKeepAlive) {
                    if (res) {
                        work.evictionFn(work.evictionCtx, res.Get());
                    }
                }
            }
            work.evictedKeepAlive.clear();
            work.droppedRetired.clear();
            if (work.droppedTexBytes > 0ull && work.pruneDevice) {
                PlacedUmaTextureHeapPool::Instance().PruneExpired(work.pruneDevice);
            }
            if (work.budget) {
                if (work.droppedTexBytes > 0ull) {
                    work.budget->RecordSrvTextureFree(work.droppedTexBytes);
                }
                if (work.droppedBufBytes > 0ull) {
                    work.budget->RecordStagingFree(work.droppedBufBytes);
                }
            }
            if (work.bytesChangedFn) {
                work.bytesChangedFn(work.bytesChangedCtx, work.newLiveBytes);
            }
        }
        return totalPurged;
    }

private:
    struct Entry {
        void* owner = nullptr;
        PurgeLockedFn fn = nullptr;
    };

    CpuUmaPurgeRegistry() noexcept = default;
    std::mutex mutex_;
    std::vector<Entry> entries_;
};

inline size_t PurgeCpuUmaTextureAtVa(UINT64 titleAddr) noexcept
{
    return CpuUmaPurgeRegistry::Instance().PurgeAtVa(titleAddr);
}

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

    static StreamingRecheckResolverRegistry& Instance() noexcept
    {
        static auto* s_instance = new StreamingRecheckResolverRegistry();
        return *s_instance;
    }

    void Register(void* owner, RecheckFn fn) noexcept
    {
        if (!owner || !fn) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : entries_) {
            if (entry.owner == owner) {
                return;
            }
        }
        try {
            entries_.push_back(Entry{owner, fn});
        } catch (...) {
        }
    }

    void Unregister(void* owner) noexcept
    {
        if (!owner) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0u; i < entries_.size(); ++i) {
            if (entries_[i].owner == owner) {
                entries_[i] = entries_.back();
                entries_.pop_back();
                return;
            }
        }
    }

    void RunForOwner(
        void* owner,
        UINT64 curFrameIndex,
        UINT64 curXmemGen,
        UINT64 nowMs,
        std::vector<UINT64>& outRebindTitleVas,
        StreamingRecheckTelemetry& outTelemetry) noexcept
    {
        if (!owner) {
            return;
        }
        RecheckFn fn = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& entry : entries_) {
                if (entry.owner == owner) {
                    fn = entry.fn;
                    break;
                }
            }
        }
        if (fn) {
            fn(owner, curFrameIndex, curXmemGen, nowMs, outRebindTitleVas, outTelemetry);
        }
    }

private:
    struct Entry {
        void* owner = nullptr;
        RecheckFn fn = nullptr;
    };
    StreamingRecheckResolverRegistry() noexcept = default;
    std::mutex mutex_;
    std::vector<Entry> entries_;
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

inline HRESULT PrepareDeferredUmaTextureRequest(
    const void* owner,
    const DeferredUmaTextureDesc& desc,
    UINT maxTexDim,
    UINT max3dDim,
    UINT maxDepthOrArray,
    bool clampToMaxMips,
    bool normalizeSmallBc,
    PreparedDeferredUmaRequest& out) noexcept
{
    out = {};
    const D3D12_RESOURCE_DIMENSION expectedDim =
        (desc.expectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN)
            ? desc.expectedDim
            : desc.scarlettDesc.Dimension;
    UINT64 resWidth = desc.scarlettDesc.Width ? desc.scarlettDesc.Width : static_cast<UINT64>(desc.width);
    UINT resHeight = desc.scarlettDesc.Height ? desc.scarlettDesc.Height : desc.height;
    const UINT16 resDepthOrArray =
        desc.scarlettDesc.DepthOrArraySize ? desc.scarlettDesc.DepthOrArraySize : desc.depthOrArray;
    const UINT16 rawEffectiveMips = desc.scarlettDesc.MipLevels ? desc.scarlettDesc.MipLevels : desc.mipLevels;
    const UINT maxDimExtent = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? max3dDim : maxTexDim;
    if (desc.titleAddr == 0u ||
        desc.createFmt == DXGI_FORMAT_UNKNOWN ||
        (expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE3D) ||
        resWidth == 0ull || resWidth > maxDimExtent ||
        resHeight == 0u || resHeight > maxDimExtent ||
        resDepthOrArray == 0u || resDepthOrArray > maxDepthOrArray ||
        rawEffectiveMips == 0u || rawEffectiveMips > XG_MAX_MIPS) {
        return E_INVALIDARG;
    }
    if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D && resHeight != 1u) {
        return E_INVALIDARG;
    }
    UINT16 effectiveMips = rawEffectiveMips;
    if (clampToMaxMips) {
        const UINT maxExtent = (std::max)({
            static_cast<UINT>(resWidth),
            resHeight,
            (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? static_cast<UINT>(resDepthOrArray) : 1u});
        const UINT maxMips = (std::min)(
            static_cast<UINT>(std::bit_width(maxExtent)),
            static_cast<UINT>(XG_MAX_MIPS));
        effectiveMips = static_cast<UINT16>(
            (std::min)(static_cast<UINT>(rawEffectiveMips), maxMips));
        if (effectiveMips == 0u) {
            return E_INVALIDARG;
        }
    }
    if (normalizeSmallBc) {
        if (!TryNormalizeSmallBcDimensions(
                expectedDim, desc.createFmt, resWidth, resHeight, effectiveMips, maxDimExtent)) {
            return E_INVALIDARG;
        }
    } else {
        TryNormalizeSmallBcDimensions(
            expectedDim, desc.createFmt, resWidth, resHeight, effectiveMips, maxDimExtent);
    }

    D3D12_RESOURCE_DESC resolvedScarlettDesc = desc.scarlettDesc;
    resolvedScarlettDesc.Alignment = StripDeferredSubsetViewAlignment(resolvedScarlettDesc.Alignment);
    resolvedScarlettDesc.Dimension = expectedDim;
    resolvedScarlettDesc.Width = resWidth;
    resolvedScarlettDesc.Height = resHeight;
    resolvedScarlettDesc.DepthOrArraySize = resDepthOrArray;
    resolvedScarlettDesc.MipLevels = effectiveMips;
    if (resolvedScarlettDesc.Format == DXGI_FORMAT_UNKNOWN) {
        resolvedScarlettDesc.Format = desc.createFmt;
    }
    if (resolvedScarlettDesc.SampleDesc.Count == 0u) {
        resolvedScarlettDesc.SampleDesc = {1u, 0u};
    }
    if (resolvedScarlettDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        const rdna2::Format fmtInfo = rdna2::describe(resolvedScarlettDesc.Format);
        if (fmtInfo.bytes && fmtInfo.texels) {
            const XG_SWIZZLE_MODE resolvedMode = ResolveSwizzleMode(resolvedScarlettDesc, fmtInfo);
            resolvedScarlettDesc.Layout = (resolvedMode == XG_SWIZZLE_MODE_LINEAR)
                ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                : static_cast<D3D12_TEXTURE_LAYOUT>(
                      kExplicitSwizzleFlag + static_cast<UINT>(resolvedMode));
        }
    }
    out.expectedDim = expectedDim;
    out.resWidth = resWidth;
    out.resHeight = resHeight;
    out.resDepthOrArray = resDepthOrArray;
    out.effectiveMips = effectiveMips;
    out.resolvedScarlettDesc = resolvedScarlettDesc;
    out.lookupKey = UmaTextureLookupKey{
        owner,
        desc.titleAddr,
        static_cast<UINT>(expectedDim),
        static_cast<UINT>(resWidth),
        resHeight,
        resDepthOrArray,
        effectiveMips,
        static_cast<UINT>(desc.createFmt),
        static_cast<UINT>(resolvedScarlettDesc.Format),
        static_cast<UINT>(resolvedScarlettDesc.Layout)};
    return S_OK;
}

inline void ResolveUmaProbeAddressWithAlias(
    UINT64 titleAddr, size_t probeBytes, UINT64& outProbeVa, bool& outReadable) noexcept
{
    const auto fullProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(titleAddr, probeBytes);
    outProbeVa = fullProbe.cpuVa ? fullProbe.cpuVa : titleAddr;
    outReadable = fullProbe.readable;
    if (!outReadable) {
        const UINT64 aliased = TranslateScarlettUmaAlias(titleAddr);
        if (aliased != 0ull && aliased != titleAddr) {
            const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliased, probeBytes);
            if (aliasProbe.readable) {
                outProbeVa = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliased;
                outReadable = true;
            }
        }
    }
}

inline bool ProbeInitialUmaResidencyWithAlias(
    UINT64 titleAddr,
    size_t minResidentBytes,
    UINT64& outReadableAddr,
    bool& outIsReservedStreaming) noexcept
{
    const auto minProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(titleAddr, minResidentBytes);
    outReadableAddr = minProbe.cpuVa ? minProbe.cpuVa : titleAddr;
    outIsReservedStreaming = false;
    if (minProbe.readable) {
        return true;
    }
    if (minProbe.state == MEM_RESERVE) {
        outIsReservedStreaming = true;
        return true;
    }
    const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
    if (aliasedAddr != titleAddr) {
        const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliasedAddr, minResidentBytes);
        if (aliasProbe.readable) {
            outReadableAddr = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliasedAddr;
            return true;
        }
        if (aliasProbe.state == MEM_RESERVE) {
            outReadableAddr = aliasedAddr;
            outIsReservedStreaming = true;
            return true;
        }
    }
    return false;
}

inline void RefreshFullRangeUmaTextureCoherency(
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
    bool* outReuploaded = nullptr) noexcept
{
    if (outReuploaded) {
        *outReuploaded = false;
    }
    uint64_t curLo = 0ull;
    uint64_t curHi = 0ull;
    if (!SafeHashUmaBytes128(probeVa, cohEntry.totalBytes, fullDigest, curLo, curHi)) {
        return;
    }
    const bool needsReupload =
        forceReuploadOnDirty ||
        (cohEntry.minUploadedMip > 0u) ||
        (cohEntry.minUploadedMip > minResidentMip) ||
        !cohEntry.hasDigest ||
        (curLo != cohEntry.digestLo) ||
        (curHi != cohEntry.digestHi);
    if (needsReupload) {
        HRESULT reuploadHr = E_FAIL;
        if (reuploadFn) {
            reuploadHr = reuploadFn(
                reuploadCtx, device, tex, cohEntry.resolvedScarlettDesc,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)));
            if (cohEntry.uploaded && reuploadHr == S_FALSE) {
                if (reuploadFn == &ScarlettUmaUploader::UploadTextureCallback && reuploadCtx != nullptr) {
                    reuploadHr = static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                        tex, cohEntry.resolvedScarlettDesc,
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)),
                        D3D12_RESOURCE_STATE_COMMON, false);
                } else {
                    reuploadHr = E_NOTIMPL;
                }
            }
        }
        if (SUCCEEDED(reuploadHr)) {
            if (outReuploaded) {
                *outReuploaded = (reuploadHr == S_OK);
            }
            UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                &tex, true, curLo, curHi,
                (reuploadHr == S_OK) ? 0u : minResidentMip,
                (reuploadHr == S_OK || cohEntry.uploaded),
                curCohFrame, curXcrdapiEpoch);
        }
    } else if ((curCohFrame != 0ull && curCohFrame != cohEntry.lastCheckedFrame) ||
               (curXcrdapiEpoch != UINT64_MAX && curXcrdapiEpoch != cohEntry.xcrdapiWriteEpoch)) {
        UmaTextureCoherencyCache::Instance().NoteCheckedFrame(&tex, curCohFrame, curXcrdapiEpoch);
    }
}

inline void UploadPartialResidentUmaMipsCoherency(
    ID3D12Resource& tex,
    const UmaTextureCoherencyEntry& cohEntry,
    const TextureLayout& cohLayout,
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
    bool* outReuploaded = nullptr) noexcept
{
    if (outReuploaded) {
        *outReuploaded = false;
    }
    if (reuploadFn != &ScarlettUmaUploader::UploadTextureCallback || reuploadCtx == nullptr) {
        return;
    }
    std::vector<std::byte> residentBuf;
    bool anyNonZero = false;
    if (!ReadResidentMipsIntoBuffer(cohLayout, minProbeVa, minResidentMip, residentBuf, anyNonZero)) {
        return;
    }
    if (!anyNonZero && !(allowZeroWhenPreviouslyUploaded && cohEntry.uploaded)) {
        return;
    }
    uint64_t curLo = 0ull;
    uint64_t curHi = 0ull;
    const bool hashed = SafeHashUmaBytes128(
        reinterpret_cast<UINT64>(residentBuf.data()),
        static_cast<UINT64>(residentBuf.size()), fullDigest, curLo, curHi);
    if (requireDigestChangeCheck) {
        if (!hashed ||
            (cohEntry.hasDigest && curLo == cohEntry.digestLo && curHi == cohEntry.digestHi &&
             cohEntry.minUploadedMip <= minResidentMip)) {
            return;
        }
    }
    const HRESULT partHr = static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
        tex, cohEntry.resolvedScarlettDesc, residentBuf.data(),
        D3D12_RESOURCE_STATE_COMMON, !cohEntry.uploaded);
    if (SUCCEEDED(partHr)) {
        if (outReuploaded) {
            *outReuploaded = (partHr == S_OK);
        }
        UmaTextureCoherencyCache::Instance().UpdateIfPresent(
            &tex, hashed, curLo, curHi, newMinUploadedMip,
            (partHr == S_OK || cohEntry.uploaded),
            curCohFrame, curXcrdapiEpoch);
    }
}

} // namespace srv_backing

inline size_t PurgeCpuUmaTextureAtVa(UINT64 titleAddr) noexcept
{
    return srv_backing::PurgeCpuUmaTextureAtVa(titleAddr);
}

} // namespace pc_compat
#endif
