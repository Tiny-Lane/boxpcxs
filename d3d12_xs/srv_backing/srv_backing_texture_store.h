#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "../../common/pc_compat_hash.h"
#include "../../common/srw_lock.h"
#include "../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::srv_backing {

struct TextureContentStoreStats {
    UINT64 liveHostedCount = 0ull;
    UINT64 liveBindingCount = 0ull;
    UINT64 sharedBindingCount = 0ull;
    UINT64 liveBytes = 0ull;
    UINT64 keptCount = 0ull;
    UINT64 keptBytes = 0ull;
    UINT64 dedupHitsLive = 0ull;
    UINT64 dedupHitsKept = 0ull;
    UINT64 dedupBytesSaved = 0ull;
    UINT64 mipCopyTransitions = 0ull;
    UINT64 mipCopyBytes = 0ull;
    UINT64 deadVaDetaches = 0ull;
    UINT64 keptTrims = 0ull;
    UINT64 keptTrimmedBytes = 0ull;
    UINT64 pool4kHeapBytes = 0ull;
    UINT64 pool64kHeapBytes = 0ull;
};

struct TextureContentKey {
    const void* owner = nullptr;
    UINT dimension = 0u;
    UINT width = 0u;
    UINT height = 0u;
    UINT16 depthOrArray = 1u;
    UINT16 fullMipLevels = 1u;
    UINT createFormat = 0u;
    UINT scarlettFormat = 0u;
    UINT layout = 0u;
    UINT allocatedBaseMip = 0u;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;

    bool operator==(const TextureContentKey&) const noexcept = default;
};

struct TextureContentKeyHash {
    size_t operator()(const TextureContentKey& k) const noexcept
    {
        uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k.owner)) * 0x9E3779B185EBCA87ull;
        h ^= k.digestLo;
        h = pc_compat::hash::SplitMix64(h ^ (k.digestHi * 0xC2B2AE3D27D4EB4Full));
        const uint64_t g0 = (static_cast<uint64_t>(k.width) << 32u) | static_cast<uint64_t>(k.height);
        const uint64_t g1 = (static_cast<uint64_t>(k.dimension) << 40u) |
                            (static_cast<uint64_t>(k.depthOrArray) << 24u) |
                            (static_cast<uint64_t>(k.fullMipLevels) << 8u) |
                            static_cast<uint64_t>(k.allocatedBaseMip & 0xFFu);
        const uint64_t g2 = (static_cast<uint64_t>(k.createFormat) << 32u) ^
                            static_cast<uint64_t>(k.scarlettFormat) ^
                            (static_cast<uint64_t>(k.layout) * 0xBF58476D1CE4E5B9ull);
        h = pc_compat::hash::SplitMix64(h ^ g0);
        h = pc_compat::hash::SplitMix64(h ^ g1 ^ g2);
        return static_cast<size_t>(h ? h : 1ull);
    }
};

// Canonical GPU-resident exact-mip-range texture owned by TextureContentStore.
// Shared across VA aliases, reloads, and identical assets while activeBindings > 0;
// enters unreferenced LRU kept cache when activeBindings drops to 0.
struct HostedUmaTexture {
    const void* owner = nullptr;
    ID3D12Device* device = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    UINT64 vramBytes = 0ull;
    UINT allocatedBaseMip = 0u;
    UINT16 fullMipLevels = 1u;
    TextureContentKey contentKey{};
    bool indexedInStore = false;
    std::atomic<uint32_t> activeBindings{0u};
    UINT64 lastActiveFrame = 0ull;
    bool inKept = false;
    std::list<std::shared_ptr<HostedUmaTexture>>::iterator keptIt{};

    bool IsShared() const noexcept
    {
        return activeBindings.load(std::memory_order_acquire) > 1u;
    }
};

// Content-identity texture store for mip-range deduplication and kept LRU reuse:
// - Deduplicates live VA aliases/reloads/duplicate assets onto one GPU resource.
// - Holds unreferenced (activeBindings == 0) complete textures in an LRU kept cache.
// - Under VRAM pressure, trims ONLY unreferenced kept textures (never live ones).
// - Never destroys D3D12 COM objects while holding its internal lock.
class TextureContentStore final {
public:
    static constexpr UINT64 kMinKeptCapBytes = 128ull * 1024ull * 1024ull;
    static constexpr UINT64 kDefaultSafeImmediateDropAgeFrames = 4ull;

    static TextureContentStore& Instance() noexcept
    {
        static auto* s_inst = new TextureContentStore();
        return *s_inst;
    }

    bool AcquireByContentKey(
        const TextureContentKey& key,
        UINT64 curFrame,
        std::shared_ptr<HostedUmaTexture>& outHosted,
        bool& outWasKept) noexcept
    {
        outHosted.reset();
        outWasKept = false;
        if (!key.owner) return false;
        pc_compat::SrwExclusiveGuard guard(lock_);
        const auto it = byContent_.find(key);
        if (it == byContent_.end() || !it->second || !it->second->resource) {
            return false;
        }
        auto hosted = it->second;
        auto& st = GetOrCreateOwnerLocked(key.owner);
        const uint32_t prev = hosted->activeBindings.fetch_add(1u, std::memory_order_acq_rel);
        hosted->lastActiveFrame = curFrame;
        if (hosted->inKept) {
            st.kept.erase(hosted->keptIt);
            hosted->inKept = false;
            st.keptCount = (st.keptCount > 0ull) ? (st.keptCount - 1ull) : 0ull;
            st.keptBytes = (st.keptBytes >= hosted->vramBytes) ? (st.keptBytes - hosted->vramBytes) : 0ull;
            ++st.liveHostedCount;
            st.liveBytes += hosted->vramBytes;
            ++st.dedupHitsKept;
            outWasKept = true;
        } else if (prev == 0u) {
            ++st.liveHostedCount;
            st.liveBytes += hosted->vramBytes;
            ++st.dedupHitsKept;
            outWasKept = true;
        } else {
            ++st.sharedBindingCount;
            ++st.dedupHitsLive;
            outWasKept = false;
        }
        ++st.liveBindingCount;
        st.dedupBytesSaved += hosted->vramBytes;
        outHosted = std::move(hosted);
        return true;
    }

    bool BindExistingHosted(
        const std::shared_ptr<HostedUmaTexture>& hosted,
        UINT64 curFrame) noexcept
    {
        if (!hosted || !hosted->owner || !hosted->resource) return false;
        pc_compat::SrwExclusiveGuard guard(lock_);
        auto& st = GetOrCreateOwnerLocked(hosted->owner);
        const uint32_t prev = hosted->activeBindings.fetch_add(1u, std::memory_order_acq_rel);
        hosted->lastActiveFrame = curFrame;
        if (hosted->inKept) {
            st.kept.erase(hosted->keptIt);
            hosted->inKept = false;
            st.keptCount = (st.keptCount > 0ull) ? (st.keptCount - 1ull) : 0ull;
            st.keptBytes = (st.keptBytes >= hosted->vramBytes) ? (st.keptBytes - hosted->vramBytes) : 0ull;
            ++st.liveHostedCount;
            st.liveBytes += hosted->vramBytes;
            ++st.dedupHitsKept;
        } else if (prev == 0u) {
            ++st.liveHostedCount;
            st.liveBytes += hosted->vramBytes;
            ++st.dedupHitsKept;
        } else {
            ++st.sharedBindingCount;
            ++st.dedupHitsLive;
        }
        ++st.liveBindingCount;
        st.dedupBytesSaved += hosted->vramBytes;
        return true;
    }

    std::shared_ptr<HostedUmaTexture> RegisterNewHosted(
        const void* owner,
        ID3D12Device* device,
        Microsoft::WRL::ComPtr<ID3D12Resource> resource,
        UINT64 vramBytes,
        UINT allocatedBaseMip,
        UINT16 fullMipLevels,
        const TextureContentKey* optContentKey,
        UINT64 curFrame,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDroppedKept,
        UINT64& outDroppedBytes) noexcept
    {
        if (!owner || !resource) return nullptr;
        std::shared_ptr<HostedUmaTexture> hosted;
        try {
            hosted = std::make_shared<HostedUmaTexture>();
        } catch (...) {
            return nullptr;
        }
        hosted->owner = owner;
        hosted->device = device;
        hosted->resource = std::move(resource);
        hosted->vramBytes = vramBytes;
        hosted->allocatedBaseMip = allocatedBaseMip;
        hosted->fullMipLevels = fullMipLevels;
        hosted->activeBindings.store(1u, std::memory_order_release);
        hosted->lastActiveFrame = curFrame;

        pc_compat::SrwExclusiveGuard guard(lock_);
        auto& st = GetOrCreateOwnerLocked(owner);
        try {
            byResource_[hosted->resource.Get()] = hosted;
        } catch (...) {
        }
        if (optContentKey && optContentKey->owner == owner) {
            IndexHostedLocked(st, hosted, *optContentKey, outDroppedKept, outDroppedBytes);
        }
        ++st.liveHostedCount;
        ++st.liveBindingCount;
        st.liveBytes += vramBytes;
        return hosted;
    }

    void IndexExistingHosted(
        const std::shared_ptr<HostedUmaTexture>& hosted,
        const TextureContentKey& contentKey,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDroppedKept,
        UINT64& outDroppedBytes) noexcept
    {
        if (!hosted || !hosted->owner || hosted->owner != contentKey.owner || !hosted->resource) return;
        pc_compat::SrwExclusiveGuard guard(lock_);
        auto itOwner = owners_.find(hosted->owner);
        if (itOwner == owners_.end()) return;
        UnindexHostedLocked(hosted);
        IndexHostedLocked(itOwner->second, hosted, contentKey, outDroppedKept, outDroppedBytes);
    }

    void UnindexHosted(const std::shared_ptr<HostedUmaTexture>& hosted) noexcept
    {
        if (!hosted || !hosted->indexedInStore) return;
        pc_compat::SrwExclusiveGuard guard(lock_);
        UnindexHostedLocked(hosted);
    }

    void ReleaseBinding(
        const std::shared_ptr<HostedUmaTexture>& hosted,
        UINT64 curFrame,
        UINT64 keptCapBytes,
        bool allowKeep,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outEvictedKept,
        UINT64& outEvictedKeptBytes,
        bool& outBecameUnreferenced,
        bool& outEnteredKept) noexcept
    {
        outBecameUnreferenced = false;
        outEnteredKept = false;
        if (!hosted || !hosted->owner) return;
        pc_compat::SrwExclusiveGuard guard(lock_);
        auto itOwner = owners_.find(hosted->owner);
        if (itOwner == owners_.end()) return;
        auto& st = itOwner->second;
        if (st.liveBindingCount > 0ull) --st.liveBindingCount;
        uint32_t cur = hosted->activeBindings.load(std::memory_order_acquire);
        if (cur == 0u) return;
        const uint32_t next = cur - 1u;
        hosted->activeBindings.store(next, std::memory_order_release);
        if (next > 0u) {
            if (st.sharedBindingCount > 0ull) --st.sharedBindingCount;
            return;
        }

        outBecameUnreferenced = true;
        if (st.liveHostedCount > 0ull) --st.liveHostedCount;
        st.liveBytes = (st.liveBytes >= hosted->vramBytes) ? (st.liveBytes - hosted->vramBytes) : 0ull;
        hosted->lastActiveFrame = curFrame;

        if (allowKeep && hosted->indexedInStore && hosted->resource &&
            keptCapBytes > 0ull && hosted->vramBytes <= keptCapBytes) {
            try {
                st.kept.push_front(hosted);
                hosted->keptIt = st.kept.begin();
                hosted->inKept = true;
                ++st.keptCount;
                st.keptBytes += hosted->vramBytes;
                outEnteredKept = true;
            } catch (...) {
                hosted->inKept = false;
                outEnteredKept = false;
            }
            if (outEnteredKept) {
                while (st.keptBytes > keptCapBytes && !st.kept.empty()) {
                    auto victim = std::move(st.kept.back());
                    st.kept.pop_back();
                    if (!victim) continue;
                    victim->inKept = false;
                    if (st.keptCount > 0ull) --st.keptCount;
                    st.keptBytes = (st.keptBytes >= victim->vramBytes) ? (st.keptBytes - victim->vramBytes) : 0ull;
                    ++st.keptTrims;
                    st.keptTrimmedBytes += victim->vramBytes;
                    DetachDeadHostedLocked(victim, outEvictedKept, outEvictedKeptBytes);
                }
                return;
            }
        }

        DetachDeadHostedLocked(hosted, outEvictedKept, outEvictedKeptBytes);
    }

    void TrimKeptForOwner(
        const void* owner,
        UINT64 keptCapBytes,
        UINT64 curFrame,
        UINT64 minSafeAgeFrames,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outImmediateDrop,
        UINT64& outImmediateDropBytes,
        std::vector<std::pair<Microsoft::WRL::ComPtr<ID3D12Resource>, UINT64>>& outRetireDrop) noexcept
    {
        if (!owner) return;
        pc_compat::SrwExclusiveGuard guard(lock_);
        const auto itOwner = owners_.find(owner);
        if (itOwner == owners_.end()) return;
        auto& st = itOwner->second;
        while (st.keptBytes > keptCapBytes && !st.kept.empty()) {
            auto victim = std::move(st.kept.back());
            st.kept.pop_back();
            if (!victim) continue;
            victim->inKept = false;
            if (st.keptCount > 0ull) --st.keptCount;
            st.keptBytes = (st.keptBytes >= victim->vramBytes) ? (st.keptBytes - victim->vramBytes) : 0ull;
            ++st.keptTrims;
            st.keptTrimmedBytes += victim->vramBytes;
            const bool safeImmediate =
                (minSafeAgeFrames == 0ull) ||
                (curFrame != 0ull && victim->lastActiveFrame != 0ull &&
                 curFrame >= victim->lastActiveFrame + minSafeAgeFrames);
            UnindexHostedLocked(victim);
            if (victim->resource) {
                byResource_.erase(victim->resource.Get());
                if (safeImmediate) {
                    outImmediateDropBytes += victim->vramBytes;
                    try {
                        outImmediateDrop.push_back(std::move(victim->resource));
                    } catch (...) {
                        victim->resource.Reset();
                    }
                } else {
                    try {
                        outRetireDrop.emplace_back(std::move(victim->resource), victim->vramBytes);
                    } catch (...) {
                        outImmediateDropBytes += victim->vramBytes;
                        victim->resource.Reset();
                    }
                }
            }
        }
    }

    void ClearForOwner(
        const void* owner,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDroppedKept,
        UINT64& outDroppedKeptBytes) noexcept
    {
        if (!owner) return;
        pc_compat::SrwExclusiveGuard guard(lock_);
        const auto itOwner = owners_.find(owner);
        if (itOwner == owners_.end()) return;
        auto& st = itOwner->second;
        for (auto& victim : st.kept) {
            if (!victim) continue;
            victim->inKept = false;
            DetachDeadHostedLocked(victim, outDroppedKept, outDroppedKeptBytes);
        }
        st.kept.clear();
        st.keptCount = 0ull;
        st.keptBytes = 0ull;
        st.liveHostedCount = 0ull;
        st.liveBindingCount = 0ull;
        st.sharedBindingCount = 0ull;
        st.liveBytes = 0ull;
        for (auto it = byContent_.begin(); it != byContent_.end();) {
            if (it->first.owner == owner) it = byContent_.erase(it);
            else ++it;
        }
        for (auto it = byResource_.begin(); it != byResource_.end();) {
            if (auto sp = it->second.lock(); !sp || sp->owner == owner) it = byResource_.erase(it);
            else ++it;
        }
    }

    void RemoveOwner(const void* owner) noexcept
    {
        if (!owner) return;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> dropped;
        UINT64 droppedBytes = 0ull;
        ClearForOwner(owner, dropped, droppedBytes);
        {
            pc_compat::SrwExclusiveGuard guard(lock_);
            owners_.erase(owner);
        }
        dropped.clear();
    }

    bool IsResourceShared(const ID3D12Resource* res) const noexcept
    {
        if (!res) return false;
        pc_compat::SrwSharedGuard guard(lock_);
        const auto it = byResource_.find(res);
        if (it == byResource_.end()) return false;
        const auto sp = it->second.lock();
        return sp && sp->IsShared();
    }

    UINT64 KeptBytesForOwner(const void* owner) const noexcept
    {
        if (!owner) return 0ull;
        pc_compat::SrwSharedGuard guard(lock_);
        const auto it = owners_.find(owner);
        return (it != owners_.end()) ? it->second.keptBytes : 0ull;
    }

    void RecordMipCopyTransition(const void* owner, UINT64 copiedBytes) noexcept
    {
        if (!owner) return;
        pc_compat::SrwExclusiveGuard guard(lock_);
        auto& st = GetOrCreateOwnerLocked(owner);
        ++st.mipCopyTransitions;
        st.mipCopyBytes += copiedBytes;
    }

    void RecordDeadVaDetach(const void* owner, UINT64 count = 1ull) noexcept
    {
        if (!owner || count == 0ull) return;
        pc_compat::SrwExclusiveGuard guard(lock_);
        auto& st = GetOrCreateOwnerLocked(owner);
        st.deadVaDetaches += count;
    }

    TextureContentStoreStats SnapshotStats(
        const void* ownerFilter = nullptr,
        UINT64 pool4kHeapBytes = 0ull,
        UINT64 pool64kHeapBytes = 0ull) const noexcept
    {
        TextureContentStoreStats out{};
        out.pool4kHeapBytes = pool4kHeapBytes;
        out.pool64kHeapBytes = pool64kHeapBytes;
        pc_compat::SrwSharedGuard guard(lock_);
        const auto accumulate = [&](const OwnerState& st) noexcept {
            out.liveHostedCount += st.liveHostedCount;
            out.liveBindingCount += st.liveBindingCount;
            out.sharedBindingCount += st.sharedBindingCount;
            out.liveBytes += st.liveBytes;
            out.keptCount += st.keptCount;
            out.keptBytes += st.keptBytes;
            out.dedupHitsLive += st.dedupHitsLive;
            out.dedupHitsKept += st.dedupHitsKept;
            out.dedupBytesSaved += st.dedupBytesSaved;
            out.mipCopyTransitions += st.mipCopyTransitions;
            out.mipCopyBytes += st.mipCopyBytes;
            out.deadVaDetaches += st.deadVaDetaches;
            out.keptTrims += st.keptTrims;
            out.keptTrimmedBytes += st.keptTrimmedBytes;
        };
        if (ownerFilter) {
            if (const auto it = owners_.find(ownerFilter); it != owners_.end()) {
                accumulate(it->second);
            }
        } else {
            for (const auto& kv : owners_) {
                accumulate(kv.second);
            }
        }
        return out;
    }

private:
    struct OwnerState {
        std::list<std::shared_ptr<HostedUmaTexture>> kept;
        UINT64 liveHostedCount = 0ull;
        UINT64 liveBindingCount = 0ull;
        UINT64 sharedBindingCount = 0ull;
        UINT64 liveBytes = 0ull;
        UINT64 keptCount = 0ull;
        UINT64 keptBytes = 0ull;
        UINT64 dedupHitsLive = 0ull;
        UINT64 dedupHitsKept = 0ull;
        UINT64 dedupBytesSaved = 0ull;
        UINT64 mipCopyTransitions = 0ull;
        UINT64 mipCopyBytes = 0ull;
        UINT64 deadVaDetaches = 0ull;
        UINT64 keptTrims = 0ull;
        UINT64 keptTrimmedBytes = 0ull;
    };

    TextureContentStore() noexcept = default;

    OwnerState& GetOrCreateOwnerLocked(const void* owner) noexcept
    {
        return owners_[owner];
    }

    void UnindexHostedLocked(const std::shared_ptr<HostedUmaTexture>& hosted) noexcept
    {
        if (!hosted || !hosted->indexedInStore) return;
        if (const auto it = byContent_.find(hosted->contentKey);
            it != byContent_.end() && it->second.get() == hosted.get()) {
            byContent_.erase(it);
        }
        hosted->indexedInStore = false;
    }

    void IndexHostedLocked(
        OwnerState& st,
        const std::shared_ptr<HostedUmaTexture>& hosted,
        const TextureContentKey& contentKey,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDroppedKept,
        UINT64& outDroppedBytes) noexcept
    {
        const auto existing = byContent_.find(contentKey);
        if (existing != byContent_.end() && existing->second && existing->second.get() != hosted.get()) {
            auto old = existing->second;
            if (!old->inKept && old->activeBindings.load(std::memory_order_acquire) > 0u) {
                // Another live texture already owns this content key; keep this copy unindexed.
                hosted->indexedInStore = false;
                return;
            }
            if (old->inKept) {
                st.kept.erase(old->keptIt);
                old->inKept = false;
                if (st.keptCount > 0ull) --st.keptCount;
                st.keptBytes = (st.keptBytes >= old->vramBytes) ? (st.keptBytes - old->vramBytes) : 0ull;
                ++st.keptTrims;
                st.keptTrimmedBytes += old->vramBytes;
                DetachDeadHostedLocked(old, outDroppedKept, outDroppedBytes);
            } else {
                byContent_.erase(existing);
                old->indexedInStore = false;
            }
        }
        hosted->contentKey = contentKey;
        try {
            byContent_[contentKey] = hosted;
            hosted->indexedInStore = true;
        } catch (...) {
            hosted->indexedInStore = false;
        }
    }

    void DetachDeadHostedLocked(
        const std::shared_ptr<HostedUmaTexture>& hosted,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDropped,
        UINT64& outDroppedBytes) noexcept
    {
        if (!hosted) return;
        UnindexHostedLocked(hosted);
        if (hosted->resource) {
            byResource_.erase(hosted->resource.Get());
            outDroppedBytes += hosted->vramBytes;
            try {
                outDropped.push_back(std::move(hosted->resource));
            } catch (...) {
                hosted->resource.Reset();
            }
        }
    }

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::unordered_map<const void*, OwnerState> owners_;
    std::unordered_map<TextureContentKey, std::shared_ptr<HostedUmaTexture>, TextureContentKeyHash> byContent_;
    std::unordered_map<const ID3D12Resource*, std::weak_ptr<HostedUmaTexture>> byResource_;
};

// Implemented in srv_backing_uma_texture_pools.cpp so pool4k/pool64k heap sizes are included.
TextureContentStoreStats SnapshotGlobalTextureContentStoreStats() noexcept;

// Full-span liveness probe for dead-VA retirement (N07): walks every 64 KiB XMem page
// or contiguous Win32 VAD across [va, va + spanBytes) so any live committed middle page
// keeps the texture alive (never relying on head/tail endpoints alone).
inline bool ProbeFullSpanHasCommittedBytes(
    UINT64 va, UINT64 spanBytes,
    const mapped_identity::Api& mappedApi,
    bool& outAllFree,
    bool& outAllReserveOrFree) noexcept
{
    outAllFree = true;
    outAllReserveOrFree = true;
    if (va == 0ull || spanBytes == 0ull || va > UINTPTR_MAX || spanBytes > UINTPTR_MAX - va) {
        outAllFree = false;
        outAllReserveOrFree = false;
        return true;
    }

    const UINT64 end = va + spanBytes;
    if (mappedApi.queryUmaRange) {
        UINT64 dummyCpu = va;
        const DWORD whole = mappedApi.queryUmaRange(va, static_cast<SIZE_T>(spanBytes), &dummyCpu);
        if (whole == MEM_COMMIT) {
            outAllFree = false;
            outAllReserveOrFree = false;
            return true;
        }
        if (whole == MEM_RESERVE) {
            constexpr UINT64 kPage4K = 0x1000ull;
            constexpr UINT64 kPage64K = 0x10000ull;
            const UINT64 pageGranularity = (spanBytes <= 256ull * 1024ull) ? kPage4K : kPage64K;
            outAllFree = false;
            for (UINT64 cursor = va; cursor < end;) {
                const UINT64 step = (std::min)(end - cursor, pageGranularity - (cursor & (pageGranularity - 1ull)));
                UINT64 pageCpu = cursor;
                const DWORD pageState = mappedApi.queryUmaRange(cursor, static_cast<SIZE_T>(step), &pageCpu);
                if (pageState == MEM_COMMIT) {
                    outAllReserveOrFree = false;
                    return true;
                }
                if (pageState == 0u) {
                    uma_upload_detail::InvalidateUmaIntervalCacheSlot(cursor);
                    uma_upload_detail::UmaVirtualRegion region{};
                    if (!uma_upload_detail::QueryUmaVirtualRegion(static_cast<uintptr_t>(cursor), region) ||
                        region.readable || region.state == MEM_COMMIT) {
                        outAllReserveOrFree = false;
                        return true;
                    }
                    if (region.state != MEM_FREE && region.state != MEM_RESERVE) {
                        outAllReserveOrFree = false;
                        return true;
                    }
                    const UINT64 nextCursor = static_cast<UINT64>(region.end);
                    if (nextCursor <= cursor) {
                        outAllReserveOrFree = false;
                        return true;
                    }
                    cursor = (std::min)(end, nextCursor);
                    continue;
                }
                if (pageState != MEM_RESERVE) {
                    outAllReserveOrFree = false;
                    return true;
                }
                cursor += step;
            }
            // Fall through to Win32 VAD check only if any sub-64KiB direct commit could exist
            // inside a >256KiB MEM_RESERVE placeholder window.
            if (pageGranularity == kPage4K) {
                return false;
            }
        }
    }

    for (UINT64 cursor = va; cursor < end;) {
        uma_upload_detail::InvalidateUmaIntervalCacheSlot(cursor);
        uma_upload_detail::UmaVirtualRegion region{};
        if (!uma_upload_detail::QueryUmaVirtualRegion(static_cast<uintptr_t>(cursor), region)) {
            outAllFree = false;
            outAllReserveOrFree = false;
            return true;
        }
        if (region.readable || region.state == MEM_COMMIT) {
            outAllFree = false;
            outAllReserveOrFree = false;
            return true;
        }
        if (region.state == MEM_RESERVE) {
            outAllFree = false;
        } else if (region.state != MEM_FREE) {
            outAllFree = false;
            outAllReserveOrFree = false;
            return true;
        }
        const UINT64 nextCursor = static_cast<UINT64>(region.end);
        if (nextCursor <= cursor) {
            outAllFree = false;
            outAllReserveOrFree = false;
            return true;
        }
        cursor = (std::min)(end, nextCursor);
    }
    return false;
}

// Re-validates stable binding identity, hosted/resource pointers, and XMem mapping
// generation under lock before detaching a dead VA candidate (closes same-key ABA, N07).
inline bool MatchesDeadVaDetachIdentity(
    UINT64 expectedBindingToken,
    UINT64 actualBindingToken,
    const ID3D12Resource* expectedResource,
    const ID3D12Resource* actualResource,
    const HostedUmaTexture* expectedHosted,
    const HostedUmaTexture* actualHosted,
    UINT64 observedMapGen,
    UINT64 currentMapGen) noexcept
{
    return currentMapGen == observedMapGen &&
           actualResource != nullptr &&
           expectedBindingToken != 0ull &&
           actualBindingToken == expectedBindingToken &&
           actualResource == expectedResource &&
           actualHosted == expectedHosted;
}

// Fair wrap-around incremental cursor over std::list<Key> (N08): guarantees every node
// is visited in bounded passes without starvation by > 4096 cold live bindings, while
// remaining iterator-safe across erasures and LRU touch-splices.
template <typename Key>
struct IncrementalListSweepCursor {
    typename std::list<Key>::iterator pos{};
    bool valid = false;

    void Reset() noexcept { valid = false; }

    void AdvancePast(typename std::list<Key>::iterator it, std::list<Key>& list) noexcept
    {
        if (valid && pos == it) {
            ++pos;
            if (pos == list.end()) valid = false;
        }
    }

    bool Next(std::list<Key>& list, Key& outKey) noexcept
    {
        if (list.empty()) {
            valid = false;
            return false;
        }
        if (!valid || pos == list.end()) {
            pos = list.begin();
            valid = true;
        }
        outKey = *pos;
        ++pos;
        if (pos == list.end()) valid = false;
        return true;
    }
};

} // namespace pc_compat::srv_backing
