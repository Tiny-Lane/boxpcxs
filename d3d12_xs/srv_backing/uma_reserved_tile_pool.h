#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "../../common/pc_compat_config.h"
#include "../../common/srw_lock.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../scarlett_fence_wait.h"
#include "../scarlett_vram_budget.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::srv_backing {

// Listener registry allowing Reserved Resource mip upgrades and VRAM-pressure
// demotions to update ResourceMinLODClamp in place on all live SRVs without
// purging slots, installing placeholders, or bumping invalidation epochs.
class ReservedTextureLodRegistry final {
public:
    using RefreshFn = void (*)(void* ctx, ID3D12Resource* res,
                               UINT prevMappedBaseMip, UINT newMappedBaseMip) noexcept;

    static ReservedTextureLodRegistry& Instance() noexcept
    {
        static auto* s_inst = new ReservedTextureLodRegistry();
        return *s_inst;
    }

    void Register(void* ctx, RefreshFn fn) noexcept
    {
        if (!ctx || !fn) return;
        AcquireSRWLockExclusive(&lock_);
        bool found = false;
        for (auto& e : listeners_) {
            if (e.ctx == ctx) { e.fn = fn; found = true; break; }
        }
        if (!found) {
            try { listeners_.push_back(Listener{ctx, fn}); } catch (...) {}
        }
        hasListeners_.store(!listeners_.empty(), std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
    }

    void Unregister(void* ctx) noexcept
    {
        if (!ctx) return;
        AcquireSRWLockExclusive(&lock_);
        for (size_t i = 0u; i < listeners_.size(); ++i) {
            if (listeners_[i].ctx == ctx) {
                listeners_[i] = listeners_.back();
                listeners_.pop_back();
                break;
            }
        }
        hasListeners_.store(!listeners_.empty(), std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
    }

    void NotifyMinLodChanged(ID3D12Resource* res, UINT prevBase, UINT newBase) noexcept
    {
        if (!res || prevBase == newBase || !hasListeners_.load(std::memory_order_acquire)) return;
        std::array<Listener, 8u> stackSnap{};
        size_t n = 0u;
        std::vector<Listener> heapSnap;
        AcquireSRWLockShared(&lock_);
        if (listeners_.size() <= stackSnap.size()) {
            n = listeners_.size();
            for (size_t i = 0u; i < n; ++i) stackSnap[i] = listeners_[i];
        } else {
            try { heapSnap = listeners_; } catch (...) {}
        }
        ReleaseSRWLockShared(&lock_);
        const Listener* ptr = heapSnap.empty() ? stackSnap.data() : heapSnap.data();
        const size_t count = heapSnap.empty() ? n : heapSnap.size();
        for (size_t i = 0u; i < count; ++i) {
            if (ptr[i].fn) ptr[i].fn(ptr[i].ctx, res, prevBase, newBase);
        }
    }

private:
    struct Listener { void* ctx = nullptr; RefreshFn fn = nullptr; };
    ReservedTextureLodRegistry() noexcept = default;
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<Listener> listeners_;
    std::atomic<bool> hasListeners_{false};
};

// D3D12 Reserved Resource (64 KiB tiled streaming texture) backing pool.
// Keeps each streaming texture's packed mip-tail permanently mapped while
// dynamically mapping/unmapping top standard mips in place on an async COPY
// queue with GPU-side fence waits (zero CPU stall, zero gray fallback).
class UmaReservedTilePool final {
public:
    static constexpr UINT64 kTileBytes = 65536ull;
    static constexpr UINT kTilesPerHeap = 256u; // 16 MiB demotable top-mip tile heap
    static constexpr UINT kTailTilesPerHeap = 64u; // 4 MiB permanent packed mip-tail tile heap
    static constexpr UINT64 kTileHeapBytes = kTileBytes * UINT64{kTilesPerHeap};
    static constexpr UINT64 kTailTileHeapBytes = kTileBytes * UINT64{kTailTilesPerHeap};
    static_assert((kTilesPerHeap % 64u) == 0u && kTilesPerHeap <= 256u);
    static_assert((kTailTilesPerHeap % 64u) == 0u && kTailTilesPerHeap <= kTilesPerHeap);
    static constexpr UINT64 kMinReservedTextureBytes = 128ull * 1024ull;
    static constexpr UINT64 kUnmapDelayFrames = 3ull;

    struct Stats {
        UINT64 reservedCreated = 0ull, mipUpgrades = 0ull, topMipDemotions = 0ull;
        UINT64 demotedBytesQueued = 0ull, unmappedBytesFreed = 0ull;
        UINT64 liveHeapBytes = 0ull, liveMappedBytes = 0ull;
    };

    static UmaReservedTilePool& Instance() noexcept
    {
        static auto* s_inst = new UmaReservedTilePool();
        return *s_inst;
    }

    static bool IsEnvEnabled() noexcept
    {
        static const bool s_on = pc_compat::ReadEnvBoolFlag(L"PC_COMPAT_D3D12_RESERVED_TEXTURES", true);
        return s_on;
    }

    bool IsEligibleAndSupported(
        ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, UINT64 totalLayoutBytes) noexcept
    {
        if (!IsEnvEnabled() || !device ||
            desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels <= 1u ||
            desc.SampleDesc.Count != 1u || desc.Flags != D3D12_RESOURCE_FLAG_NONE ||
            totalLayoutBytes < kMinReservedTextureBytes) {
            return false;
        }
        auto dev = GetOrCreateDeviceState(device);
        return dev && dev->supported;
    }

    HRESULT CreateReservedTexture(
        ID3D12Device* device, const D3D12_RESOURCE_DESC& fullNativeDesc, UINT initialBaseMip,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
        UINT& outMappedBaseMip, UINT& outTailBaseMip, UINT64& outMappedBytes,
        DXGI_FORMAT neutralCopyFmt = DXGI_FORMAT_UNKNOWN) noexcept
    {
        outRes.Reset();
        outMappedBaseMip = outTailBaseMip = 0u;
        outMappedBytes = 0ull;
        if (!IsEnvEnabled() || !device) return E_NOTIMPL;
        auto dev = GetOrCreateDeviceState(device);
        if (!dev || !dev->supported) return E_NOTIMPL;

        D3D12_RESOURCE_DESC rDesc = fullNativeDesc;
        rDesc.Alignment = 0ull;
        rDesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        HRESULT hr = device->CreateReservedResource(
            &rDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(res.GetAddressOf()));
        if (FAILED(hr) || !res) return FAILED(hr) ? hr : E_FAIL;

        const UINT mipLevels = rDesc.MipLevels;
        const UINT slices = rDesc.DepthOrArraySize ? static_cast<UINT>(rDesc.DepthOrArraySize) : 1u;
        if (mipLevels <= 1u || slices == 0u || slices > (UINT_MAX / mipLevels)) return E_NOTIMPL;
        const UINT totalSubs = mipLevels * slices;
        UINT numTotalTiles = 0u, numSubTilings = totalSubs;
        D3D12_PACKED_MIP_INFO packed{};
        D3D12_TILE_SHAPE shape{};
        std::vector<D3D12_SUBRESOURCE_TILING> subTilings;
        try { subTilings.resize(totalSubs); } catch (...) { return E_OUTOFMEMORY; }
        device->GetResourceTiling(res.Get(), &numTotalTiles, &packed, &shape, &numSubTilings, 0u, subTilings.data());
        if (numTotalTiles == 0u || numSubTilings < mipLevels) return E_NOTIMPL;

        const UINT numStd = packed.NumStandardMips;
        const bool hasPacked = (packed.NumPackedMips > 0u && packed.NumTilesForPackedMips > 0u &&
                                numStd > 0u && numStd < mipLevels);
        if (!hasPacked && numStd <= 1u) return E_NOTIMPL;
        const UINT tailBaseMip = hasPacked ? numStd : (numStd - 1u);
        if (hasPacked && packed.NumTilesForPackedMips > kTilesPerHeap) return E_NOTIMPL;

        auto tracked = std::shared_ptr<TrackedTexture>(new (std::nothrow) TrackedTexture());
        if (!tracked) return E_OUTOFMEMORY;
        try {
            tracked->mipTilesPerSlice.assign(mipLevels, 0u);
            tracked->stdMipAllocs.resize(size_t{tailBaseMip} * slices);
            tracked->tailAllocs.resize(slices);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        for (UINT m = 0u; m < numStd && m < mipLevels; ++m) {
            const UINT64 t64 = UINT64{subTilings[m].WidthInTiles} * subTilings[m].HeightInTiles * subTilings[m].DepthInTiles;
            if (t64 == 0ull || t64 > kTilesPerHeap) return E_NOTIMPL;
            tracked->mipTilesPerSlice[m] = static_cast<UINT>(t64);
        }

        const UINT effBase = (std::min)(initialBaseMip, tailBaseMip);
        const UINT initLod = (initialBaseMip < mipLevels) ? initialBaseMip : tailBaseMip;
        const UINT tailTilesPerSlice = hasPacked ? packed.NumTilesForPackedMips : tracked->mipTilesPerSlice[tailBaseMip];
        tracked->owner = dev;
        tracked->mipLevels = mipLevels;
        tracked->slices = slices;
        tracked->tailBaseMip = tailBaseMip;
        tracked->mappedBaseMip = effBase;
        tracked->mappedBaseMipAtomic.store(initLod, std::memory_order_release);
        tracked->tailBytes = UINT64{tailTilesPerSlice} * slices * kTileBytes;

        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> reclaimedKeepAlive;
        std::shared_ptr<ScarlettVramBudget> reclaimedBudget;
        UINT64 reclaimedAccountedBytes = 0ull;
        UINT64 totalMapped = 0ull;
        HRESULT result = S_OK;
        {
            std::lock_guard<std::mutex> lock(dev->mutex);
            if (!EnsureTileQueueLocked(*dev)) {
                result = E_FAIL;
            } else {
                ReclaimCompletedTileFreesLocked(*dev, false, reclaimedAccountedBytes, reclaimedKeepAlive);
                if (reclaimedAccountedBytes > 0ull) reclaimedBudget = dev->lastBudgetWeak.lock();
                UINT neutralTileIdx = UINT_MAX;
                if (neutralCopyFmt != DXGI_FORMAT_UNKNOWN) {
                    (void)EnsureNeutralTileLocked(*dev, neutralCopyFmt, shape, neutralTileIdx);
                }
                tracked->neutralTileIdx = neutralTileIdx;
                bool fail = false;
                for (UINT s = 0u; s < slices && !fail; ++s) {
                    fail = !AllocateAndMapSubresourceLocked(*dev, res.Get(), s * mipLevels + tailBaseMip,
                                                            tailTilesPerSlice, tracked->tailAllocs[s],
                                                            /*isTail=*/true);
                    if (!fail) totalMapped += UINT64{tailTilesPerSlice} * kTileBytes;
                }
                for (UINT m = effBase; m < tailBaseMip && !fail; ++m) {
                    const UINT need = tracked->mipTilesPerSlice[m];
                    for (UINT s = 0u; s < slices && !fail; ++s) {
                        fail = !AllocateAndMapSubresourceLocked(*dev, res.Get(), s * mipLevels + m, need,
                                                                tracked->stdMipAllocs[size_t{m} * slices + s],
                                                                /*isTail=*/false);
                        if (!fail) totalMapped += UINT64{need} * kTileBytes;
                    }
                }
                if (!fail && effBase > 0u && neutralTileIdx != UINT_MAX && dev->neutralTileHeap) {
                    // Map unmapped top mips [0 .. effBase) to the shared 1-tile neutral-gray
                    // tile via REUSE_SINGLE_TILE (0 extra VRAM per texture) so Load(), Gather(),
                    // and sub-mip-range SRVs never read (0,0,0,0) -> neon green before streaming.
                    MapNeutralTileRangeLocked(*dev, res.Get(), *tracked, 0u, effBase, neutralTileIdx);
                }
                UINT64 mapFence = 0ull;
                if (fail || FAILED(SignalTileQueueLocked(*dev, mapFence))) {
                    UnmapAllSubresourcesLocked(*dev, res.Get(), *tracked);
                    (void)SignalAndWaitTileQueueLocked(*dev);
                    (void)FreeAllocVecLocked(*dev, tracked->tailAllocs);
                    (void)FreeAllocVecLocked(*dev, tracked->stdMipAllocs);
                    PruneEmptyHeapsLocked(*dev, true);
                    result = E_OUTOFMEMORY;
                } else {
                    tracked->pendingMapFence.store(mapFence, std::memory_order_release);
                    tracked->mappedBytes = totalMapped;
                    try {
                        dev->textures.emplace(res.Get(), tracked);
                    } catch (...) {
                        UnmapAllSubresourcesLocked(*dev, res.Get(), *tracked);
                        (void)SignalAndWaitTileQueueLocked(*dev);
                        (void)FreeAllocVecLocked(*dev, tracked->tailAllocs);
                        (void)FreeAllocVecLocked(*dev, tracked->stdMipAllocs);
                        PruneEmptyHeapsLocked(*dev, true);
                        result = E_OUTOFMEMORY;
                    }
                }
            }
        }
        reclaimedKeepAlive.clear();
        if (reclaimedAccountedBytes > 0ull) {
            SubAtomicSat(liveMappedBytes_, reclaimedAccountedBytes);
            SubAtomicSat(pendingDemoteBytes_, reclaimedAccountedBytes);
            unmappedBytesFreed_.fetch_add(reclaimedAccountedBytes, std::memory_order_relaxed);
            if (reclaimedBudget) reclaimedBudget->RecordSrvTextureFree(reclaimedAccountedBytes);
        }
        if (FAILED(result)) return result;
        {
            AcquireSRWLockExclusive(&indexLock_);
            try { resourceToDevice_[res.Get()] = tracked; } catch (...) {}
            ReleaseSRWLockExclusive(&indexLock_);
        }
        reservedCreated_.fetch_add(1ull, std::memory_order_relaxed);
        liveMappedBytes_.fetch_add(totalMapped, std::memory_order_relaxed);
        outRes = std::move(res);
        outMappedBaseMip = initLod;
        outTailBaseMip = tailBaseMip;
        outMappedBytes = totalMapped;
        return S_OK;
    }

    bool TryGetMappedBaseMip(const ID3D12Resource* res, UINT& outMappedBaseMip) const noexcept
    {
        auto tracked = LookupTracked(res);
        if (!tracked) return false;
        outMappedBaseMip = tracked->mappedBaseMipAtomic.load(std::memory_order_acquire);
        return true;
    }

    bool IsReservedTexture(const ID3D12Resource* res) const noexcept
    {
        UINT dummy = 0u;
        return TryGetMappedBaseMip(res, dummy);
    }

    // Lock-free eligibility check for Phase-1/Phase-0 top-mip demotion: returns
    // true only when the Reserved texture currently has standard top mips mapped
    // above its permanent packed tail and is not already queued for demotion.
    bool CanDemoteTopMips(const ID3D12Resource* res) const noexcept
    {
        auto tracked = LookupTracked(res);
        if (!tracked) return false;
        return !tracked->pendingDemoteAtomic.load(std::memory_order_acquire) &&
               tracked->mappedBaseMipAtomic.load(std::memory_order_acquire) < tracked->tailBaseMip;
    }

    UINT64 PendingDemoteBytes() const noexcept
    {
        return pendingDemoteBytes_.load(std::memory_order_acquire);
    }

    using AuxiliaryQueueWaitFn = HRESULT (*)(ID3D12CommandQueue* consumerQueue) noexcept;
    using AsyncSubmitNotifyFn = void (*)() noexcept;

    AuxiliaryQueueWaitFn RegisterAuxiliaryQueueWait(AuxiliaryQueueWaitFn fn) noexcept
    {
        return auxQueueWaitFn_.exchange(fn, std::memory_order_acq_rel);
    }

    void RegisterAsyncSubmitNotify(AsyncSubmitNotifyFn fn) noexcept
    {
        asyncSubmitNotifyFn_.store(fn, std::memory_order_release);
    }

    // Non-blocking GPU-side wait ensuring consumerQueue sees completed COPY-queue
    // UpdateTileMappings (and any pending async neutral-gray uploads) before
    // executing CopyTextureRegion or draws.
    HRESULT QueueGpuWaitForResource(
        const ID3D12Resource* res, ID3D12CommandQueue* consumerQueue) const noexcept
    {
        if (!consumerQueue) return S_OK;
        if (const auto aux = auxQueueWaitFn_.load(std::memory_order_acquire)) {
            const HRESULT hr = aux(consumerQueue);
            if (FAILED(hr)) return hr;
        }
        if (!res || reservedCreated_.load(std::memory_order_relaxed) == 0ull) return S_OK;
        auto tracked = LookupTracked(res);
        if (!tracked) return S_OK;
        const UINT64 target = tracked->pendingMapFence.load(std::memory_order_acquire);
        if (target == 0ull) return S_OK;
        auto dev = tracked->owner.lock();
        if (!dev) return S_OK;
        return QueueGpuWaitForFence(*dev, target, consumerQueue);
    }

    // Non-blocking GPU-side wait ensuring consumerQueue observes all submitted
    // COPY-queue tile mappings and async neutral-gray uploads on its device
    // (for title graphics/compute queues).
    HRESULT QueueGpuWaitLatest(ID3D12CommandQueue* consumerQueue) const noexcept
    {
        if (!consumerQueue) return S_OK;
        if (const auto aux = auxQueueWaitFn_.load(std::memory_order_acquire)) {
            const HRESULT hr = aux(consumerQueue);
            if (FAILED(hr)) return hr;
        }
        if (reservedCreated_.load(std::memory_order_relaxed) == 0ull) return S_OK;
        Microsoft::WRL::ComPtr<ID3D12Device> consumerDev;
        const HRESULT hr = consumerQueue->GetDevice(IID_PPV_ARGS(consumerDev.GetAddressOf()));
        if (FAILED(hr)) return hr;
        if (!consumerDev) return E_UNEXPECTED;
        std::shared_ptr<DeviceState> dev;
        const HRESULT match = FindDeviceState(consumerDev.Get(), dev);
        if (FAILED(match)) return match;
        if (!dev) return S_OK;
        const UINT64 target = dev->latestSignaledFence.load(std::memory_order_acquire);
        if (target == 0ull) return S_OK;
        return QueueGpuWaitForFence(*dev, target, consumerQueue);
    }

    // Blocks CPU until the device's async COPY tile queue completes all submitted
    // mappings/unmaps. Intended for tests and explicit device flush/teardown only.
    HRESULT WaitForTileQueueIdle(ID3D12Device* device) noexcept
    {
        if (!device || reservedCreated_.load(std::memory_order_relaxed) == 0ull) return S_OK;
        std::shared_ptr<DeviceState> dev;
        const HRESULT match = FindDeviceState(device, dev);
        if (FAILED(match)) return match;
        if (!dev) return S_OK;
        std::lock_guard<std::mutex> lock(dev->mutex);
        if (!dev->tileFence || dev->tileFenceValue == 0ull) return S_OK;
        return WaitTileFenceLocked(*dev, dev->tileFenceValue);
    }

    HRESULT MapMipsForUpgrade(
        ID3D12Resource* res, UINT newBaseMip,
        UINT& outOldBaseMip, UINT64& outAddedBytes, bool& outNeedsUpload) noexcept
    {
        outOldBaseMip = 0u;
        outAddedBytes = 0ull;
        outNeedsUpload = false;
        auto tracked = LookupTracked(res);
        auto dev = tracked ? tracked->owner.lock() : nullptr;
        if (!dev) return S_FALSE;

        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> reclaimedKeepAlive;
        std::shared_ptr<ScarlettVramBudget> reclaimedBudget;
        UINT64 reclaimedAccountedBytes = 0ull;
        UINT64 added = 0ull;
        HRESULT result = S_OK;
        bool canceledOnly = false;
        {
            std::lock_guard<std::mutex> lock(dev->mutex);
            if (dev->textures.find(res) == dev->textures.end()) return S_FALSE;
            const UINT oldBase = tracked->mappedBaseMip;
            outOldBaseMip = oldBase;
            if (newBaseMip >= oldBase) return S_FALSE;

            if (tracked->pendingDemote) {
                for (size_t i = 0u; i < dev->pendingUnmaps.size(); ++i) {
                    auto& p = dev->pendingUnmaps[i];
                    if (p.resource.Get() == res && p.fromMip <= newBaseMip) {
                        const UINT restoredMip = p.fromMip;
                        const UINT64 restoredBytes = p.queuedBytes;
                        if (i + 1u < dev->pendingUnmaps.size()) p = std::move(dev->pendingUnmaps.back());
                        dev->pendingUnmaps.pop_back();
                        tracked->pendingDemote = false;
                        tracked->pendingDemoteAtomic.store(false, std::memory_order_release);
                        tracked->mappedBaseMip = restoredMip;
                        tracked->mappedBytes += restoredBytes;
                        tracked->mappedBaseMipAtomic.store(restoredMip, std::memory_order_release);
                        outAddedBytes = restoredBytes;
                        canceledOnly = true;
                        break;
                    }
                }
                if (!canceledOnly) {
                    FlushPendingUnmapsForResourceAsyncLocked(*dev, res, reclaimedKeepAlive, reclaimedAccountedBytes);
                }
            }
            if (!canceledOnly) {
                if (!EnsureTileQueueLocked(*dev)) {
                    result = E_FAIL;
                } else {
                    ReclaimCompletedTileFreesLocked(*dev, false, reclaimedAccountedBytes, reclaimedKeepAlive);
                    bool fail = false;
                    const UINT targetEnd = (std::min)(oldBase, tracked->tailBaseMip);
                    for (UINT m = newBaseMip; m < targetEnd && !fail; ++m) {
                        const UINT need = tracked->mipTilesPerSlice[m];
                        for (UINT s = 0u; s < tracked->slices && !fail; ++s) {
                            auto& dst = tracked->stdMipAllocs[size_t{m} * tracked->slices + s];
                            if (!dst.spans.empty()) continue;
                            fail = !AllocateAndMapSubresourceLocked(*dev, res, s * tracked->mipLevels + m, need, dst);
                            if (!fail) added += UINT64{need} * kTileBytes;
                        }
                    }
                    UINT64 mapFence = 0ull;
                    if (fail || FAILED(SignalTileQueueLocked(*dev, mapFence))) {
                        for (UINT m = newBaseMip; m < targetEnd; ++m) {
                            for (UINT s = 0u; s < tracked->slices; ++s) {
                                auto& dst = tracked->stdMipAllocs[size_t{m} * tracked->slices + s];
                                if (!dst.spans.empty()) {
                                    UnmapSubresourceLocked(*dev, res, s * tracked->mipLevels + m, dst.totalTiles);
                                }
                            }
                        }
                        (void)SignalAndWaitTileQueueLocked(*dev);
                        for (UINT m = newBaseMip; m < targetEnd; ++m) {
                            for (UINT s = 0u; s < tracked->slices; ++s) {
                                auto& dst = tracked->stdMipAllocs[size_t{m} * tracked->slices + s];
                                if (!dst.spans.empty()) FreeMipAllocLocked(*dev, dst);
                            }
                        }
                        PruneEmptyHeapsLocked(*dev, true);
                        result = E_OUTOFMEMORY;
                    } else {
                        tracked->pendingMapFence.store(mapFence, std::memory_order_release);
                        tracked->mappedBaseMip = newBaseMip;
                        tracked->mappedBytes += added;
                        outAddedBytes = added;
                        outNeedsUpload = true;
                    }
                }
            }
            if (reclaimedAccountedBytes > 0ull) reclaimedBudget = dev->lastBudgetWeak.lock();
        }
        reclaimedKeepAlive.clear();
        if (reclaimedAccountedBytes > 0ull) {
            SubAtomicSat(liveMappedBytes_, reclaimedAccountedBytes);
            SubAtomicSat(pendingDemoteBytes_, reclaimedAccountedBytes);
            unmappedBytesFreed_.fetch_add(reclaimedAccountedBytes, std::memory_order_relaxed);
            if (reclaimedBudget) reclaimedBudget->RecordSrvTextureFree(reclaimedAccountedBytes);
        }
        if (FAILED(result)) return result;
        if (canceledOnly) {
            SubAtomicSat(pendingDemoteBytes_, outAddedBytes);
        } else {
            liveMappedBytes_.fetch_add(added, std::memory_order_relaxed);
        }
        mipUpgrades_.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    }

    void CommitUpgradedLod(ID3D12Resource* res, UINT prevBaseMip, UINT newBaseMip) noexcept
    {
        if (!res) return;
        if (auto tracked = LookupTracked(res)) {
            tracked->mappedBaseMipAtomic.store(newBaseMip, std::memory_order_release);
        }
        ReservedTextureLodRegistry::Instance().NotifyMinLodChanged(res, prevBaseMip, newBaseMip);
    }

    bool DemoteTopMipsToTail(
        ID3D12Resource* res, UINT64 curFrame, UINT& outNewTailBaseMip, UINT64& outDemotedBytes) noexcept
    {
        outNewTailBaseMip = 0u;
        outDemotedBytes = 0ull;
        auto tracked = LookupTracked(res);
        auto dev = tracked ? tracked->owner.lock() : nullptr;
        if (!dev) return false;

        UINT prevBase = 0u, newBase = 0u;
        UINT64 queued = 0ull;
        {
            std::lock_guard<std::mutex> lock(dev->mutex);
            if (dev->textures.find(res) == dev->textures.end() ||
                tracked->pendingDemote || tracked->mappedBaseMip >= tracked->tailBaseMip) {
                return false;
            }
            prevBase = tracked->mappedBaseMip;
            newBase = tracked->tailBaseMip;
            for (UINT m = prevBase; m < newBase; ++m) {
                for (UINT s = 0u; s < tracked->slices; ++s) {
                    queued += UINT64{tracked->stdMipAllocs[size_t{m} * tracked->slices + s].totalTiles} * kTileBytes;
                }
            }
            if (queued == 0ull) return false;
            try {
                dev->pendingUnmaps.push_back(PendingUnmapItem{
                    res, tracked, prevBase, newBase, curFrame + kUnmapDelayFrames, queued});
            } catch (...) {
                return false;
            }
            tracked->pendingDemote = true;
            tracked->pendingDemoteAtomic.store(true, std::memory_order_release);
            tracked->mappedBaseMip = newBase;
            tracked->mappedBytes = (tracked->mappedBytes >= queued) ? (tracked->mappedBytes - queued) : tracked->tailBytes;
            tracked->mappedBaseMipAtomic.store(newBase, std::memory_order_release);
        }
        ReservedTextureLodRegistry::Instance().NotifyMinLodChanged(res, prevBase, newBase);
        topMipDemotions_.fetch_add(1ull, std::memory_order_relaxed);
        demotedBytesQueued_.fetch_add(queued, std::memory_order_relaxed);
        pendingDemoteBytes_.fetch_add(queued, std::memory_order_relaxed);
        outNewTailBaseMip = newBase;
        outDemotedBytes = queued;
        return true;
    }

    UINT64 DrainPendingUnmaps(
        ID3D12Device* device, UINT64 curFrame, bool forceImmediate,
        const std::shared_ptr<ScarlettVramBudget>& budget = nullptr) noexcept
    {
        if (!device || reservedCreated_.load(std::memory_order_relaxed) == 0ull) return 0ull;
        std::shared_ptr<DeviceState> dev;
        if (FAILED(FindDeviceState(device, dev))) return 0ull;
        if (!dev) return 0ull;
        UINT64 freed = 0ull;
        std::shared_ptr<ScarlettVramBudget> effectiveBudget = budget;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> keepAlive;
        {
            std::lock_guard<std::mutex> lock(dev->mutex);
            if (budget) dev->lastBudgetWeak = budget;
            else effectiveBudget = dev->lastBudgetWeak.lock();
            ReclaimCompletedTileFreesLocked(*dev, forceImmediate, freed, keepAlive);

            std::vector<PendingTileFree> newlyUnmapped;
            bool issued = false;
            size_t w = 0u;
            for (size_t i = 0u; i < dev->pendingUnmaps.size(); ++i) {
                auto& item = dev->pendingUnmaps[i];
                if (!forceImmediate && curFrame < item.readyFrame) {
                    if (w != i) dev->pendingUnmaps[w] = std::move(item);
                    ++w;
                    continue;
                }
                PendingTileFree tf{};
                if (UnmapAndDetachPendingItemLocked(*dev, item, tf, issued)) {
                    try { newlyUnmapped.push_back(std::move(tf)); } catch (...) {
                        // OOM fallback: wait synchronously so tile bits are never leaked.
                        (void)SignalAndWaitTileQueueLocked(*dev);
                        freed += FreeAllocVecLocked(*dev, tf.allocs);
                        try { keepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
                    }
                } else {
                    try { keepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
                }
            }
            dev->pendingUnmaps.resize(w);

            if (!newlyUnmapped.empty()) {
                UINT64 unmapFence = 0ull;
                bool completedNow = false;
                if (forceImmediate) {
                    if (issued) (void)SignalAndWaitTileQueueLocked(*dev);
                    completedNow = true;
                } else if (issued && SUCCEEDED(SignalTileQueueLocked(*dev, unmapFence))) {
                    const UINT64 done = dev->tileFence ? dev->tileFence->GetCompletedValue() : UINT64_MAX;
                    if (done != UINT64_MAX) UpdateCompletedFenceCache(*dev, done);
                    completedNow = (done == UINT64_MAX || done >= unmapFence);
                } else {
                    if (issued) (void)SignalAndWaitTileQueueLocked(*dev);
                    completedNow = true;
                }
                for (auto& tf : newlyUnmapped) {
                    if (completedNow) {
                        freed += FreeAllocVecLocked(*dev, tf.allocs);
                        try { keepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
                    } else {
                        tf.fenceValue = unmapFence;
                        try {
                            dev->pendingTileFrees.push_back(std::move(tf));
                        } catch (...) {
                            (void)WaitTileFenceLocked(*dev, unmapFence);
                            freed += FreeAllocVecLocked(*dev, tf.allocs);
                            try { keepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
                        }
                    }
                }
            }
            if (freed > 0ull || forceImmediate) PruneEmptyHeapsLocked(*dev, !forceImmediate);
        }
        keepAlive.clear();
        if (freed > 0ull) {
            SubAtomicSat(liveMappedBytes_, freed);
            SubAtomicSat(pendingDemoteBytes_, freed);
            unmappedBytesFreed_.fetch_add(freed, std::memory_order_relaxed);
            if (effectiveBudget) effectiveBudget->RecordSrvTextureFree(freed);
        }
        return freed;
    }

    UINT64 ReleaseTexture(
        ID3D12Resource* res,
        const std::shared_ptr<ScarlettVramBudget>& pendingUnmapBudget = nullptr) noexcept
    {
        if (!res || reservedCreated_.load(std::memory_order_relaxed) == 0ull) return 0ull;
        std::shared_ptr<TrackedTexture> tracked;
        {
            AcquireSRWLockExclusive(&indexLock_);
            if (const auto it = resourceToDevice_.find(res); it != resourceToDevice_.end()) {
                tracked = std::move(it->second);
                resourceToDevice_.erase(it);
            }
            ReleaseSRWLockExclusive(&indexLock_);
        }
        auto dev = tracked ? tracked->owner.lock() : nullptr;
        if (!dev) return 0ull;
        UINT64 pendingFreed = 0ull, liveFreed = 0ull, reclaimedExtra = 0ull;
        std::shared_ptr<ScarlettVramBudget> effectiveBudget = pendingUnmapBudget;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> keepAlive;
        {
            std::lock_guard<std::mutex> lock(dev->mutex);
            if (pendingUnmapBudget) dev->lastBudgetWeak = pendingUnmapBudget;
            else effectiveBudget = dev->lastBudgetWeak.lock();
            ReclaimCompletedTileFreesLocked(*dev, false, reclaimedExtra, keepAlive);

            // Detach any queued demote items for res (their tiles stay in stdMipAllocs
            // until UnmapAllSubresourcesLocked unmaps the entire texture below).
            size_t w = 0u;
            for (size_t i = 0u; i < dev->pendingUnmaps.size(); ++i) {
                auto& item = dev->pendingUnmaps[i];
                if (item.resource.Get() != res) {
                    if (w != i) dev->pendingUnmaps[w] = std::move(item);
                    ++w;
                    continue;
                }
                pendingFreed += item.queuedBytes;
                try { keepAlive.push_back(std::move(item.resource)); } catch (...) { item.resource.Reset(); }
            }
            dev->pendingUnmaps.resize(w);
            tracked->pendingDemote = false;
            tracked->pendingDemoteAtomic.store(false, std::memory_order_release);
            dev->textures.erase(res);

            PendingTileFree tf{};
            tf.accountOnComplete = false;
            tf.keepAlive = res;
            try { tf.allocs.reserve(tracked->stdMipAllocs.size() + tracked->tailAllocs.size()); } catch (...) {}
            const auto collectAllocs = [&](std::vector<SubresourceTileAlloc>& vec) noexcept {
                for (auto& a : vec) {
                    if (a.totalTiles == 0u) continue;
                    liveFreed += UINT64{a.totalTiles} * kTileBytes;
                    try { tf.allocs.push_back(std::move(a)); } catch (...) { FreeMipAllocLocked(*dev, a); }
                    a = {};
                }
            };
            bool issued = false;
            if (EnsureTileQueueLocked(*dev)) {
                UnmapAllSubresourcesLocked(*dev, res, *tracked);
                issued = true;
            }
            collectAllocs(tracked->stdMipAllocs);
            collectAllocs(tracked->tailAllocs);
            tf.bytes = liveFreed;

            // liveFreed covers all currently mapped tiles including any pending demote
            // mips (whose stdMipAllocs were not yet detached); split accurately.
            if (pendingFreed > liveFreed) pendingFreed = liveFreed;

            UINT64 unmapFence = 0ull;
            bool completedNow = true;
            if (issued && !tf.allocs.empty()) {
                if (SUCCEEDED(SignalTileQueueLocked(*dev, unmapFence))) {
                    const UINT64 done = dev->tileFence ? dev->tileFence->GetCompletedValue() : UINT64_MAX;
                    if (done != UINT64_MAX) UpdateCompletedFenceCache(*dev, done);
                    completedNow = (done == UINT64_MAX || done >= unmapFence);
                } else {
                    (void)SignalAndWaitTileQueueLocked(*dev);
                    completedNow = true;
                }
            }
            if (completedNow) {
                (void)FreeAllocVecLocked(*dev, tf.allocs);
                PruneEmptyHeapsLocked(*dev, true);
                try { keepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
            } else {
                tf.fenceValue = unmapFence;
                try {
                    dev->pendingTileFrees.push_back(std::move(tf));
                } catch (...) {
                    (void)WaitTileFenceLocked(*dev, unmapFence);
                    (void)FreeAllocVecLocked(*dev, tf.allocs);
                    PruneEmptyHeapsLocked(*dev, true);
                    try { keepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
                }
            }
        }
        keepAlive.clear();
        const UINT64 totalSub = liveFreed + reclaimedExtra;
        if (totalSub > 0ull) {
            SubAtomicSat(liveMappedBytes_, totalSub);
            unmappedBytesFreed_.fetch_add(totalSub, std::memory_order_relaxed);
        }
        if ((pendingFreed + reclaimedExtra) > 0ull) {
            SubAtomicSat(pendingDemoteBytes_, pendingFreed + reclaimedExtra);
            if (effectiveBudget) {
                effectiveBudget->RecordSrvTextureFree(pendingFreed + reclaimedExtra);
            }
        }
        return liveFreed;
    }

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device) return;
        Microsoft::WRL::ComPtr<IUnknown> identity;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()))) || !identity) return;
        std::shared_ptr<DeviceState> dev;
        {
            AcquireSRWLockExclusive(&devicesLock_);
            if (const auto it = devices_.find(identity.Get()); it != devices_.end()) {
                dev = std::move(it->second);
                devices_.erase(it);
            }
            ReleaseSRWLockExclusive(&devicesLock_);
        }
        if (!dev) return;
        {
            AcquireSRWLockExclusive(&indexLock_);
            for (auto it = resourceToDevice_.begin(); it != resourceToDevice_.end();) {
                if (!it->second || it->second->owner.lock() == dev) it = resourceToDevice_.erase(it);
                else ++it;
            }
            ReleaseSRWLockExclusive(&indexLock_);
        }
        UINT64 droppedHeap = 0ull, droppedMapped = 0ull, droppedPending = 0ull;
        {
            std::lock_guard<std::mutex> lock(dev->mutex);
            if (dev->tileFence && dev->tileFenceValue > 0ull) {
                (void)WaitTileFenceLocked(*dev, dev->tileFenceValue);
            }
            for (const auto& kv : dev->textures) if (kv.second) droppedMapped += kv.second->mappedBytes;
            for (auto& p : dev->pendingUnmaps) {
                droppedMapped += p.queuedBytes;
                droppedPending += p.queuedBytes;
                pool_core::SafeReleaseComOnTeardown(p.resource);
            }
            for (auto& tf : dev->pendingTileFrees) {
                if (tf.accountOnComplete) {
                    droppedMapped += tf.bytes;
                    droppedPending += tf.bytes;
                }
                pool_core::SafeReleaseComOnTeardown(tf.keepAlive);
            }
            dev->pendingTileFrees.clear();
            dev->pendingUnmaps.clear();
            dev->textures.clear();
            for (auto& h : dev->heaps) {
                if (h.heap) droppedHeap += UINT64{h.capacityTiles} * kTileBytes;
                pool_core::SafeReleaseComOnTeardown(h.heap);
            }
            dev->heaps.clear();
            for (auto& h : dev->tailHeaps) {
                if (h.heap) droppedHeap += UINT64{h.capacityTiles} * kTileBytes;
                pool_core::SafeReleaseComOnTeardown(h.heap);
            }
            dev->tailHeaps.clear();
            dev->neutralTiles.clear();
            pool_core::SafeReleaseComOnTeardown(dev->neutralTileHeap);
            pool_core::SafeReleaseComOnTeardown(dev->tileFence);
            pool_core::SafeReleaseComOnTeardown(dev->tileQueue);
            if (dev->tileEvent) { CloseHandle(dev->tileEvent); dev->tileEvent = nullptr; }
        }
        SubAtomicSat(liveHeapBytes_, droppedHeap);
        SubAtomicSat(liveMappedBytes_, droppedMapped);
        SubAtomicSat(pendingDemoteBytes_, droppedPending);
    }

    UINT64 LiveHeapCapacityBytes() const noexcept { return liveHeapBytes_.load(std::memory_order_acquire); }

    Stats SnapshotStats() const noexcept
    {
        return Stats{
            reservedCreated_.load(std::memory_order_relaxed), mipUpgrades_.load(std::memory_order_relaxed),
            topMipDemotions_.load(std::memory_order_relaxed), demotedBytesQueued_.load(std::memory_order_relaxed),
            unmappedBytesFreed_.load(std::memory_order_relaxed),
            liveHeapBytes_.load(std::memory_order_acquire), liveMappedBytes_.load(std::memory_order_acquire)};
    }

private:
    struct DeviceState;
    struct TileSpan { uint16_t startTile = 0u, tileCount = 0u; };
    struct SubresourceTileAlloc { uint32_t heapId = 0u; UINT totalTiles = 0u; std::vector<TileSpan> spans; };
    struct TileHeapSlab {
        uint32_t heapId = 0u;
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        std::array<uint64_t, 4u> usedBits{};
        UINT capacityTiles = kTilesPerHeap;
        UINT freeTiles = kTilesPerHeap;
    };
    struct TrackedTexture {
        std::weak_ptr<DeviceState> owner;
        UINT mipLevels = 0u, slices = 0u, tailBaseMip = 0u, mappedBaseMip = 0u;
        UINT neutralTileIdx = UINT_MAX;
        std::atomic<UINT> mappedBaseMipAtomic{0u};
        std::atomic<UINT64> pendingMapFence{0ull};
        std::atomic<bool> pendingDemoteAtomic{false};
        bool pendingDemote = false;
        UINT64 mappedBytes = 0ull, tailBytes = 0ull;
        std::vector<UINT> mipTilesPerSlice;
        std::vector<SubresourceTileAlloc> stdMipAllocs, tailAllocs;
    };
    static constexpr UINT kMaxNeutralTileSlots = 32u;
    struct NeutralTileEntry {
        DXGI_FORMAT normFmt = DXGI_FORMAT_UNKNOWN;
        UINT tileIdx = 0u;
        UINT tileW = 0u;
        UINT tileH = 0u;
    };
    struct PendingUnmapItem {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::shared_ptr<TrackedTexture> tracked;
        UINT fromMip = 0u, toMip = 0u;
        UINT64 readyFrame = 0ull, queuedBytes = 0ull;
    };
    struct PendingTileFree {
        UINT64 fenceValue = 0ull;
        UINT64 bytes = 0ull;
        bool accountOnComplete = true;
        std::vector<SubresourceTileAlloc> allocs;
        Microsoft::WRL::ComPtr<ID3D12Resource> keepAlive;
    };
    struct DeviceState {
        ID3D12Device* device = nullptr;
        bool supported = false;
        std::mutex mutex;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> tileQueue;
        Microsoft::WRL::ComPtr<ID3D12Fence> tileFence;
        HANDLE tileEvent = nullptr;
        UINT64 tileFenceValue = 0ull;
        std::atomic<UINT64> latestSignaledFence{0ull};
        std::atomic<UINT64> completedFenceCache{0ull};
        uint32_t nextHeapId = 1u;
        std::vector<TileHeapSlab> heaps;
        std::vector<TileHeapSlab> tailHeaps;
        Microsoft::WRL::ComPtr<ID3D12Heap> neutralTileHeap;
        std::vector<NeutralTileEntry> neutralTiles;
        std::unordered_map<const ID3D12Resource*, std::shared_ptr<TrackedTexture>> textures;
        std::vector<PendingUnmapItem> pendingUnmaps;
        std::vector<PendingTileFree> pendingTileFrees;
        std::weak_ptr<ScarlettVramBudget> lastBudgetWeak;
    };

    UmaReservedTilePool() noexcept = default;

    static void SubAtomicSat(std::atomic<UINT64>& target, UINT64 delta) noexcept
    {
        if (delta == 0ull) return;
        UINT64 cur = target.load(std::memory_order_relaxed);
        while (!target.compare_exchange_weak(
            cur, (cur > delta) ? (cur - delta) : 0ull, std::memory_order_acq_rel, std::memory_order_relaxed)) {}
    }

    static void UpdateCompletedFenceCache(DeviceState& dev, UINT64 completed) noexcept
    {
        UINT64 cur = dev.completedFenceCache.load(std::memory_order_relaxed);
        while (completed > cur &&
               !dev.completedFenceCache.compare_exchange_weak(
                   cur, completed, std::memory_order_release, std::memory_order_relaxed)) {}
    }

    std::shared_ptr<TrackedTexture> LookupTracked(const ID3D12Resource* res) const noexcept
    {
        if (!res || reservedCreated_.load(std::memory_order_relaxed) == 0ull) return nullptr;
        AcquireSRWLockShared(&indexLock_);
        std::shared_ptr<TrackedTexture> out;
        if (const auto it = resourceToDevice_.find(res); it != resourceToDevice_.end()) out = it->second;
        ReleaseSRWLockShared(&indexLock_);
        return out;
    }

    std::shared_ptr<DeviceState> FindDeviceState(const IUnknown* identity) const noexcept
    {
        AcquireSRWLockShared(&devicesLock_);
        std::shared_ptr<DeviceState> found;
        if (const auto it = devices_.find(identity); it != devices_.end()) found = it->second;
        ReleaseSRWLockShared(&devicesLock_);
        return found;
    }

    HRESULT FindDeviceState(ID3D12Device* device, std::shared_ptr<DeviceState>& out) const noexcept
    {
        Microsoft::WRL::ComPtr<IUnknown> identity;
        const HRESULT hr = device->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()));
        if (FAILED(hr)) return hr;
        if (!identity) return E_UNEXPECTED;
        out = FindDeviceState(identity.Get());
        return out ? S_OK : S_FALSE;
    }

    std::shared_ptr<DeviceState> GetOrCreateDeviceState(ID3D12Device* device) noexcept
    {
        // A queue can return a different interface pointer for the same COM device.
        // Key registration by its canonical identity so submission never allocates
        // a snapshot just to search the other registered devices.
        Microsoft::WRL::ComPtr<IUnknown> identity;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()))) || !identity) return nullptr;
        if (auto existing = FindDeviceState(identity.Get())) return existing;
        D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
        const bool ok = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) &&
                        opts.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2;
        std::shared_ptr<DeviceState> result;
        try {
            auto created = std::make_shared<DeviceState>();
            created->device = device;
            created->supported = ok;
            // ReleaseForDevice unregisters this identity before the owning device dies.
            SrwExclusiveGuard lock(devicesLock_);
            result = devices_.try_emplace(identity.Get(), std::move(created)).first->second;
        } catch (...) {
            return nullptr;
        }
        return result;
    }

    static HRESULT QueueGpuWaitForFence(
        DeviceState& dev, UINT64 target, ID3D12CommandQueue* consumerQueue) noexcept
    {
        if (target == 0ull || !consumerQueue) return S_OK;
        if (target <= dev.completedFenceCache.load(std::memory_order_acquire)) return S_OK;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> tileQueue;
        Microsoft::WRL::ComPtr<ID3D12Fence> tileFence;
        {
            std::lock_guard<std::mutex> lock(dev.mutex);
            tileQueue = dev.tileQueue;
            tileFence = dev.tileFence;
        }
        if (!tileQueue || !tileFence || consumerQueue == tileQueue.Get()) return S_OK;
        const UINT64 done = tileFence->GetCompletedValue();
        if (done != UINT64_MAX) {
            UpdateCompletedFenceCache(dev, done);
            if (done >= target) return S_OK;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> consumerDev;
        const HRESULT hr = consumerQueue->GetDevice(IID_PPV_ARGS(consumerDev.GetAddressOf()));
        if (FAILED(hr)) return hr;
        if (!consumerDev) return E_UNEXPECTED;
        const HRESULT match = CheckFenceDeviceIdentity(consumerDev.Get(), dev.device);
        if (match != S_OK) return match;
        if (done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        return consumerQueue->Wait(tileFence.Get(), target);
    }

    static bool EnsureTileQueueLocked(DeviceState& dev) noexcept
    {
        if (dev.tileQueue && dev.tileFence && dev.tileEvent) return true;
        if (!dev.device) return false;
        D3D12_COMMAND_QUEUE_DESC qd{
            D3D12_COMMAND_LIST_TYPE_COPY, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        if (FAILED(dev.device->CreateCommandQueue(&qd, IID_PPV_ARGS(dev.tileQueue.GetAddressOf()))) || !dev.tileQueue) {
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(dev.device->CreateCommandQueue(&qd, IID_PPV_ARGS(dev.tileQueue.GetAddressOf()))) || !dev.tileQueue) {
                return false;
            }
        }
        if (FAILED(dev.device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(dev.tileFence.GetAddressOf()))) || !dev.tileFence) {
            dev.tileQueue.Reset();
            return false;
        }
        dev.tileEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!dev.tileEvent) { dev.tileFence.Reset(); dev.tileQueue.Reset(); return false; }
        return true;
    }

    static HRESULT SignalTileQueueLocked(DeviceState& dev, UINT64& outFenceVal) noexcept
    {
        outFenceVal = 0ull;
        if (!dev.tileQueue || !dev.tileFence) return E_UNEXPECTED;
        const UINT64 target = ++dev.tileFenceValue;
        const HRESULT hr = dev.tileQueue->Signal(dev.tileFence.Get(), target);
        if (FAILED(hr)) return hr;
        dev.latestSignaledFence.store(target, std::memory_order_release);
        if (const auto notify = Instance().asyncSubmitNotifyFn_.load(std::memory_order_acquire)) {
            notify();
        }
        outFenceVal = target;
        return S_OK;
    }

    static HRESULT WaitTileFenceLocked(DeviceState& dev, UINT64 target) noexcept
    {
        if (target == 0ull) return S_OK;
        if (!dev.tileFence || !dev.tileEvent) return E_UNEXPECTED;
        UINT64 done = dev.tileFence->GetCompletedValue();
        if (done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        UpdateCompletedFenceCache(dev, done);
        if (done >= target) return S_OK;
        const HRESULT hr = dev.tileFence->SetEventOnCompletion(target, dev.tileEvent);
        if (FAILED(hr)) return hr;
        if (WaitForSingleObject(dev.tileEvent, 5000u) != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        done = dev.tileFence->GetCompletedValue();
        if (done == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        UpdateCompletedFenceCache(dev, done);
        return S_OK;
    }

    static HRESULT SignalAndWaitTileQueueLocked(DeviceState& dev) noexcept
    {
        UINT64 target = 0ull;
        const HRESULT hr = SignalTileQueueLocked(dev, target);
        return FAILED(hr) ? hr : WaitTileFenceLocked(dev, target);
    }

    static void ReclaimCompletedTileFreesLocked(
        DeviceState& dev, bool forceImmediate, UINT64& outAccountedFreed,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outKeepAlive) noexcept
    {
        if (dev.pendingTileFrees.empty()) return;
        UINT64 done = 0ull;
        if (forceImmediate) {
            UINT64 maxFence = 0ull;
            for (const auto& tf : dev.pendingTileFrees) maxFence = (std::max)(maxFence, tf.fenceValue);
            (void)WaitTileFenceLocked(dev, maxFence);
            done = UINT64_MAX;
        } else if (dev.tileFence) {
            done = dev.tileFence->GetCompletedValue();
            if (done != UINT64_MAX) UpdateCompletedFenceCache(dev, done);
        } else {
            done = UINT64_MAX;
        }
        size_t w = 0u;
        for (size_t i = 0u; i < dev.pendingTileFrees.size(); ++i) {
            auto& tf = dev.pendingTileFrees[i];
            if (!forceImmediate && done != UINT64_MAX && done < tf.fenceValue) {
                if (w != i) dev.pendingTileFrees[w] = std::move(tf);
                ++w;
                continue;
            }
            const UINT64 freedNow = FreeAllocVecLocked(dev, tf.allocs);
            if (tf.accountOnComplete) outAccountedFreed += freedNow;
            if (tf.keepAlive) {
                try { outKeepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
            }
        }
        dev.pendingTileFrees.resize(w);
    }

    TileHeapSlab* FindOrCreateHeapWithFreeTilesLocked(
        DeviceState& dev, UINT neededTiles, bool isTail) noexcept
    {
        if (neededTiles == 0u || neededTiles > kTilesPerHeap) return nullptr;
        const bool useTailPool = isTail && neededTiles <= kTailTilesPerHeap;
        auto& pool = useTailPool ? dev.tailHeaps : dev.heaps;
        const UINT slabTiles = useTailPool ? kTailTilesPerHeap : kTilesPerHeap;
        const UINT64 slabBytes = useTailPool ? kTailTileHeapBytes : kTileHeapBytes;
        TileHeapSlab* best = nullptr;
        for (auto& s : pool) {
            if (s.heap && s.freeTiles >= neededTiles && (!best || s.freeTiles < best->freeTiles)) best = &s;
        }
        if (best) return best;
        D3D12_HEAP_DESC hd{};
        hd.SizeInBytes = slabBytes;
        hd.Properties = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        if (FAILED(dev.device->CreateHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()))) || !heap) return nullptr;
        try {
            pool.push_back(TileHeapSlab{dev.nextHeapId++, std::move(heap), {}, slabTiles, slabTiles});
        } catch (...) {
            return nullptr;
        }
        liveHeapBytes_.fetch_add(slabBytes, std::memory_order_acq_rel);
        return &pool.back();
    }

    bool AllocateAndMapSubresourceLocked(
        DeviceState& dev, ID3D12Resource* res, UINT sub, UINT neededTiles,
        SubresourceTileAlloc& outAlloc, bool isTail = false) noexcept
    {
        outAlloc = {};
        TileHeapSlab* slab = FindOrCreateHeapWithFreeTilesLocked(dev, neededTiles, isTail);
        if (!slab || !slab->heap) return false;
        const UINT wordCount = (slab->capacityTiles + 63u) / 64u;
        std::vector<TileSpan> spans;
        UINT rem = neededTiles;
        for (UINT w = 0u; w < wordCount && w < 4u && rem > 0u; ++w) {
            uint64_t freeMask = ~slab->usedBits[w];
            while (freeMask != 0ull && rem > 0u) {
                const UINT bit = static_cast<UINT>(std::countr_zero(freeMask));
                const UINT take = (std::min)(rem, static_cast<UINT>(std::countr_one(freeMask >> bit)));
                const uint64_t mask = (take >= 64u) ? ~0ull : (((uint64_t{1} << take) - 1ull) << bit);
                slab->usedBits[w] |= mask;
                freeMask &= ~mask;
                rem -= take;
                const uint16_t start = static_cast<uint16_t>((w << 6u) + bit);
                if (!spans.empty() && static_cast<UINT>(spans.back().startTile) + spans.back().tileCount == start) {
                    spans.back().tileCount = static_cast<uint16_t>(spans.back().tileCount + take);
                } else {
                    try { spans.push_back(TileSpan{start, static_cast<uint16_t>(take)}); } catch (...) {
                        slab->usedBits[w] &= ~mask;
                        for (const auto& sp : spans) ReleaseSpanBitsLocked(*slab, sp);
                        return false;
                    }
                }
            }
        }
        if (rem != 0u) {
            for (const auto& sp : spans) ReleaseSpanBitsLocked(*slab, sp);
            return false;
        }
        std::vector<D3D12_TILE_RANGE_FLAGS> flags;
        std::vector<UINT> offsets, counts;
        try {
            flags.assign(spans.size(), D3D12_TILE_RANGE_FLAG_NONE);
            offsets.reserve(spans.size());
            counts.reserve(spans.size());
            for (const auto& sp : spans) { offsets.push_back(sp.startTile); counts.push_back(sp.tileCount); }
        } catch (...) {
            for (const auto& sp : spans) ReleaseSpanBitsLocked(*slab, sp);
            return false;
        }
        slab->freeTiles -= neededTiles;
        const D3D12_TILED_RESOURCE_COORDINATE coord{0u, 0u, 0u, sub};
        const D3D12_TILE_REGION_SIZE region{neededTiles, FALSE, 0u, 0u, 0u};
        dev.tileQueue->UpdateTileMappings(
            res, 1u, &coord, &region, slab->heap.Get(),
            static_cast<UINT>(spans.size()), flags.data(), offsets.data(), counts.data(), D3D12_TILE_MAPPING_FLAG_NONE);
        outAlloc = SubresourceTileAlloc{slab->heapId, neededTiles, std::move(spans)};
        return true;
    }

    static void ReleaseSpanBitsLocked(TileHeapSlab& slab, const TileSpan& sp) noexcept
    {
        for (UINT pos = sp.startTile, rem = sp.tileCount; rem > 0u;) {
            const UINT w = pos >> 6u, bit = pos & 63u, take = (std::min)(rem, 64u - bit);
            const uint64_t mask = (take >= 64u) ? ~0ull : (((uint64_t{1} << take) - 1ull) << bit);
            if (w < 4u) slab.usedBits[w] &= ~mask;
            pos += take;
            rem -= take;
        }
    }

    static void FreeMipAllocLocked(DeviceState& dev, SubresourceTileAlloc& alloc) noexcept
    {
        if (!alloc.spans.empty() && alloc.heapId != 0u) {
            auto releaseFrom = [&](std::vector<TileHeapSlab>& pool) noexcept -> bool {
                for (auto& slab : pool) {
                    if (slab.heapId == alloc.heapId) {
                        for (const auto& sp : alloc.spans) ReleaseSpanBitsLocked(slab, sp);
                        slab.freeTiles = (std::min)(slab.capacityTiles, slab.freeTiles + alloc.totalTiles);
                        return true;
                    }
                }
                return false;
            };
            if (!releaseFrom(dev.heaps)) {
                static_cast<void>(releaseFrom(dev.tailHeaps));
            }
        }
        alloc = {};
    }

    static UINT64 FreeAllocVecLocked(DeviceState& dev, std::vector<SubresourceTileAlloc>& vec) noexcept
    {
        UINT64 freed = 0ull;
        for (auto& a : vec) { freed += UINT64{a.totalTiles} * kTileBytes; FreeMipAllocLocked(dev, a); }
        vec.clear();
        return freed;
    }

    static void UnmapSubresourceLocked(DeviceState& dev, ID3D12Resource* res, UINT sub, UINT tiles) noexcept
    {
        if (!dev.tileQueue || !res || tiles == 0u) return;
        const D3D12_TILED_RESOURCE_COORDINATE coord{0u, 0u, 0u, sub};
        const D3D12_TILE_REGION_SIZE region{tiles, FALSE, 0u, 0u, 0u};
        const D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NULL;
        dev.tileQueue->UpdateTileMappings(res, 1u, &coord, &region, nullptr, 1u, &flag, nullptr, &tiles, D3D12_TILE_MAPPING_FLAG_NONE);
    }

    static DXGI_FORMAT StripSrgbForTileResourceFormat(DXGI_FORMAT fmt) noexcept
    {
        switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_BC1_UNORM_SRGB:      return DXGI_FORMAT_BC1_UNORM;
        case DXGI_FORMAT_BC2_UNORM_SRGB:      return DXGI_FORMAT_BC2_UNORM;
        case DXGI_FORMAT_BC3_UNORM_SRGB:      return DXGI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_BC7_UNORM_SRGB:      return DXGI_FORMAT_BC7_UNORM;
        default: return fmt;
        }
    }

    static constexpr std::array<uint8_t, 16u> MakeNeutralTileBc7Block(uint32_t rgb7) noexcept
    {
        std::array<uint8_t, 16u> out{};
        UINT bitPos = 0u;
        const auto writeBits = [&](uint32_t value, UINT count) noexcept {
            for (UINT i = 0u; i < count; ++i, ++bitPos) {
                if ((value >> i) & 1u) {
                    out[bitPos >> 3u] = static_cast<uint8_t>(out[bitPos >> 3u] | (1u << (bitPos & 7u)));
                }
            }
        };
        writeBits(0x40u, 7u);
        writeBits(rgb7, 7u); writeBits(rgb7, 7u);
        writeBits(rgb7, 7u); writeBits(rgb7, 7u);
        writeBits(rgb7, 7u); writeBits(rgb7, 7u);
        writeBits(0u, 7u);   writeBits(0u, 7u);
        writeBits(0u, 1u);   writeBits(0u, 1u);
        return out;
    }

    static bool FillNeutralTileBlockBytes(
        DXGI_FORMAT normFmt, std::byte outBlock[16], UINT& outBlockBytes, UINT& outBlockDim) noexcept
    {
        outBlockBytes = 0u;
        outBlockDim = 1u;
        std::memset(outBlock, 0, 16u);
        static constexpr uint8_t kBc1Gray[8u] = {0x10u, 0x84u, 0xEFu, 0x7Bu, 0xAAu, 0xAAu, 0xAAu, 0xAAu};
        static constexpr uint8_t kBc1SrgbGray[8u] = {0xF7u, 0xBDu, 0xD7u, 0xBDu, 0xAAu, 0xAAu, 0xAAu, 0xAAu};
        static constexpr uint8_t kBc4Gray[8u] = {0x80u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        static constexpr auto kBc7Gray = MakeNeutralTileBc7Block(64u);
        static constexpr auto kBc7SrgbGray = MakeNeutralTileBc7Block(94u);
        switch (normFmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM: {
            static constexpr uint8_t kRgba8[4u] = {0x80u, 0x80u, 0x80u, 0x00u};
            std::memcpy(outBlock, kRgba8, 4u);
            outBlockBytes = 4u;
            return true;
        }
        case DXGI_FORMAT_B8G8R8X8_UNORM: {
            static constexpr uint8_t kBgrx8[4u] = {0x80u, 0x80u, 0x80u, 0xFFu};
            std::memcpy(outBlock, kBgrx8, 4u);
            outBlockBytes = 4u;
            return true;
        }
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: {
            static constexpr uint8_t kRgba8Srgb[4u] = {0xBCu, 0xBCu, 0xBCu, 0x00u};
            std::memcpy(outBlock, kRgba8Srgb, 4u);
            outBlockBytes = 4u;
            return true;
        }
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: {
            static constexpr uint8_t kBgrx8Srgb[4u] = {0xBCu, 0xBCu, 0xBCu, 0xFFu};
            std::memcpy(outBlock, kBgrx8Srgb, 4u);
            outBlockBytes = 4u;
            return true;
        }
        case DXGI_FORMAT_R8G8_UNORM: {
            static constexpr uint8_t kRg8[2u] = {0x80u, 0x80u};
            std::memcpy(outBlock, kRg8, 2u);
            outBlockBytes = 2u;
            return true;
        }
        case DXGI_FORMAT_R8_UNORM:
            outBlock[0] = std::byte{0x80u};
            outBlockBytes = 1u;
            return true;
        case DXGI_FORMAT_R10G10B10A2_UNORM: {
            const uint32_t packed = (512u << 20u) | (512u << 10u) | 512u;
            std::memcpy(outBlock, &packed, 4u);
            outBlockBytes = 4u;
            return true;
        }
        case DXGI_FORMAT_R16G16B16A16_UNORM: {
            static constexpr uint16_t kRgba16[4u] = {0x8000u, 0x8000u, 0x8000u, 0x0000u};
            std::memcpy(outBlock, kRgba16, 8u);
            outBlockBytes = 8u;
            return true;
        }
        case DXGI_FORMAT_R16G16_UNORM: {
            static constexpr uint16_t kRg16[2u] = {0x8000u, 0x8000u};
            std::memcpy(outBlock, kRg16, 4u);
            outBlockBytes = 4u;
            return true;
        }
        case DXGI_FORMAT_R16_UNORM: {
            const uint16_t r16 = 0x8000u;
            std::memcpy(outBlock, &r16, 2u);
            outBlockBytes = 2u;
            return true;
        }
        case DXGI_FORMAT_BC1_UNORM:
            std::memcpy(outBlock, kBc1Gray, 8u);
            outBlockBytes = 8u;
            outBlockDim = 4u;
            return true;
        case DXGI_FORMAT_BC1_UNORM_SRGB:
            std::memcpy(outBlock, kBc1SrgbGray, 8u);
            outBlockBytes = 8u;
            outBlockDim = 4u;
            return true;
        case DXGI_FORMAT_BC2_UNORM:
            std::memset(outBlock, 0x00, 8u);
            std::memcpy(outBlock + 8u, kBc1Gray, 8u);
            outBlockBytes = 16u;
            outBlockDim = 4u;
            return true;
        case DXGI_FORMAT_BC2_UNORM_SRGB:
            std::memset(outBlock, 0x00, 8u);
            std::memcpy(outBlock + 8u, kBc1SrgbGray, 8u);
            outBlockBytes = 16u;
            outBlockDim = 4u;
            return true;
        case DXGI_FORMAT_BC3_UNORM: {
            static constexpr uint8_t kBc3AlphaZero[8u] = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
            std::memcpy(outBlock, kBc3AlphaZero, 8u);
            std::memcpy(outBlock + 8u, kBc1Gray, 8u);
            outBlockBytes = 16u;
            outBlockDim = 4u;
            return true;
        }
        case DXGI_FORMAT_BC3_UNORM_SRGB: {
            static constexpr uint8_t kBc3AlphaZero[8u] = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
            std::memcpy(outBlock, kBc3AlphaZero, 8u);
            std::memcpy(outBlock + 8u, kBc1SrgbGray, 8u);
            outBlockBytes = 16u;
            outBlockDim = 4u;
            return true;
        }
        case DXGI_FORMAT_BC4_UNORM:
            std::memcpy(outBlock, kBc4Gray, 8u);
            outBlockBytes = 8u;
            outBlockDim = 4u;
            return true;
        case DXGI_FORMAT_BC5_UNORM:
            std::memcpy(outBlock, kBc4Gray, 8u);
            std::memcpy(outBlock + 8u, kBc4Gray, 8u);
            outBlockBytes = 16u;
            outBlockDim = 4u;
            return true;
        case DXGI_FORMAT_BC7_UNORM:
            std::memcpy(outBlock, kBc7Gray.data(), 16u);
            outBlockBytes = 16u;
            outBlockDim = 4u;
            return true;
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            std::memcpy(outBlock, kBc7SrgbGray.data(), 16u);
            outBlockBytes = 16u;
            outBlockDim = 4u;
            return true;
        default:
            return false;
        }
    }

    static bool EnsureNeutralTileLocked(
        DeviceState& dev, DXGI_FORMAT concreteFmt, const D3D12_TILE_SHAPE& shape, UINT& outTileIdx) noexcept
    {
        outTileIdx = UINT_MAX;
        if (!dev.device || !dev.tileQueue ||
            shape.WidthInTexels == 0u || shape.HeightInTexels == 0u || shape.DepthInTexels != 1u) {
            return false;
        }
        // Keep _UNORM_SRGB distinct from _UNORM so sRGB-sampled reserved top mips
        // receive sRGB-encoded mid-gray (~188..189 -> linear ~0.50) rather than 0x80 (-> 0.216).
        const DXGI_FORMAT normFmt = concreteFmt;
        for (const auto& e : dev.neutralTiles) {
            if (e.normFmt == normFmt && e.tileW == shape.WidthInTexels && e.tileH == shape.HeightInTexels) {
                outTileIdx = e.tileIdx;
                return true;
            }
        }
        if (dev.neutralTiles.size() >= kMaxNeutralTileSlots) {
            return false;
        }
        std::byte block[16u]{};
        UINT blockBytes = 0u, blockDim = 1u;
        if (!FillNeutralTileBlockBytes(normFmt, block, blockBytes, blockDim)) {
            return false;
        }
        if (!dev.neutralTileHeap) {
            const D3D12_HEAP_DESC hd{
                kTileBytes * UINT64{kMaxNeutralTileSlots},
                {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u},
                kTileBytes,
                D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
            if (FAILED(dev.device->CreateHeap(&hd, IID_PPV_ARGS(dev.neutralTileHeap.GetAddressOf()))) ||
                !dev.neutralTileHeap) {
                return false;
            }
        }
        D3D12_RESOURCE_DESC hDesc{};
        hDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        hDesc.Alignment = 0ull;
        hDesc.Width = shape.WidthInTexels;
        hDesc.Height = shape.HeightInTexels;
        hDesc.DepthOrArraySize = 1u;
        hDesc.MipLevels = 1u;
        hDesc.Format = StripSrgbForTileResourceFormat(normFmt);
        hDesc.SampleDesc = {1u, 0u};
        hDesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        hDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        Microsoft::WRL::ComPtr<ID3D12Resource> helperTex;
        if (FAILED(dev.device->CreateReservedResource(
                &hDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(helperTex.GetAddressOf()))) ||
            !helperTex) {
            return false;
        }
        UINT hTotalTiles = 0u, hSubCount = 1u;
        D3D12_PACKED_MIP_INFO hPacked{};
        D3D12_TILE_SHAPE hShape{};
        D3D12_SUBRESOURCE_TILING hSub{};
        dev.device->GetResourceTiling(helperTex.Get(), &hTotalTiles, &hPacked, &hShape, &hSubCount, 0u, &hSub);
        if (hTotalTiles != 1u) {
            return false;
        }
        const UINT slot = static_cast<UINT>(dev.neutralTiles.size());
        const D3D12_TILED_RESOURCE_COORDINATE hCoord{0u, 0u, 0u, 0u};
        const D3D12_TILE_REGION_SIZE hRegion{1u, FALSE, 0u, 0u, 0u};
        const D3D12_TILE_RANGE_FLAGS mapFlag = D3D12_TILE_RANGE_FLAG_NONE;
        const UINT oneTile = 1u;
        dev.tileQueue->UpdateTileMappings(
            helperTex.Get(), 1u, &hCoord, &hRegion, dev.neutralTileHeap.Get(),
            1u, &mapFlag, &slot, &oneTile, D3D12_TILE_MAPPING_FLAG_NONE);

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT numRows = 0u;
        UINT64 totalUpBytes = 0ull;
        dev.device->GetCopyableFootprints(&hDesc, 0u, 1u, 0ull, &fp, &numRows, nullptr, &totalUpBytes);
        if (totalUpBytes == 0ull || totalUpBytes == UINT64_MAX || numRows == 0u) {
            const D3D12_TILE_RANGE_FLAGS nullFlag = D3D12_TILE_RANGE_FLAG_NULL;
            dev.tileQueue->UpdateTileMappings(
                helperTex.Get(), 1u, &hCoord, &hRegion, nullptr, 1u, &nullFlag, nullptr, &oneTile,
                D3D12_TILE_MAPPING_FLAG_NONE);
            (void)SignalAndWaitTileQueueLocked(dev);
            return false;
        }
        const D3D12_HEAP_PROPERTIES upHeap{
            D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC upDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, totalUpBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3D12Resource> upBuf;
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        if (FAILED(dev.device->CreateCommittedResource(
                &upHeap, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(upBuf.GetAddressOf()))) || !upBuf ||
            FAILED(upBuf->Map(0u, &noRead, &mapped)) || !mapped) {
            const D3D12_TILE_RANGE_FLAGS nullFlag = D3D12_TILE_RANGE_FLAG_NULL;
            dev.tileQueue->UpdateTileMappings(
                helperTex.Get(), 1u, &hCoord, &hRegion, nullptr, 1u, &nullFlag, nullptr, &oneTile,
                D3D12_TILE_MAPPING_FLAG_NONE);
            (void)SignalAndWaitTileQueueLocked(dev);
            return false;
        }
        auto* dst = static_cast<std::byte*>(mapped);
        const UINT blocksPerRow = (shape.WidthInTexels + blockDim - 1u) / blockDim;
        for (UINT r = 0u; r < numRows; ++r) {
            std::byte* rowPtr = dst + fp.Offset + UINT64{r} * fp.Footprint.RowPitch;
            for (UINT c = 0u; c < blocksPerRow; ++c) {
                std::memcpy(rowPtr + UINT64{c} * blockBytes, block, blockBytes);
            }
        }
        const D3D12_RANGE written{0u, static_cast<SIZE_T>(totalUpBytes)};
        upBuf->Unmap(0u, &written);

        const D3D12_COMMAND_LIST_TYPE listType = dev.tileQueue->GetDesc().Type;
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        bool copiedOk = false;
        if (SUCCEEDED(dev.device->CreateCommandAllocator(listType, IID_PPV_ARGS(alloc.GetAddressOf()))) && alloc &&
            SUCCEEDED(dev.device->CreateCommandList(0u, listType, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) && list) {
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = upBuf.Get();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = helperTex.Get();
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = 0u;
            list->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
            if (SUCCEEDED(list->Close())) {
                ID3D12CommandList* cls[] = {list.Get()};
                dev.tileQueue->ExecuteCommandLists(1u, cls);
                copiedOk = true;
            }
        }
        const D3D12_TILE_RANGE_FLAGS nullFlag = D3D12_TILE_RANGE_FLAG_NULL;
        dev.tileQueue->UpdateTileMappings(
            helperTex.Get(), 1u, &hCoord, &hRegion, nullptr, 1u, &nullFlag, nullptr, &oneTile,
            D3D12_TILE_MAPPING_FLAG_NONE);
        const bool waitedOk = SUCCEEDED(SignalAndWaitTileQueueLocked(dev));
        if (!copiedOk || !waitedOk) {
            return false;
        }
        try {
            dev.neutralTiles.push_back(NeutralTileEntry{normFmt, slot, shape.WidthInTexels, shape.HeightInTexels});
        } catch (...) {
            return false;
        }
        outTileIdx = slot;
        return true;
    }

    static void MapNeutralTileRangeLocked(
        DeviceState& dev, ID3D12Resource* res, const TrackedTexture& t,
        UINT fromMip, UINT toMip, UINT neutralTileIdx) noexcept
    {
        if (!dev.tileQueue || !dev.neutralTileHeap || !res ||
            fromMip >= toMip || neutralTileIdx >= kMaxNeutralTileSlots) return;
        std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords;
        std::vector<D3D12_TILE_REGION_SIZE> regions;
        UINT total = 0u;
        for (UINT m = fromMip; m < toMip && m < t.tailBaseMip; ++m) {
            const UINT tiles = t.mipTilesPerSlice[m];
            if (tiles == 0u) continue;
            for (UINT s = 0u; s < t.slices; ++s) {
                try {
                    coords.push_back(D3D12_TILED_RESOURCE_COORDINATE{0u, 0u, 0u, s * t.mipLevels + m});
                    regions.push_back(D3D12_TILE_REGION_SIZE{tiles, FALSE, 0u, 0u, 0u});
                    total += tiles;
                } catch (...) {
                    return;
                }
            }
        }
        if (coords.empty() || total == 0u) return;
        const D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE;
        dev.tileQueue->UpdateTileMappings(
            res, static_cast<UINT>(coords.size()), coords.data(), regions.data(),
            dev.neutralTileHeap.Get(), 1u, &flag, &neutralTileIdx, &total,
            D3D12_TILE_MAPPING_FLAG_NONE);
    }

    static void UnmapMipRangeLocked(
        DeviceState& dev, ID3D12Resource* res, const TrackedTexture& t, UINT fromMip, UINT toMip) noexcept
    {
        if (!dev.tileQueue || !res || fromMip >= toMip) return;
        std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords;
        std::vector<D3D12_TILE_REGION_SIZE> regions;
        UINT total = 0u;
        for (UINT m = fromMip; m < toMip && m < t.tailBaseMip; ++m) {
            for (UINT s = 0u; s < t.slices; ++s) {
                const auto& a = t.stdMipAllocs[size_t{m} * t.slices + s];
                if (a.totalTiles == 0u) continue;
                try {
                    coords.push_back(D3D12_TILED_RESOURCE_COORDINATE{0u, 0u, 0u, s * t.mipLevels + m});
                    regions.push_back(D3D12_TILE_REGION_SIZE{a.totalTiles, FALSE, 0u, 0u, 0u});
                    total += a.totalTiles;
                } catch (...) { break; }
            }
        }
        if (coords.empty() || total == 0u) return;
        const D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NULL;
        dev.tileQueue->UpdateTileMappings(
            res, static_cast<UINT>(coords.size()), coords.data(), regions.data(),
            nullptr, 1u, &flag, nullptr, &total, D3D12_TILE_MAPPING_FLAG_NONE);
    }

    static void UnmapAllSubresourcesLocked(DeviceState& dev, ID3D12Resource* res, const TrackedTexture& t) noexcept
    {
        UnmapMipRangeLocked(dev, res, t, 0u, t.tailBaseMip);
        for (UINT s = 0u; s < t.slices; ++s) {
            if (t.tailAllocs[s].totalTiles > 0u) {
                UnmapSubresourceLocked(dev, res, s * t.mipLevels + t.tailBaseMip, t.tailAllocs[s].totalTiles);
            }
        }
    }

    static bool UnmapAndDetachPendingItemLocked(
        DeviceState& dev, PendingUnmapItem& item, PendingTileFree& outFree, bool& issuedAny) noexcept
    {
        outFree = {};
        outFree.accountOnComplete = true;
        if (item.resource && item.tracked && EnsureTileQueueLocked(dev)) {
            if (item.tracked->neutralTileIdx != UINT_MAX && dev.neutralTileHeap) {
                MapNeutralTileRangeLocked(
                    dev, item.resource.Get(), *item.tracked, item.fromMip, item.toMip,
                    item.tracked->neutralTileIdx);
            } else {
                UnmapMipRangeLocked(dev, item.resource.Get(), *item.tracked, item.fromMip, item.toMip);
            }
            issuedAny = true;
        }
        if (item.tracked) {
            for (UINT m = item.fromMip; m < item.toMip && m < item.tracked->tailBaseMip; ++m) {
                for (UINT s = 0u; s < item.tracked->slices; ++s) {
                    auto& a = item.tracked->stdMipAllocs[size_t{m} * item.tracked->slices + s];
                    if (a.totalTiles == 0u) continue;
                    outFree.bytes += UINT64{a.totalTiles} * kTileBytes;
                    try { outFree.allocs.push_back(std::move(a)); } catch (...) { FreeMipAllocLocked(dev, a); }
                    a = {};
                }
            }
            item.tracked->pendingDemote = false;
            item.tracked->pendingDemoteAtomic.store(false, std::memory_order_release);
        }
        outFree.keepAlive = std::move(item.resource);
        return !outFree.allocs.empty();
    }

    static void FlushPendingUnmapsForResourceAsyncLocked(
        DeviceState& dev, const ID3D12Resource* res,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outKeepAlive,
        UINT64& outImmediateFreed) noexcept
    {
        bool issued = false;
        std::vector<PendingTileFree> detached;
        size_t w = 0u;
        for (size_t i = 0u; i < dev.pendingUnmaps.size(); ++i) {
            auto& item = dev.pendingUnmaps[i];
            if (item.resource.Get() != res) {
                if (w != i) dev.pendingUnmaps[w] = std::move(item);
                ++w;
                continue;
            }
            PendingTileFree tf{};
            if (UnmapAndDetachPendingItemLocked(dev, item, tf, issued)) {
                try { detached.push_back(std::move(tf)); } catch (...) {
                    (void)SignalAndWaitTileQueueLocked(dev);
                    outImmediateFreed += FreeAllocVecLocked(dev, tf.allocs);
                    try { outKeepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
                }
            } else {
                try { outKeepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
            }
        }
        dev.pendingUnmaps.resize(w);
        if (detached.empty()) return;
        UINT64 unmapFence = 0ull;
        if (issued && SUCCEEDED(SignalTileQueueLocked(dev, unmapFence))) {
            for (auto& tf : detached) {
                tf.fenceValue = unmapFence;
                try {
                    dev.pendingTileFrees.push_back(std::move(tf));
                } catch (...) {
                    (void)WaitTileFenceLocked(dev, unmapFence);
                    outImmediateFreed += FreeAllocVecLocked(dev, tf.allocs);
                    try { outKeepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
                }
            }
        } else {
            if (issued) (void)SignalAndWaitTileQueueLocked(dev);
            for (auto& tf : detached) {
                outImmediateFreed += FreeAllocVecLocked(dev, tf.allocs);
                try { outKeepAlive.push_back(std::move(tf.keepAlive)); } catch (...) { tf.keepAlive.Reset(); }
            }
        }
    }

    void PruneEmptyHeapsLocked(DeviceState& dev, bool keepOne) noexcept
    {
        UINT64 dropped = 0ull;
        auto prunePool = [&](std::vector<TileHeapSlab>& pool) noexcept {
            UINT kept = 0u;
            size_t w = 0u;
            for (size_t i = 0u; i < pool.size(); ++i) {
                auto& slab = pool[i];
                if (slab.freeTiles == slab.capacityTiles) {
                    if (keepOne && kept == 0u) ++kept;
                    else {
                        if (slab.heap) dropped += UINT64{slab.capacityTiles} * kTileBytes;
                        slab.heap.Reset();
                        continue;
                    }
                }
                if (w != i) pool[w] = std::move(slab);
                ++w;
            }
            pool.resize(w);
        };
        prunePool(dev.heaps);
        prunePool(dev.tailHeaps);
        if (dropped > 0ull) SubAtomicSat(liveHeapBytes_, dropped);
    }

    mutable SRWLOCK devicesLock_ = SRWLOCK_INIT;
    std::unordered_map<const IUnknown*, std::shared_ptr<DeviceState>> devices_;
    mutable SRWLOCK indexLock_ = SRWLOCK_INIT;
    std::unordered_map<const ID3D12Resource*, std::shared_ptr<TrackedTexture>> resourceToDevice_;
    std::atomic<UINT64> reservedCreated_{0ull}, mipUpgrades_{0ull}, topMipDemotions_{0ull};
    std::atomic<UINT64> demotedBytesQueued_{0ull}, unmappedBytesFreed_{0ull};
    std::atomic<UINT64> liveHeapBytes_{0ull}, liveMappedBytes_{0ull};
    std::atomic<UINT64> pendingDemoteBytes_{0ull};
    std::atomic<AuxiliaryQueueWaitFn> auxQueueWaitFn_{nullptr};
    std::atomic<AsyncSubmitNotifyFn> asyncSubmitNotifyFn_{nullptr};
};

} // namespace pc_compat::srv_backing
