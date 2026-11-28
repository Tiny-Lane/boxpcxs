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
        if (!entry) {
            return true;
        }
        const UINT64 nowMs = ::GetTickCount64();
        UINT64 prevMs = entry->lastPanicTrimMs.load(std::memory_order_acquire);
        while (prevMs == 0ull || nowMs < prevMs || (nowMs - prevMs) >= kUmaOomPanicTrimCooldownMs) {
            if (entry->lastPanicTrimMs.compare_exchange_weak(
                    prevMs, nowMs, std::memory_order_acq_rel, std::memory_order_acquire)) {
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
// Protects textures touched within the last 2 frames from premature soft-trim eviction.
class UmaTextureRecencyTracker final {
public:
    static constexpr UINT64 kDefaultRecencyWindowFrames = 2ull;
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
        const UINT64 effectiveFrame = (frame != 0ull) ? frame : CurrentFrame();
        if (effectiveFrame == 0ull) {
            return;
        }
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

inline bool& ForceHardTrimTargetFlag() noexcept
{
    static thread_local bool flag = false;
    return flag;
}

struct ForceHardTrimTargetScope final {
    bool prev = false;
    ForceHardTrimTargetScope() noexcept
        : prev(ForceHardTrimTargetFlag())
    {
        ForceHardTrimTargetFlag() = true;
    }
    ~ForceHardTrimTargetScope() noexcept
    {
        ForceHardTrimTargetFlag() = prev;
    }
};

// Returns the D3D12 typeless family for a DXGI_FORMAT, or DXGI_FORMAT_UNKNOWN if none.
// Used to prevent invalid cross-codec block-compressed casts (e.g. BC1 <-> BC4 or BC3 <-> BC5/BC7)
// and to allow linear/sRGB or UNORM/SNORM views of the same UMA texture to share one typeless resource.
inline DXGI_FORMAT TypelessFamilyForFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return DXGI_FORMAT_R32G32B32_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return DXGI_FORMAT_R32G32_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
        return DXGI_FORMAT_R16G16_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return DXGI_FORMAT_R8G8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
        return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return DXGI_FORMAT_R8_TYPELESS;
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
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
        return DXGI_FORMAT_BC6H_TYPELESS;
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return DXGI_FORMAT_BC7_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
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

} // namespace srv_backing

inline size_t PurgeCpuUmaTextureAtVa(UINT64 titleAddr) noexcept
{
    return srv_backing::PurgeCpuUmaTextureAtVa(titleAddr);
}

inline UINT64 ScarlettSrvBackingResolver::TrimUmaTexturesTo(UINT64 targetBytes) noexcept
{
    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    TextureBytesChangedFn bytesChangedFn = nullptr;
    void* bytesChangedCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    std::vector<srv_backing::DeferredTextureReclaimPool::DeadTextureEntry> deferredDeadOut;
    UINT64 evictedBytes = 0ull;
    UINT64 newLiveBytes = 0ull;
    UINT64 droppedTexBytes = 0ull;
    UINT64 droppedBufBytes = 0ull;
    UINT64 deadCapBytes = 0ull;
    bool didForceHardTarget = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        bytesChangedFn = textureBytesChangedFn_;
        bytesChangedCtx = textureBytesChangedCtx_;
        budget = vramBudget_;

        const auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
        const UINT64 curFrame = recency.CurrentFrame();
        const bool forceHardTarget = (targetBytes == 0ull) || srv_backing::ForceHardTrimTargetFlag();
        didForceHardTarget = forceHardTarget;
        const bool useRecencyGuard = !forceHardTarget && (curFrame != 0ull);
        const UINT64 configuredMaxCap = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
        deadCapBytes = forceHardTarget
            ? 0ull
            : srv_backing::DeferredTextureReclaimPool::ComputeCapBytesForSrvBudget(configuredMaxCap);
        const UINT64 hardCapBytes = forceHardTarget
            ? targetBytes
            : (std::max)(targetBytes, configuredMaxCap);

        auto evictTailOnce = [&]() noexcept {
            const UmaTextureKey victimKey = umaTextureLru_.back();
            umaTextureLru_.pop_back();
            const auto vit = umaTextures_.find(victimKey);
            if (vit != umaTextures_.end()) {
                const UINT64 victimBytes = vit->second.bytes;
                umaTextureBytes_ = (umaTextureBytes_ >= victimBytes)
                    ? (umaTextureBytes_ - victimBytes)
                    : 0ull;
                evictedBytes += victimBytes;
                Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(vit->second.resource);
                umaTextures_.erase(vit);
                if (victimRes) {
                    const srv_backing::UmaTextureLookupKey victimLk{
                        this, victimKey.address, victimKey.dimension, victimKey.width,
                        victimKey.height, victimKey.depthOrArray, victimKey.mipLevels,
                        victimKey.createFormat, victimKey.scarlettFormat, victimKey.layout};
                    srv_backing::UmaTextureCoherencyEntry victimCoh{};
                    const bool hasVictimCoh =
                        srv_backing::UmaTextureCoherencyCache::Instance().Lookup(victimRes.Get(), victimCoh);
                    srv_backing::UmaTextureShardedReadCache::Instance().EraseIfMatch(victimLk, victimRes.Get());
                    srv_backing::UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
                        umaTextureResolverEpoch_.load(std::memory_order_relaxed), victimRes.Get());
                    srv_backing::UmaTextureCoherencyCache::Instance().Erase(victimRes.Get());
                    umaTexturesByNative_.erase(victimRes.Get());
                    umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                    umaTextureEvictions_.fetch_add(1u, std::memory_order_relaxed);
                    if (evictionFn) {
                        try {
                            evictedKeepAlive.push_back(victimRes);
                        } catch (...) {
                        }
                    }
                    if (!forceHardTarget && deadCapBytes > 0ull) {
                        try {
                            srv_backing::DeferredTextureReclaimPool::DeadTextureEntry dead{};
                            dead.owner = this;
                            dead.device = device_.Get();
                            dead.lookupKey = victimLk;
                            dead.nativeDesc = victimRes->GetDesc();
                            dead.allocatedBaseMip = hasVictimCoh ? victimCoh.allocatedBaseMip : 0u;
                            dead.vramBytes = victimBytes;
                            dead.resource = std::move(victimRes);
                            dead.coherency = victimCoh;
                            deferredDeadOut.push_back(std::move(dead));
                        } catch (...) {
                            RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/true,
                                                 &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                        }
                    } else {
                        RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/true,
                                             &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                    }
                }
            }
        };

        // Pass 1 (soft trim): skip textures touched in the last 2 frames (second-chance)
        // so active on-screen textures are preserved while colder LRU entries are evicted.
        // Memoize all-recent scans per curFrame to eliminate O(N log N) thrashing during
        // loading bursts when every live texture was touched within the recency window.
        const bool skipKnownAllRecentPass1 =
            useRecencyGuard && (curFrame == lastAllRecentTrimFrame_);
        if (!skipKnownAllRecentPass1) {
            size_t passRemaining = umaTextureLru_.size();
            while (passRemaining > 0u && !umaTextureLru_.empty() && umaTextureBytes_ > targetBytes) {
                --passRemaining;
                if (useRecencyGuard) {
                    const auto vit = umaTextures_.find(umaTextureLru_.back());
                    if (vit != umaTextures_.end() && vit->second.resource &&
                        recency.IsRecentlyTouched(
                            vit->second.resource.Get(), curFrame,
                            srv_backing::UmaTextureRecencyTracker::kDefaultRecencyWindowFrames)) {
                        if (umaTextureLru_.size() > 1u) {
                            umaTextureLru_.splice(
                                umaTextureLru_.begin(), umaTextureLru_, std::prev(umaTextureLru_.end()));
                        }
                        continue;
                    }
                }
                evictTailOnce();
            }
            if (useRecencyGuard && !umaTextureLru_.empty() && umaTextureBytes_ > targetBytes) {
                lastAllRecentTrimFrame_ = curFrame;
            }
        }

        // Pass 2 (hard-cap fallback): if live bytes still exceed hardCapBytes (or explicit flush/OOM),
        // fall back to strict LRU eviction down to hardCapBytes.
        while (!umaTextureLru_.empty() && umaTextureBytes_ > hardCapBytes) {
            evictTailOnce();
        }
        newLiveBytes = umaTextureBytes_;
        liveUmaTextureBytes_.store(newLiveBytes, std::memory_order_release);
        liveCommittedUmaTextureBytes_.store(umaTextureBytes_ + retiredTextureBytes_, std::memory_order_relaxed);
    }
    if (evictionFn) {
        for (const auto& evictedRes : evictedKeepAlive) {
            if (evictedRes) {
                evictionFn(evictionCtx, evictedRes.Get());
            }
        }
    }
    auto& reclaimPool = srv_backing::DeferredTextureReclaimPool::Instance();
    if (didForceHardTarget) {
        reclaimPool.DrainForOwner(this, droppedRetired, droppedTexBytes);
    } else {
        for (auto& dead : deferredDeadOut) {
            reclaimPool.PushDead(std::move(dead), deadCapBytes, droppedRetired, droppedTexBytes);
        }
        reclaimPool.ReclaimExpired(this, deadCapBytes, droppedRetired, droppedTexBytes);
    }
    deferredDeadOut.clear();
    // Physically release any retired ring overflow BEFORE subtracting from ScarlettVramBudget.
    evictedKeepAlive.clear();
    droppedRetired.clear();
    if (droppedTexBytes > 0ull) {
        auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
        pool.PruneExpired(device_.Get());
        pool.ClearOomCooldownsOnFreedBytes(device_.Get(), droppedTexBytes);
    }
    if (budget) {
        if (droppedTexBytes > 0ull) {
            budget->RecordSrvTextureFree(droppedTexBytes);
        }
        if (droppedBufBytes > 0ull) {
            budget->RecordStagingFree(droppedBufBytes);
        }
    }
    if (evictedBytes > 0ull && bytesChangedFn) {
        bytesChangedFn(bytesChangedCtx, newLiveBytes);
    }
    return evictedBytes;
}

inline UINT64 ScarlettSrvBackingResolver::DrainRetiredResources() noexcept
{
    std::deque<RetiredResource> toRelease;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> deadToRelease;
    std::shared_ptr<ScarlettVramBudget> budget;
    UINT64 drainedBytes = 0ull;
    UINT64 drainedTexBytes = 0ull;
    UINT64 drainedBufBytes = 0ull;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
        drainedBytes = retiredBytes_;
        drainedTexBytes = retiredTextureBytes_;
        drainedBufBytes = retiredBufferBytes_;
        toRelease.swap(retiredResources_);
        retiredBytes_ = 0ull;
        retiredTextureBytes_ = 0ull;
        retiredBufferBytes_ = 0ull;
        liveCommittedUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_relaxed);
    }
    UINT64 drainedDeadTexBytes = 0ull;
    srv_backing::DeferredTextureReclaimPool::Instance().DrainForOwner(
        this, deadToRelease, drainedDeadTexBytes);
    drainedTexBytes += drainedDeadTexBytes;
    drainedBytes += drainedDeadTexBytes;
    toRelease.clear();
    deadToRelease.clear();
    {
        auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
        pool.PruneExpired(device_.Get());
        pool.ClearOomCooldownsOnFreedBytes(device_.Get(), drainedTexBytes);
    }
    if (budget) {
        if (drainedTexBytes > 0ull) {
            budget->RecordSrvTextureFree(drainedTexBytes);
        }
        if (drainedBufBytes > 0ull) {
            budget->RecordStagingFree(drainedBufBytes);
        }
    }
    return drainedBytes;
}

inline ScarlettSrvBackingResolver::~ScarlettSrvBackingResolver() noexcept
{
    srv_backing::CpuUmaPurgeRegistry::Instance().Unregister(this);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        textureEvictionFn_ = nullptr;
        textureEvictionCtx_ = nullptr;
        textureBytesChangedFn_ = nullptr;
        textureBytesChangedCtx_ = nullptr;
    }
    Clear();
    if (uploadFenceEvent_) {
        CloseHandle(uploadFenceEvent_);
        uploadFenceEvent_ = nullptr;
    }
}

inline void ScarlettSrvBackingResolver::Clear() noexcept
{
    TextureBytesChangedFn bytesChangedFn = nullptr;
    void* bytesChangedCtx = nullptr;
    bool notifyZero = false;
    std::shared_ptr<ScarlettVramBudget> budget;
    UINT64 releaseTexBytes = 0ull;
    UINT64 releaseInternalL1Bytes = 0ull;
    UINT64 releaseBufBytes = 0ull;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, srv_backing::kCbvRingMaxSlabs> oldCbvSlabs{};
    std::map<UmaBufferKey, UmaBufferCacheNode> oldUmaBuffers;
    std::map<UmaTextureKey, UmaTextureCacheNode> oldUmaTextures;
    std::deque<RetiredResource> oldRetired;
    Microsoft::WRL::ComPtr<ID3D12Resource> oldFallback;
    Microsoft::WRL::ComPtr<ID3D12Resource> oldTagBuf;
    Microsoft::WRL::ComPtr<ID3D12Resource> oldDeferredTexTagBuf;
    std::map<PlaceholderKey, Microsoft::WRL::ComPtr<ID3D12Resource>> oldPlaceholders;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> oldDeadTextures;
    UINT64 releaseDeadTexBytes = 0ull;
    srv_backing::DeferredTextureReclaimPool::Instance().DrainForOwner(
        this, oldDeadTextures, releaseDeadTexBytes);
    {
        std::unique_lock<std::shared_mutex> cbvLock(cbvStagingMutex_);
        srv_backing::CbvRingState* state = cbvState_.get();
        for (size_t i = 0u; i < srv_backing::kCbvRingMaxSlabs; ++i) {
            std::byte* mapped = state ? state->slabMapped[i].exchange(nullptr, std::memory_order_acq_rel) : nullptr;
            if (state) {
                state->slabGpuBase[i].store(0ull, std::memory_order_relaxed);
            }
            if (cbvSlabs_[i] && mapped) {
                cbvSlabs_[i]->Unmap(0, nullptr);
            }
            oldCbvSlabs[i] = std::move(cbvSlabs_[i]);
        }
        if (state) {
            state->cursor.store(0ull, std::memory_order_relaxed);
        }
        std::atomic_ref<std::byte*>(cbvRingMapped_).store(nullptr, std::memory_order_release);
    }
    {
        for (auto& shard : placeholderShards_) {
            AcquireSRWLockExclusive(&shard.lock);
        }
        for (auto& shard : placeholderShards_) {
            for (auto& kv : shard.entries) {
                try {
                    oldPlaceholders.emplace(kv.first, std::move(kv.second));
                } catch (...) {
                }
            }
            shard.entries.clear();
        }
        for (size_t i = srv_backing::kPlaceholderShardCount; i > 0u; --i) {
            ReleaseSRWLockExclusive(&placeholderShards_[i - 1u].lock);
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
        releaseTexBytes = umaTextureBytes_ + retiredTextureBytes_;
        releaseInternalL1Bytes = cbvRingAccountedL1Bytes_;
        releaseBufBytes = umaUploadBytes_ + retiredBufferBytes_ + cbvRingAccountedL0Bytes_;
        cbvRingAccountedL1Bytes_ = 0ull;
        cbvRingAccountedL0Bytes_ = 0ull;
        bytesMaterializedSinceCapRefresh_ = 0ull;
        lastAllRecentTrimFrame_ = 0ull;
        oldUmaBuffers.swap(umaBuffers_);
        umaBufferLru_.clear();
        umaUploadBytes_ = 0ull;
        liveUmaBufferBytes_.store(0ull, std::memory_order_relaxed);
        oldUmaTextures.swap(umaTextures_);
        umaTextureLru_.clear();
        umaTexturesByNative_.clear();
        umaTextureResolverEpoch_.store(
            srv_backing::g_srvBackingResolverEpoch.fetch_add(1ull, std::memory_order_relaxed),
            std::memory_order_release);
        umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
        notifyZero = (umaTextureBytes_ != 0ull);
        umaTextureBytes_ = 0ull;
        pinnedUmaTextureBytes_ = 0ull;
        liveUmaTextureBytes_.store(0ull, std::memory_order_relaxed);
        liveCommittedUmaTextureBytes_.store(0ull, std::memory_order_relaxed);
        bytesChangedFn = textureBytesChangedFn_;
        bytesChangedCtx = textureBytesChangedCtx_;
        oldRetired.swap(retiredResources_);
        retiredBytes_ = 0ull;
        retiredTextureBytes_ = 0ull;
        retiredBufferBytes_ = 0ull;
        oldFallback = std::move(fallbackBuffer_);
        oldTagBuf = std::move(tagBuffer_);
        tagBufferReserved_ = false;
        tagBufIds_.clear();
        tagBufOrder_.clear();
        nextTagBufId_ = 1u;
        nextTagBufIdRaw_ = 1u;
        nextTagBufIdStride48_ = 1u;
        nextTagBufIdStride64_ = 1u;
        tagBufWraparounds_.store(0ull, std::memory_order_relaxed);
        tagBufWrapLogged_.store(false, std::memory_order_relaxed);
        oldDeferredTexTagBuf = std::move(deferredTexTagBuffer_);
        deferredTexTagBufferReserved_ = false;
        deferredTexTagIds_.clear();
        deferredTexTagOrder_.clear();
        nextDeferredTexTagId_ = 1u;
        deferredTexTagWraparounds_.store(0ull, std::memory_order_relaxed);
        deferredTexTagWrapLogged_.store(false, std::memory_order_relaxed);
    }
    // Purge upload buffer digest entries before dropping COM resources so recycled
    // pointer addresses cannot produce false ABA cache hits.
    auto& bufDigestCache = srv_backing::UmaUploadBufferDigestCache::Instance();
    for (const auto& kv : oldUmaBuffers) {
        if (kv.second.resource) {
            bufDigestCache.Erase(kv.second.resource.Get());
        }
    }
    for (const auto& retired : oldRetired) {
        if (!retired.isTexture && retired.resource) {
            bufDigestCache.Erase(retired.resource.Get());
        }
    }
    // Physically release all COM resources BEFORE subtracting from ScarlettVramBudget.
    for (auto& slab : oldCbvSlabs) {
        slab.Reset();
    }
    oldUmaBuffers.clear();
    oldUmaTextures.clear();
    oldRetired.clear();
    oldDeadTextures.clear();
    oldFallback.Reset();
    oldTagBuf.Reset();
    oldDeferredTexTagBuf.Reset();
    oldPlaceholders.clear();
    releaseTexBytes += releaseDeadTexBytes;
    {
        auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
        pool.PruneExpired(device_.Get());
        pool.ClearOomCooldownsOnFreedBytes(device_.Get(), releaseTexBytes);
    }
    if (budget) {
        if (releaseTexBytes > 0ull) {
            budget->RecordSrvTextureFree(releaseTexBytes);
        }
        if (releaseInternalL1Bytes > 0ull) {
            budget->RecordPooledGpuUploadFree(releaseInternalL1Bytes);
        }
        if (releaseBufBytes > 0ull) {
            budget->RecordStagingFree(releaseBufBytes);
        }
    }
    if (notifyZero && bytesChangedFn) {
        bytesChangedFn(bytesChangedCtx, 0ull);
    }
}

inline HRESULT ScarlettSrvBackingResolver::CreateUmaTextureWithOomRetry(
    const D3D12_RESOURCE_DESC& nativeDesc,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
    const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo,
    bool skipPlacedPool,
    bool* outNeedsZeroClear) noexcept
{
    outCreated.Reset();
    if (outNeedsZeroClear) {
        *outNeedsZeroClear = false;
    }
    if (!device_) {
        return E_NOTIMPL;
    }
    auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
    if (pool.IsDeviceRemoved(device_.Get())) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (!srv_backing::IsValidUmaTextureNativeDesc(nativeDesc)) {
        return E_INVALIDARG;
    }
    if (precomputedAllocInfo != nullptr &&
        (precomputedAllocInfo->SizeInBytes == 0ull ||
         precomputedAllocInfo->SizeInBytes == UINT64_MAX)) {
        return E_INVALIDARG;
    }
    bool didOomTrim = false;
    if (!skipPlacedPool) {
        HRESULT placedHr = pool.TryCreatePlacedTexture(
            device_.Get(), nativeDesc, outCreated, precomputedAllocInfo, outNeedsZeroClear);
        if (placedHr == S_OK && outCreated) {
            return S_OK;
        }
        if (srv_backing::IsDeviceRemovedHr(placedHr)) {
            outCreated.Reset();
            if (outNeedsZeroClear) {
                *outNeedsZeroClear = false;
            }
            return placedHr;
        }
        if (placedHr == E_OUTOFMEMORY) {
            if (pool.TryAcquirePanicTrimSlot(device_.Get())) {
                // Reclaim LRU UMA textures and drain retired heaps before retrying pooled placement.
                const UINT64 liveBytes = LiveUmaTextureBytes();
                UINT64 evictedBytes = 0ull;
                {
                    srv_backing::ForceHardTrimTargetScope forceHardTrim;
                    evictedBytes = TrimUmaTexturesTo(liveBytes / 2ull);
                }
                const UINT64 drainedBytes = DrainRetiredResources();
                didOomTrim = true;
                if (evictedBytes > 0ull || drainedBytes > 0ull) {
                    placedHr = pool.TryCreatePlacedTexture(
                        device_.Get(), nativeDesc, outCreated, precomputedAllocInfo, outNeedsZeroClear);
                    if (placedHr == S_OK && outCreated) {
                        return S_OK;
                    }
                    if (srv_backing::IsDeviceRemovedHr(placedHr)) {
                        outCreated.Reset();
                        if (outNeedsZeroClear) {
                            *outNeedsZeroClear = false;
                        }
                        return placedHr;
                    }
                }
            }
            outCreated.Reset();
        }
        if (outNeedsZeroClear) {
            *outNeedsZeroClear = false;
        }
    }

    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN,
        1u,
        1u};
    if (!pool.IsL1CommittedOomCooldownActive(device_.Get())) {
        HRESULT hr = device_->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(outCreated.GetAddressOf()));
        if (SUCCEEDED(hr) && outCreated) {
            return S_OK;
        }
        if (srv_backing::IsDeviceRemovedHr(hr)) {
            pool.MarkDeviceRemoved(device_.Get());
            outCreated.Reset();
            return hr;
        }
        if (hr != E_OUTOFMEMORY) {
            outCreated.Reset();
            return FAILED(hr) ? hr : E_FAIL;
        }

        // VRAM pressure recovery: trim 50% of LRU UMA textures and release retired resources
        // outside the lock so physical VRAM is actually freed before retrying DEFAULT.
        if (!didOomTrim && pool.TryAcquirePanicTrimSlot(device_.Get())) {
            const UINT64 liveBytes = LiveUmaTextureBytes();
            UINT64 evictedBytes = 0ull;
            {
                srv_backing::ForceHardTrimTargetScope forceHardTrim;
                evictedBytes = TrimUmaTexturesTo(liveBytes / 2ull);
            }
            const UINT64 drainedBytes = DrainRetiredResources();
            if (evictedBytes > 0ull || drainedBytes > 0ull) {
                outCreated.Reset();
                hr = device_->CreateCommittedResource(
                    &defaultHeap, D3D12_HEAP_FLAG_NONE, &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(outCreated.GetAddressOf()));
                if (SUCCEEDED(hr) && outCreated) {
                    return S_OK;
                }
                if (srv_backing::IsDeviceRemovedHr(hr)) {
                    pool.MarkDeviceRemoved(device_.Get());
                    outCreated.Reset();
                    return hr;
                }
                if (hr != E_OUTOFMEMORY) {
                    outCreated.Reset();
                    return FAILED(hr) ? hr : E_FAIL;
                }
            }
        }
        pool.NoteL1CommittedOom(device_.Get());
    }

    // Still E_OUTOFMEMORY on L1 DEFAULT: fall back to L0 system-memory CUSTOM heap.
    const D3D12_HEAP_PROPERTIES l0Heap{
        D3D12_HEAP_TYPE_CUSTOM,
        D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE,
        D3D12_MEMORY_POOL_L0,
        1u,
        1u};
    outCreated.Reset();
    const HRESULT l0Hr = device_->CreateCommittedResource(
        &l0Heap, D3D12_HEAP_FLAG_NONE, &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(outCreated.GetAddressOf()));
    if (SUCCEEDED(l0Hr) && outCreated) {
        return S_OK;
    }
    if (srv_backing::IsDeviceRemovedHr(l0Hr)) {
        pool.MarkDeviceRemoved(device_.Get());
    }
    outCreated.Reset();
    return FAILED(l0Hr) ? l0Hr : E_FAIL;
}

inline void ScarlettSrvBackingResolver::InsertOrReuseUmaTexture(
    const UmaTextureKey& key,
    Microsoft::WRL::ComPtr<ID3D12Resource>&& created,
    UINT64 vramBytes,
    bool isPinned,
    const UmaTextureMeta& meta,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outTex) noexcept
{
    srv_backing::CpuUmaPurgeRegistry::Instance().Register(
        this,
        [](void* owner, UINT64 addr, UINT64 secondaryAddr,
           srv_backing::CpuUmaPurgePostWork& outWork) noexcept -> size_t {
            auto* self = static_cast<ScarlettSrvBackingResolver*>(owner);
            size_t purged = 0u;
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                const auto purgeOneAddr = [&](UINT64 targetAddr) noexcept {
                    if (targetAddr == 0ull || self->umaTextures_.empty()) {
                        return;
                    }
                    UmaTextureKey low{};
                    low.address = targetAddr;
                    auto it = self->umaTextures_.lower_bound(low);
                    while (it != self->umaTextures_.end() && it->first.address == targetAddr) {
                        const UmaTextureKey victimKey = it->first;
                        const UINT64 victimBytes = it->second.bytes;
                        const bool wasPinned = it->second.pinned;
                        if (wasPinned) {
                            self->pinnedUmaTextureBytes_ = (self->pinnedUmaTextureBytes_ >= victimBytes)
                                ? (self->pinnedUmaTextureBytes_ - victimBytes)
                                : 0ull;
                        } else {
                            self->umaTextureLru_.erase(it->second.lruIt);
                        }
                        self->umaTextureBytes_ = (self->umaTextureBytes_ >= victimBytes)
                            ? (self->umaTextureBytes_ - victimBytes)
                            : 0ull;
                        Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(it->second.resource);
                        it = self->umaTextures_.erase(it);
                        ++purged;
                        if (victimRes) {
                            const srv_backing::UmaTextureLookupKey victimLk{
                                self, victimKey.address, victimKey.dimension, victimKey.width,
                                victimKey.height, victimKey.depthOrArray, victimKey.mipLevels,
                                victimKey.createFormat, victimKey.scarlettFormat, victimKey.layout};
                            srv_backing::UmaTextureShardedReadCache::Instance().EraseIfMatch(
                                victimLk, victimRes.Get());
                            srv_backing::UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
                                self->umaTextureResolverEpoch_.load(std::memory_order_relaxed), victimRes.Get());
                            srv_backing::UmaTextureCoherencyCache::Instance().Erase(victimRes.Get());
                            self->umaTexturesByNative_.erase(victimRes.Get());
                            self->umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                            self->umaTextureEvictions_.fetch_add(1u, std::memory_order_relaxed);
                            if (self->textureEvictionFn_) {
                                try {
                                    outWork.evictedKeepAlive.push_back(victimRes);
                                } catch (...) {
                                }
                            }
                            self->RetireResourceLocked(
                                std::move(victimRes), victimBytes, /*isTexture=*/true,
                                &outWork.droppedRetired, &outWork.droppedTexBytes, &outWork.droppedBufBytes);
                        }
                    }
                };
                purgeOneAddr(addr);
                purgeOneAddr(secondaryAddr);
                if (purged > 0u) {
                    outWork.evictionFn = self->textureEvictionFn_;
                    outWork.evictionCtx = self->textureEvictionCtx_;
                    outWork.bytesChangedFn = self->textureBytesChangedFn_;
                    outWork.bytesChangedCtx = self->textureBytesChangedCtx_;
                    outWork.newLiveBytes = self->umaTextureBytes_;
                    outWork.budget = self->vramBudget_;
                    outWork.pruneDevice = self->device_.Get();
                    self->liveUmaTextureBytes_.store(self->umaTextureBytes_, std::memory_order_release);
                    self->liveCommittedUmaTextureBytes_.store(
                        self->umaTextureBytes_ + self->retiredTextureBytes_, std::memory_order_relaxed);
                }
            }
            if (purged > 0u) {
                srv_backing::UmaTextureShardedReadCache::Instance().EraseByAddress(self, addr);
                if (secondaryAddr != 0ull) {
                    srv_backing::UmaTextureShardedReadCache::Instance().EraseByAddress(self, secondaryAddr);
                }
            }
            return purged;
        });
    const srv_backing::UmaTextureLookupKey lookupKey{
        this, key.address, key.dimension, key.width, key.height,
        key.depthOrArray, key.mipLevels, key.createFormat, key.scarlettFormat, key.layout};
    bool sidecarAttached = false;
    const UINT64 ownerEpochForHook = umaTextureResolverEpoch_.load(std::memory_order_acquire);
    if (created) {
        Microsoft::WRL::ComPtr<srv_backing::UmaTextureSidecarHook> hook;
        hook.Attach(new (std::nothrow) srv_backing::UmaTextureSidecarHook(
            lookupKey, ownerEpochForHook, created.Get()));
        if (hook && SUCCEEDED(created->SetPrivateDataInterface(
                        srv_backing::kUmaTextureSidecarGuid, hook.Get()))) {
            sidecarAttached = true;
        } else {
            srv_backing::g_umaSidecarAttachFailures.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    TextureBytesChangedFn bytesChangedFn = nullptr;
    void* bytesChangedCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    bool notifyBytesChanged = false;
    bool insertedNewTexture = false;
    bool needCapRefresh = false;
    UINT64 newLiveBytes = 0ull;
    UINT64 droppedTexBytes = 0ull;
    UINT64 droppedBufBytes = 0ull;
    UINT64 deadCapBytes = 0ull;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    std::vector<srv_backing::DeferredTextureReclaimPool::DeadTextureEntry> deferredDeadOut;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        bytesChangedFn = textureBytesChangedFn_;
        bytesChangedCtx = textureBytesChangedCtx_;
        budget = vramBudget_;
        const auto it = umaTextures_.find(key);
        if (it != umaTextures_.end()) {
            if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
            }
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
            outTex = it->second.resource;
        } else {
            const UINT64 prevBytes = umaTextureBytes_;
            const UINT64 maxTexBudget = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
            deadCapBytes = srv_backing::DeferredTextureReclaimPool::ComputeCapBytesForSrvBudget(maxTexBudget);
            if (umaTextureBytes_ + vramBytes > maxTexBudget) {
                // Hysteresis: when crossing the soft cap, trim down to 90% of the cap so
                // subsequent frames do not thrash by evicting and immediately re-materializing.
                const UINT64 hysteresisCap =
                    ScarlettVramBudget::ComputeReclaimTrimTargetBytes(maxTexBudget);
                const UINT64 targetCap = (std::min)(maxTexBudget, hysteresisCap);
                const UINT64 evictDownTo = (targetCap > vramBytes) ? (targetCap - vramBytes) : 0ull;
                const auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
                const UINT64 curFrame = recency.CurrentFrame();
                const bool useRecencyGuard = (curFrame != 0ull);

                auto evictInsertTail = [&]() noexcept {
                    const UmaTextureKey victimKey = umaTextureLru_.back();
                    umaTextureLru_.pop_back();
                    const auto vit = umaTextures_.find(victimKey);
                    if (vit != umaTextures_.end()) {
                        umaTextureBytes_ = (umaTextureBytes_ >= vit->second.bytes)
                            ? (umaTextureBytes_ - vit->second.bytes)
                            : 0ull;
                        Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(vit->second.resource);
                        const UINT64 victimBytes = vit->second.bytes;
                        umaTextures_.erase(vit);
                        if (victimRes) {
                            const srv_backing::UmaTextureLookupKey victimLk{
                                this, victimKey.address, victimKey.dimension, victimKey.width,
                                victimKey.height, victimKey.depthOrArray, victimKey.mipLevels,
                                victimKey.createFormat, victimKey.scarlettFormat, victimKey.layout};
                            srv_backing::UmaTextureCoherencyEntry victimCoh{};
                            const bool hasVictimCoh =
                                srv_backing::UmaTextureCoherencyCache::Instance().Lookup(
                                    victimRes.Get(), victimCoh);
                            srv_backing::UmaTextureShardedReadCache::Instance().EraseIfMatch(
                                victimLk, victimRes.Get());
                            srv_backing::UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
                                umaTextureResolverEpoch_.load(std::memory_order_relaxed), victimRes.Get());
                            srv_backing::UmaTextureCoherencyCache::Instance().Erase(victimRes.Get());
                            umaTexturesByNative_.erase(victimRes.Get());
                            umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                            umaTextureEvictions_.fetch_add(1u, std::memory_order_relaxed);
                            if (evictionFn) {
                                try {
                                    evictedKeepAlive.push_back(victimRes);
                                } catch (...) {
                                }
                            }
                            if (deadCapBytes > 0ull) {
                                try {
                                    srv_backing::DeferredTextureReclaimPool::DeadTextureEntry dead{};
                                    dead.owner = this;
                                    dead.device = device_.Get();
                                    dead.lookupKey = victimLk;
                                    dead.nativeDesc = victimRes->GetDesc();
                                    dead.allocatedBaseMip = hasVictimCoh ? victimCoh.allocatedBaseMip : 0u;
                                    dead.vramBytes = victimBytes;
                                    dead.resource = std::move(victimRes);
                                    dead.coherency = victimCoh;
                                    deferredDeadOut.push_back(std::move(dead));
                                } catch (...) {
                                    RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/true,
                                                         &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                                }
                            } else {
                                RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/true,
                                                     &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                            }
                        }
                    }
                };

                const bool skipKnownAllRecentPass1 =
                    useRecencyGuard && (curFrame == lastAllRecentTrimFrame_);
                if (!skipKnownAllRecentPass1) {
                    size_t passRemaining = umaTextureLru_.size();
                    while (passRemaining > 0u && !umaTextureLru_.empty() && umaTextureBytes_ > evictDownTo) {
                        --passRemaining;
                        if (useRecencyGuard) {
                            const auto vit = umaTextures_.find(umaTextureLru_.back());
                            if (vit != umaTextures_.end() && vit->second.resource &&
                                recency.IsRecentlyTouched(
                                    vit->second.resource.Get(), curFrame,
                                    srv_backing::UmaTextureRecencyTracker::kDefaultRecencyWindowFrames)) {
                                if (umaTextureLru_.size() > 1u) {
                                    umaTextureLru_.splice(
                                        umaTextureLru_.begin(), umaTextureLru_, std::prev(umaTextureLru_.end()));
                                }
                                continue;
                            }
                        }
                        evictInsertTail();
                    }
                    if (useRecencyGuard && !umaTextureLru_.empty() && umaTextureBytes_ > evictDownTo) {
                        lastAllRecentTrimFrame_ = curFrame;
                    }
                }
                // If Pass 1 could not make room for the incoming allocation under maxTexBudget,
                // evict oldest LRU entries down to the 90% hysteresis target (evictDownTo) in one
                // batch instead of evicting 1 texture per insert and thrashing every allocation.
                if (umaTextureBytes_ + vramBytes > maxTexBudget) {
                    while (!umaTextureLru_.empty() && umaTextureBytes_ > evictDownTo) {
                        evictInsertTail();
                    }
                }
            }
            const bool pinEntry = isPinned &&
                (pinnedUmaTextureBytes_ <= maxPinnedUmaTextureBytes_) &&
                (vramBytes <= maxPinnedUmaTextureBytes_ - pinnedUmaTextureBytes_);
            try {
                if (pinEntry) {
                    umaTextures_.emplace(key, UmaTextureCacheNode{created, vramBytes, umaTextureLru_.end(), true});
                } else {
                    umaTextureLru_.push_front(key);
                    umaTextures_.emplace(key, UmaTextureCacheNode{created, vramBytes, umaTextureLru_.begin(), false});
                }
                try {
                    umaTexturesByNative_[created.Get()] = meta;
                } catch (...) {
                }
                if (pinEntry) {
                    pinnedUmaTextureBytes_ += vramBytes;
                }
                umaTextureBytes_ += vramBytes;
                if (sidecarAttached) {
                    srv_backing::UmaTextureShardedReadCache::Instance().Insert(lookupKey, created.Get());
                    srv_backing::UmaTextureMetaByNativeCache::Instance().Insert(
                        umaTextureResolverEpoch_.load(std::memory_order_relaxed), created.Get(), meta);
                }
                srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(created.Get());
                insertedNewTexture = true;
                bytesMaterializedSinceCapRefresh_ += vramBytes;
                if (bytesMaterializedSinceCapRefresh_ >= kSrvCapRefreshThresholdBytes) {
                    bytesMaterializedSinceCapRefresh_ = 0ull;
                    needCapRefresh = (budget != nullptr);
                }
            } catch (...) {
                if (!pinEntry && !umaTextureLru_.empty() &&
                    !(umaTextureLru_.front() < key) && !(key < umaTextureLru_.front())) {
                    umaTextureLru_.pop_front();
                }
            }
            newLiveBytes = umaTextureBytes_;
            liveUmaTextureBytes_.store(newLiveBytes, std::memory_order_release);
            liveCommittedUmaTextureBytes_.store(umaTextureBytes_ + retiredTextureBytes_, std::memory_order_relaxed);
            notifyBytesChanged = (newLiveBytes != prevBytes);
            outTex = std::move(created);
        }
    }
    if (evictionFn) {
        for (const auto& evictedRes : evictedKeepAlive) {
            if (evictedRes) {
                evictionFn(evictionCtx, evictedRes.Get());
            }
        }
    }
    if (!deferredDeadOut.empty() ||
        srv_backing::DeferredTextureReclaimPool::Instance().LiveDeadBytes() > 0ull) {
        auto& reclaimPool = srv_backing::DeferredTextureReclaimPool::Instance();
        for (auto& dead : deferredDeadOut) {
            reclaimPool.PushDead(std::move(dead), deadCapBytes, droppedRetired, droppedTexBytes);
        }
        if (deadCapBytes > 0ull) {
            reclaimPool.ReclaimExpired(this, deadCapBytes, droppedRetired, droppedTexBytes);
        }
        deferredDeadOut.clear();
    }
    // Physically release any retired ring overflow BEFORE subtracting from ScarlettVramBudget.
    evictedKeepAlive.clear();
    droppedRetired.clear();
    if (droppedTexBytes > 0ull) {
        auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
        pool.PruneExpired(device_.Get());
        pool.ClearOomCooldownsOnFreedBytes(device_.Get(), droppedTexBytes);
    }
    if (budget) {
        if (insertedNewTexture && vramBytes > 0ull) {
            budget->RecordSrvTextureAlloc(vramBytes);
        }
        if (droppedTexBytes > 0ull) {
            budget->RecordSrvTextureFree(droppedTexBytes);
        }
        if (droppedBufBytes > 0ull) {
            budget->RecordStagingFree(droppedBufBytes);
        }
    }
    if (notifyBytesChanged && bytesChangedFn) {
        bytesChangedFn(bytesChangedCtx, newLiveBytes);
    }
    if (needCapRefresh && budget) {
        const UINT64 dynamicCap = budget->ComputeDynamicSrvTextureCapBytes(/*forceDxgiRefresh=*/true);
        if (dynamicCap >= kMaxSingleUmaTextureBytes) {
            SetMaxUmaTextureBytes(dynamicCap);
            if (LiveUmaTextureBytes() > dynamicCap) {
                const UINT64 trimTarget = ScarlettVramBudget::ComputeReclaimTrimTargetBytes(dynamicCap);
                UINT64 evicted = TrimUmaTexturesTo(trimTarget);
                if (LiveUmaTextureBytes() > dynamicCap) {
                    srv_backing::ForceHardTrimTargetScope forceHardTrim;
                    evicted += TrimUmaTexturesTo(trimTarget);
                }
                if (evicted > 0ull || RetiredTextureBytes() > 0ull) {
                    DrainRetiredResources();
                }
            }
        }
    }
}

inline bool ScarlettSrvBackingResolver::TryMaterializeUmaTexture(
    const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
    DXGI_FORMAT rawViewFmt, DXGI_FORMAT desiredFmt,
    D3D12_SRV_DIMENSION reqViewDim, D3D12_RESOURCE_DIMENSION expectedDim,
    UINT mapping, UINT64 titleAddr,
    UINT reqMostDetailedMip, UINT reqMipLevels,
    UINT reqField18, UINT reqField1C,
    ScarlettDescriptorBridge::NativeSrv& out,
    float reqMinLodClamp,
    DeferredUmaTextureDesc* outDeferredTex) noexcept
try
{
    auto traceReject = [&](const char* stage, UINT resDimV, UINT64 resWV, UINT resHV, UINT16 resDV,
                           UINT16 resMipsV, UINT resFmtV, UINT sampV, UINT qualV, UINT layoutV,
                           size_t mip0B, size_t totB, HRESULT hrV) noexcept {
        static std::atomic<UINT64> rejectCount{0};
        const UINT64 idx = rejectCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (idx <= 32u || (idx & (idx - 1u)) == 0u) {
            DWORD mbiState = 0u;
            DWORD mbiProt = 0u;
            UINT64 mbiSize = 0ull;
            if (titleAddr) {
                const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(titleAddr, 1u);
                mbiState = probe.state;
                if (probe.state == MEM_COMMIT || probe.state == MEM_RESERVE) {
                    mbiProt = probe.readable ? PAGE_READWRITE : PAGE_NOACCESS;
                } else {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleAddr)), &mbi, sizeof(mbi))) {
                        mbiState = mbi.State;
                        mbiProt = mbi.Protect;
                        mbiSize = static_cast<UINT64>(mbi.RegionSize);
                    }
                }
            }
            char buf[512]{};
            std::snprintf(buf, sizeof(buf),
                "[pc_compat][srv_uma_reject] #%llu stage=%s resRead=%zu resDim=%u expDim=%u "
                "size=%llux%ux%u mips=%u resFmt=%u viewFmt=%u samp=%u,%u layout=0x%X "
                "addr=0x%llX mip0B=%zu totB=%zu hr=0x%08lX mbiState=0x%lX mbiProt=0x%lX mbiSize=0x%llX\n",
                static_cast<unsigned long long>(idx), stage, static_cast<size_t>(resRead),
                resDimV, static_cast<UINT>(expectedDim), static_cast<unsigned long long>(resWV),
                resHV, static_cast<UINT>(resDV), static_cast<UINT>(resMipsV), resFmtV,
                static_cast<UINT>(rawViewFmt), sampV, qualV, layoutV,
                static_cast<unsigned long long>(titleAddr), mip0B, totB, static_cast<DWORD>(hrV),
                mbiState, mbiProt, static_cast<unsigned long long>(mbiSize));
            OutputDebugStringA(buf);
        }
    };
    if (resRead < 56u || !titleAddr) {
        traceReject("resRead_or_null", 0u, 0ull, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, E_INVALIDARG);
        return false;
    }
    if (reqViewDim == D3D12_SRV_DIMENSION_TEXTURE2DMS || reqViewDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
        traceReject("msaa_view", 0u, 0ull, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, E_NOTIMPL);
        return false;
    }

    const auto resDim = static_cast<D3D12_RESOURCE_DIMENSION>(srv_backing::ReadU32(resBuf, 0x00));
    const UINT64 resAlignment = srv_backing::ReadU64(resBuf, 0x08);
    UINT64 resWidth = srv_backing::ReadU64(resBuf, 0x10);
    UINT resHeight = srv_backing::ReadU32(resBuf, 0x18);
    const UINT16 resDepthOrArray = srv_backing::ReadU16(resBuf, 0x1C);
    const UINT16 resMipLevelsRaw = srv_backing::ReadU16(resBuf, 0x1E);
    const auto resRawFmt = static_cast<DXGI_FORMAT>(srv_backing::ReadU32(resBuf, 0x20));
    const UINT resSampleCount = srv_backing::ReadU32(resBuf, 0x24);
    const UINT resSampleQuality = srv_backing::ReadU32(resBuf, 0x28);
    const auto resLayout = static_cast<D3D12_TEXTURE_LAYOUT>(srv_backing::ReadU32(resBuf, 0x2C));
    const auto resFlags = static_cast<D3D12_RESOURCE_FLAGS>(srv_backing::ReadU32(resBuf, 0x30));

    const UINT maxDimExtent = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? kMaxUmaTexture3DDimension
        : kMaxUmaTextureDimension;
    if (resDim != expectedDim ||
        resSampleCount != 1u || resSampleQuality != 0u ||
        resWidth == 0ull || resWidth > maxDimExtent ||
        resHeight == 0u || resHeight > maxDimExtent ||
        resDepthOrArray == 0u || resDepthOrArray > kMaxUmaTextureDepthOrArray) {
        traceReject("desc_bounds", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(resRawFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), 0u, 0u, E_INVALIDARG);
        return false;
    }
    if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D && resHeight != 1u) {
        traceReject("tex1d_height", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(resRawFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), 0u, 0u, E_INVALIDARG);
        return false;
    }

    const UINT maxExtent = (std::max)({
        static_cast<UINT>(resWidth),
        resHeight,
        (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? static_cast<UINT>(resDepthOrArray) : 1u});
    const UINT maxMips = static_cast<UINT>(std::bit_width(maxExtent));
    const UINT effectiveMips = (std::min)(
        resMipLevelsRaw ? static_cast<UINT>(resMipLevelsRaw) : maxMips,
        (std::min)(maxMips, XG_MAX_MIPS));
    if (effectiveMips == 0u) {
        traceReject("effective_mips", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(resRawFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), 0u, 0u, E_INVALIDARG);
        return false;
    }

    const DXGI_FORMAT scarlettResFmt = (resRawFmt != DXGI_FORMAT_UNKNOWN) ? resRawFmt : rawViewFmt;
    const rdna2::Format srcFmtInfo = rdna2::describe(scarlettResFmt);
    if (!srcFmtInfo.bytes || !srcFmtInfo.texels) {
        traceReject("src_fmt_info", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
        return false;
    }

    const DXGI_FORMAT translatedResFmt = srv_backing::TranslateScarlettSrvFormat(scarlettResFmt);
    DXGI_FORMAT createFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT viewFmt = desiredFmt;

    if (srv_backing::IsTypelessFormat(translatedResFmt)) {
        if (!srv_backing::IsCompatibleWithTypeless(translatedResFmt, viewFmt)) {
            viewFmt = srv_backing::DefaultTypedSrvForTypeless(translatedResFmt);
        }
        if (srv_backing::IsPlanarDepthStencilSrvFormat(viewFmt) || !SupportsTextureSrv(expectedDim, viewFmt)) {
            traceReject("typeless_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
            return false;
        }
        createFmt = translatedResFmt;
    } else {
        if (srv_backing::IsPlanarDepthStencilSrvFormat(translatedResFmt) ||
            srv_backing::IsPlanarDepthStencilSrvFormat(viewFmt)) {
            traceReject("depth_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
            return false;
        }
        const rdna2::Format viewFmtInfo = rdna2::describe(viewFmt);
        const DXGI_FORMAT resFamily = srv_backing::TypelessFamilyForFormat(translatedResFmt);
        const DXGI_FORMAT viewFamily = srv_backing::TypelessFamilyForFormat(viewFmt);
        const bool resIsBc = srv_backing::IsBlockCompressedFormat(translatedResFmt);
        const bool viewIsBc = srv_backing::IsBlockCompressedFormat(viewFmt);
        // Block-compressed codecs have incompatible bit encodings even when block size matches
        // (e.g. BC1 vs BC4, BC3 vs BC5 vs BC7); only cast within the same BC typeless family.
        const bool bcCodecCompatible = (!resIsBc && !viewIsBc) ||
                                       (resIsBc && viewIsBc && resFamily != DXGI_FORMAT_UNKNOWN && resFamily == viewFamily);
        if (bcCodecCompatible &&
            viewFmtInfo.bytes == srcFmtInfo.bytes && viewFmtInfo.texels == srcFmtInfo.texels &&
            SupportsTextureSrv(expectedDim, viewFmt)) {
            if (viewFmt != translatedResFmt &&
                resFamily != DXGI_FORMAT_UNKNOWN &&
                resFamily == viewFamily) {
                // Share one typeless backing resource when the title views a typed texture as
                // sRGB/linear or UNORM/SNORM within the same format family.
                createFmt = resFamily;
            } else {
                createFmt = viewFmt;
            }
        } else if (SupportsTextureSrv(expectedDim, translatedResFmt)) {
            const rdna2::Format resFmtInfo = rdna2::describe(translatedResFmt);
            if (resFmtInfo.bytes != srcFmtInfo.bytes || resFmtInfo.texels != srcFmtInfo.texels) {
                traceReject("fmt_bpe_mismatch", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                            resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                            static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
                return false;
            }
            createFmt = translatedResFmt;
            viewFmt = translatedResFmt;
        } else if (translatedResFmt == DXGI_FORMAT_B4G4R4A4_UNORM &&
                   SupportsTextureSrv(expectedDim, DXGI_FORMAT_R8G8B8A8_UNORM)) {
            // Desktop adapters without B4G4R4A4 Texture SRV support expand 16-bit B4G4R4A4
            // to 32-bit R8G8B8A8 during UMA upload (both ScarlettUmaUploader and DefaultUploadTexture).
            createFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else {
            traceReject("unsupported_srv_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
            return false;
        }
    }

    if (srv_backing::IsBlockCompressedFormat(createFmt)) {
        if (!srv_backing::TryNormalizeSmallBcDimensions(
                expectedDim, createFmt, resWidth, resHeight, effectiveMips, maxDimExtent)) {
            traceReject("bc_alignment", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_INVALIDARG);
            return false;
        }
    }

    D3D12_RESOURCE_DESC scarlettDesc{};
    scarlettDesc.Dimension = expectedDim;
    scarlettDesc.Alignment = resAlignment;
    scarlettDesc.Width = resWidth;
    scarlettDesc.Height = resHeight;
    scarlettDesc.DepthOrArraySize = resDepthOrArray;
    scarlettDesc.MipLevels = static_cast<UINT16>(effectiveMips);
    scarlettDesc.Format = scarlettResFmt;
    scarlettDesc.SampleDesc = {1u, 0u};
    scarlettDesc.Layout = resLayout;
    scarlettDesc.Flags = resFlags;

    D3D12_RESOURCE_DESC resolvedScarlettDesc = scarlettDesc;
    if (resolvedScarlettDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        const XG_SWIZZLE_MODE resolvedMode = srv_backing::ResolveSwizzleMode(scarlettDesc, srcFmtInfo);
        resolvedScarlettDesc.Layout = (resolvedMode == XG_SWIZZLE_MODE_LINEAR)
            ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
            : static_cast<D3D12_TEXTURE_LAYOUT>(
                  srv_backing::kExplicitSwizzleFlag + static_cast<UINT>(resolvedMode));
    }
    const UINT sanitizedMapping = srv_backing::SanitizeComponentMapping(mapping);

    // Fast path: check sharded read cache BEFORE computing 14-mip RDNA2 layout or probing residency.
    const UmaTextureKey key{
        titleAddr,
        static_cast<UINT>(expectedDim),
        static_cast<UINT>(resWidth),
        resHeight,
        resDepthOrArray,
        static_cast<UINT16>(effectiveMips),
        static_cast<UINT>(createFmt),
        static_cast<UINT>(scarlettResFmt),
        static_cast<UINT>(resolvedScarlettDesc.Layout),
    };

    Microsoft::WRL::ComPtr<ID3D12Resource> tex;
    UploadTextureFn customUploader = nullptr;
    void* customCtx = nullptr;
    const bool isPinned = srv_backing::IsPinnedUmaTextureFormat(createFmt, scarlettResFmt);
    const bool alwaysDefer = alwaysDeferWorldTextures_.load(std::memory_order_relaxed);
    const bool canDeferFast =
        lazyWorldTextures_.load(std::memory_order_relaxed) &&
        outDeferredTex != nullptr &&
        !isPinned;
    const srv_backing::UmaTextureLookupKey lookupKey{
        this, key.address, key.dimension, key.width, key.height,
        key.depthOrArray, key.mipLevels, key.createFormat, key.scarlettFormat, key.layout};
    const bool hasLiveTextures = liveUmaTextureBytes_.load(std::memory_order_acquire) > 0ull;
    if (!(canDeferFast && alwaysDefer) && hasLiveTextures &&
        srv_backing::UmaTextureShardedReadCache::Instance().Lookup(lookupKey, tex)) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(tex.Get());
    }

    srv_backing::TextureLayout layout{};
    UINT minResidentMip = 0u;
    bool isPoolBStreaming = false;
    const float clampedMinLodEarly = srv_backing::SanitizeMinLod(reqMinLodClamp);
    const UINT minLodMipEarly = static_cast<UINT>(std::floor((std::max)(0.0f, clampedMinLodEarly)));
    const UINT clampedMostDetailedMipEarly = (reqMostDetailedMip < effectiveMips) ? reqMostDetailedMip : 0u;
    minResidentMip = (std::min)(
        effectiveMips - 1u,
        (std::max)(clampedMostDetailedMipEarly, minLodMipEarly));
    const UINT64 maxTotalTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    bool hitExistingTexture = (tex != nullptr);
    if (!tex) {
        if (!srv_backing::ComputeScarlettTextureLayout(scarlettDesc, layout)) {
            traceReject("compute_layout", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_FAIL);
            return false;
        }
        isPoolBStreaming = (titleAddr >= 0x067FFF0000ull && titleAddr < 0x0C7FFF0000ull);

        if (layout.totalBytes > kMaxSingleUmaTextureBytes || layout.totalBytes > maxTotalTexBytes) {
            traceReject("oversized_layout", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.mip0Bytes, layout.totalBytes, E_OUTOFMEMORY);
            return false;
        }
        if (!canDeferFast ||
            (!alwaysDefer && hasLiveTextures &&
             srv_backing::g_umaSidecarAttachFailures.load(std::memory_order_relaxed) > 0ull)) {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = umaTextures_.find(key);
            if (it != umaTextures_.end()) {
                if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                    umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
                }
                srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
                tex = it->second.resource;
                hitExistingTexture = true;
            } else if (!canDeferFast) {
                customUploader = uploadTextureFn_;
                customCtx = uploadTextureCtx_;
            }
        }
    }

    // Coherency refresh on cached UMA texture HIT (when !canDeferFast):
    // Detects dynamic CPU pixel overwrites (Bink2 YUV frames, UI glyph atlases, HUD)
    // and upgrades MEM_RESERVE / mip-clamped streaming textures once mip 0 is resident.
    if (hitExistingTexture && tex && !canDeferFast) {
        srv_backing::UmaTextureCoherencyEntry cohEntry{};
        if (srv_backing::UmaTextureCoherencyCache::Instance().Lookup(tex.Get(), cohEntry) &&
            cohEntry.totalBytes > 0ull && cohEntry.titleAddr != 0ull &&
            (minResidentMip == 0u || cohEntry.minUploadedMip > minResidentMip)) {
            auto& xcrdapiTracker = srv_backing::XcrdapiDirtyRangeTracker::Instance();
            xcrdapiTracker.DrainThrottled();
            bool xcrdapiDirty = xcrdapiTracker.WasRangeWrittenSince(
                cohEntry.titleAddr, cohEntry.totalBytes, cohEntry.xcrdapiWriteEpoch);
            if (!xcrdapiDirty) {
                const UINT64 aliasedCheck = TranslateScarlettUmaAlias(cohEntry.titleAddr);
                if (aliasedCheck != 0ull && aliasedCheck != cohEntry.titleAddr) {
                    xcrdapiDirty = xcrdapiTracker.WasRangeWrittenSince(
                        aliasedCheck, cohEntry.totalBytes, cohEntry.xcrdapiWriteEpoch);
                }
            }
            const UINT64 curCohFrame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
            const bool skipSameFrameStaticBcCheck =
                !xcrdapiDirty &&
                curCohFrame != 0ull &&
                cohEntry.lastCheckedFrame == curCohFrame &&
                cohEntry.uploaded &&
                cohEntry.hasDigest &&
                cohEntry.minUploadedMip == 0u &&
                cohEntry.totalBytes > 256ull * 1024ull &&
                srv_backing::IsBlockCompressedFormat(cohEntry.resolvedScarlettDesc.Format);
            if (!skipSameFrameStaticBcCheck) {
            auto fullProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes));
            UINT64 probeVa = fullProbe.cpuVa ? fullProbe.cpuVa : cohEntry.titleAddr;
            bool readable = fullProbe.readable;
            if (!readable) {
                const UINT64 aliased = TranslateScarlettUmaAlias(cohEntry.titleAddr);
                if (aliased != 0ull && aliased != cohEntry.titleAddr) {
                    const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                        aliased, static_cast<size_t>(cohEntry.totalBytes));
                    if (aliasProbe.readable) {
                        probeVa = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliased;
                        readable = true;
                    }
                }
            }
            const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
                cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format,
                cohEntry.isPinned, cohEntry.uploaded);
            if (readable) {
                uint64_t curLo = 0ull;
                uint64_t curHi = 0ull;
                if (srv_backing::SafeHashUmaBytes128(probeVa, cohEntry.totalBytes, fullDigest, curLo, curHi)) {
                    const bool needsReupload =
                        (cohEntry.minUploadedMip > 0u) ||
                        (cohEntry.minUploadedMip > minResidentMip) ||
                        !cohEntry.hasDigest ||
                        (curLo != cohEntry.digestLo) ||
                        (curHi != cohEntry.digestHi);
                    if (needsReupload) {
                        UploadTextureFn reuploadFn = nullptr;
                        void* reuploadCtx = nullptr;
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            reuploadFn = uploadTextureFn_;
                            reuploadCtx = uploadTextureCtx_;
                        }
                        HRESULT reuploadHr = E_FAIL;
                        if (reuploadFn) {
                            reuploadHr = reuploadFn(
                                reuploadCtx, *device_.Get(), *tex.Get(),
                                cohEntry.resolvedScarlettDesc,
                                reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)));
                            if (cohEntry.uploaded && reuploadHr == S_FALSE) {
                                // Previously non-zero dynamic texture was cleared to all zeros;
                                // ScarlettUmaUploader::UploadTextureNow skips all-zero uploads, so
                                // force a zero-fill upload to clear GPU pixels.
                                if (reuploadFn == &ScarlettUmaUploader::UploadTextureCallback &&
                                    reuploadCtx != nullptr) {
                                    reuploadHr = static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                                        *tex.Get(), cohEntry.resolvedScarlettDesc,
                                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)),
                                        D3D12_RESOURCE_STATE_COMMON, false);
                                } else {
                                    srv_backing::TextureLayout clearLayout{};
                                    if (srv_backing::ComputeScarlettTextureLayout(
                                            cohEntry.resolvedScarlettDesc, clearLayout)) {
                                        reuploadHr = DefaultUploadTexture(*tex.Get(), clearLayout, probeVa);
                                    }
                                }
                            }
                        } else {
                            srv_backing::TextureLayout reuploadLayout{};
                            if (srv_backing::ComputeScarlettTextureLayout(
                                    cohEntry.resolvedScarlettDesc, reuploadLayout)) {
                                reuploadHr = DefaultUploadTexture(*tex.Get(), reuploadLayout, probeVa);
                            }
                        }
                        if (SUCCEEDED(reuploadHr)) {
                            srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                tex.Get(), true, curLo, curHi,
                                (reuploadHr == S_OK) ? 0u : minResidentMip,
                                (reuploadHr == S_OK || cohEntry.uploaded),
                                curCohFrame);
                        }
                    } else if (curCohFrame != 0ull && curCohFrame != cohEntry.lastCheckedFrame) {
                        srv_backing::UmaTextureCoherencyCache::Instance().NoteCheckedFrame(tex.Get(), curCohFrame);
                    }
                }
            } else {
                // Partial-residency / padded-tail fallback: fullProbe.readable can be false
                // when RDNA2 alignment padding crosses into an uncommitted page, or when only
                // mip 0 / streaming mips are committed. Probe mip0 / resident mips safely.
                srv_backing::TextureLayout cohLayout{};
                if (srv_backing::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, cohLayout) &&
                    cohLayout.minResidentBytes > 0u) {
                    const bool isPoolBHit =
                        (cohEntry.titleAddr >= 0x067FFF0000ull && cohEntry.titleAddr < 0x0C7FFF0000ull);
                    auto minCohProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                        cohEntry.titleAddr, static_cast<size_t>(cohLayout.minResidentBytes));
                    UINT64 minProbeVa = minCohProbe.cpuVa ? minCohProbe.cpuVa : cohEntry.titleAddr;
                    bool minReadable = minCohProbe.readable;
                    if (!minReadable) {
                        const UINT64 aliased = TranslateScarlettUmaAlias(cohEntry.titleAddr);
                        if (aliased != 0ull && aliased != cohEntry.titleAddr) {
                            const auto aliasMinProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                                aliased, static_cast<size_t>(cohLayout.minResidentBytes));
                            if (aliasMinProbe.readable) {
                                minProbeVa = aliasMinProbe.cpuVa ? aliasMinProbe.cpuVa : aliased;
                                minReadable = true;
                            }
                        }
                    }
                    if (!isPoolBHit && minResidentMip == 0u && minReadable) {
                        uint64_t curLo = 0ull;
                        uint64_t curHi = 0ull;
                        if (srv_backing::SafeHashUmaBytes128(
                                minProbeVa, static_cast<UINT64>(cohLayout.minResidentBytes),
                                fullDigest, curLo, curHi)) {
                            const bool needsReupload =
                                (cohEntry.minUploadedMip > 0u) ||
                                !cohEntry.hasDigest ||
                                (curLo != cohEntry.digestLo) ||
                                (curHi != cohEntry.digestHi);
                            if (needsReupload) {
                                std::vector<std::byte> safeCopy;
                                if (srv_backing::ReadUmaMemorySafe(minProbeVa, cohLayout.totalBytes, safeCopy)) {
                                    UploadTextureFn reuploadFn = nullptr;
                                    void* reuploadCtx = nullptr;
                                    {
                                        std::lock_guard<std::mutex> lock(mutex_);
                                        reuploadFn = uploadTextureFn_;
                                        reuploadCtx = uploadTextureCtx_;
                                    }
                                    HRESULT reuploadHr = E_FAIL;
                                    if (reuploadFn) {
                                        reuploadHr = reuploadFn(
                                            reuploadCtx, *device_.Get(), *tex.Get(),
                                            cohEntry.resolvedScarlettDesc, safeCopy.data());
                                        if (cohEntry.uploaded && reuploadHr == S_FALSE &&
                                            reuploadFn == &ScarlettUmaUploader::UploadTextureCallback &&
                                            reuploadCtx != nullptr) {
                                            reuploadHr = static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                                                *tex.Get(), cohEntry.resolvedScarlettDesc, safeCopy.data(),
                                                D3D12_RESOURCE_STATE_COMMON, false);
                                        }
                                    } else {
                                        reuploadHr = DefaultUploadTexture(*tex.Get(), cohLayout, minProbeVa);
                                    }
                                    if (SUCCEEDED(reuploadHr)) {
                                        srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                            tex.Get(), true, curLo, curHi, 0u,
                                            (reuploadHr == S_OK || cohEntry.uploaded),
                                            curCohFrame);
                                    }
                                }
                            } else if (curCohFrame != 0ull && curCohFrame != cohEntry.lastCheckedFrame) {
                                srv_backing::UmaTextureCoherencyCache::Instance().NoteCheckedFrame(tex.Get(), curCohFrame);
                            }
                        }
                    } else if (cohEntry.minUploadedMip > minResidentMip || !cohEntry.hasDigest) {
                        std::vector<std::byte> residentBuf;
                        bool anyNonZero = false;
                        if (srv_backing::ReadResidentMipsIntoBuffer(
                                cohLayout, minProbeVa, minResidentMip, residentBuf, anyNonZero) &&
                            (anyNonZero || cohEntry.uploaded)) {
                            uint64_t curLo = 0ull;
                            uint64_t curHi = 0ull;
                            if (srv_backing::SafeHashUmaBytes128(
                                    reinterpret_cast<UINT64>(residentBuf.data()),
                                    static_cast<UINT64>(residentBuf.size()), fullDigest, curLo, curHi) &&
                                (!cohEntry.hasDigest || curLo != cohEntry.digestLo ||
                                 curHi != cohEntry.digestHi || cohEntry.minUploadedMip > minResidentMip)) {
                                UploadTextureFn reuploadFn = nullptr;
                                void* reuploadCtx = nullptr;
                                {
                                    std::lock_guard<std::mutex> lock(mutex_);
                                    reuploadFn = uploadTextureFn_;
                                    reuploadCtx = uploadTextureCtx_;
                                }
                                if (reuploadFn == &ScarlettUmaUploader::UploadTextureCallback &&
                                    reuploadCtx != nullptr) {
                                    const HRESULT partHr =
                                        static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                                            *tex.Get(), cohEntry.resolvedScarlettDesc, residentBuf.data(),
                                            D3D12_RESOURCE_STATE_COMMON, !cohEntry.uploaded);
                                    if (SUCCEEDED(partHr)) {
                                        const UINT newMinMip = minReadable
                                            ? 0u
                                            : ((minResidentMip > 0u) ? minResidentMip : 1u);
                                        srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                            tex.Get(), true, curLo, curHi, newMinMip,
                                            (partHr == S_OK || cohEntry.uploaded),
                                            curCohFrame);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            }
        }
    }

    if (!tex) {
        // Zero-exception residency probe: Tier-1 xmem bitmap resolves Pool A/B aliases and
        // detects MEM_RESERVE streaming textures in O(1) without SEH faults or VirtualQuery.
        auto minProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
            titleAddr, static_cast<size_t>(layout.minResidentBytes));
        UINT64 readableAddr = minProbe.cpuVa ? minProbe.cpuVa : titleAddr;
        bool isReservedStreaming = false;
        if (!minProbe.readable) {
            if (minProbe.state == MEM_RESERVE) {
                // Xbox Scarlett streaming texture pool: VA is MEM_RESERVE at WriteShaderResourceViewX (0x230)
                // time and gets committed + populated by DirectStorage before draw. Materialize the real-sized
                // DEFAULT texture now (zero-initialized) so draw-time UMA sync uploads real pixels once committed.
                isReservedStreaming = true;
            } else {
                // Fallback for non-fast placeholder aliases (if any): check TranslateScarlettUmaAlias once.
                const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
                if (aliasedAddr != titleAddr) {
                    const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                        aliasedAddr, static_cast<size_t>(layout.minResidentBytes));
                    if (aliasProbe.readable) {
                        readableAddr = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliasedAddr;
                    } else if (aliasProbe.state == MEM_RESERVE) {
                        readableAddr = aliasedAddr;
                        isReservedStreaming = true;
                    } else {
                        traceReject("uncommitted_mip0", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                                    resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                                    static_cast<UINT>(resLayout), layout.minResidentBytes, layout.totalBytes, HRESULT_FROM_WIN32(ERROR_NOACCESS));
                        return false;
                    }
                } else {
                    traceReject("uncommitted_mip0", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                                resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                                static_cast<UINT>(resLayout), layout.minResidentBytes, layout.totalBytes, HRESULT_FROM_WIN32(ERROR_NOACCESS));
                    return false;
                }
            }
        }

        const bool shouldDefer =
            canDeferFast;
        if (shouldDefer) {
            const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(createFmt, viewFmt);
            if (!SupportsTextureSrv(expectedDim, reconciledFmt)) {
                traceReject("reconciled_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                            resMipLevelsRaw, static_cast<UINT>(reconciledFmt), resSampleCount, resSampleQuality,
                            static_cast<UINT>(resLayout), layout.mip0Bytes, layout.totalBytes, E_NOTIMPL);
                return false;
            }
            D3D12_RESOURCE_DESC syntheticNativeDesc{};
            syntheticNativeDesc.Dimension = expectedDim;
            syntheticNativeDesc.Alignment = 0ull;
            syntheticNativeDesc.Width = resWidth;
            syntheticNativeDesc.Height = resHeight;
            syntheticNativeDesc.DepthOrArraySize = resDepthOrArray;
            syntheticNativeDesc.MipLevels = static_cast<UINT16>(effectiveMips);
            syntheticNativeDesc.Format = createFmt;
            syntheticNativeDesc.SampleDesc = {1u, 0u};
            syntheticNativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            syntheticNativeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

            D3D12_SHADER_RESOURCE_VIEW_DESC resolvedSrvDesc{};
            srv_backing::BuildTextureSrvDesc(syntheticNativeDesc, reconciledFmt, reqViewDim, sanitizedMapping,
                                             reqMostDetailedMip, reqMipLevels, reqField18, reqField1C,
                                             viewBuf, resolvedSrvDesc);
            bool hasSubsetView = false;
            UINT subsetFirstSlice = 0u;
            UINT subsetSliceCount = 0u;
            if (resolvedSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY &&
                (resolvedSrvDesc.Texture1DArray.FirstArraySlice != 0u ||
                 resolvedSrvDesc.Texture1DArray.ArraySize != resDepthOrArray)) {
                hasSubsetView = true;
                subsetFirstSlice = resolvedSrvDesc.Texture1DArray.FirstArraySlice;
                subsetSliceCount = resolvedSrvDesc.Texture1DArray.ArraySize;
            } else if (resolvedSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                       (resolvedSrvDesc.Texture2DArray.FirstArraySlice != 0u ||
                        resolvedSrvDesc.Texture2DArray.ArraySize != resDepthOrArray)) {
                hasSubsetView = true;
                subsetFirstSlice = resolvedSrvDesc.Texture2DArray.FirstArraySlice;
                subsetSliceCount = resolvedSrvDesc.Texture2DArray.ArraySize;
            } else if (resolvedSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY &&
                       (resolvedSrvDesc.TextureCubeArray.First2DArrayFace != 0u ||
                        resolvedSrvDesc.TextureCubeArray.NumCubes * 6u != resDepthOrArray)) {
                hasSubsetView = true;
                subsetFirstSlice = resolvedSrvDesc.TextureCubeArray.First2DArrayFace;
                subsetSliceCount = resolvedSrvDesc.TextureCubeArray.NumCubes;
            }
            {
            UINT resolvedMostDetailedMip = 0u;
            UINT resolvedSrvMipLevels = effectiveMips;
            float resolvedMinLodClamp = 0.0f;
            switch (resolvedSrvDesc.ViewDimension) {
            case D3D12_SRV_DIMENSION_TEXTURE1D:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture1D.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture1D.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture1D.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture1DArray.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture1DArray.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture1DArray.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2D:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture2D.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture2D.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture2D.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture2DArray.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture2DArray.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture2DArray.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture3D.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture3D.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture3D.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                resolvedMostDetailedMip = resolvedSrvDesc.TextureCube.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.TextureCube.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.TextureCube.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                resolvedMostDetailedMip = resolvedSrvDesc.TextureCubeArray.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.TextureCubeArray.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.TextureCubeArray.ResourceMinLODClamp;
                break;
            default:
                break;
            }
            if (alwaysDefer) {
                out.resource.Reset();
                out.useDefaultDesc = false;
                out.desc = resolvedSrvDesc;
            } else {
            Microsoft::WRL::ComPtr<ID3D12Resource> tagBuf;
            const HRESULT tagHr = GetOrCreateDeferredTexTagBuffer(tagBuf);
            if (FAILED(tagHr) || !tagBuf) {
                traceReject("deferred_tag_buf", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                            resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                            static_cast<UINT>(resLayout), layout.mip0Bytes, layout.totalBytes, tagHr);
                return false;
            }
            UINT minLodBits = 0u;
            std::memcpy(&minLodBits, &resolvedMinLodClamp, sizeof(minLodBits));
            const UINT tagLayoutKey = hasSubsetView
                ? (static_cast<UINT>(resolvedScarlettDesc.Layout) ^
                   ((subsetFirstSlice & 0x7FFFu) << 16u) ^
                   ((subsetSliceCount & 0x7FFFu) << 1u) ^ 0x80000000u)
                : static_cast<UINT>(resolvedScarlettDesc.Layout);
            const uint32_t tagId = GetOrAssignDeferredTexTagId(DeferredTexTagKey{
                titleAddr,
                static_cast<UINT>(expectedDim),
                static_cast<UINT>(resolvedSrvDesc.ViewDimension),
                static_cast<UINT>(resWidth),
                resHeight,
                resDepthOrArray,
                static_cast<UINT16>(effectiveMips),
                static_cast<UINT>(createFmt),
                static_cast<UINT>(reconciledFmt),
                static_cast<UINT>(scarlettResFmt),
                tagLayoutKey,
                resolvedMostDetailedMip,
                resolvedSrvMipLevels,
                minLodBits,
                sanitizedMapping,
            });
            const UINT64 maxSlots =
                kDeferredTexTagBufferBytes / static_cast<UINT64>(kDeferredTexTagStrideBytes);
            const bool wrapped = (tagId == 0u || static_cast<UINT64>(tagId) >= maxSlots);
            const UINT64 taggedFirstElement = wrapped
                ? (1ull + (static_cast<UINT64>(tagId ? (tagId - 1u) : 0u) % (maxSlots - 1ull)))
                : static_cast<UINT64>(tagId);
            if (wrapped) {
                deferredTexTagWraparounds_.fetch_add(1u, std::memory_order_relaxed);
                if (!deferredTexTagWrapLogged_.exchange(true, std::memory_order_relaxed)) {
                    char wrapBuf[256]{};
                    std::snprintf(
                        wrapBuf, sizeof(wrapBuf),
                        "[pc_compat][deferred_tex_tag_wrap] tagId=%u maxSlots=%llu slot=%llu addr=0x%llX %ux%u fmt=%u\n",
                        static_cast<unsigned>(tagId),
                        static_cast<unsigned long long>(maxSlots),
                        static_cast<unsigned long long>(taggedFirstElement),
                        static_cast<unsigned long long>(titleAddr),
                        static_cast<unsigned>(resWidth),
                        static_cast<unsigned>(resHeight),
                        static_cast<unsigned>(reconciledFmt));
                    OutputDebugStringA(wrapBuf);
                }
            }

            out.resource = std::move(tagBuf);
            out.useDefaultDesc = false;
            out.desc = {};
            out.desc.Format = DXGI_FORMAT_UNKNOWN;
            out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            // D3D12 Debug Layer (#27) requires D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING on
            // StructuredBuffer SRVs (Format == DXGI_FORMAT_UNKNOWN). The real texture's
            // sanitized swizzle is preserved in DeferredTexTagKey (unique tag slot) and
            // outDeferredTex->shader4ComponentMapping for draw-time texture SRV creation.
            out.desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            out.desc.Buffer = {
                taggedFirstElement,
                1u,
                kDeferredTexTagStrideBytes,
                D3D12_BUFFER_SRV_FLAG_NONE,
            };
            }
            if (outDeferredTex) {
                outDeferredTex->isDeferred = true;
                outDeferredTex->titleAddr = titleAddr;
                outDeferredTex->backingBytes = static_cast<UINT64>(layout.totalBytes);
                outDeferredTex->scarlettDesc = resolvedScarlettDesc;
                if (hasSubsetView) {
                    outDeferredTex->scarlettDesc.Alignment =
                        srv_backing::PackDeferredSubsetViewAlignment(
                            resolvedScarlettDesc.Alignment, subsetFirstSlice, subsetSliceCount);
                }
                outDeferredTex->createFmt = createFmt;
                outDeferredTex->viewFmt = reconciledFmt;
                outDeferredTex->expectedDim = expectedDim;
                outDeferredTex->viewDim = resolvedSrvDesc.ViewDimension;
                outDeferredTex->width = static_cast<UINT>(resWidth);
                outDeferredTex->height = resHeight;
                outDeferredTex->depthOrArray = resDepthOrArray;
                outDeferredTex->mipLevels = static_cast<UINT16>(effectiveMips);
                outDeferredTex->mostDetailedMip = resolvedMostDetailedMip;
                outDeferredTex->srvMipLevels = resolvedSrvMipLevels;
                outDeferredTex->minResidentMip = minResidentMip;
                outDeferredTex->minLodClamp = resolvedMinLodClamp;
                outDeferredTex->shader4ComponentMapping = sanitizedMapping;
            }
            texUmaDeferred_.fetch_add(1u, std::memory_order_relaxed);
            return true;
            }
        }

        // Single-flight per-key coordinator when materializing eagerly so concurrent worker
        // threads never create and detile duplicate Desktop textures for the same key.
        HRESULT waitHr = E_FAIL;
        std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> inFlightEntry;
        if (!srv_backing::UmaTextureInFlightTable::Instance().AcquireOrWait(
                lookupKey, waitHr, tex, inFlightEntry)) {
            if (!SUCCEEDED(waitHr) || !tex) {
                return false;
            }
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(tex.Get());
        }

        if (!tex) {
            HRESULT finalFlightHr = E_FAIL;
            struct InFlightScopeGuard {
                std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> entry;
                HRESULT& hrRef;
                Microsoft::WRL::ComPtr<ID3D12Resource>& resRef;
                ~InFlightScopeGuard() noexcept
                {
                    srv_backing::UmaTextureInFlightTable::Instance().Complete(entry, hrRef, resRef);
                }
            } inFlightGuard{std::move(inFlightEntry), finalFlightHr, tex};

            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = umaTextures_.find(key);
                if (it != umaTextures_.end()) {
                    if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                        umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
                    }
                    srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
                    tex = it->second.resource;
                    finalFlightHr = S_OK;
                }
            }

            if (!tex) {
        D3D12_RESOURCE_DESC nativeDesc{};
        nativeDesc.Dimension = expectedDim;
        nativeDesc.Alignment = 0ull;
        nativeDesc.Width = resWidth;
        nativeDesc.Height = resHeight;
        nativeDesc.DepthOrArraySize = resDepthOrArray;
        nativeDesc.MipLevels = static_cast<UINT16>(effectiveMips);
        nativeDesc.Format = createFmt;
        nativeDesc.SampleDesc = {1u, 0u};
        nativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        nativeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        const D3D12_RESOURCE_ALLOCATION_INFO allocInfo =
            device_->GetResourceAllocationInfo(0u, 1u, &nativeDesc);
        if (allocInfo.SizeInBytes == UINT64_MAX || allocInfo.SizeInBytes == 0ull) {
            traceReject("invalid_alloc_info", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.mip0Bytes, layout.totalBytes, E_INVALIDARG);
            return false;
        }
        const UINT64 vramBytes = allocInfo.SizeInBytes;
        UINT64 effectiveMaxTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
        {
            std::shared_ptr<ScarlettVramBudget> capBudget;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                capBudget = vramBudget_;
            }
            if (capBudget) {
                const UINT64 dynamicCap = capBudget->ComputeDynamicSrvTextureCapBytes(/*forceDxgiRefresh=*/false);
                if (dynamicCap >= kMaxSingleUmaTextureBytes && dynamicCap < effectiveMaxTexBytes) {
                    SetMaxUmaTextureBytes(dynamicCap);
                    effectiveMaxTexBytes = dynamicCap;
                }
            }
        }
        if (vramBytes > kMaxSingleUmaTextureBytes || vramBytes > effectiveMaxTexBytes) {
            traceReject("oversized_vram", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.mip0Bytes, static_cast<size_t>(vramBytes), E_OUTOFMEMORY);
            return false;
        }

        // Proactive VRAM budget trim before allocation so eager translated-only materialization
        // stays under the DXGI budget even across concurrent worker threads.
        if (liveUmaTextureBytes_.load(std::memory_order_relaxed) + vramBytes > effectiveMaxTexBytes) {
            const UINT64 hysteresisCap = ScarlettVramBudget::ComputeReclaimTrimTargetBytes(effectiveMaxTexBytes);
            const UINT64 trimTarget = (hysteresisCap > vramBytes) ? (hysteresisCap - vramBytes) : 0ull;
            UINT64 evicted = TrimUmaTexturesTo(trimTarget);
            if (liveUmaTextureBytes_.load(std::memory_order_relaxed) + vramBytes > effectiveMaxTexBytes) {
                // All live textures were touched within the 2-frame recency window (e.g. loading
                // bursts): reclaim a full hysteresis batch immediately before D3D12 allocation.
                srv_backing::ForceHardTrimTargetScope forceHardTrim;
                evicted += TrimUmaTexturesTo(trimTarget);
            }
            if (evicted > 0ull || RetiredTextureBytes() > 0ull) {
                DrainRetiredResources();
            }
        }

        // Only probe the full texture range when we actually need it (never probe past
        // layout.minResidentBytes when minResidentMip > 0, preserving PAGE_GUARD on mip-0).
        const bool needFullRangeCheck =
            !isReservedStreaming && minResidentMip == 0u &&
            (isPoolBStreaming || customUploader != nullptr);
        const auto fullProbe = needFullRangeCheck
            ? pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                  readableAddr, static_cast<size_t>(layout.totalBytes))
            : pc_compat::uma_upload::UmaRangeProbeResult{};
        const bool fullRangeCommitted = needFullRangeCheck && fullProbe.readable;
        if (fullRangeCommitted && fullProbe.cpuVa != 0ull) {
            readableAddr = fullProbe.cpuVa;
        }
        const bool deferMipClampedUpload = !isReservedStreaming &&
            (minResidentMip > 0u || (isPoolBStreaming && !fullRangeCommitted));

        // Uncommitted MEM_RESERVE streaming textures and mip-clamped textures use committed
        // DEFAULT resources (guaranteed zero-initialized by D3D12 on creation) instead of
        // recycled placed heap slots, avoiding multi-MB zeroBuf allocations and blocking
        // UploadTextureNow stalls inside WriteShaderResourceViewX.
        const bool preferCommittedZeroInit = isReservedStreaming || deferMipClampedUpload;
        bool needsZeroClear = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT createHr = CreateUmaTextureWithOomRetry(
            nativeDesc, created, &allocInfo, preferCommittedZeroInit, &needsZeroClear);
        if (FAILED(createHr) || !created) {
            traceReject("create_resource", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.mip0Bytes, layout.totalBytes, createHr);
            return false;
        }
        HRESULT uploadHr = (isReservedStreaming || deferMipClampedUpload) ? S_OK : E_FAIL;
        UINT uploadedMinMip = UINT_MAX;
        bool uploadedAny = false;
        bool hasInitDigest = false;
        uint64_t initDigestLo = 0ull;
        uint64_t initDigestHi = 0ull;
        const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
            static_cast<UINT64>(layout.totalBytes), resolvedScarlettDesc.Format, isPinned, true);
        if (!isReservedStreaming && !deferMipClampedUpload && customUploader) {
            bool clearedAllZeroPlaced = false;
            if (fullRangeCommitted) {
                hasInitDigest = srv_backing::SafeHashUmaBytes128(
                    readableAddr, static_cast<UINT64>(layout.totalBytes), fullDigest,
                    initDigestLo, initDigestHi);
                uploadHr = customUploader(customCtx, *device_.Get(), *created.Get(), resolvedScarlettDesc,
                                          reinterpret_cast<const void*>(static_cast<UINT_PTR>(readableAddr)));
                if (needsZeroClear && uploadHr == S_FALSE) {
                    // Recycled placed pool allocations can retain stale VRAM from previous textures;
                    // force zero-initialization instead of skipping all-zero textures.
                    clearedAllZeroPlaced = true;
                    if (customUploader == &ScarlettUmaUploader::UploadTextureCallback && customCtx != nullptr) {
                        uploadHr = static_cast<ScarlettUmaUploader*>(customCtx)->UploadTextureNow(
                            *created.Get(), resolvedScarlettDesc,
                            reinterpret_cast<const void*>(static_cast<UINT_PTR>(readableAddr)),
                            D3D12_RESOURCE_STATE_COMMON, false);
                    } else {
                        uploadHr = DefaultUploadTexture(*created.Get(), layout, readableAddr);
                    }
                }
            } else {
                std::vector<std::byte> safeCopy;
                if (srv_backing::ReadUmaMemorySafe(readableAddr, layout.totalBytes, safeCopy)) {
                    const UINT64 initDigestBytes = (std::min)(
                        static_cast<UINT64>(safeCopy.size()),
                        static_cast<UINT64>(layout.minResidentBytes));
                    hasInitDigest = srv_backing::SafeHashUmaBytes128(
                        reinterpret_cast<UINT64>(safeCopy.data()),
                        initDigestBytes, fullDigest,
                        initDigestLo, initDigestHi);
                    uploadHr = customUploader(customCtx, *device_.Get(), *created.Get(), resolvedScarlettDesc,
                                              safeCopy.data());
                    if (needsZeroClear && uploadHr == S_FALSE) {
                        clearedAllZeroPlaced = true;
                        if (customUploader == &ScarlettUmaUploader::UploadTextureCallback && customCtx != nullptr) {
                            uploadHr = static_cast<ScarlettUmaUploader*>(customCtx)->UploadTextureNow(
                                *created.Get(), resolvedScarlettDesc, safeCopy.data(),
                                D3D12_RESOURCE_STATE_COMMON, false);
                        } else {
                            uploadHr = DefaultUploadTexture(*created.Get(), layout, readableAddr);
                        }
                    }
                }
            }
            if (SUCCEEDED(uploadHr)) {
                uploadedMinMip = 0u;
                uploadedAny = !clearedAllZeroPlaced && (uploadHr == S_OK);
            }
        } else if (!isReservedStreaming && !deferMipClampedUpload) {
            hasInitDigest = srv_backing::SafeHashUmaBytes128(
                readableAddr, static_cast<UINT64>(layout.totalBytes), fullDigest,
                initDigestLo, initDigestHi);
            uploadHr = DefaultUploadTexture(*created.Get(), layout, readableAddr);
            if (SUCCEEDED(uploadHr)) {
                uploadedMinMip = 0u;
                uploadedAny = true;
            }
        } else if (!isReservedStreaming && deferMipClampedUpload &&
                   customUploader == &ScarlettUmaUploader::UploadTextureCallback &&
                   customCtx != nullptr) {
            // Production async uploader with partial/mip-clamped residency: upload only committed
            // resident mips >= minResidentMip without touching mip-0 / PAGE_GUARD pages, and mark
            // minUploadedMip > 0 so cache-hit coherency upgrades mip 0 once streamed in.
            // Created resource is a committed zero-initialized DEFAULT texture so no zeroBuf
            // allocation or blocking clear upload is needed when resident mips are empty.
            std::vector<std::byte> residentBuf;
            bool anyNonZero = false;
            if (srv_backing::ReadResidentMipsIntoBuffer(
                    layout, readableAddr, minResidentMip, residentBuf, anyNonZero) &&
                anyNonZero) {
                const HRESULT partHr = customUploader(
                    customCtx, *device_.Get(), *created.Get(), resolvedScarlettDesc, residentBuf.data());
                if (SUCCEEDED(partHr)) {
                    uploadedMinMip = (minResidentMip > 0u) ? minResidentMip : 1u;
                    uploadedAny = (partHr == S_OK);
                }
            }
        }
        if (FAILED(uploadHr)) {
            traceReject("upload_failed", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.mip0Bytes, layout.totalBytes, uploadHr);
            return false;
        }

        InsertOrReuseUmaTexture(
            key,
            std::move(created),
            vramBytes,
            isPinned,
            UmaTextureMeta{titleAddr, static_cast<UINT64>(layout.totalBytes), resolvedScarlettDesc},
            tex);
        if (tex) {
            const UINT64 initFrame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
            srv_backing::UmaTextureCoherencyCache::Instance().Upsert(
                tex.Get(),
                srv_backing::UmaTextureCoherencyEntry{
                    titleAddr,
                    static_cast<UINT64>(layout.totalBytes),
                    initDigestLo,
                    initDigestHi,
                    uploadedMinMip,
                    uploadedAny,
                    hasInitDigest,
                    isPinned,
                    resolvedScarlettDesc,
                    initFrame});
            finalFlightHr = S_OK;
        }
            }
        }
    }

    if (!tex) {
        return false;
    }
    const D3D12_RESOURCE_DESC finalDesc = tex->GetDesc();
    const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(finalDesc.Format, viewFmt);
    if (!SupportsTextureSrv(expectedDim, reconciledFmt)) {
        traceReject("reconciled_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(reconciledFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), layout.mip0Bytes, layout.totalBytes, E_NOTIMPL);
        return false;
    }
    srv_backing::BuildTextureSrvDesc(finalDesc, reconciledFmt, reqViewDim, sanitizedMapping,
                                     reqMostDetailedMip, reqMipLevels, reqField18, reqField1C,
                                     viewBuf, out.desc);
    out.resource = std::move(tex);
    out.useDefaultDesc = false;
    texUmaUploaded_.fetch_add(1u, std::memory_order_relaxed);
    return true;
}
catch (...) {
    out = {};
    return false;
}

inline HRESULT ScarlettSrvBackingResolver::MaterializeDeferredUmaTexture(
    const DeferredUmaTextureDesc& desc,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
try
{
    outResource.Reset();
    if (!device_) {
        return E_NOTIMPL;
    }
    if (srv_backing::PlacedUmaTextureHeapPool::Instance().IsDeviceRemoved(device_.Get())) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    const D3D12_RESOURCE_DIMENSION expectedDim =
        (desc.expectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN)
            ? desc.expectedDim
            : desc.scarlettDesc.Dimension;
    UINT64 resWidth = desc.scarlettDesc.Width ? desc.scarlettDesc.Width : static_cast<UINT64>(desc.width);
    UINT resHeight = desc.scarlettDesc.Height ? desc.scarlettDesc.Height : desc.height;
    const UINT16 resDepthOrArray =
        desc.scarlettDesc.DepthOrArraySize ? desc.scarlettDesc.DepthOrArraySize : desc.depthOrArray;
    const UINT16 rawEffectiveMips = desc.scarlettDesc.MipLevels ? desc.scarlettDesc.MipLevels : desc.mipLevels;
    const UINT maxDimExtent = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? kMaxUmaTexture3DDimension
        : kMaxUmaTextureDimension;
    if (desc.titleAddr == 0u ||
        desc.createFmt == DXGI_FORMAT_UNKNOWN ||
        (expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE3D) ||
        resWidth == 0ull || resWidth > maxDimExtent ||
        resHeight == 0u || resHeight > maxDimExtent ||
        resDepthOrArray == 0u || resDepthOrArray > kMaxUmaTextureDepthOrArray ||
        rawEffectiveMips == 0u || rawEffectiveMips > XG_MAX_MIPS) {
        return E_INVALIDARG;
    }
    if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D && resHeight != 1u) {
        return E_INVALIDARG;
    }
    const UINT maxExtent = (std::max)({
        static_cast<UINT>(resWidth),
        resHeight,
        (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? static_cast<UINT>(resDepthOrArray) : 1u});
    const UINT maxMips = (std::min)(
        static_cast<UINT>(std::bit_width(maxExtent)),
        static_cast<UINT>(XG_MAX_MIPS));
    const UINT16 effectiveMips = static_cast<UINT16>(
        (std::min)(static_cast<UINT>(rawEffectiveMips), maxMips));
    if (effectiveMips == 0u) {
        return E_INVALIDARG;
    }
    if (!srv_backing::TryNormalizeSmallBcDimensions(
            expectedDim, desc.createFmt, resWidth, resHeight, effectiveMips, maxDimExtent)) {
        return E_INVALIDARG;
    }

    D3D12_RESOURCE_DESC resolvedScarlettDesc = desc.scarlettDesc;
    resolvedScarlettDesc.Alignment = srv_backing::StripDeferredSubsetViewAlignment(resolvedScarlettDesc.Alignment);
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
            const XG_SWIZZLE_MODE resolvedMode = srv_backing::ResolveSwizzleMode(resolvedScarlettDesc, fmtInfo);
            resolvedScarlettDesc.Layout = (resolvedMode == XG_SWIZZLE_MODE_LINEAR)
                ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                : static_cast<D3D12_TEXTURE_LAYOUT>(
                      srv_backing::kExplicitSwizzleFlag + static_cast<UINT>(resolvedMode));
        }
    }

    const UmaTextureKey key{
        desc.titleAddr,
        static_cast<UINT>(expectedDim),
        static_cast<UINT>(resWidth),
        resHeight,
        resDepthOrArray,
        effectiveMips,
        static_cast<UINT>(desc.createFmt),
        static_cast<UINT>(resolvedScarlettDesc.Format),
        static_cast<UINT>(resolvedScarlettDesc.Layout),
    };

    const UINT64 maxTotalTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    if (desc.backingBytes > kMaxSingleUmaTextureBytes || desc.backingBytes > maxTotalTexBytes) {
        return E_OUTOFMEMORY;
    }
    const srv_backing::UmaTextureLookupKey lookupKey{
        this, key.address, key.dimension, key.width, key.height,
        key.depthOrArray, key.mipLevels, key.createFormat, key.scarlettFormat, key.layout};

    // Sharded SRWLOCK fast path: zero global mutex_ contention across concurrent readers.
    if (liveUmaTextureBytes_.load(std::memory_order_acquire) > 0ull &&
        srv_backing::UmaTextureShardedReadCache::Instance().Lookup(lookupKey, outResource)) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
        return S_OK;
    }

    // Single-flight per-key coordinator: if another worker thread is already creating this
    // exact texture key, wait for its result instead of issuing duplicate D3D12 allocations.
    HRESULT waitHr = E_FAIL;
    std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> inFlightEntry;
    if (!srv_backing::UmaTextureInFlightTable::Instance().AcquireOrWait(
            lookupKey, waitHr, outResource, inFlightEntry)) {
        if (SUCCEEDED(waitHr) && outResource) {
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
            return S_OK;
        }
        outResource.Reset();
        return FAILED(waitHr) ? waitHr : E_FAIL;
    }

    HRESULT finalHr = E_FAIL;
    struct InFlightScopeGuard {
        std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> entry;
        HRESULT& hrRef;
        Microsoft::WRL::ComPtr<ID3D12Resource>& resRef;
        ~InFlightScopeGuard() noexcept
        {
            srv_backing::UmaTextureInFlightTable::Instance().Complete(entry, hrRef, resRef);
        }
    } inFlightGuard{std::move(inFlightEntry), finalHr, outResource};

    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = umaTextures_.find(key);
        if (it != umaTextures_.end()) {
            if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
            }
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
            outResource = it->second.resource;
            finalHr = S_OK;
            return finalHr;
        }
    }

    D3D12_RESOURCE_DESC nativeDesc{};
    nativeDesc.Dimension = expectedDim;
    nativeDesc.Alignment = 0ull;
    nativeDesc.Width = resWidth;
    nativeDesc.Height = resHeight;
    nativeDesc.DepthOrArraySize = resDepthOrArray;
    nativeDesc.MipLevels = effectiveMips;
    nativeDesc.Format = desc.createFmt;
    nativeDesc.SampleDesc = {1u, 0u};
    nativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    nativeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    const D3D12_RESOURCE_ALLOCATION_INFO allocInfo =
        device_->GetResourceAllocationInfo(0u, 1u, &nativeDesc);
    if (allocInfo.SizeInBytes == UINT64_MAX || allocInfo.SizeInBytes == 0ull) {
        finalHr = E_INVALIDARG;
        return finalHr;
    }
    const UINT64 vramBytes = allocInfo.SizeInBytes;
    UINT64 effectiveMaxTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    {
        std::shared_ptr<ScarlettVramBudget> capBudget;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            capBudget = vramBudget_;
        }
        if (capBudget) {
            const UINT64 dynamicCap = capBudget->ComputeDynamicSrvTextureCapBytes(/*forceDxgiRefresh=*/false);
            if (dynamicCap >= kMaxSingleUmaTextureBytes && dynamicCap < effectiveMaxTexBytes) {
                SetMaxUmaTextureBytes(dynamicCap);
                effectiveMaxTexBytes = dynamicCap;
            }
        }
    }
    if (vramBytes == 0ull || vramBytes > kMaxSingleUmaTextureBytes || vramBytes > effectiveMaxTexBytes) {
        finalHr = E_OUTOFMEMORY;
        return finalHr;
    }

    if (liveUmaTextureBytes_.load(std::memory_order_relaxed) + vramBytes > effectiveMaxTexBytes) {
        const UINT64 hysteresisCap = ScarlettVramBudget::ComputeReclaimTrimTargetBytes(effectiveMaxTexBytes);
        const UINT64 trimTarget = (hysteresisCap > vramBytes) ? (hysteresisCap - vramBytes) : 0ull;
        UINT64 evicted = TrimUmaTexturesTo(trimTarget);
        if (liveUmaTextureBytes_.load(std::memory_order_relaxed) + vramBytes > effectiveMaxTexBytes) {
            srv_backing::ForceHardTrimTargetScope forceHardTrim;
            evicted += TrimUmaTexturesTo(trimTarget);
        }
        if (evicted > 0ull || RetiredTextureBytes() > 0ull) {
            DrainRetiredResources();
        }
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    const HRESULT createHr = CreateUmaTextureWithOomRetry(
        nativeDesc, created, &allocInfo, /*skipPlacedPool=*/false);
    if (FAILED(createHr) || !created) {
        finalHr = FAILED(createHr) ? createHr : E_FAIL;
        return finalHr;
    }

    const bool isPinned = srv_backing::IsPinnedUmaTextureFormat(desc.createFmt, resolvedScarlettDesc.Format);
    const UINT64 backingBytes = desc.backingBytes ? desc.backingBytes : vramBytes;
    InsertOrReuseUmaTexture(
        key,
        std::move(created),
        vramBytes,
        isPinned,
        UmaTextureMeta{desc.titleAddr, backingBytes, resolvedScarlettDesc},
        outResource);
    finalHr = outResource ? S_OK : E_FAIL;
    return finalHr;
}
catch (...) {
    outResource.Reset();
    return E_OUTOFMEMORY;
}

inline bool ScarlettSrvBackingResolver::BuildSrvDescForDeferredUmaTexture(
    const DeferredUmaTextureDesc& desc,
    ID3D12Resource* nativeResource,
    D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc) const noexcept
{
    outSrvDesc = {};
    if (!nativeResource) {
        return false;
    }
    const D3D12_RESOURCE_DESC nativeDesc = nativeResource->GetDesc();
    const DXGI_FORMAT viewFmt =
        (desc.viewFmt != DXGI_FORMAT_UNKNOWN) ? desc.viewFmt : desc.createFmt;
    const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(nativeDesc.Format, viewFmt);
    const D3D12_RESOURCE_DIMENSION expectedDim =
        (desc.expectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN)
            ? desc.expectedDim
            : nativeDesc.Dimension;
    if (!SupportsTextureSrv(expectedDim, reconciledFmt)) {
        return false;
    }
    const UINT nativeMips = nativeDesc.MipLevels ? static_cast<UINT>(nativeDesc.MipLevels) : 1u;
    const UINT nativeArray = nativeDesc.DepthOrArraySize ? static_cast<UINT>(nativeDesc.DepthOrArraySize) : 1u;
    const UINT fullMips = desc.scarlettDesc.MipLevels
        ? static_cast<UINT>(desc.scarlettDesc.MipLevels)
        : (desc.mipLevels ? static_cast<UINT>(desc.mipLevels) : nativeMips);
    const UINT baseMipOffset = (fullMips > nativeMips) ? (fullMips - nativeMips) : 0u;
    const UINT adjMostDetailed = (desc.mostDetailedMip > baseMipOffset)
        ? (desc.mostDetailedMip - baseMipOffset)
        : 0u;
    const UINT mostDetailedMip = (adjMostDetailed < nativeMips) ? adjMostDetailed : 0u;
    const UINT remainingMips = nativeMips - mostDetailedMip;
    const UINT mipLevels =
        (desc.srvMipLevels == UINT(-1) || desc.srvMipLevels == 0u || desc.srvMipLevels > remainingMips)
            ? remainingMips
            : desc.srvMipLevels;
    const UINT planeSlice = srv_backing::StencilPlaneSlice(reconciledFmt);
    const float rawMinLod = srv_backing::SanitizeMinLod(desc.minLodClamp);
    const float minLod = (rawMinLod > static_cast<float>(baseMipOffset))
        ? (rawMinLod - static_cast<float>(baseMipOffset))
        : 0.0f;

    D3D12_SRV_DIMENSION dim = desc.viewDim;
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        dim = (dim == D3D12_SRV_DIMENSION_TEXTURE1DARRAY)
            ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
            : D3D12_SRV_DIMENSION_TEXTURE1D;
    } else if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        dim = D3D12_SRV_DIMENSION_TEXTURE3D;
    } else {
        if (dim == D3D12_SRV_DIMENSION_UNKNOWN ||
            dim == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
            dim = D3D12_SRV_DIMENSION_TEXTURE2D;
        } else if (dim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
            dim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        } else if ((dim == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                    dim == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) &&
                   (nativeArray < 6u || nativeDesc.Width != nativeDesc.Height)) {
            dim = (nativeArray > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
        }
    }

    outSrvDesc.Format = reconciledFmt;
    outSrvDesc.ViewDimension = dim;
    outSrvDesc.Shader4ComponentMapping = srv_backing::SanitizeComponentMapping(desc.shader4ComponentMapping);
    UINT subsetFirst = 0u;
    UINT subsetCount = 0u;
    const bool hasSubsetView = srv_backing::UnpackDeferredSubsetViewAlignment(
        desc.scarlettDesc.Alignment, subsetFirst, subsetCount);
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        outSrvDesc.Texture1D = {mostDetailedMip, mipLevels, minLod};
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
        const UINT firstSlice = (hasSubsetView && subsetFirst < nativeArray) ? subsetFirst : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (hasSubsetView && subsetCount > 0u && subsetCount <= maxSlices)
            ? subsetCount
            : maxSlices;
        outSrvDesc.Texture1DArray = {mostDetailedMip, mipLevels, firstSlice, arraySize, minLod};
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
        const UINT firstSlice = (hasSubsetView && subsetFirst < nativeArray) ? subsetFirst : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (hasSubsetView && subsetCount > 0u && subsetCount <= maxSlices)
            ? subsetCount
            : maxSlices;
        outSrvDesc.Texture2DArray = {mostDetailedMip, mipLevels, firstSlice, arraySize, planeSlice, minLod};
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        outSrvDesc.Texture3D = {mostDetailedMip, mipLevels, minLod};
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        outSrvDesc.TextureCube = {mostDetailedMip, mipLevels, minLod};
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
        const UINT firstFace = (hasSubsetView && subsetFirst + 6u <= nativeArray) ? subsetFirst : 0u;
        const UINT maxCubes = (nativeArray - firstFace) / 6u;
        const UINT numCubes = (hasSubsetView && subsetCount > 0u && subsetCount <= maxCubes)
            ? subsetCount
            : (std::max)(1u, maxCubes);
        outSrvDesc.TextureCubeArray = {mostDetailedMip, mipLevels, firstFace, numCubes, minLod};
        break;
    }
    default:
        outSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        outSrvDesc.Texture2D = {mostDetailedMip, mipLevels, planeSlice, minLod};
        break;
    }
    return true;
}

inline HRESULT ScarlettSrvBackingResolver::LookupDeferredUmaTexture(
    const DeferredUmaTextureDesc& desc,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
{
    outResource.Reset();
    if (!device_ || liveUmaTextureBytes_.load(std::memory_order_acquire) == 0ull) {
        return S_FALSE;
    }
    const D3D12_RESOURCE_DIMENSION expectedDim =
        (desc.expectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN)
            ? desc.expectedDim
            : desc.scarlettDesc.Dimension;
    UINT64 resWidth = desc.scarlettDesc.Width ? desc.scarlettDesc.Width : static_cast<UINT64>(desc.width);
    UINT resHeight = desc.scarlettDesc.Height ? desc.scarlettDesc.Height : desc.height;
    const UINT16 resDepthOrArray =
        desc.scarlettDesc.DepthOrArraySize ? desc.scarlettDesc.DepthOrArraySize : desc.depthOrArray;
    const UINT16 effectiveMips = desc.scarlettDesc.MipLevels ? desc.scarlettDesc.MipLevels : desc.mipLevels;
    if (desc.titleAddr == 0u || desc.createFmt == DXGI_FORMAT_UNKNOWN ||
        resWidth == 0ull || resHeight == 0u || resDepthOrArray == 0u || effectiveMips == 0u) {
        return E_INVALIDARG;
    }
    const UINT lookupMaxDim = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? kMaxUmaTexture3DDimension
        : kMaxUmaTextureDimension;
    srv_backing::TryNormalizeSmallBcDimensions(
        expectedDim, desc.createFmt, resWidth, resHeight, effectiveMips, lookupMaxDim);
    D3D12_RESOURCE_DESC resolvedScarlettDesc = desc.scarlettDesc;
    resolvedScarlettDesc.Alignment = srv_backing::StripDeferredSubsetViewAlignment(resolvedScarlettDesc.Alignment);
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
            const XG_SWIZZLE_MODE resolvedMode = srv_backing::ResolveSwizzleMode(resolvedScarlettDesc, fmtInfo);
            resolvedScarlettDesc.Layout = (resolvedMode == XG_SWIZZLE_MODE_LINEAR)
                ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                : static_cast<D3D12_TEXTURE_LAYOUT>(
                      srv_backing::kExplicitSwizzleFlag + static_cast<UINT>(resolvedMode));
        }
    }
    const srv_backing::UmaTextureLookupKey lookupKey{
        this,
        desc.titleAddr,
        static_cast<UINT>(expectedDim),
        static_cast<UINT>(resWidth),
        resHeight,
        resDepthOrArray,
        effectiveMips,
        static_cast<UINT>(desc.createFmt),
        static_cast<UINT>(resolvedScarlettDesc.Format),
        static_cast<UINT>(resolvedScarlettDesc.Layout)};
    if (srv_backing::UmaTextureShardedReadCache::Instance().Lookup(lookupKey, outResource) && outResource) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
        return S_OK;
    }
    outResource.Reset();
    return S_FALSE;
}

inline HRESULT ScarlettSrvBackingResolver::MaterializeDeferredUmaTextureAndUpload(
    const DeferredUmaTextureDesc& desc,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
try
{
    outResource.Reset();
    if (!device_) {
        return E_NOTIMPL;
    }
    if (srv_backing::PlacedUmaTextureHeapPool::Instance().IsDeviceRemoved(device_.Get())) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    const D3D12_RESOURCE_DIMENSION expectedDim =
        (desc.expectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN)
            ? desc.expectedDim
            : desc.scarlettDesc.Dimension;
    UINT64 resWidth = desc.scarlettDesc.Width ? desc.scarlettDesc.Width : static_cast<UINT64>(desc.width);
    UINT resHeight = desc.scarlettDesc.Height ? desc.scarlettDesc.Height : desc.height;
    const UINT16 resDepthOrArray =
        desc.scarlettDesc.DepthOrArraySize ? desc.scarlettDesc.DepthOrArraySize : desc.depthOrArray;
    const UINT16 rawEffectiveMips = desc.scarlettDesc.MipLevels ? desc.scarlettDesc.MipLevels : desc.mipLevels;
    const UINT maxDimExtent = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? kMaxUmaTexture3DDimension
        : kMaxUmaTextureDimension;
    if (desc.titleAddr == 0u ||
        desc.createFmt == DXGI_FORMAT_UNKNOWN ||
        (expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE3D) ||
        resWidth == 0ull || resWidth > maxDimExtent ||
        resHeight == 0u || resHeight > maxDimExtent ||
        resDepthOrArray == 0u || resDepthOrArray > kMaxUmaTextureDepthOrArray ||
        rawEffectiveMips == 0u || rawEffectiveMips > XG_MAX_MIPS) {
        return E_INVALIDARG;
    }
    if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D && resHeight != 1u) {
        return E_INVALIDARG;
    }
    const UINT maxExtent = (std::max)({
        static_cast<UINT>(resWidth),
        resHeight,
        (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? static_cast<UINT>(resDepthOrArray) : 1u});
    const UINT maxMips = (std::min)(
        static_cast<UINT>(std::bit_width(maxExtent)),
        static_cast<UINT>(XG_MAX_MIPS));
    const UINT16 effectiveMips = static_cast<UINT16>(
        (std::min)(static_cast<UINT>(rawEffectiveMips), maxMips));
    if (effectiveMips == 0u) {
        return E_INVALIDARG;
    }
    if (!srv_backing::TryNormalizeSmallBcDimensions(
            expectedDim, desc.createFmt, resWidth, resHeight, effectiveMips, maxDimExtent)) {
        return E_INVALIDARG;
    }

    D3D12_RESOURCE_DESC resolvedScarlettDesc = desc.scarlettDesc;
    resolvedScarlettDesc.Alignment = srv_backing::StripDeferredSubsetViewAlignment(resolvedScarlettDesc.Alignment);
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
            const XG_SWIZZLE_MODE resolvedMode = srv_backing::ResolveSwizzleMode(resolvedScarlettDesc, fmtInfo);
            resolvedScarlettDesc.Layout = (resolvedMode == XG_SWIZZLE_MODE_LINEAR)
                ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
                : static_cast<D3D12_TEXTURE_LAYOUT>(
                      srv_backing::kExplicitSwizzleFlag + static_cast<UINT>(resolvedMode));
        }
    }

    const UmaTextureKey key{
        desc.titleAddr,
        static_cast<UINT>(expectedDim),
        static_cast<UINT>(resWidth),
        resHeight,
        resDepthOrArray,
        effectiveMips,
        static_cast<UINT>(desc.createFmt),
        static_cast<UINT>(resolvedScarlettDesc.Format),
        static_cast<UINT>(resolvedScarlettDesc.Layout),
    };
    const UINT64 maxTotalTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    if (desc.backingBytes > kMaxSingleUmaTextureBytes || desc.backingBytes > maxTotalTexBytes) {
        return E_OUTOFMEMORY;
    }
    const srv_backing::UmaTextureLookupKey lookupKey{
        this, key.address, key.dimension, key.width, key.height,
        key.depthOrArray, key.mipLevels, key.createFormat, key.scarlettFormat, key.layout};

    const UINT minResidentMip = (std::min)(
        static_cast<UINT>(effectiveMips - 1u),
        desc.minResidentMip);

    auto& xcrdapiTracker = srv_backing::XcrdapiDirtyRangeTracker::Instance();
    xcrdapiTracker.DrainThrottled();
    const uint64_t curXcrdapiEpoch = xcrdapiTracker.CurrentEpoch();
    const bool isBcCreateFmt = srv_backing::IsBlockCompressedFormat(desc.createFmt);

    auto isXcrdapiDirtyRange = [&](UINT64 addr, UINT64 bytes, uint64_t sinceEpoch) noexcept -> bool {
        if (xcrdapiTracker.WasRangeWrittenSince(addr, bytes, sinceEpoch)) {
            return true;
        }
        const UINT64 aliasVa = TranslateScarlettUmaAlias(addr);
        if (aliasVa != 0ull && aliasVa != addr) {
            return xcrdapiTracker.WasRangeWrittenSince(aliasVa, bytes, sinceEpoch);
        }
        return false;
    };

    auto uploadTextureAtBaseMip = [&](
        ID3D12Resource& dstTex,
        UINT allocBaseMip,
        UINT64 srcBaseVa,
        bool skipZero,
        UploadTextureFn upFn,
        void* upCtx,
        const srv_backing::TextureLayout& fullSrvLayout) noexcept -> HRESULT {
        if (allocBaseMip == 0u) {
            if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
                return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
                    dstTex,
                    resolvedScarlettDesc,
                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)),
                    D3D12_RESOURCE_STATE_COMMON,
                    skipZero);
            }
            if (upFn) {
                return upFn(
                    upCtx,
                    *device_.Get(),
                    dstTex,
                    resolvedScarlettDesc,
                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)));
            }
            return DefaultUploadTexture(dstTex, fullSrvLayout, srcBaseVa);
        }
        ScarlettTextureLayout fullUploadLayout{};
        if (ComputeScarlettTextureLayout(resolvedScarlettDesc, fullUploadLayout) != S_OK) {
            return E_FAIL;
        }
        ScarlettTextureLayout clampedUploadLayout{};
        if (!MakeMipClampedScarlettLayout(fullUploadLayout, allocBaseMip, clampedUploadLayout)) {
            return E_FAIL;
        }
        const D3D12_RESOURCE_DESC clampedScarlettDesc =
            MakeMipClampedScarlettDesc(resolvedScarlettDesc, allocBaseMip);
        if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
            return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
                dstTex,
                clampedScarlettDesc,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)),
                D3D12_RESOURCE_STATE_COMMON,
                skipZero,
                &clampedUploadLayout);
        }
        srv_backing::TextureLayout clampedSrvLayout = fullSrvLayout;
        clampedSrvLayout.mipLevels = fullSrvLayout.mipLevels - allocBaseMip;
        clampedSrvLayout.tailMip = (fullSrvLayout.tailMip > allocBaseMip)
            ? (fullSrvLayout.tailMip - allocBaseMip)
            : 0u;
        for (UINT m = 0u; m < clampedSrvLayout.mipLevels; ++m) {
            clampedSrvLayout.mips[m] = fullSrvLayout.mips[m + allocBaseMip];
        }
        return DefaultUploadTexture(dstTex, clampedSrvLayout, srcBaseVa);
    };

    auto maybeRefreshCachedCoherency = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& cachedTexRef) noexcept {
        ID3D12Resource* cachedTex = cachedTexRef.Get();
        if (!cachedTex) {
            return;
        }
        srv_backing::UmaTextureCoherencyEntry cohEntry{};
        if (!srv_backing::UmaTextureCoherencyCache::Instance().Lookup(cachedTex, cohEntry) ||
            cohEntry.totalBytes == 0ull || cohEntry.titleAddr == 0ull) {
            return;
        }
        const UINT64 curCohFrame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
        const bool xcrdapiDirty = isXcrdapiDirtyRange(
            cohEntry.titleAddr, cohEntry.totalBytes, cohEntry.xcrdapiWriteEpoch);

        // Mip-on-Demand seamless upgrade: if this texture was allocated clamped at
        // allocatedBaseMip > 0, check when DirectStorage writes or a new frame arrives
        // whether higher-detail top mip levels have become committed/mapped.
        if (cohEntry.allocatedBaseMip > 0u) {
            const bool shouldProbeUpgrade =
                xcrdapiDirty ||
                !cohEntry.uploaded ||
                (curCohFrame == 0ull || cohEntry.lastCheckedFrame != curCohFrame);
            if (!shouldProbeUpgrade) {
                return;
            }
            srv_backing::TextureLayout fullLayout{};
            if (!srv_backing::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, fullLayout)) {
                return;
            }
            UINT newBaseMip = cohEntry.allocatedBaseMip;
            UINT64 newResolvedVa = cohEntry.titleAddr;
            bool newAnyMapped = false;
            srv_backing::ProbeMipOnDemandActiveBase(
                fullLayout, expectedDim, resWidth, resHeight, isBcCreateFmt,
                cohEntry.titleAddr, minResidentMip, newBaseMip, newResolvedVa, newAnyMapped);
            if (newAnyMapped && newBaseMip < cohEntry.allocatedBaseMip) {
                D3D12_RESOURCE_DESC fullNativeDesc{};
                fullNativeDesc.Dimension = expectedDim;
                fullNativeDesc.Alignment = 0ull;
                fullNativeDesc.Width = resWidth;
                fullNativeDesc.Height = resHeight;
                fullNativeDesc.DepthOrArraySize = resDepthOrArray;
                fullNativeDesc.MipLevels = effectiveMips;
                fullNativeDesc.Format = desc.createFmt;
                fullNativeDesc.SampleDesc = {1u, 0u};
                fullNativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                fullNativeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
                const D3D12_RESOURCE_DESC upgradedDesc =
                    MakeMipClampedScarlettDesc(fullNativeDesc, newBaseMip);
                const D3D12_RESOURCE_ALLOCATION_INFO upAllocInfo =
                    device_->GetResourceAllocationInfo(0u, 1u, &upgradedDesc);
                if (upAllocInfo.SizeInBytes == UINT64_MAX || upAllocInfo.SizeInBytes == 0ull) {
                    return;
                }
                const UINT64 upVramBytes = upAllocInfo.SizeInBytes;
                Microsoft::WRL::ComPtr<ID3D12Resource> upgradedTex;
                bool upNeedsZeroClear = false;
                bool upFromDeadPool = false;
                UINT64 revivedDeadBytes = 0ull;
                if (srv_backing::DeferredTextureReclaimPool::Instance().TryReviveByNativeDesc(
                        this, device_.Get(), upgradedDesc, upgradedTex, revivedDeadBytes) &&
                    upgradedTex) {
                    upNeedsZeroClear = true;
                    upFromDeadPool = true;
                } else {
                    static_cast<void>(CreateUmaTextureWithOomRetry(
                        upgradedDesc, upgradedTex, &upAllocInfo, false, &upNeedsZeroClear));
                }
                if (upgradedTex) {
                    UploadTextureFn upFn = nullptr;
                    void* upCtx = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        upFn = uploadTextureFn_;
                        upCtx = uploadTextureCtx_;
                    }
                    HRESULT upHr = uploadTextureAtBaseMip(
                        *upgradedTex.Get(), newBaseMip, newResolvedVa, !upNeedsZeroClear,
                        upFn, upCtx, fullLayout);
                    if (upNeedsZeroClear && upHr == S_FALSE) {
                        upHr = uploadTextureAtBaseMip(
                            *upgradedTex.Get(), newBaseMip, newResolvedVa, false,
                            upFn, upCtx, fullLayout);
                    }
                    if (SUCCEEDED(upHr)) {
                        const UINT64 resolverEpoch =
                            umaTextureResolverEpoch_.load(std::memory_order_acquire);
                        Microsoft::WRL::ComPtr<srv_backing::UmaTextureSidecarHook> sidecar;
                        sidecar.Attach(new (std::nothrow) srv_backing::UmaTextureSidecarHook(
                            lookupKey, resolverEpoch, upgradedTex.Get()));
                        const bool sidecarOk = sidecar &&
                            SUCCEEDED(upgradedTex->SetPrivateDataInterface(
                                srv_backing::kUmaTextureSidecarGuid, sidecar.Get()));
                        Microsoft::WRL::ComPtr<ID3D12Resource> displacedOld;
                        UINT64 oldVramBytes = 0ull;
                        TextureEvictionFn evictFn = nullptr;
                        void* evictCtx = nullptr;
                        std::shared_ptr<ScarlettVramBudget> upBudget;
                        UINT64 deadCapBytes = 0ull;
                        bool swapped = false;
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            evictFn = textureEvictionFn_;
                            evictCtx = textureEvictionCtx_;
                            upBudget = vramBudget_;
                            deadCapBytes = srv_backing::DeferredTextureReclaimPool::ComputeCapBytesForSrvBudget(
                                maxTotalUmaTextureBytes_.load(std::memory_order_relaxed));
                            const auto it = umaTextures_.find(key);
                            if (it != umaTextures_.end() && it->second.resource.Get() == cachedTex) {
                                oldVramBytes = it->second.bytes;
                                displacedOld = std::move(it->second.resource);
                                it->second.resource = upgradedTex;
                                it->second.bytes = upVramBytes;
                                umaTextureBytes_ = (umaTextureBytes_ >= oldVramBytes)
                                    ? (umaTextureBytes_ - oldVramBytes + upVramBytes)
                                    : upVramBytes;
                                if (it->second.pinned) {
                                    pinnedUmaTextureBytes_ = (pinnedUmaTextureBytes_ >= oldVramBytes)
                                        ? (pinnedUmaTextureBytes_ - oldVramBytes + upVramBytes)
                                        : upVramBytes;
                                }
                                const UmaTextureMeta upMeta{
                                    desc.titleAddr, static_cast<UINT64>(fullLayout.totalBytes),
                                    cohEntry.resolvedScarlettDesc};
                                umaTexturesByNative_.erase(cachedTex);
                                try {
                                    umaTexturesByNative_[upgradedTex.Get()] = upMeta;
                                } catch (...) {
                                }
                                if (sidecarOk) {
                                    srv_backing::UmaTextureShardedReadCache::Instance().Insert(
                                        lookupKey, upgradedTex.Get());
                                    srv_backing::UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
                                        resolverEpoch, cachedTex);
                                    srv_backing::UmaTextureMetaByNativeCache::Instance().Insert(
                                        resolverEpoch, upgradedTex.Get(), upMeta);
                                }
                                srv_backing::UmaTextureCoherencyCache::Instance().Erase(cachedTex);
                                liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
                                liveCommittedUmaTextureBytes_.store(
                                    umaTextureBytes_ + retiredTextureBytes_, std::memory_order_relaxed);
                                umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                                swapped = true;
                            }
                        }
                        if (swapped) {
                            srv_backing::UmaTextureCoherencyEntry newCoh = cohEntry;
                            newCoh.allocatedBaseMip = newBaseMip;
                            newCoh.minUploadedMip = newBaseMip;
                            newCoh.uploaded = (upHr == S_OK);
                            newCoh.hasDigest = false;
                            newCoh.lastCheckedFrame = curCohFrame;
                            newCoh.xcrdapiWriteEpoch = curXcrdapiEpoch;
                            srv_backing::UmaTextureCoherencyCache::Instance().Upsert(
                                upgradedTex.Get(), newCoh);
                            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(
                                upgradedTex.Get());
                            srv_backing::g_mipOnDemandUpgrades.fetch_add(1ull, std::memory_order_relaxed);
                            if (evictFn && displacedOld) {
                                evictFn(evictCtx, displacedOld.Get());
                            }
                            std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedDead;
                            UINT64 droppedDeadBytes = 0ull;
                            if (displacedOld) {
                                srv_backing::DeferredTextureReclaimPool::DeadTextureEntry dead{};
                                dead.owner = this;
                                dead.device = device_.Get();
                                dead.lookupKey = lookupKey;
                                dead.nativeDesc = displacedOld->GetDesc();
                                dead.allocatedBaseMip = cohEntry.allocatedBaseMip;
                                dead.vramBytes = oldVramBytes;
                                dead.resource = std::move(displacedOld);
                                dead.coherency = cohEntry;
                                srv_backing::DeferredTextureReclaimPool::Instance().PushDead(
                                    std::move(dead), deadCapBytes, droppedDead, droppedDeadBytes);
                            }
                            droppedDead.clear();
                            if (upBudget) {
                                if (!upFromDeadPool && upVramBytes > 0ull) {
                                    upBudget->RecordSrvTextureAlloc(upVramBytes);
                                }
                                if (droppedDeadBytes > 0ull) {
                                    upBudget->RecordSrvTextureFree(droppedDeadBytes);
                                }
                            }
                            cachedTexRef = std::move(upgradedTex);
                            return;
                        }
                    }
                    if (upFromDeadPool && upVramBytes > 0ull) {
                        std::shared_ptr<ScarlettVramBudget> relBudget;
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            relBudget = vramBudget_;
                        }
                        upgradedTex.Reset();
                        if (relBudget && revivedDeadBytes > 0ull) {
                            relBudget->RecordSrvTextureFree(revivedDeadBytes);
                        }
                    }
                }
            } else if (newAnyMapped && (xcrdapiDirty || !cohEntry.uploaded)) {
                UploadTextureFn upFn = nullptr;
                void* upCtx = nullptr;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    upFn = uploadTextureFn_;
                    upCtx = uploadTextureCtx_;
                }
                const HRESULT reupHr = uploadTextureAtBaseMip(
                    *cachedTex, cohEntry.allocatedBaseMip, newResolvedVa, !cohEntry.uploaded,
                    upFn, upCtx, fullLayout);
                if (SUCCEEDED(reupHr)) {
                    srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                        cachedTex, false, 0ull, 0ull, cohEntry.allocatedBaseMip,
                        (reupHr == S_OK || cohEntry.uploaded), curCohFrame, curXcrdapiEpoch);
                }
            } else {
                srv_backing::UmaTextureCoherencyCache::Instance().NoteCheckedFrame(
                    cachedTex, curCohFrame, curXcrdapiEpoch);
            }
            return;
        }

        const bool isDynamicFmt = !srv_backing::IsBlockCompressedFormat(cohEntry.resolvedScarlettDesc.Format);
        const bool needUpgrade = !cohEntry.uploaded || (cohEntry.minUploadedMip > minResidentMip);
        const bool needDynamicRefresh =
            isDynamicFmt && (curCohFrame == 0ull || cohEntry.lastCheckedFrame != curCohFrame);
        if (!needUpgrade && !needDynamicRefresh && !xcrdapiDirty) {
            return;
        }
        auto fullProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
            cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes));
        UINT64 probeVa = fullProbe.cpuVa ? fullProbe.cpuVa : cohEntry.titleAddr;
        bool readable = fullProbe.readable;
        if (!readable) {
            const UINT64 aliased = TranslateScarlettUmaAlias(cohEntry.titleAddr);
            if (aliased != 0ull && aliased != cohEntry.titleAddr) {
                const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                    aliased, static_cast<size_t>(cohEntry.totalBytes));
                if (aliasProbe.readable) {
                    probeVa = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliased;
                    readable = true;
                }
            }
        }
        const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
            cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format,
            cohEntry.isPinned, cohEntry.uploaded);
        if (readable) {
            uint64_t curLo = 0ull;
            uint64_t curHi = 0ull;
            if (srv_backing::SafeHashUmaBytes128(probeVa, cohEntry.totalBytes, fullDigest, curLo, curHi)) {
                const bool needsReupload =
                    xcrdapiDirty ||
                    !cohEntry.uploaded ||
                    (cohEntry.minUploadedMip > 0u) ||
                    (cohEntry.minUploadedMip > minResidentMip) ||
                    !cohEntry.hasDigest ||
                    (curLo != cohEntry.digestLo) ||
                    (curHi != cohEntry.digestHi);
                if (needsReupload) {
                    UploadTextureFn reuploadFn = nullptr;
                    void* reuploadCtx = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        reuploadFn = uploadTextureFn_;
                        reuploadCtx = uploadTextureCtx_;
                    }
                    HRESULT reuploadHr = E_FAIL;
                    if (reuploadFn) {
                        reuploadHr = reuploadFn(
                            reuploadCtx, *device_.Get(), *cachedTex,
                            cohEntry.resolvedScarlettDesc,
                            reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)));
                        if (cohEntry.uploaded && reuploadHr == S_FALSE) {
                            if (reuploadFn == &ScarlettUmaUploader::UploadTextureCallback &&
                                reuploadCtx != nullptr) {
                                reuploadHr = static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                                    *cachedTex, cohEntry.resolvedScarlettDesc,
                                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)),
                                    D3D12_RESOURCE_STATE_COMMON, false);
                            } else {
                                srv_backing::TextureLayout clearLayout{};
                                if (srv_backing::ComputeScarlettTextureLayout(
                                        cohEntry.resolvedScarlettDesc, clearLayout)) {
                                    reuploadHr = DefaultUploadTexture(*cachedTex, clearLayout, probeVa);
                                }
                            }
                        }
                    } else {
                        srv_backing::TextureLayout reuploadLayout{};
                        if (srv_backing::ComputeScarlettTextureLayout(
                                cohEntry.resolvedScarlettDesc, reuploadLayout)) {
                            reuploadHr = DefaultUploadTexture(*cachedTex, reuploadLayout, probeVa);
                        }
                    }
                    if (SUCCEEDED(reuploadHr)) {
                        srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                            cachedTex, true, curLo, curHi,
                            (reuploadHr == S_OK) ? 0u : minResidentMip,
                            (reuploadHr == S_OK || cohEntry.uploaded),
                            curCohFrame, curXcrdapiEpoch);
                    }
                } else if ((curCohFrame != 0ull && curCohFrame != cohEntry.lastCheckedFrame) ||
                           curXcrdapiEpoch != cohEntry.xcrdapiWriteEpoch) {
                    srv_backing::UmaTextureCoherencyCache::Instance().NoteCheckedFrame(
                        cachedTex, curCohFrame, curXcrdapiEpoch);
                }
            }
        } else if (needUpgrade) {
            srv_backing::TextureLayout cohLayout{};
            if (srv_backing::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, cohLayout) &&
                cohLayout.minResidentBytes > 0u) {
                auto minCohProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                    cohEntry.titleAddr, static_cast<size_t>(cohLayout.minResidentBytes));
                UINT64 minProbeVa = minCohProbe.cpuVa ? minCohProbe.cpuVa : cohEntry.titleAddr;
                if (!minCohProbe.readable) {
                    const UINT64 aliased = TranslateScarlettUmaAlias(cohEntry.titleAddr);
                    if (aliased != 0ull && aliased != cohEntry.titleAddr) {
                        const auto aliasMinProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                            aliased, static_cast<size_t>(cohLayout.minResidentBytes));
                        if (aliasMinProbe.readable) {
                            minProbeVa = aliasMinProbe.cpuVa ? aliasMinProbe.cpuVa : aliased;
                        }
                    }
                }
                std::vector<std::byte> residentBuf;
                bool anyNonZero = false;
                if (srv_backing::ReadResidentMipsIntoBuffer(
                        cohLayout, minProbeVa, minResidentMip, residentBuf, anyNonZero) &&
                    anyNonZero) {
                    UploadTextureFn reuploadFn = nullptr;
                    void* reuploadCtx = nullptr;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        reuploadFn = uploadTextureFn_;
                        reuploadCtx = uploadTextureCtx_;
                    }
                    if (reuploadFn == &ScarlettUmaUploader::UploadTextureCallback &&
                        reuploadCtx != nullptr) {
                        const HRESULT partHr =
                            static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                                *cachedTex, cohEntry.resolvedScarlettDesc, residentBuf.data(),
                                D3D12_RESOURCE_STATE_COMMON, !cohEntry.uploaded);
                        if (SUCCEEDED(partHr)) {
                            uint64_t curLo = 0ull;
                            uint64_t curHi = 0ull;
                            const bool hashed = srv_backing::SafeHashUmaBytes128(
                                reinterpret_cast<UINT64>(residentBuf.data()),
                                static_cast<UINT64>(residentBuf.size()), fullDigest, curLo, curHi);
                            srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                cachedTex, hashed, curLo, curHi,
                                (minResidentMip > 0u) ? minResidentMip : 1u,
                                (partHr == S_OK || cohEntry.uploaded),
                                curCohFrame, curXcrdapiEpoch);
                        }
                    }
                }
            }
        }
    };

    if (liveUmaTextureBytes_.load(std::memory_order_acquire) > 0ull &&
        srv_backing::UmaTextureShardedReadCache::Instance().Lookup(lookupKey, outResource) &&
        outResource) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
        maybeRefreshCachedCoherency(outResource);
        return S_OK;
    }

    HRESULT waitHr = E_FAIL;
    std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> inFlightEntry;
    if (!srv_backing::UmaTextureInFlightTable::Instance().AcquireOrWait(
            lookupKey, waitHr, outResource, inFlightEntry)) {
        if (SUCCEEDED(waitHr) && outResource) {
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
            return S_OK;
        }
        outResource.Reset();
        return FAILED(waitHr) ? waitHr : E_FAIL;
    }

    HRESULT finalHr = E_FAIL;
    struct InFlightScopeGuard {
        std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> entry;
        HRESULT& hrRef;
        Microsoft::WRL::ComPtr<ID3D12Resource>& resRef;
        ~InFlightScopeGuard() noexcept
        {
            srv_backing::UmaTextureInFlightTable::Instance().Complete(entry, hrRef, resRef);
        }
    } inFlightGuard{std::move(inFlightEntry), finalHr, outResource};

    UploadTextureFn customUploader = nullptr;
    void* customCtx = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = umaTextures_.find(key);
        if (it != umaTextures_.end()) {
            if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
            }
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
            outResource = it->second.resource;
            finalHr = S_OK;
            return finalHr;
        }
        customUploader = uploadTextureFn_;
        customCtx = uploadTextureCtx_;
    }

    srv_backing::TextureLayout layout{};
    if (!srv_backing::ComputeScarlettTextureLayout(resolvedScarlettDesc, layout)) {
        finalHr = E_FAIL;
        return finalHr;
    }
    if (layout.totalBytes > kMaxSingleUmaTextureBytes || layout.totalBytes > maxTotalTexBytes) {
        finalHr = E_OUTOFMEMORY;
        return finalHr;
    }

    auto minProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
        desc.titleAddr, static_cast<size_t>(layout.minResidentBytes));
    UINT64 readableAddr = minProbe.cpuVa ? minProbe.cpuVa : desc.titleAddr;
    bool isReservedStreaming = false;
    if (!minProbe.readable) {
        if (minProbe.state == MEM_RESERVE) {
            isReservedStreaming = true;
        } else {
            const UINT64 aliasedAddr = TranslateScarlettUmaAlias(desc.titleAddr);
            if (aliasedAddr != desc.titleAddr) {
                const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                    aliasedAddr, static_cast<size_t>(layout.minResidentBytes));
                if (aliasProbe.readable) {
                    readableAddr = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliasedAddr;
                } else if (aliasProbe.state == MEM_RESERVE) {
                    readableAddr = aliasedAddr;
                    isReservedStreaming = true;
                } else {
                    finalHr = HRESULT_FROM_WIN32(ERROR_NOACCESS);
                    return finalHr;
                }
            } else {
                finalHr = HRESULT_FROM_WIN32(ERROR_NOACCESS);
                return finalHr;
            }
        }
    }

    // Mip-on-Demand: probe which top mip levels are backed by committed virtual pages
    // so unmapped high-res mips do not waste VRAM before DirectStorage maps them.
    UINT allocatedBaseMip = 0u;
    UINT64 probedBaseVa = readableAddr;
    bool anyMipMapped = !isReservedStreaming;
    srv_backing::ProbeMipOnDemandActiveBase(
        layout, expectedDim, resWidth, resHeight, isBcCreateFmt,
        desc.titleAddr, minResidentMip, allocatedBaseMip, probedBaseVa, anyMipMapped);
    if (anyMipMapped && probedBaseVa != 0ull) {
        readableAddr = probedBaseVa;
        isReservedStreaming = false;
    } else if (!anyMipMapped) {
        isReservedStreaming = true;
    }

    const bool isPinned = srv_backing::IsPinnedUmaTextureFormat(desc.createFmt, resolvedScarlettDesc.Format);

    // Deferred texture reclaim pool fast resurrection: if this exact texture was
    // evicted within the ~10s defer window and has >= requested mip detail, revive it
    // directly with zero D3D12 resource creation or slab thrash.
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> revivedTex;
        UINT64 revivedVramBytes = 0ull;
        UINT revivedBaseMip = 0u;
        srv_backing::UmaTextureCoherencyEntry revivedCoh{};
        if (srv_backing::DeferredTextureReclaimPool::Instance().TryReviveExact(
                this, lookupKey, allocatedBaseMip, revivedTex, revivedVramBytes,
                revivedBaseMip, revivedCoh) &&
            revivedTex) {
            InsertOrReuseUmaTexture(
                key,
                std::move(revivedTex),
                revivedVramBytes,
                isPinned,
                UmaTextureMeta{desc.titleAddr, static_cast<UINT64>(layout.totalBytes), resolvedScarlettDesc},
                outResource);
            if (outResource) {
                // Neutralize double-count: resource VRAM remained accounted in ScarlettVramBudget
                // while resident in DeferredTextureReclaimPool.
                std::shared_ptr<ScarlettVramBudget> revBudget;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    revBudget = vramBudget_;
                }
                if (revBudget && revivedVramBytes > 0ull) {
                    revBudget->RecordSrvTextureFree(revivedVramBytes);
                }
                revivedCoh.allocatedBaseMip = revivedBaseMip;
                srv_backing::UmaTextureCoherencyCache::Instance().Upsert(outResource.Get(), revivedCoh);
                maybeRefreshCachedCoherency(outResource);
                finalHr = S_OK;
                return finalHr;
            }
        }
    }

    D3D12_RESOURCE_DESC nativeDesc{};
    nativeDesc.Dimension = expectedDim;
    nativeDesc.Alignment = 0ull;
    nativeDesc.Width = resWidth;
    nativeDesc.Height = resHeight;
    nativeDesc.DepthOrArraySize = resDepthOrArray;
    nativeDesc.MipLevels = effectiveMips;
    nativeDesc.Format = desc.createFmt;
    nativeDesc.SampleDesc = {1u, 0u};
    nativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    nativeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12_RESOURCE_DESC allocNativeDesc = nativeDesc;
    if (allocatedBaseMip > 0u) {
        allocNativeDesc = MakeMipClampedScarlettDesc(nativeDesc, allocatedBaseMip);
    }

    const D3D12_RESOURCE_ALLOCATION_INFO allocInfo =
        device_->GetResourceAllocationInfo(0u, 1u, &allocNativeDesc);
    if (allocInfo.SizeInBytes == UINT64_MAX || allocInfo.SizeInBytes == 0ull) {
        finalHr = E_INVALIDARG;
        return finalHr;
    }
    const UINT64 vramBytes = allocInfo.SizeInBytes;
    if (allocatedBaseMip > 0u) {
        const D3D12_RESOURCE_ALLOCATION_INFO fullInfo =
            device_->GetResourceAllocationInfo(0u, 1u, &nativeDesc);
        const UINT64 fullBytes = (fullInfo.SizeInBytes != UINT64_MAX && fullInfo.SizeInBytes > 0ull)
            ? fullInfo.SizeInBytes
            : static_cast<UINT64>(layout.totalBytes);
        srv_backing::g_mipOnDemandClampedAllocs.fetch_add(1ull, std::memory_order_relaxed);
        if (fullBytes > vramBytes) {
            srv_backing::g_mipOnDemandSavedBytes.fetch_add(fullBytes - vramBytes, std::memory_order_relaxed);
        }
    }
    UINT64 effectiveMaxTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    {
        std::shared_ptr<ScarlettVramBudget> capBudget;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            capBudget = vramBudget_;
        }
        if (capBudget) {
            const UINT64 dynamicCap = capBudget->ComputeDynamicSrvTextureCapBytes(/*forceDxgiRefresh=*/false);
            if (dynamicCap >= kMaxSingleUmaTextureBytes && dynamicCap < effectiveMaxTexBytes) {
                SetMaxUmaTextureBytes(dynamicCap);
                effectiveMaxTexBytes = dynamicCap;
            }
        }
    }
    if (vramBytes == 0ull || vramBytes > kMaxSingleUmaTextureBytes || vramBytes > effectiveMaxTexBytes) {
        finalHr = E_OUTOFMEMORY;
        return finalHr;
    }

    if (liveUmaTextureBytes_.load(std::memory_order_relaxed) + vramBytes > effectiveMaxTexBytes) {
        const UINT64 hysteresisCap = ScarlettVramBudget::ComputeReclaimTrimTargetBytes(effectiveMaxTexBytes);
        const UINT64 trimTarget = (hysteresisCap > vramBytes) ? (hysteresisCap - vramBytes) : 0ull;
        UINT64 evicted = TrimUmaTexturesTo(trimTarget);
        if (liveUmaTextureBytes_.load(std::memory_order_relaxed) + vramBytes > effectiveMaxTexBytes) {
            srv_backing::ForceHardTrimTargetScope forceHardTrim;
            evicted += TrimUmaTexturesTo(trimTarget);
        }
        if (evicted > 0ull || RetiredTextureBytes() > 0ull) {
            DrainRetiredResources();
        }
    }

    const bool isPoolBStreaming = (desc.titleAddr >= 0x067FFF0000ull && desc.titleAddr < 0x0C7FFF0000ull);
    const bool needFullRangeCheck =
        !isReservedStreaming && allocatedBaseMip == 0u && minResidentMip == 0u &&
        (isPoolBStreaming || customUploader != nullptr);
    const auto fullProbe = needFullRangeCheck
        ? pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
              readableAddr, static_cast<size_t>(layout.totalBytes))
        : pc_compat::uma_upload::UmaRangeProbeResult{};
    const bool fullRangeCommitted = needFullRangeCheck && fullProbe.readable;
    if (fullRangeCommitted && fullProbe.cpuVa != 0ull) {
        readableAddr = fullProbe.cpuVa;
    }
    const bool deferMipClampedUpload = !isReservedStreaming &&
        (allocatedBaseMip > 0u || minResidentMip > 0u || (isPoolBStreaming && !fullRangeCommitted));
    const bool preferCommittedZeroInit = isReservedStreaming || (allocatedBaseMip == 0u && deferMipClampedUpload);
    bool needsZeroClear = false;
    bool revivedByDescFromDeadPool = false;
    UINT64 revivedByDescBytes = 0ull;
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    if (!preferCommittedZeroInit &&
        srv_backing::DeferredTextureReclaimPool::Instance().TryReviveByNativeDesc(
            this, device_.Get(), allocNativeDesc, created, revivedByDescBytes) &&
        created) {
        needsZeroClear = true;
        revivedByDescFromDeadPool = true;
    } else {
        const HRESULT createHr = CreateUmaTextureWithOomRetry(
            allocNativeDesc, created, &allocInfo, preferCommittedZeroInit, &needsZeroClear);
        if (FAILED(createHr) || !created) {
            finalHr = FAILED(createHr) ? createHr : E_FAIL;
            return finalHr;
        }
    }

    HRESULT uploadHr = (isReservedStreaming || deferMipClampedUpload) ? S_OK : E_FAIL;
    UINT uploadedMinMip = UINT_MAX;
    bool uploadedAny = false;
    bool hasInitDigest = false;
    uint64_t initDigestLo = 0ull;
    uint64_t initDigestHi = 0ull;
    const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
        static_cast<UINT64>(layout.totalBytes), resolvedScarlettDesc.Format, isPinned, true);
    if (!isReservedStreaming && allocatedBaseMip > 0u) {
        // Direct zero-copy shifted-mip upload (routes to Rdna2AsyncTextureUploader GPU
        // compute detile or UmaTextureAheadUploader async Copy queue without staging copies).
        uploadHr = uploadTextureAtBaseMip(
            *created.Get(), allocatedBaseMip, readableAddr, !needsZeroClear,
            customUploader, customCtx, layout);
        if (needsZeroClear && uploadHr == S_FALSE) {
            uploadHr = uploadTextureAtBaseMip(
                *created.Get(), allocatedBaseMip, readableAddr, false,
                customUploader, customCtx, layout);
        }
        if (SUCCEEDED(uploadHr)) {
            uploadedMinMip = allocatedBaseMip;
            uploadedAny = (uploadHr == S_OK);
        }
    } else if (!isReservedStreaming && !deferMipClampedUpload && customUploader) {
        bool clearedAllZeroPlaced = false;
        if (fullRangeCommitted) {
            hasInitDigest = srv_backing::SafeHashUmaBytes128(
                readableAddr, static_cast<UINT64>(layout.totalBytes), fullDigest,
                initDigestLo, initDigestHi);
            uploadHr = customUploader(customCtx, *device_.Get(), *created.Get(), resolvedScarlettDesc,
                                      reinterpret_cast<const void*>(static_cast<UINT_PTR>(readableAddr)));
            if (needsZeroClear && uploadHr == S_FALSE) {
                clearedAllZeroPlaced = true;
                if (customUploader == &ScarlettUmaUploader::UploadTextureCallback && customCtx != nullptr) {
                    uploadHr = static_cast<ScarlettUmaUploader*>(customCtx)->UploadTextureNow(
                        *created.Get(), resolvedScarlettDesc,
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(readableAddr)),
                        D3D12_RESOURCE_STATE_COMMON, false);
                } else {
                    uploadHr = DefaultUploadTexture(*created.Get(), layout, readableAddr);
                }
            }
        } else {
            std::vector<std::byte> safeCopy;
            if (srv_backing::ReadUmaMemorySafe(readableAddr, layout.totalBytes, safeCopy)) {
                const UINT64 initDigestBytes = (std::min)(
                    static_cast<UINT64>(safeCopy.size()),
                    static_cast<UINT64>(layout.minResidentBytes));
                hasInitDigest = srv_backing::SafeHashUmaBytes128(
                    reinterpret_cast<UINT64>(safeCopy.data()),
                    initDigestBytes, fullDigest,
                    initDigestLo, initDigestHi);
                uploadHr = customUploader(customCtx, *device_.Get(), *created.Get(), resolvedScarlettDesc,
                                          safeCopy.data());
                if (needsZeroClear && uploadHr == S_FALSE) {
                    clearedAllZeroPlaced = true;
                    if (customUploader == &ScarlettUmaUploader::UploadTextureCallback && customCtx != nullptr) {
                        uploadHr = static_cast<ScarlettUmaUploader*>(customCtx)->UploadTextureNow(
                            *created.Get(), resolvedScarlettDesc, safeCopy.data(),
                            D3D12_RESOURCE_STATE_COMMON, false);
                    } else {
                        uploadHr = DefaultUploadTexture(*created.Get(), layout, readableAddr);
                    }
                }
            }
        }
        if (SUCCEEDED(uploadHr)) {
            uploadedMinMip = 0u;
            uploadedAny = !clearedAllZeroPlaced && (uploadHr == S_OK);
        }
    } else if (!isReservedStreaming && !deferMipClampedUpload) {
        hasInitDigest = srv_backing::SafeHashUmaBytes128(
            readableAddr, static_cast<UINT64>(layout.totalBytes), fullDigest,
            initDigestLo, initDigestHi);
        uploadHr = DefaultUploadTexture(*created.Get(), layout, readableAddr);
        if (SUCCEEDED(uploadHr)) {
            uploadedMinMip = 0u;
            uploadedAny = true;
        }
    } else if (!isReservedStreaming && deferMipClampedUpload &&
               customUploader == &ScarlettUmaUploader::UploadTextureCallback &&
               customCtx != nullptr) {
        std::vector<std::byte> residentBuf;
        bool anyNonZero = false;
        if (srv_backing::ReadResidentMipsIntoBuffer(
                layout, readableAddr, minResidentMip, residentBuf, anyNonZero) &&
            anyNonZero) {
            const HRESULT partHr = customUploader(
                customCtx, *device_.Get(), *created.Get(), resolvedScarlettDesc, residentBuf.data());
            if (SUCCEEDED(partHr)) {
                uploadedMinMip = (minResidentMip > 0u) ? minResidentMip : 1u;
                uploadedAny = (partHr == S_OK);
            }
        }
    }
    if (FAILED(uploadHr)) {
        if (revivedByDescFromDeadPool && revivedByDescBytes > 0ull) {
            std::shared_ptr<ScarlettVramBudget> failBudget;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                failBudget = vramBudget_;
            }
            created.Reset();
            if (failBudget) {
                failBudget->RecordSrvTextureFree(revivedByDescBytes);
            }
        }
        finalHr = uploadHr;
        return finalHr;
    }

    InsertOrReuseUmaTexture(
        key,
        std::move(created),
        vramBytes,
        isPinned,
        UmaTextureMeta{desc.titleAddr, static_cast<UINT64>(layout.totalBytes), resolvedScarlettDesc},
        outResource);
    if (outResource) {
        if (revivedByDescFromDeadPool && revivedByDescBytes > 0ull) {
            std::shared_ptr<ScarlettVramBudget> revBudget;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                revBudget = vramBudget_;
            }
            if (revBudget) {
                revBudget->RecordSrvTextureFree(revivedByDescBytes);
            }
        }
        const UINT64 initFrame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
        srv_backing::UmaTextureCoherencyCache::Instance().Upsert(
            outResource.Get(),
            srv_backing::UmaTextureCoherencyEntry{
                desc.titleAddr,
                static_cast<UINT64>(layout.totalBytes),
                initDigestLo,
                initDigestHi,
                uploadedMinMip,
                uploadedAny,
                hasInitDigest,
                isPinned,
                resolvedScarlettDesc,
                initFrame,
                allocatedBaseMip,
                curXcrdapiEpoch});
        texUmaUploaded_.fetch_add(1u, std::memory_order_relaxed);
        finalHr = S_OK;
        return finalHr;
    }
    finalHr = E_FAIL;
    return finalHr;
}
catch (...) {
    outResource.Reset();
    return E_OUTOFMEMORY;
}

inline bool ScarlettSrvBackingResolver::ResolveUmaTextureByNative(
    ID3D12Resource* native, UmaTextureMeta& out) const noexcept
{
    out = {};
    if (!native) {
        return false;
    }
    if (liveUmaTextureBytes_.load(std::memory_order_acquire) == 0ull) {
        return false;
    }
    // Zero-lock, zero-atomic-RMW thread-local cache for POD UmaTextureMeta,
    // keyed by globally unique umaTextureResolverEpoch_ + eviction generation (100% ABA-safe).
    constexpr size_t kTlMetaCacheSlots = 512u;
    struct TlMetaEntry {
        UINT64 ownerEpoch = 0ull;
        UINT64 gen = 0ull;
        const ID3D12Resource* native = nullptr;
        UmaTextureMeta meta{};
    };
    static thread_local std::array<TlMetaEntry, kTlMetaCacheSlots> tlMetaCache{};
    const UINT64 curEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
    const UINT64 curGen = umaTextureMetaGeneration_.load(std::memory_order_acquire);
    UINT64 h = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
    h ^= h >> 16u;
    h *= 0x9E3779B185EBCA87ull;
    const size_t tlIdx = static_cast<size_t>(h >> 32u) & (kTlMetaCacheSlots - 1u);
    auto& tlEntry = tlMetaCache[tlIdx];
    if (tlEntry.ownerEpoch == curEpoch && tlEntry.gen == curGen && tlEntry.native == native) {
        out = tlEntry.meta;
        return true;
    }
    if (srv_backing::UmaTextureMetaByNativeCache::Instance().Lookup(curEpoch, native, out)) {
        tlEntry.ownerEpoch = curEpoch;
        tlEntry.gen = curGen;
        tlEntry.native = native;
        tlEntry.meta = out;
        return true;
    }
    if (srv_backing::g_umaSidecarAttachFailures.load(std::memory_order_relaxed) == 0ull) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = umaTexturesByNative_.find(native);
    if (it == umaTexturesByNative_.end()) {
        return false;
    }
    out = it->second;
    tlEntry.ownerEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
    tlEntry.gen = umaTextureMetaGeneration_.load(std::memory_order_acquire);
    tlEntry.native = native;
    tlEntry.meta = out;
    return true;
}

} // namespace pc_compat
#endif
