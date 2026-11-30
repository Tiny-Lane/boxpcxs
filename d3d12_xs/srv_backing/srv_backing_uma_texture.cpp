#include "../scarlett_srv_backing.h"

namespace pc_compat {

namespace {

constexpr std::array<UINT64, 5u> kPostUploadRecheckDelays = {4ull, 12ull, 40ull, 120ull, 400ull};

inline bool IsPoolBStreamingAddress(UINT64 titleAddr) noexcept
{
    return titleAddr >= 0x067FFF0000ull && titleAddr < 0x0C7FFF0000ull;
}

// Builds UmaTextureMeta aligned to the allocated mip range. For mip-clamped resources
// (allocatedBaseMip > 0), backingBytes is clamped to heldBytes and scarlettDesc.Width is
// cleared (preserving Flags) so SyncTranslatedTableUmaTextures still updates recency/LRU
// without hashing or uploading unowned top mip pages that may alias neighboring textures.
inline ScarlettSrvBackingResolver::UmaTextureMeta MakeUmaTextureMeta(
    UINT64 titleAddr,
    UINT64 fullTotalBytes,
    UINT64 heldBytes,
    UINT allocatedBaseMip,
    const D3D12_RESOURCE_DESC& resolvedScarlettDesc) noexcept
{
    ScarlettSrvBackingResolver::UmaTextureMeta meta{};
    meta.titleAddress = titleAddr;
    meta.backingBytes = (allocatedBaseMip > 0u && heldBytes > 0ull) ? heldBytes : fullTotalBytes;
    meta.scarlettDesc = resolvedScarlettDesc;
    if (allocatedBaseMip > 0u) {
        meta.scarlettDesc.Width = 0ull;
    }
    return meta;
}

inline void ShiftSrvDescMinLodClamp(
    D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc,
    UINT baseMipOffset) noexcept
{
    if (baseMipOffset == 0u) {
        return;
    }
    const float shift = static_cast<float>(baseMipOffset);
    auto clampLod = [shift](float& v) noexcept {
        v = (v > shift) ? (v - shift) : 0.0f;
    };
    switch (srvDesc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        clampLod(srvDesc.Texture1D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        clampLod(srvDesc.Texture1DArray.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        clampLod(srvDesc.Texture2D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        clampLod(srvDesc.Texture2DArray.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        clampLod(srvDesc.Texture3D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        clampLod(srvDesc.TextureCube.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        clampLod(srvDesc.TextureCubeArray.ResourceMinLODClamp);
        break;
    default:
        break;
    }
}

} // namespace

UINT64 ScarlettSrvBackingResolver::TrimUmaTexturesTo(UINT64 targetBytes) noexcept
{
    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    TextureBytesChangedFn bytesChangedFn = nullptr;
    void* bytesChangedCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    UINT64 evictedBytes = 0ull;
    UINT64 newLiveBytes = 0ull;
    UINT64 droppedTexBytes = 0ull;
    UINT64 droppedBufBytes = 0ull;
    const bool flush = targetBytes == 0ull;
    if (!flush && (LiveUmaTextureBytes() <= targetBytes ||
        !srv_backing::PlacedUmaTextureHeapPool::Instance().TryAcquireColdTrimSlot(device_.Get()))) {
        return 0ull;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        bytesChangedFn = textureBytesChangedFn_;
        bytesChangedCtx = textureBytesChangedCtx_;
        budget = vramBudget_;

        const auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
        const UINT64 curFrame = recency.CurrentFrame();
        const bool useRecencyGuard = !flush && curFrame != 0ull;
        UINT64 evictionLimit = UINT64_MAX;
        if (!flush) {
            const auto stats = budget ? budget->SnapshotStats() : ScarlettVramBudget::Stats{};
            const UINT64 referenceBudget = stats.dxgiLocalBudgetBytes > 0ull
                ? stats.dxgiLocalBudgetBytes : stats.targetL1Bytes;
            const UINT64 baseFloor = budget
                ? budget->ComputeSrvWorkingSetFloorBytes()
                : (stats.isUma ? ScarlettVramBudget::kUmaSrvMinCapBytes
                               : ScarlettVramBudget::kDiscreteSrvMinCapBytes);
            // Use the live budget's existing minimum under severe pressure and
            // retain up to one eighth of the local budget when headroom permits.
            const UINT64 otherLocalBytes = stats.dxgiLocalUsageBytes > stats.liveSrvTexL1Bytes
                ? stats.dxgiLocalUsageBytes - stats.liveSrvTexL1Bytes : 0ull;
            const UINT64 textureRoom = referenceBudget > otherLocalBytes
                ? referenceBudget - otherLocalBytes : 0ull;
            const UINT64 floor = referenceBudget > 0ull
                ? (std::min)(referenceBudget / 8ull, (std::max)(baseFloor, textureRoom))
                : (budget ? baseFloor : 0ull);
            const UINT64 keepBytes = (std::max)(targetBytes, floor);
            const UINT64 eligibleBytes = umaTextureBytes_ > keepBytes ? umaTextureBytes_ - keepBytes : 0ull;
            evictionLimit = (std::min)(eligibleBytes, ScarlettVramBudget::kColdTrimHighPressureStepBytes);
        }

        auto evictTailOnce = [&](const auto& vit) noexcept {
            const UmaTextureKey victimKey = umaTextureLru_.back();
            umaTextureLru_.pop_back();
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
                    srv_backing::UmaTextureShardedReadCache::Instance().EraseIfMatch(victimLk, victimRes.Get());
                    srv_backing::UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
                        umaTextureResolverEpoch_.load(std::memory_order_relaxed), victimRes.Get());
                    srv_backing::UmaTextureCoherencyCache::Instance().Erase(victimRes.Get());
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(victimRes.Get());
                    uma_upload::NotifySubresourceDedupInvalidated(victimRes.Get());
                    umaTexturesByNative_.erase(victimRes.Get());
                    umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                    umaTextureEvictions_.fetch_add(1u, std::memory_order_relaxed);
                    if (evictionFn) {
                        try {
                            evictedKeepAlive.push_back(victimRes);
                        } catch (...) {
                        }
                    }
                    // Pressure trims bypass the resurrection cache. Existing command-list
                    // and fence references still own resources needed by queued GPU work.
                    RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/true,
                                         &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                }
            }
        };

        constexpr size_t kMaxPressureCandidates = 4096u;
        size_t passRemaining = flush ? umaTextureLru_.size()
            : (std::min)(umaTextureLru_.size(), kMaxPressureCandidates);
        while (passRemaining > 0u && evictedBytes < evictionLimit) {
            --passRemaining;
            const auto vit = umaTextures_.find(umaTextureLru_.back());
            if (vit != umaTextures_.end() && !flush &&
                (vit->second.bytes > evictionLimit - evictedBytes ||
                 (useRecencyGuard && recency.IsRecentlyTouched(
                     vit->second.resource.Get(), curFrame,
                     srv_backing::UmaTextureRecencyTracker::kDefaultRecencyWindowFrames)))) {
                umaTextureLru_.splice(
                    umaTextureLru_.begin(), umaTextureLru_, std::prev(umaTextureLru_.end()));
                continue;
            }
            evictTailOnce(vit);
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
    if (flush) {
        srv_backing::DeferredTextureReclaimPool::Instance().DrainForOwner(
            this, droppedRetired, droppedTexBytes);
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

UINT64 ScarlettSrvBackingResolver::DrainRetiredResources() noexcept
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

ScarlettSrvBackingResolver::~ScarlettSrvBackingResolver() noexcept
{
    srv_backing::CpuUmaPurgeRegistry::Instance().Unregister(this);
    srv_backing::StreamingRecheckResolverRegistry::Instance().Unregister(this);
    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByOwner(this);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        textureEvictionFn_ = nullptr;
        textureEvictionCtx_ = nullptr;
        textureBytesChangedFn_ = nullptr;
        textureBytesChangedCtx_ = nullptr;
    }
    Clear();
}

void ScarlettSrvBackingResolver::Clear() noexcept
{
    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByOwner(this);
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

HRESULT ScarlettSrvBackingResolver::CreateUmaTextureWithOomRetry(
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
    const auto reclaimForOom = [&](UINT64 requestedBytes) noexcept {
        // Release already-retired allocations before choosing any live victims.
        const UINT64 drained = DrainRetiredResources();
        constexpr UINT64 kMaxStep = ScarlettVramBudget::kColdTrimHighPressureStepBytes;
        const UINT64 reclaimGoal = (std::min)(requestedBytes, kMaxStep);
        if (drained >= reclaimGoal) {
            return drained > 0ull;
        }
        const UINT64 step = reclaimGoal - drained;
        const UINT64 liveBytes = LiveUmaTextureBytes();
        const UINT64 target = liveBytes > step ? liveBytes - step : 1ull;
        const UINT64 evicted = TrimUmaTexturesTo(target);
        if (evicted > 0ull) {
            DrainRetiredResources();
        }
        return evicted > 0ull || drained > 0ull;
    };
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
                didOomTrim = true;
                if (reclaimForOom(srv_backing::kPlacedUmaPoolHeapBytes)) {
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

        if (!didOomTrim && pool.TryAcquirePanicTrimSlot(device_.Get())) {
            const UINT64 requestedBytes = precomputedAllocInfo
                ? precomputedAllocInfo->SizeInBytes : srv_backing::kPlacedUmaPoolHeapBytes;
            if (reclaimForOom(requestedBytes)) {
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

void ScarlettSrvBackingResolver::InsertOrReuseUmaTexture(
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
                            srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(victimRes.Get());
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
    srv_backing::StreamingRecheckResolverRegistry::Instance().Register(
        this,
        [](void* owner,
           UINT64 curFrameIndex,
           UINT64 curXmemGen,
           UINT64 nowMs,
           std::vector<UINT64>& outRebindTitleVas,
           srv_backing::StreamingRecheckTelemetry& outTelemetry) noexcept {
            auto* self = static_cast<ScarlettSrvBackingResolver*>(owner);
            if (!self || !self->device_ ||
                srv_backing::PlacedUmaTextureHeapPool::Instance().IsDeviceRemoved(self->device_.Get())) {
                return;
            }
            auto& xcrdapiTracker = srv_backing::XcrdapiDirtyRangeTracker::Instance();
            xcrdapiTracker.DrainThrottled();
            const uint64_t curXcrdapiEpoch = xcrdapiTracker.CurrentEpoch();

            constexpr size_t kMaxProbesPerPresent = 256u;
            constexpr size_t kMaxUpgradesPerPresent = 32u;
            constexpr UINT64 kMaxRecheckBudgetMs = 6ull;
            constexpr UINT64 kFallbackReprobeIntervalMs = 100ull;

            std::vector<srv_backing::StreamingRecheckEntry> batch;
            srv_backing::UmaStreamingRecheckRegistry::Instance().CollectBatch(
                self, kMaxProbesPerPresent, batch);
            if (batch.empty()) {
                return;
            }

            const UINT64 effectiveFrame = (curFrameIndex != 0ull)
                ? curFrameIndex
                : srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
            const UINT64 startMs = (nowMs != 0ull) ? nowMs : ::GetTickCount64();
            size_t upgradesDone = 0u;

            for (const auto& entry : batch) {
                const UINT64 curMs = ::GetTickCount64();
                if (upgradesDone >= kMaxUpgradesPerPresent ||
                    (curMs >= startMs && (curMs - startMs) >= kMaxRecheckBudgetMs)) {
                    break;
                }
                srv_backing::UmaTextureCoherencyEntry cohEntry{};
                if (!srv_backing::UmaTextureCoherencyCache::Instance().Lookup(
                        entry.resource, cohEntry) ||
                    cohEntry.totalBytes == 0ull || cohEntry.titleAddr == 0ull) {
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                    continue;
                }
                Microsoft::WRL::ComPtr<ID3D12Resource> cachedTexRef;
                if (!srv_backing::UmaTextureShardedReadCache::Instance().Lookup(
                        entry.lookupKey, cachedTexRef) ||
                    cachedTexRef.Get() != entry.resource) {
                    cachedTexRef.Reset();
                    const UmaTextureKey key{
                        entry.lookupKey.address, entry.lookupKey.dimension,
                        entry.lookupKey.width, entry.lookupKey.height,
                        entry.lookupKey.depthOrArray, entry.lookupKey.mipLevels,
                        entry.lookupKey.createFormat, entry.lookupKey.scarlettFormat,
                        entry.lookupKey.layout};
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    const auto it = self->umaTextures_.find(key);
                    if (it != self->umaTextures_.end() && it->second.resource.Get() == entry.resource) {
                        cachedTexRef = it->second.resource;
                    }
                }
                if (!cachedTexRef || cachedTexRef.Get() != entry.resource) {
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                    continue;
                }
                const UINT targetBaseMip = (std::min)(entry.minResidentMip, cohEntry.wantedBaseMip);
                const bool targetSatisfied =
                    cohEntry.uploaded &&
                    cohEntry.allocatedBaseMip <= targetBaseMip &&
                    cohEntry.minUploadedMip <= targetBaseMip;
                if (targetSatisfied && !entry.postUploadWatch) {
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                    continue;
                }
                const UINT64 heldSpanBytes =
                    (cohEntry.heldBytes > 0ull)
                        ? cohEntry.heldBytes
                        : ((entry.heldBytes > 0ull) ? entry.heldBytes : entry.totalBytes);
                const UINT64 dirtyProbeBytes =
                    (cohEntry.allocatedBaseMip > targetBaseMip) ? entry.totalBytes : heldSpanBytes;
                if (targetSatisfied && entry.postUploadWatch) {
                    if (effectiveFrame != 0ull && entry.nextRecheckFrame != 0ull &&
                        effectiveFrame < entry.nextRecheckFrame) {
                        continue;
                    }
                    const bool watchDirty =
                        xcrdapiTracker.WasRangeWrittenSince(
                            entry.titleAddr, heldSpanBytes, entry.lastProbedXcrdapiEpoch) ||
                        (entry.aliasAddr != 0ull && entry.aliasAddr != entry.titleAddr &&
                         xcrdapiTracker.WasRangeWrittenSince(
                             entry.aliasAddr, heldSpanBytes, entry.lastProbedXcrdapiEpoch));
                    if (!watchDirty) {
                        const UINT8 nextLooks = static_cast<UINT8>(entry.recheckLooks + 1u);
                        if (nextLooks >= kPostUploadRecheckDelays.size()) {
                            srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                        } else {
                            const UINT64 nextFrame = (effectiveFrame != 0ull)
                                ? (effectiveFrame + kPostUploadRecheckDelays[nextLooks])
                                : 0ull;
                            srv_backing::UmaStreamingRecheckRegistry::Instance().AdvancePostUploadWatch(
                                entry.resource, nextLooks, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                        }
                        continue;
                    }
                }
                const bool xcrdapiDirty =
                    xcrdapiTracker.WasRangeWrittenSince(
                        entry.titleAddr, dirtyProbeBytes, entry.lastProbedXcrdapiEpoch) ||
                    (entry.aliasAddr != 0ull && entry.aliasAddr != entry.titleAddr &&
                     xcrdapiTracker.WasRangeWrittenSince(
                         entry.aliasAddr, dirtyProbeBytes, entry.lastProbedXcrdapiEpoch));
                const bool xmemChanged =
                    (curXmemGen != 0ull && curXmemGen != entry.lastProbedXmemGen);
                const bool fallbackElapsed =
                    (entry.lastProbedTickMs == 0ull ||
                     curMs >= entry.lastProbedTickMs + kFallbackReprobeIntervalMs);
                if (!targetSatisfied && !xcrdapiDirty && !xmemChanged && !fallbackElapsed) {
                    continue;
                }

                ++outTelemetry.checks;
                srv_backing::UmaStreamingRecheckRegistry::Instance().UpdateProbedState(
                    entry.resource, curXcrdapiEpoch, curXmemGen, curMs);

                ScarlettTextureLayout fullLayout{};
                if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, fullLayout) != S_OK) {
                    continue;
                }
                const D3D12_RESOURCE_DIMENSION expectedDim =
                    static_cast<D3D12_RESOURCE_DIMENSION>(entry.lookupKey.dimension);
                const UINT64 resWidth = static_cast<UINT64>(entry.lookupKey.width);
                const UINT resHeight = entry.lookupKey.height;
                const UINT16 resDepthOrArray = entry.lookupKey.depthOrArray;
                const UINT16 effectiveMips = entry.lookupKey.mipLevels;
                const DXGI_FORMAT createFmt = static_cast<DXGI_FORMAT>(entry.lookupKey.createFormat);

                UINT newBaseMip = cohEntry.allocatedBaseMip;
                UINT64 newResolvedVa = cohEntry.titleAddr;
                bool newAnyMapped = false;
                UINT64 newHeldBytes = heldSpanBytes;
                srv_backing::ProbeMipOnDemandActiveBase(
                    fullLayout, expectedDim, resWidth, resHeight, entry.isBcCreateFmt,
                    cohEntry.titleAddr, targetBaseMip,
                    newBaseMip, newResolvedVa, newAnyMapped, &newHeldBytes);
                if (!newAnyMapped) {
                    continue;
                }

                UploadTextureFn upFn = nullptr;
                void* upCtx = nullptr;
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    upFn = self->uploadTextureFn_;
                    upCtx = self->uploadTextureCtx_;
                }
                if (!upFn) {
                    continue;
                }

                auto uploadAtBaseMip = [&](
                    ID3D12Resource& dstTex,
                    UINT allocBaseMip,
                    UINT64 srcBaseVa,
                    bool skipZero) noexcept -> HRESULT {
                    if (allocBaseMip == 0u) {
                        if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
                            return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
                                dstTex,
                                cohEntry.resolvedScarlettDesc,
                                reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)),
                                D3D12_RESOURCE_STATE_COMMON,
                                skipZero, &fullLayout);
                        }
                        return upFn(
                            upCtx,
                            *self->device_.Get(),
                            dstTex,
                            cohEntry.resolvedScarlettDesc,
                            reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)));
                    }
                    ScarlettTextureLayout clampedUploadLayout{};
                    if (!MakeMipClampedScarlettLayout(fullLayout, allocBaseMip, clampedUploadLayout)) {
                        return E_FAIL;
                    }
                    const D3D12_RESOURCE_DESC clampedScarlettDesc =
                        MakeMipClampedScarlettDesc(cohEntry.resolvedScarlettDesc, allocBaseMip);
                    if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
                        return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
                            dstTex,
                            clampedScarlettDesc,
                            reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)),
                            D3D12_RESOURCE_STATE_COMMON,
                            skipZero,
                            &clampedUploadLayout);
                    }
                    return E_NOTIMPL;
                };

                if (cohEntry.allocatedBaseMip > 0u && newBaseMip < cohEntry.allocatedBaseMip) {
                    // Do not replace a visible coarse texture with newly-mapped but still
                    // all-zero fine mip pages before DirectStorage writes pixel data.
                    if (cohEntry.uploaded &&
                        !srv_backing::HasNonZeroBytesInMipRange(
                            fullLayout, newResolvedVa, newBaseMip, cohEntry.allocatedBaseMip)) {
                        continue;
                    }
                    D3D12_RESOURCE_DESC fullNativeDesc{};
                    fullNativeDesc.Dimension = expectedDim;
                    fullNativeDesc.Alignment = 0ull;
                    fullNativeDesc.Width = resWidth;
                    fullNativeDesc.Height = resHeight;
                    fullNativeDesc.DepthOrArraySize = resDepthOrArray;
                    fullNativeDesc.MipLevels = effectiveMips;
                    fullNativeDesc.Format = createFmt;
                    fullNativeDesc.SampleDesc = {1u, 0u};
                    fullNativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                    fullNativeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
                    const D3D12_RESOURCE_DESC upgradedDesc =
                        MakeMipClampedScarlettDesc(fullNativeDesc, newBaseMip);
                    const D3D12_RESOURCE_ALLOCATION_INFO upAllocInfo =
                        self->device_->GetResourceAllocationInfo(0u, 1u, &upgradedDesc);
                    if (upAllocInfo.SizeInBytes == UINT64_MAX || upAllocInfo.SizeInBytes == 0ull) {
                        continue;
                    }
                    const UINT64 upVramBytes = upAllocInfo.SizeInBytes;
                    const UINT64 maxTotalTexBytes =
                        self->maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
                    if (upVramBytes > kMaxSingleUmaTextureBytes || upVramBytes > maxTotalTexBytes) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<ID3D12Resource> upgradedTex;
                    bool upNeedsZeroClear = false;
                    bool upFromDeadPool = false;
                    UINT64 revivedDeadBytes = 0ull;
                    if (srv_backing::DeferredTextureReclaimPool::Instance().TryReviveByNativeDesc(
                            self, self->device_.Get(), upgradedDesc, upgradedTex, revivedDeadBytes) &&
                        upgradedTex) {
                        uma_upload::NotifySubresourceDedupInvalidated(upgradedTex.Get());
                        upNeedsZeroClear = true;
                        upFromDeadPool = true;
                    } else {
                        static_cast<void>(self->CreateUmaTextureWithOomRetry(
                            upgradedDesc, upgradedTex, &upAllocInfo, false, &upNeedsZeroClear));
                    }
                    if (!upgradedTex) {
                        continue;
                    }
                    HRESULT upHr = uploadAtBaseMip(
                        *upgradedTex.Get(), newBaseMip, newResolvedVa, !upNeedsZeroClear);
                    if (upNeedsZeroClear && upHr == S_FALSE) {
                        upHr = uploadAtBaseMip(
                            *upgradedTex.Get(), newBaseMip, newResolvedVa, false);
                    }
                    if (SUCCEEDED(upHr) && (!cohEntry.uploaded || upHr == S_OK)) {
                        const UINT64 resolverEpoch =
                            self->umaTextureResolverEpoch_.load(std::memory_order_acquire);
                        Microsoft::WRL::ComPtr<srv_backing::UmaTextureSidecarHook> sidecar;
                        sidecar.Attach(new (std::nothrow) srv_backing::UmaTextureSidecarHook(
                            entry.lookupKey, resolverEpoch, upgradedTex.Get()));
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
                        const UmaTextureKey key{
                            entry.lookupKey.address, entry.lookupKey.dimension,
                            entry.lookupKey.width, entry.lookupKey.height,
                            entry.lookupKey.depthOrArray, entry.lookupKey.mipLevels,
                            entry.lookupKey.createFormat, entry.lookupKey.scarlettFormat,
                            entry.lookupKey.layout};
                        {
                            std::lock_guard<std::mutex> lock(self->mutex_);
                            evictFn = self->textureEvictionFn_;
                            evictCtx = self->textureEvictionCtx_;
                            upBudget = self->vramBudget_;
                            deadCapBytes = srv_backing::DeferredTextureReclaimPool::ComputeCapBytesForSrvBudget(
                                self->maxTotalUmaTextureBytes_.load(std::memory_order_relaxed));
                            const auto it = self->umaTextures_.find(key);
                            if (it != self->umaTextures_.end() && it->second.resource.Get() == entry.resource) {
                                oldVramBytes = it->second.bytes;
                                displacedOld = std::move(it->second.resource);
                                it->second.resource = upgradedTex;
                                it->second.bytes = upVramBytes;
                                self->umaTextureBytes_ = (self->umaTextureBytes_ >= oldVramBytes)
                                    ? (self->umaTextureBytes_ - oldVramBytes + upVramBytes)
                                    : upVramBytes;
                                if (it->second.pinned) {
                                    self->pinnedUmaTextureBytes_ = (self->pinnedUmaTextureBytes_ >= oldVramBytes)
                                        ? (self->pinnedUmaTextureBytes_ - oldVramBytes + upVramBytes)
                                        : upVramBytes;
                                }
                                const UmaTextureMeta upMeta = MakeUmaTextureMeta(
                                    cohEntry.titleAddr,
                                    static_cast<UINT64>(fullLayout.totalSizeBytes),
                                    newHeldBytes,
                                    newBaseMip,
                                    cohEntry.resolvedScarlettDesc);
                                self->umaTexturesByNative_.erase(entry.resource);
                                try {
                                    self->umaTexturesByNative_[upgradedTex.Get()] = upMeta;
                                } catch (...) {
                                }
                                if (sidecarOk) {
                                    srv_backing::UmaTextureShardedReadCache::Instance().Insert(
                                        entry.lookupKey, upgradedTex.Get());
                                    srv_backing::UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
                                        resolverEpoch, entry.resource);
                                    srv_backing::UmaTextureMetaByNativeCache::Instance().Insert(
                                        resolverEpoch, upgradedTex.Get(), upMeta);
                                }
                                srv_backing::UmaTextureCoherencyCache::Instance().Erase(entry.resource);
                                self->liveUmaTextureBytes_.store(
                                    self->umaTextureBytes_, std::memory_order_release);
                                self->liveCommittedUmaTextureBytes_.store(
                                    self->umaTextureBytes_ + self->retiredTextureBytes_,
                                    std::memory_order_relaxed);
                                self->umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                                swapped = true;
                            }
                        }
                        if (swapped) {
                            srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                            srv_backing::UmaTextureCoherencyEntry newCoh = cohEntry;
                            newCoh.allocatedBaseMip = newBaseMip;
                            newCoh.minUploadedMip = newBaseMip;
                            newCoh.uploaded = (upHr == S_OK);
                            newCoh.hasDigest = false;
                            newCoh.lastCheckedFrame = effectiveFrame;
                            newCoh.xcrdapiWriteEpoch = curXcrdapiEpoch;
                            newCoh.lastCheckedXmemGen = curXmemGen;
                            newCoh.wantedBaseMip = targetBaseMip;
                            newCoh.heldBytes = newHeldBytes;
                            srv_backing::UmaTextureCoherencyCache::Instance().Upsert(
                                upgradedTex.Get(), newCoh);
                            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(
                                upgradedTex.Get());
                            const bool stillNeedsUpgrade = (newBaseMip > targetBaseMip || upHr != S_OK);
                            if (stillNeedsUpgrade || IsPoolBStreamingAddress(cohEntry.titleAddr)) {
                                srv_backing::StreamingRecheckEntry nextEntry = entry;
                                nextEntry.resource = upgradedTex.Get();
                                nextEntry.minResidentMip = targetBaseMip;
                                nextEntry.allocatedBaseMip = newBaseMip;
                                nextEntry.heldBytes = newHeldBytes;
                                nextEntry.lastProbedXcrdapiEpoch = curXcrdapiEpoch;
                                nextEntry.lastProbedXmemGen = curXmemGen;
                                nextEntry.lastProbedTickMs = curMs;
                                nextEntry.postUploadWatch = !stillNeedsUpgrade;
                                nextEntry.recheckLooks = 0u;
                                nextEntry.nextRecheckFrame = (!stillNeedsUpgrade && effectiveFrame != 0ull)
                                    ? (effectiveFrame + kPostUploadRecheckDelays[0])
                                    : 0ull;
                                srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                                    nextEntry);
                            }
                            if (evictFn && displacedOld) {
                                evictFn(evictCtx, displacedOld.Get());
                            }
                            try {
                                outRebindTitleVas.push_back(cohEntry.titleAddr);
                                if (entry.aliasAddr != 0ull && entry.aliasAddr != cohEntry.titleAddr) {
                                    outRebindTitleVas.push_back(entry.aliasAddr);
                                }
                            } catch (...) {
                            }
                            std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedDead;
                            UINT64 droppedDeadBytes = 0ull;
                            if (displacedOld) {
                                uma_upload::NotifySubresourceDedupInvalidated(displacedOld.Get());
                                srv_backing::DeferredTextureReclaimPool::DeadTextureEntry dead{};
                                dead.owner = self;
                                dead.device = self->device_.Get();
                                dead.lookupKey = entry.lookupKey;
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
                            if (upHr == S_OK) {
                                ++outTelemetry.upgrades;
                                ++upgradesDone;
                            }
                            continue;
                        }
                    }
                    if (upFromDeadPool && upVramBytes > 0ull) {
                        std::shared_ptr<ScarlettVramBudget> relBudget;
                        {
                            std::lock_guard<std::mutex> lock(self->mutex_);
                            relBudget = self->vramBudget_;
                        }
                        upgradedTex.Reset();
                        if (relBudget && revivedDeadBytes > 0ull) {
                            relBudget->RecordSrvTextureFree(revivedDeadBytes);
                        }
                    }
                } else if (cohEntry.allocatedBaseMip > 0u) {
                    if (!cohEntry.uploaded || xcrdapiDirty) {
                        const HRESULT reupHr = uploadAtBaseMip(
                            *cachedTexRef.Get(), cohEntry.allocatedBaseMip,
                            newResolvedVa, !cohEntry.uploaded);
                        if (SUCCEEDED(reupHr)) {
                            srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                cachedTexRef.Get(), false, 0ull, 0ull, cohEntry.allocatedBaseMip,
                                (reupHr == S_OK || cohEntry.uploaded),
                                effectiveFrame, curXcrdapiEpoch);
                            if (reupHr == S_OK) {
                                if (!cohEntry.uploaded) {
                                    ++outTelemetry.upgrades;
                                }
                                ++upgradesDone;
                                if (cohEntry.allocatedBaseMip <= targetBaseMip) {
                                    if (IsPoolBStreamingAddress(cohEntry.titleAddr) && !entry.postUploadWatch) {
                                        const UINT64 nextFrame = (effectiveFrame != 0ull)
                                            ? (effectiveFrame + kPostUploadRecheckDelays[0])
                                            : 0ull;
                                        srv_backing::UmaStreamingRecheckRegistry::Instance().AdvancePostUploadWatch(
                                            entry.resource, 0u, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                                    } else if (!entry.postUploadWatch) {
                                        srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(
                                            entry.resource);
                                    } else {
                                        const UINT8 nextLooks = static_cast<UINT8>(entry.recheckLooks + 1u);
                                        if (nextLooks >= kPostUploadRecheckDelays.size()) {
                                            srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(
                                                entry.resource);
                                        } else {
                                            const UINT64 nextFrame = (effectiveFrame != 0ull)
                                                ? (effectiveFrame + kPostUploadRecheckDelays[nextLooks])
                                                : 0ull;
                                            srv_backing::UmaStreamingRecheckRegistry::Instance().AdvancePostUploadWatch(
                                                entry.resource, nextLooks, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                                        }
                                    }
                                }
                            }
                        }
                    }
                } else {
                    UINT64 probeVa = 0ull;
                    bool readable = false;
                    srv_backing::ResolveUmaProbeAddressWithAlias(
                        cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes),
                        probeVa, readable);
                    const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
                        cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format,
                        cohEntry.isPinned, cohEntry.uploaded);
                    bool didReupload = false;
                    if (readable) {
                        srv_backing::RefreshFullRangeUmaTextureCoherency(
                            *self->device_.Get(), *cachedTexRef.Get(), cohEntry, probeVa,
                            targetBaseMip, fullDigest, !cohEntry.uploaded || xcrdapiDirty,
                            effectiveFrame, curXcrdapiEpoch, upFn, upCtx, &didReupload);
                        if (didReupload) {
                            if (IsPoolBStreamingAddress(cohEntry.titleAddr) && !entry.postUploadWatch) {
                                const UINT64 nextFrame = (effectiveFrame != 0ull)
                                    ? (effectiveFrame + kPostUploadRecheckDelays[0])
                                    : 0ull;
                                srv_backing::UmaStreamingRecheckRegistry::Instance().AdvancePostUploadWatch(
                                    cachedTexRef.Get(), 0u, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                            } else {
                                srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(
                                    cachedTexRef.Get());
                            }
                            ++outTelemetry.upgrades;
                            ++upgradesDone;
                        }
                    } else if (fullLayout.MinResidentBytes() > 0u) {
                        UINT64 minProbeVa = 0ull;
                        bool minUnusedReadable = false;
                        srv_backing::ResolveUmaProbeAddressWithAlias(
                            cohEntry.titleAddr, static_cast<size_t>(fullLayout.MinResidentBytes()),
                            minProbeVa, minUnusedReadable);
                        bool mip0Readable = false;
                        if (targetBaseMip == 0u && fullLayout.mipLevels > 0u &&
                            fullLayout.Mip0Bytes() > 0u) {
                            mip0Readable = true;
                            for (UINT slice = 0u; slice < fullLayout.slices; ++slice) {
                                const size_t sliceOff = static_cast<size_t>(slice) * fullLayout.arrayStrideBytes;
                                const size_t m0Off = sliceOff + fullLayout.mips[0].offsetBytes;
                                if (m0Off >= fullLayout.totalSizeBytes ||
                                    static_cast<UINT64>(m0Off) > UINT64_MAX - cohEntry.titleAddr) {
                                    mip0Readable = false;
                                    break;
                                }
                                const size_t m0Len = (std::min)(
                                    fullLayout.Mip0Bytes(), fullLayout.totalSizeBytes - m0Off);
                                UINT64 m0ProbeVa = 0ull;
                                bool m0SliceReadable = false;
                                srv_backing::ResolveUmaProbeAddressWithAlias(
                                    cohEntry.titleAddr + static_cast<UINT64>(m0Off),
                                    m0Len, m0ProbeVa, m0SliceReadable);
                                if (!m0SliceReadable) {
                                    mip0Readable = false;
                                    break;
                                }
                            }
                        }
                        const UINT newMinMip = mip0Readable
                            ? 0u
                            : ((targetBaseMip > 0u) ? targetBaseMip : 1u);
                        srv_backing::UploadPartialResidentUmaMipsCoherency(
                            *cachedTexRef.Get(), cohEntry, fullLayout, minProbeVa,
                            targetBaseMip, newMinMip, fullDigest,
                            /*allowZeroWhenPreviouslyUploaded=*/false,
                            /*requireDigestChangeCheck=*/false,
                            effectiveFrame, curXcrdapiEpoch, upFn, upCtx, &didReupload);
                        if (didReupload) {
                            if (newMinMip <= targetBaseMip) {
                                srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(
                                    cachedTexRef.Get());
                            }
                            ++outTelemetry.upgrades;
                            ++upgradesDone;
                        }
                    }
                }
            }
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
    TextureBytesChangedFn bytesChangedFn = nullptr;
    void* bytesChangedCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    bool notifyBytesChanged = false;
    bool insertedNewTexture = false;
    bool needCapRefresh = false;
    UINT64 newLiveBytes = 0ull;
    {
        std::lock_guard<std::mutex> lock(mutex_);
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
    if (budget && insertedNewTexture && vramBytes > 0ull) {
        budget->RecordSrvTextureAlloc(vramBytes);
    }
    if (notifyBytesChanged && bytesChangedFn) {
        bytesChangedFn(bytesChangedCtx, newLiveBytes);
    }
    if (needCapRefresh && budget) {
        const UINT64 dynamicCap = budget->ComputeDynamicSrvTextureCapBytes(/*forceDxgiRefresh=*/true);
        if (dynamicCap >= kMaxSingleUmaTextureBytes) {
            SetMaxUmaTextureBytes(dynamicCap);
        }
        const auto plan = budget->ComputeSmoothColdTrimPlan();
        const UINT64 liveBytes = LiveUmaTextureBytes();
        const bool overCap = dynamicCap >= kMaxSingleUmaTextureBytes && liveBytes > dynamicCap;
        if (plan.shouldTrimColdSrv || overCap) {
            const UINT64 target = plan.shouldTrimColdSrv ? plan.targetSrvTexBytes
                : ScarlettVramBudget::ComputeReclaimTrimTargetBytes(dynamicCap);
            const UINT64 evicted = TrimUmaTexturesTo(target);
            if (evicted > 0ull) {
                srv_backing::g_allocationSmoothTrimCount.fetch_add(1ull, std::memory_order_relaxed);
                srv_backing::g_allocationSmoothTrimBytes.fetch_add(evicted, std::memory_order_relaxed);
                DrainRetiredResources();
            }
        }
    }
}

HRESULT ScarlettSrvBackingResolver::UploadInitialUmaTexture(
    UploadTextureFn uploader, void* context, ID3D12Resource& dest,
    const D3D12_RESOURCE_DESC& desc, const ScarlettTextureLayout& layout,
    UINT64 cpuVa, bool fullRangeCommitted, bool fullDigest, bool needsZeroClear,
    bool& hasDigest, uint64_t& digestLo, uint64_t& digestHi, bool& uploadedAny) noexcept
{
    std::vector<std::byte> snapshot;
    const void* source = reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuVa));
    UINT64 digestBytes = static_cast<UINT64>(layout.totalSizeBytes);
    if (!fullRangeCommitted) {
        if (!srv_backing::ReadUmaMemorySafe(cpuVa, layout.totalSizeBytes, snapshot)) {
            return E_FAIL;
        }
        source = snapshot.data();
        digestBytes = (std::min)(static_cast<UINT64>(snapshot.size()),
                                 static_cast<UINT64>(layout.MinResidentBytes()));
    }
    hasDigest = srv_backing::SafeHashUmaBytes128(
        reinterpret_cast<UINT64>(source), digestBytes, fullDigest, digestLo, digestHi);
    HRESULT hr = (uploader == &ScarlettUmaUploader::UploadTextureCallback && context != nullptr)
        ? static_cast<ScarlettUmaUploader*>(context)->UploadTextureNow(
            dest, desc, source, D3D12_RESOURCE_STATE_COMMON, true, &layout)
        : uploader(context, *device_.Get(), dest, desc, source);
    uploadedAny = (hr == S_OK);
    if (needsZeroClear && hr == S_FALSE) {
        // Reused placed allocations may contain pixels from the previous texture.
        if (uploader != &ScarlettUmaUploader::UploadTextureCallback || context == nullptr) {
            return E_NOTIMPL;
        }
        hr = static_cast<ScarlettUmaUploader*>(context)->UploadTextureNow(
            dest, desc, source, D3D12_RESOURCE_STATE_COMMON, false, &layout);
    }
    return hr;
}

bool ScarlettSrvBackingResolver::TryMaterializeUmaTexture(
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
            // to 32-bit R8G8B8A8 during UMA upload.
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
        const XG_SWIZZLE_MODE resolvedMode = ResolveScarlettSwizzleMode(scarlettDesc, srcFmtInfo);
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

    ScarlettTextureLayout layout{};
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
        if (pc_compat::ComputeScarlettTextureLayout(scarlettDesc, layout) != S_OK) {
            traceReject("compute_layout", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_FAIL);
            return false;
        }
        isPoolBStreaming = (titleAddr >= 0x067FFF0000ull && titleAddr < 0x0C7FFF0000ull);

        if (layout.totalSizeBytes > kMaxSingleUmaTextureBytes || layout.totalSizeBytes > maxTotalTexBytes) {
            traceReject("oversized_layout", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, E_OUTOFMEMORY);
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
            cohEntry.totalBytes > 0ull && cohEntry.titleAddr != 0ull) {
            if (minResidentMip < cohEntry.wantedBaseMip) {
                srv_backing::UmaTextureCoherencyCache::Instance().LowerWantedBaseMip(
                    tex.Get(), minResidentMip);
            }
            if (cohEntry.allocatedBaseMip > 0u) {
                // Clamped resource: do not hash/upload full totalBytes against the clamped
                // native texture. If the caller now views a finer mip than allocated, queue
                // an active streaming upgrade.
                if (minResidentMip < cohEntry.allocatedBaseMip || !cohEntry.uploaded) {
                    const UINT64 aliasVa = TranslateScarlettUmaAlias(cohEntry.titleAddr);
                    srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        srv_backing::StreamingRecheckEntry{
                            this,
                            tex.Get(),
                            cohEntry.titleAddr,
                            (aliasVa != 0ull && aliasVa != cohEntry.titleAddr) ? aliasVa : 0ull,
                            cohEntry.totalBytes,
                            lookupKey,
                            minResidentMip,
                            cohEntry.allocatedBaseMip,
                            cohEntry.xcrdapiWriteEpoch,
                            cohEntry.lastCheckedXmemGen,
                            ::GetTickCount64(),
                            srv_backing::IsBlockCompressedFormat(createFmt),
                            cohEntry.heldBytes,
                            0u,
                            0ull,
                            false});
                }
            } else if (minResidentMip == 0u || cohEntry.minUploadedMip > minResidentMip) {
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
            UINT64 probeVa = 0ull;
            bool readable = false;
            srv_backing::ResolveUmaProbeAddressWithAlias(
                cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes), probeVa, readable);
            const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
                cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format,
                cohEntry.isPinned, cohEntry.uploaded);
            if (readable) {
                UploadTextureFn reuploadFn = nullptr;
                void* reuploadCtx = nullptr;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    reuploadFn = uploadTextureFn_;
                    reuploadCtx = uploadTextureCtx_;
                }
                srv_backing::RefreshFullRangeUmaTextureCoherency(
                    *device_.Get(), *tex.Get(), cohEntry, probeVa, minResidentMip,
                    fullDigest, /*forceReuploadOnDirty=*/false, curCohFrame, UINT64_MAX,
                    reuploadFn, reuploadCtx);
            } else {
                // Partial-residency / padded-tail fallback: fullProbe.readable can be false
                // when RDNA2 alignment padding crosses into an uncommitted page, or when only
                // mip 0 / streaming mips are committed. Probe mip0 / resident mips safely.
                ScarlettTextureLayout cohLayout{};
                if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, cohLayout) == S_OK &&
                    cohLayout.MinResidentBytes() > 0u) {
                    const bool isPoolBHit =
                        (cohEntry.titleAddr >= 0x067FFF0000ull && cohEntry.titleAddr < 0x0C7FFF0000ull);
                    UINT64 minProbeVa = 0ull;
                    bool minReadable = false;
                    srv_backing::ResolveUmaProbeAddressWithAlias(
                        cohEntry.titleAddr, static_cast<size_t>(cohLayout.MinResidentBytes()),
                        minProbeVa, minReadable);
                    if (!isPoolBHit && minResidentMip == 0u && minReadable) {
                        uint64_t curLo = 0ull;
                        uint64_t curHi = 0ull;
                        if (srv_backing::SafeHashUmaBytes128(
                                minProbeVa, static_cast<UINT64>(cohLayout.MinResidentBytes()),
                                fullDigest, curLo, curHi)) {
                            const bool needsReupload =
                                (cohEntry.minUploadedMip > 0u) ||
                                !cohEntry.hasDigest ||
                                (curLo != cohEntry.digestLo) ||
                                (curHi != cohEntry.digestHi);
                            if (needsReupload) {
                                std::vector<std::byte> safeCopy;
                                if (srv_backing::ReadUmaMemorySafe(minProbeVa, cohLayout.totalSizeBytes, safeCopy)) {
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
                        UploadTextureFn reuploadFn = nullptr;
                        void* reuploadCtx = nullptr;
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            reuploadFn = uploadTextureFn_;
                            reuploadCtx = uploadTextureCtx_;
                        }
                        const UINT newMinMip = minReadable
                            ? 0u
                            : ((minResidentMip > 0u) ? minResidentMip : 1u);
                        srv_backing::UploadPartialResidentUmaMipsCoherency(
                            *tex.Get(), cohEntry, cohLayout, minProbeVa, minResidentMip, newMinMip,
                            fullDigest, /*allowZeroWhenPreviouslyUploaded=*/true,
                            /*requireDigestChangeCheck=*/true, curCohFrame, UINT64_MAX,
                            reuploadFn, reuploadCtx);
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
        UINT64 readableAddr = titleAddr;
        bool isReservedStreaming = false;
        if (!srv_backing::ProbeInitialUmaResidencyWithAlias(
                titleAddr, static_cast<size_t>(layout.MinResidentBytes()),
                readableAddr, isReservedStreaming)) {
            traceReject("uncommitted_mip0", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.MinResidentBytes(), layout.totalSizeBytes, HRESULT_FROM_WIN32(ERROR_NOACCESS));
            return false;
        }

        const bool shouldDefer =
            canDeferFast;
        if (shouldDefer) {
            const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(createFmt, viewFmt);
            if (!SupportsTextureSrv(expectedDim, reconciledFmt)) {
                traceReject("reconciled_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                            resMipLevelsRaw, static_cast<UINT>(reconciledFmt), resSampleCount, resSampleQuality,
                            static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, E_NOTIMPL);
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
                            static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, tagHr);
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
                outDeferredTex->backingBytes = static_cast<UINT64>(layout.totalSizeBytes);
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
        const bool isBcCreateFmtEager = srv_backing::IsBlockCompressedFormat(createFmt);
        UINT eagerAllocatedBaseMip = 0u;
        UINT64 eagerProbedBaseVa = readableAddr;
        bool eagerAnyMipMapped = !isReservedStreaming;
        UINT64 eagerHeldBytes = static_cast<UINT64>(layout.totalSizeBytes);
        srv_backing::ProbeMipOnDemandActiveBase(
            layout, expectedDim, resWidth, resHeight, isBcCreateFmtEager,
            titleAddr, minResidentMip,
            eagerAllocatedBaseMip, eagerProbedBaseVa, eagerAnyMipMapped, &eagerHeldBytes);
        if (eagerAnyMipMapped && eagerProbedBaseVa != 0ull) {
            readableAddr = eagerProbedBaseVa;
            isReservedStreaming = false;
        } else if (!eagerAnyMipMapped) {
            isReservedStreaming = true;
        }
        // Only clamp eager allocations when production ScarlettUmaUploader is installed
        // (custom unit-test uploaders expect the unshifted Scarlett desc).
        if (eagerAllocatedBaseMip > 0u &&
            !(customUploader == &ScarlettUmaUploader::UploadTextureCallback && customCtx != nullptr)) {
            eagerAllocatedBaseMip = 0u;
            eagerHeldBytes = static_cast<UINT64>(layout.totalSizeBytes);
        }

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
        const D3D12_RESOURCE_DESC allocNativeDesc = (eagerAllocatedBaseMip > 0u)
            ? MakeMipClampedScarlettDesc(nativeDesc, eagerAllocatedBaseMip)
            : nativeDesc;

        const D3D12_RESOURCE_ALLOCATION_INFO allocInfo =
            device_->GetResourceAllocationInfo(0u, 1u, &allocNativeDesc);
        if (allocInfo.SizeInBytes == UINT64_MAX || allocInfo.SizeInBytes == 0ull) {
            traceReject("invalid_alloc_info", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, E_INVALIDARG);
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
                if (dynamicCap >= kMaxSingleUmaTextureBytes && dynamicCap != effectiveMaxTexBytes) {
                    SetMaxUmaTextureBytes(dynamicCap);
                    effectiveMaxTexBytes = dynamicCap;
                }
            }
        }
        if (vramBytes > kMaxSingleUmaTextureBytes || vramBytes > effectiveMaxTexBytes) {
            traceReject("oversized_vram", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.Mip0Bytes(), static_cast<size_t>(vramBytes), E_OUTOFMEMORY);
            return false;
        }

        // Proactive VRAM budget trim before allocation so eager translated-only materialization
        // stays under the DXGI budget even across concurrent worker threads.
        if (liveUmaTextureBytes_.load(std::memory_order_relaxed) + vramBytes > effectiveMaxTexBytes) {
            const UINT64 hysteresisCap = ScarlettVramBudget::ComputeReclaimTrimTargetBytes(effectiveMaxTexBytes);
            const UINT64 trimTarget = hysteresisCap > vramBytes ? hysteresisCap - vramBytes : 1ull;
            if (TrimUmaTexturesTo(trimTarget) > 0ull) {
                DrainRetiredResources();
            }
        }

        // Only probe the full texture range when we actually need it (never probe past
        // layout.MinResidentBytes() when minResidentMip > 0, preserving PAGE_GUARD on mip-0).
        const bool needFullRangeCheck =
            !isReservedStreaming && eagerAllocatedBaseMip == 0u && minResidentMip == 0u &&
            (isPoolBStreaming || customUploader != nullptr);
        const auto fullProbe = needFullRangeCheck
            ? pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                  readableAddr, static_cast<size_t>(layout.totalSizeBytes))
            : pc_compat::uma_upload::UmaRangeProbeResult{};
        const bool fullRangeCommitted = needFullRangeCheck && fullProbe.readable;
        if (fullRangeCommitted && fullProbe.cpuVa != 0ull) {
            readableAddr = fullProbe.cpuVa;
        }
        const bool deferMipClampedUpload = !isReservedStreaming &&
            (eagerAllocatedBaseMip > 0u || minResidentMip > 0u || (isPoolBStreaming && !fullRangeCommitted));

        // Uncommitted MEM_RESERVE streaming textures and mip-clamped textures use committed
        // DEFAULT resources (guaranteed zero-initialized by D3D12 on creation) instead of
        // recycled placed heap slots, avoiding multi-MB zeroBuf allocations and blocking
        // UploadTextureNow stalls inside WriteShaderResourceViewX.
        const bool preferCommittedZeroInit =
            isReservedStreaming || (eagerAllocatedBaseMip == 0u && deferMipClampedUpload);
        bool needsZeroClear = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT createHr = CreateUmaTextureWithOomRetry(
            allocNativeDesc, created, &allocInfo, preferCommittedZeroInit, &needsZeroClear);
        if (FAILED(createHr) || !created) {
            traceReject("create_resource", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, createHr);
            return false;
        }
        HRESULT uploadHr = (isReservedStreaming || deferMipClampedUpload) ? S_OK : E_FAIL;
        UINT uploadedMinMip = UINT_MAX;
        bool uploadedAny = false;
        bool hasInitDigest = false;
        uint64_t initDigestLo = 0ull;
        uint64_t initDigestHi = 0ull;
        const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
            static_cast<UINT64>(layout.totalSizeBytes), resolvedScarlettDesc.Format, isPinned, true);
        if (!isReservedStreaming && eagerAllocatedBaseMip > 0u &&
            customUploader == &ScarlettUmaUploader::UploadTextureCallback &&
            customCtx != nullptr) {
            ScarlettTextureLayout clampedUploadLayout{};
            if (MakeMipClampedScarlettLayout(layout, eagerAllocatedBaseMip, clampedUploadLayout)) {
                const D3D12_RESOURCE_DESC clampedScarlettDesc =
                    MakeMipClampedScarlettDesc(resolvedScarlettDesc, eagerAllocatedBaseMip);
                uploadHr = static_cast<ScarlettUmaUploader*>(customCtx)->UploadTextureNow(
                    *created.Get(), clampedScarlettDesc,
                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(readableAddr)),
                    D3D12_RESOURCE_STATE_COMMON, !needsZeroClear, &clampedUploadLayout);
                if (needsZeroClear && uploadHr == S_FALSE) {
                    uploadHr = static_cast<ScarlettUmaUploader*>(customCtx)->UploadTextureNow(
                        *created.Get(), clampedScarlettDesc,
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(readableAddr)),
                        D3D12_RESOURCE_STATE_COMMON, false, &clampedUploadLayout);
                }
                if (SUCCEEDED(uploadHr)) {
                    uploadedMinMip = eagerAllocatedBaseMip;
                    uploadedAny = (uploadHr == S_OK);
                }
            } else {
                uploadHr = E_FAIL;
            }
        } else if (!isReservedStreaming && !deferMipClampedUpload && customUploader) {
            uploadHr = UploadInitialUmaTexture(
                customUploader, customCtx, *created.Get(), resolvedScarlettDesc, layout,
                readableAddr, fullRangeCommitted, fullDigest, needsZeroClear,
                hasInitDigest, initDigestLo, initDigestHi, uploadedAny);
            if (SUCCEEDED(uploadHr)) {
                uploadedMinMip = 0u;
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
                        static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, uploadHr);
            return false;
        }

        InsertOrReuseUmaTexture(
            key,
            std::move(created),
            vramBytes,
            isPinned,
            MakeUmaTextureMeta(
                titleAddr, static_cast<UINT64>(layout.totalSizeBytes),
                eagerHeldBytes, eagerAllocatedBaseMip, resolvedScarlettDesc),
            tex);
        if (tex) {
            const UINT64 initFrame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
            const uint64_t initXcrdapiEpoch =
                srv_backing::XcrdapiDirtyRangeTracker::Instance().CurrentEpoch();
            const UINT64 initXmemGen = srv_backing::QueryXMemMappingGenerationSrv();
            srv_backing::UmaTextureCoherencyCache::Instance().Upsert(
                tex.Get(),
                srv_backing::UmaTextureCoherencyEntry{
                    titleAddr,
                    static_cast<UINT64>(layout.totalSizeBytes),
                    initDigestLo,
                    initDigestHi,
                    uploadedMinMip,
                    uploadedAny,
                    hasInitDigest,
                    isPinned,
                    resolvedScarlettDesc,
                    initFrame,
                    eagerAllocatedBaseMip,
                    initXcrdapiEpoch,
                    initXmemGen,
                    minResidentMip,
                    eagerHeldBytes});
            const bool needsRecheck =
                (eagerAllocatedBaseMip > minResidentMip) || !uploadedAny || (uploadedMinMip > minResidentMip);
            if (needsRecheck || isPoolBStreaming) {
                const UINT64 aliasVa = TranslateScarlettUmaAlias(titleAddr);
                srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                    srv_backing::StreamingRecheckEntry{
                        this,
                        tex.Get(),
                        titleAddr,
                        (aliasVa != 0ull && aliasVa != titleAddr) ? aliasVa : 0ull,
                        static_cast<UINT64>(layout.totalSizeBytes),
                        lookupKey,
                        minResidentMip,
                        eagerAllocatedBaseMip,
                        initXcrdapiEpoch,
                        initXmemGen,
                        ::GetTickCount64(),
                        isBcCreateFmtEager,
                        eagerHeldBytes,
                        0u,
                        (!needsRecheck && initFrame != 0ull) ? (initFrame + kPostUploadRecheckDelays[0]) : 0ull,
                        !needsRecheck});
            }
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
                    static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, E_NOTIMPL);
        return false;
    }
    const UINT finalNativeMips = finalDesc.MipLevels ? static_cast<UINT>(finalDesc.MipLevels) : 1u;
    const UINT eagerBaseMipOffset = (effectiveMips > finalNativeMips) ? (effectiveMips - finalNativeMips) : 0u;
    UINT adjMostDetailed = reqMostDetailedMip;
    UINT adjReqMipLevels = reqMipLevels;
    if (eagerBaseMipOffset > 0u) {
        if (reqMostDetailedMip >= eagerBaseMipOffset) {
            adjMostDetailed = reqMostDetailedMip - eagerBaseMipOffset;
        } else {
            const UINT lostMips = eagerBaseMipOffset - reqMostDetailedMip;
            adjMostDetailed = 0u;
            if (reqMipLevels != UINT(-1) && reqMipLevels != 0u) {
                adjReqMipLevels = (reqMipLevels > lostMips) ? (reqMipLevels - lostMips) : 1u;
            }
        }
    }
    srv_backing::BuildTextureSrvDesc(finalDesc, reconciledFmt, reqViewDim, sanitizedMapping,
                                     adjMostDetailed, adjReqMipLevels, reqField18, reqField1C,
                                     viewBuf, out.desc);
    ShiftSrvDescMinLodClamp(out.desc, eagerBaseMipOffset);
    out.resource = std::move(tex);
    out.useDefaultDesc = false;
    texUmaUploaded_.fetch_add(1u, std::memory_order_relaxed);
    return true;
}
catch (...) {
    out = {};
    return false;
}

HRESULT ScarlettSrvBackingResolver::MaterializeDeferredUmaTexture(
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
    srv_backing::PreparedDeferredUmaRequest req{};
    const HRESULT prepHr = srv_backing::PrepareDeferredUmaTextureRequest(
        this, desc, kMaxUmaTextureDimension, kMaxUmaTexture3DDimension,
        kMaxUmaTextureDepthOrArray, /*clampToMaxMips=*/true, /*normalizeSmallBc=*/true, req);
    if (FAILED(prepHr)) {
        return prepHr;
    }
    const D3D12_RESOURCE_DIMENSION expectedDim = req.expectedDim;
    const UINT64 resWidth = req.resWidth;
    const UINT resHeight = req.resHeight;
    const UINT16 resDepthOrArray = req.resDepthOrArray;
    const UINT16 effectiveMips = req.effectiveMips;
    const D3D12_RESOURCE_DESC& resolvedScarlettDesc = req.resolvedScarlettDesc;
    const srv_backing::UmaTextureLookupKey& lookupKey = req.lookupKey;
    const UmaTextureKey key{
        lookupKey.address, lookupKey.dimension, lookupKey.width, lookupKey.height,
        lookupKey.depthOrArray, lookupKey.mipLevels, lookupKey.createFormat,
        lookupKey.scarlettFormat, lookupKey.layout};
    const UINT64 maxTotalTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    if (desc.backingBytes > kMaxSingleUmaTextureBytes || desc.backingBytes > maxTotalTexBytes) {
        return E_OUTOFMEMORY;
    }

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
            if (dynamicCap >= kMaxSingleUmaTextureBytes && dynamicCap != effectiveMaxTexBytes) {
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
        const UINT64 trimTarget = hysteresisCap > vramBytes ? hysteresisCap - vramBytes : 1ull;
        if (TrimUmaTexturesTo(trimTarget) > 0ull) {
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

bool ScarlettSrvBackingResolver::BuildSrvDescForDeferredUmaTexture(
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
    UINT adjReqMipLevels = desc.srvMipLevels;
    if (baseMipOffset > desc.mostDetailedMip &&
        adjReqMipLevels != UINT(-1) && adjReqMipLevels != 0u) {
        const UINT lostMips = baseMipOffset - desc.mostDetailedMip;
        adjReqMipLevels = (adjReqMipLevels > lostMips) ? (adjReqMipLevels - lostMips) : 1u;
    }
    const UINT mipLevels =
        (adjReqMipLevels == UINT(-1) || adjReqMipLevels == 0u || adjReqMipLevels > remainingMips)
            ? remainingMips
            : adjReqMipLevels;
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

HRESULT ScarlettSrvBackingResolver::LookupDeferredUmaTexture(
    const DeferredUmaTextureDesc& desc,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
{
    outResource.Reset();
    if (!device_ || liveUmaTextureBytes_.load(std::memory_order_acquire) == 0ull) {
        return S_FALSE;
    }
    srv_backing::PreparedDeferredUmaRequest req{};
    const HRESULT prepHr = srv_backing::PrepareDeferredUmaTextureRequest(
        this, desc, kMaxUmaTextureDimension, kMaxUmaTexture3DDimension,
        kMaxUmaTextureDepthOrArray, /*clampToMaxMips=*/true, /*normalizeSmallBc=*/true, req);
    if (FAILED(prepHr)) {
        return prepHr;
    }
    if (srv_backing::UmaTextureShardedReadCache::Instance().Lookup(req.lookupKey, outResource) && outResource) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
        return S_OK;
    }
    outResource.Reset();
    return S_FALSE;
}

HRESULT ScarlettSrvBackingResolver::MaterializeDeferredUmaTextureAndUpload(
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
    srv_backing::PreparedDeferredUmaRequest req{};
    const HRESULT prepHr = srv_backing::PrepareDeferredUmaTextureRequest(
        this, desc, kMaxUmaTextureDimension, kMaxUmaTexture3DDimension,
        kMaxUmaTextureDepthOrArray, /*clampToMaxMips=*/true, /*normalizeSmallBc=*/true, req);
    if (FAILED(prepHr)) {
        return prepHr;
    }
    const D3D12_RESOURCE_DIMENSION expectedDim = req.expectedDim;
    const UINT64 resWidth = req.resWidth;
    const UINT resHeight = req.resHeight;
    const UINT16 resDepthOrArray = req.resDepthOrArray;
    const UINT16 effectiveMips = req.effectiveMips;
    const D3D12_RESOURCE_DESC& resolvedScarlettDesc = req.resolvedScarlettDesc;
    const srv_backing::UmaTextureLookupKey& lookupKey = req.lookupKey;
    const UmaTextureKey key{
        lookupKey.address, lookupKey.dimension, lookupKey.width, lookupKey.height,
        lookupKey.depthOrArray, lookupKey.mipLevels, lookupKey.createFormat,
        lookupKey.scarlettFormat, lookupKey.layout};
    const UINT64 maxTotalTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    if (desc.backingBytes > kMaxSingleUmaTextureBytes || desc.backingBytes > maxTotalTexBytes) {
        return E_OUTOFMEMORY;
    }

    const float clampedMinLodReq = srv_backing::SanitizeMinLod(desc.minLodClamp);
    const UINT minLodMipReq = static_cast<UINT>(std::floor((std::max)(0.0f, clampedMinLodReq)));
    const UINT clampedMostDetailedReq = (desc.mostDetailedMip < effectiveMips) ? desc.mostDetailedMip : 0u;
    const UINT minResidentMip = (std::min)(
        static_cast<UINT>(effectiveMips - 1u),
        (std::max)(desc.minResidentMip, (std::max)(clampedMostDetailedReq, minLodMipReq)));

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
        const D3D12_RESOURCE_DESC& fullDesc,
        const ScarlettTextureLayout& fullLayout,
        ID3D12Resource& dstTex,
        UINT allocBaseMip,
        UINT64 srcBaseVa,
        bool skipZero,
        UploadTextureFn upFn,
        void* upCtx) noexcept -> HRESULT {
        if (allocBaseMip == 0u) {
            if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
                return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
                    dstTex,
                    fullDesc,
                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)),
                    D3D12_RESOURCE_STATE_COMMON,
                    skipZero, &fullLayout);
            }
            if (upFn) {
                return upFn(
                    upCtx,
                    *device_.Get(),
                    dstTex,
                    fullDesc,
                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)));
            }
            return E_NOTIMPL;
        }
        ScarlettTextureLayout clampedUploadLayout{};
        if (!MakeMipClampedScarlettLayout(fullLayout, allocBaseMip, clampedUploadLayout)) {
            return E_FAIL;
        }
        const D3D12_RESOURCE_DESC clampedScarlettDesc =
            MakeMipClampedScarlettDesc(fullDesc, allocBaseMip);
        if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
            return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
                dstTex,
                clampedScarlettDesc,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)),
                D3D12_RESOURCE_STATE_COMMON,
                skipZero,
                &clampedUploadLayout);
        }
        return E_NOTIMPL;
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
        const UINT64 curXmemGen = srv_backing::QueryXMemMappingGenerationSrv();
        const UINT effectiveWantedBaseMip = (std::min)(cohEntry.wantedBaseMip, minResidentMip);
        if (minResidentMip < cohEntry.wantedBaseMip) {
            srv_backing::UmaTextureCoherencyCache::Instance().LowerWantedBaseMip(
                cachedTex, minResidentMip);
        }
        const UINT64 ownedSpanBytes = (cohEntry.heldBytes > 0ull) ? cohEntry.heldBytes : cohEntry.totalBytes;
        const UINT64 xcrdapiProbeBytes =
            (cohEntry.allocatedBaseMip > effectiveWantedBaseMip) ? cohEntry.totalBytes : ownedSpanBytes;
        const bool xcrdapiDirty = isXcrdapiDirtyRange(
            cohEntry.titleAddr, xcrdapiProbeBytes, cohEntry.xcrdapiWriteEpoch);
        const bool xmemChanged = (curXmemGen != 0ull && curXmemGen != cohEntry.lastCheckedXmemGen);

        // Mip-on-Demand seamless upgrade: if this texture was allocated clamped at
        // allocatedBaseMip > 0, upgrade immediately when a finer SRV view arrives or when
        // DirectStorage/xmem maps higher-detail mip levels (never probing unviewed top mips).
        if (cohEntry.allocatedBaseMip > 0u) {
            const bool wantFinerThanAllocated = (effectiveWantedBaseMip < cohEntry.allocatedBaseMip);
            const bool shouldProbeUpgrade =
                wantFinerThanAllocated ||
                xcrdapiDirty ||
                xmemChanged ||
                !cohEntry.uploaded;
            if (!shouldProbeUpgrade) {
                return;
            }
            ScarlettTextureLayout fullLayout{};
            if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, fullLayout) != S_OK) {
                return;
            }
            UINT newBaseMip = cohEntry.allocatedBaseMip;
            UINT64 newResolvedVa = cohEntry.titleAddr;
            bool newAnyMapped = false;
            UINT64 newHeldBytes = ownedSpanBytes;
            srv_backing::ProbeMipOnDemandActiveBase(
                fullLayout, expectedDim, resWidth, resHeight, isBcCreateFmt,
                cohEntry.titleAddr, effectiveWantedBaseMip,
                newBaseMip, newResolvedVa, newAnyMapped, &newHeldBytes);
            if (newAnyMapped && newBaseMip < cohEntry.allocatedBaseMip) {
                // Guard against replacing visible coarse mips with newly-mapped all-zero fine pages.
                if (cohEntry.uploaded &&
                    !srv_backing::HasNonZeroBytesInMipRange(
                        fullLayout, newResolvedVa, newBaseMip, cohEntry.allocatedBaseMip)) {
                    const UINT64 aliasVa = TranslateScarlettUmaAlias(cohEntry.titleAddr);
                    srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        srv_backing::StreamingRecheckEntry{
                            this,
                            cachedTex,
                            cohEntry.titleAddr,
                            (aliasVa != 0ull && aliasVa != cohEntry.titleAddr) ? aliasVa : 0ull,
                            cohEntry.totalBytes,
                            lookupKey,
                            effectiveWantedBaseMip,
                            cohEntry.allocatedBaseMip,
                            curXcrdapiEpoch,
                            curXmemGen,
                            ::GetTickCount64(),
                            isBcCreateFmt,
                            ownedSpanBytes,
                            0u,
                            0ull,
                            false});
                    return;
                }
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
                    uma_upload::NotifySubresourceDedupInvalidated(upgradedTex.Get());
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
                        cohEntry.resolvedScarlettDesc, fullLayout, *upgradedTex.Get(), newBaseMip, newResolvedVa, !upNeedsZeroClear,
                        upFn, upCtx);
                    if (upNeedsZeroClear && upHr == S_FALSE) {
                        upHr = uploadTextureAtBaseMip(
                            cohEntry.resolvedScarlettDesc, fullLayout, *upgradedTex.Get(), newBaseMip, newResolvedVa, false,
                            upFn, upCtx);
                    }
                    if (SUCCEEDED(upHr) && (!cohEntry.uploaded || upHr == S_OK)) {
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
                                const UmaTextureMeta upMeta = MakeUmaTextureMeta(
                                    desc.titleAddr,
                                    static_cast<UINT64>(fullLayout.totalSizeBytes),
                                    newHeldBytes,
                                    newBaseMip,
                                    cohEntry.resolvedScarlettDesc);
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
                            srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(cachedTex);
                            srv_backing::UmaTextureCoherencyEntry newCoh = cohEntry;
                            newCoh.allocatedBaseMip = newBaseMip;
                            newCoh.minUploadedMip = newBaseMip;
                            newCoh.uploaded = (upHr == S_OK);
                            newCoh.hasDigest = false;
                            newCoh.lastCheckedFrame = curCohFrame;
                            newCoh.xcrdapiWriteEpoch = curXcrdapiEpoch;
                            newCoh.lastCheckedXmemGen = curXmemGen;
                            newCoh.wantedBaseMip = effectiveWantedBaseMip;
                            newCoh.heldBytes = newHeldBytes;
                            srv_backing::UmaTextureCoherencyCache::Instance().Upsert(
                                upgradedTex.Get(), newCoh);
                            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(
                                upgradedTex.Get());
                            const UINT64 aliasVa = TranslateScarlettUmaAlias(cohEntry.titleAddr);
                            const UINT64 distinctAlias =
                                (aliasVa != 0ull && aliasVa != cohEntry.titleAddr) ? aliasVa : 0ull;
                            const bool stillNeedsUpgrade =
                                (newBaseMip > effectiveWantedBaseMip) || (upHr != S_OK);
                            if (stillNeedsUpgrade || IsPoolBStreamingAddress(cohEntry.titleAddr)) {
                                srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                                    srv_backing::StreamingRecheckEntry{
                                        this,
                                        upgradedTex.Get(),
                                        cohEntry.titleAddr,
                                        distinctAlias,
                                        cohEntry.totalBytes,
                                        lookupKey,
                                        effectiveWantedBaseMip,
                                        newBaseMip,
                                        curXcrdapiEpoch,
                                        curXmemGen,
                                        ::GetTickCount64(),
                                        isBcCreateFmt,
                                        newHeldBytes,
                                        0u,
                                        (!stillNeedsUpgrade && curCohFrame != 0ull)
                                            ? (curCohFrame + kPostUploadRecheckDelays[0])
                                            : 0ull,
                                        !stillNeedsUpgrade});
                            }
                            if (evictFn && displacedOld) {
                                evictFn(evictCtx, displacedOld.Get());
                            }
                            // Rebind any descriptor slots referencing this title VA so they
                            // pick up the upgraded resource instead of staying NULL after evictFn.
                            srv_backing::UmaStreamingRecheckRegistry::Instance().EnqueuePendingRebindVa(
                                this, cohEntry.titleAddr, distinctAlias);
                            if (upHr == S_OK) {
                                srv_backing::g_umaInlineMipUpgradesOk.fetch_add(1ull, std::memory_order_relaxed);
                            }
                            std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedDead;
                            UINT64 droppedDeadBytes = 0ull;
                            if (displacedOld) {
                                uma_upload::NotifySubresourceDedupInvalidated(displacedOld.Get());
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
                    cohEntry.resolvedScarlettDesc, fullLayout, *cachedTex, cohEntry.allocatedBaseMip, newResolvedVa, !cohEntry.uploaded,
                    upFn, upCtx);
                if (SUCCEEDED(reupHr)) {
                    srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                        cachedTex, false, 0ull, 0ull, cohEntry.allocatedBaseMip,
                        (reupHr == S_OK || cohEntry.uploaded), curCohFrame, curXcrdapiEpoch);
                    if (reupHr == S_OK && !cohEntry.uploaded) {
                        srv_backing::g_umaInlineMipUpgradesOk.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                if (wantFinerThanAllocated) {
                    const UINT64 aliasVa = TranslateScarlettUmaAlias(cohEntry.titleAddr);
                    srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        srv_backing::StreamingRecheckEntry{
                            this,
                            cachedTex,
                            cohEntry.titleAddr,
                            (aliasVa != 0ull && aliasVa != cohEntry.titleAddr) ? aliasVa : 0ull,
                            cohEntry.totalBytes,
                            lookupKey,
                            effectiveWantedBaseMip,
                            cohEntry.allocatedBaseMip,
                            curXcrdapiEpoch,
                            curXmemGen,
                            ::GetTickCount64(),
                            isBcCreateFmt,
                            ownedSpanBytes,
                            0u,
                            0ull,
                            false});
                }
            } else {
                if (wantFinerThanAllocated) {
                    const UINT64 aliasVa = TranslateScarlettUmaAlias(cohEntry.titleAddr);
                    srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        srv_backing::StreamingRecheckEntry{
                            this,
                            cachedTex,
                            cohEntry.titleAddr,
                            (aliasVa != 0ull && aliasVa != cohEntry.titleAddr) ? aliasVa : 0ull,
                            cohEntry.totalBytes,
                            lookupKey,
                            effectiveWantedBaseMip,
                            cohEntry.allocatedBaseMip,
                            curXcrdapiEpoch,
                            curXmemGen,
                            ::GetTickCount64(),
                            isBcCreateFmt,
                            ownedSpanBytes,
                            0u,
                            0ull,
                            false});
                }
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
        UINT64 probeVa = 0ull;
        bool readable = false;
        srv_backing::ResolveUmaProbeAddressWithAlias(
            cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes), probeVa, readable);
        const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
            cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format,
            cohEntry.isPinned, cohEntry.uploaded);
        if (readable) {
            UploadTextureFn reuploadFn = nullptr;
            void* reuploadCtx = nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                reuploadFn = uploadTextureFn_;
                reuploadCtx = uploadTextureCtx_;
            }
            srv_backing::RefreshFullRangeUmaTextureCoherency(
                *device_.Get(), *cachedTex, cohEntry, probeVa, minResidentMip,
                fullDigest, xcrdapiDirty, curCohFrame, curXcrdapiEpoch,
                reuploadFn, reuploadCtx);
        } else if (needUpgrade || xcrdapiDirty) {
            ScarlettTextureLayout cohLayout{};
            if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, cohLayout) == S_OK &&
                cohLayout.MinResidentBytes() > 0u) {
                UINT64 minProbeVa = 0ull;
                bool minUnusedReadable = false;
                srv_backing::ResolveUmaProbeAddressWithAlias(
                    cohEntry.titleAddr, static_cast<size_t>(cohLayout.MinResidentBytes()),
                    minProbeVa, minUnusedReadable);
                UploadTextureFn reuploadFn = nullptr;
                void* reuploadCtx = nullptr;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    reuploadFn = uploadTextureFn_;
                    reuploadCtx = uploadTextureCtx_;
                }
                const UINT newMinMip = (minResidentMip > 0u) ? minResidentMip : 1u;
                bool mip0Readable = false;
                if (minResidentMip == 0u && cohLayout.mipLevels > 0u &&
                    cohLayout.Mip0Bytes() > 0u) {
                    mip0Readable = true;
                    for (UINT slice = 0u; slice < cohLayout.slices; ++slice) {
                        const size_t sliceOff = static_cast<size_t>(slice) * cohLayout.arrayStrideBytes;
                        const size_t m0Off = sliceOff + cohLayout.mips[0].offsetBytes;
                        if (m0Off >= cohLayout.totalSizeBytes ||
                            static_cast<UINT64>(m0Off) > UINT64_MAX - cohEntry.titleAddr) {
                            mip0Readable = false;
                            break;
                        }
                        const size_t m0Len = (std::min)(
                            cohLayout.Mip0Bytes(), cohLayout.totalSizeBytes - m0Off);
                        UINT64 m0ProbeVa = 0ull;
                        bool m0SliceReadable = false;
                        srv_backing::ResolveUmaProbeAddressWithAlias(
                            cohEntry.titleAddr + static_cast<UINT64>(m0Off),
                            m0Len, m0ProbeVa, m0SliceReadable);
                        if (!m0SliceReadable) {
                            mip0Readable = false;
                            break;
                        }
                    }
                }
                const UINT effectiveNewMinMip = mip0Readable ? 0u : newMinMip;
                srv_backing::UploadPartialResidentUmaMipsCoherency(
                    *cachedTex, cohEntry, cohLayout, minProbeVa, minResidentMip, effectiveNewMinMip,
                    fullDigest, /*allowZeroWhenPreviouslyUploaded=*/false,
                    /*requireDigestChangeCheck=*/false, curCohFrame, curXcrdapiEpoch,
                    reuploadFn, reuploadCtx);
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

    ScarlettTextureLayout layout{};
    if (pc_compat::ComputeScarlettTextureLayout(resolvedScarlettDesc, layout) != S_OK) {
        finalHr = E_FAIL;
        return finalHr;
    }
    if (layout.totalSizeBytes > kMaxSingleUmaTextureBytes || layout.totalSizeBytes > maxTotalTexBytes) {
        finalHr = E_OUTOFMEMORY;
        return finalHr;
    }

    UINT64 readableAddr = desc.titleAddr;
    bool isReservedStreaming = false;
    if (!srv_backing::ProbeInitialUmaResidencyWithAlias(
            desc.titleAddr, static_cast<size_t>(layout.MinResidentBytes()),
            readableAddr, isReservedStreaming)) {
        finalHr = HRESULT_FROM_WIN32(ERROR_NOACCESS);
        return finalHr;
    }

    // Mip-on-Demand: probe which top mip levels are backed by committed virtual pages
    // starting from the SRV's viewed mip floor so unviewed aliased top mips are never
    // allocated, probed, or hashed.
    UINT allocatedBaseMip = 0u;
    UINT64 probedBaseVa = readableAddr;
    bool anyMipMapped = !isReservedStreaming;
    UINT64 heldBytes = static_cast<UINT64>(layout.totalSizeBytes);
    srv_backing::ProbeMipOnDemandActiveBase(
        layout, expectedDim, resWidth, resHeight, isBcCreateFmt,
        desc.titleAddr, minResidentMip, allocatedBaseMip, probedBaseVa, anyMipMapped, &heldBytes);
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
            const UINT64 revivedHeldBytes =
                srv_backing::ComputeHeldBytesForBaseMip(layout, revivedBaseMip);
            InsertOrReuseUmaTexture(
                key,
                std::move(revivedTex),
                revivedVramBytes,
                isPinned,
                MakeUmaTextureMeta(
                    desc.titleAddr, static_cast<UINT64>(layout.totalSizeBytes),
                    revivedHeldBytes, revivedBaseMip, resolvedScarlettDesc),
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
                revivedCoh.wantedBaseMip = (std::min)(revivedCoh.wantedBaseMip, minResidentMip);
                revivedCoh.heldBytes = revivedHeldBytes;
                srv_backing::UmaTextureCoherencyCache::Instance().Upsert(outResource.Get(), revivedCoh);
                maybeRefreshCachedCoherency(outResource);
                srv_backing::UmaTextureCoherencyEntry postReviveCoh{};
                if (srv_backing::UmaTextureCoherencyCache::Instance().Lookup(
                        outResource.Get(), postReviveCoh) &&
                    (postReviveCoh.allocatedBaseMip > minResidentMip || !postReviveCoh.uploaded ||
                     postReviveCoh.minUploadedMip > minResidentMip)) {
                    const UINT64 aliasVa = TranslateScarlettUmaAlias(desc.titleAddr);
                    srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        srv_backing::StreamingRecheckEntry{
                            this,
                            outResource.Get(),
                            desc.titleAddr,
                            (aliasVa != 0ull && aliasVa != desc.titleAddr) ? aliasVa : 0ull,
                            static_cast<UINT64>(layout.totalSizeBytes),
                            lookupKey,
                            minResidentMip,
                            postReviveCoh.allocatedBaseMip,
                            curXcrdapiEpoch,
                            srv_backing::QueryXMemMappingGenerationSrv(),
                            ::GetTickCount64(),
                            isBcCreateFmt,
                            postReviveCoh.heldBytes,
                            0u,
                            0ull,
                            false});
                }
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
    UINT64 effectiveMaxTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    {
        std::shared_ptr<ScarlettVramBudget> capBudget;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            capBudget = vramBudget_;
        }
        if (capBudget) {
            const UINT64 dynamicCap = capBudget->ComputeDynamicSrvTextureCapBytes(/*forceDxgiRefresh=*/false);
            if (dynamicCap >= kMaxSingleUmaTextureBytes && dynamicCap != effectiveMaxTexBytes) {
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
        const UINT64 trimTarget = hysteresisCap > vramBytes ? hysteresisCap - vramBytes : 1ull;
        if (TrimUmaTexturesTo(trimTarget) > 0ull) {
            DrainRetiredResources();
        }
    }

    const bool isPoolBStreaming = (desc.titleAddr >= 0x067FFF0000ull && desc.titleAddr < 0x0C7FFF0000ull);
    const bool needFullRangeCheck =
        !isReservedStreaming && allocatedBaseMip == 0u && minResidentMip == 0u &&
        (isPoolBStreaming || customUploader != nullptr);
    const auto fullProbe = needFullRangeCheck
        ? pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
              readableAddr, static_cast<size_t>(layout.totalSizeBytes))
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
        uma_upload::NotifySubresourceDedupInvalidated(created.Get());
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
        static_cast<UINT64>(layout.totalSizeBytes), resolvedScarlettDesc.Format, isPinned, true);
    if (!isReservedStreaming && allocatedBaseMip > 0u) {
        // Direct zero-copy shifted-mip upload (routes to Rdna2AsyncTextureUploader GPU
        // compute detile or UmaTextureAheadUploader async Copy queue without staging copies).
        uploadHr = uploadTextureAtBaseMip(
            resolvedScarlettDesc, layout, *created.Get(), allocatedBaseMip, readableAddr, !needsZeroClear,
            customUploader, customCtx);
        if (needsZeroClear && uploadHr == S_FALSE) {
            uploadHr = uploadTextureAtBaseMip(
                resolvedScarlettDesc, layout, *created.Get(), allocatedBaseMip, readableAddr, false,
                customUploader, customCtx);
        }
        if (SUCCEEDED(uploadHr)) {
            uploadedMinMip = allocatedBaseMip;
            uploadedAny = (uploadHr == S_OK);
        }
    } else if (!isReservedStreaming && !deferMipClampedUpload && customUploader) {
        uploadHr = UploadInitialUmaTexture(
            customUploader, customCtx, *created.Get(), resolvedScarlettDesc, layout,
            readableAddr, fullRangeCommitted, fullDigest, needsZeroClear,
            hasInitDigest, initDigestLo, initDigestHi, uploadedAny);
        if (SUCCEEDED(uploadHr)) {
            uploadedMinMip = 0u;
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
        MakeUmaTextureMeta(
            desc.titleAddr, static_cast<UINT64>(layout.totalSizeBytes),
            heldBytes, allocatedBaseMip, resolvedScarlettDesc),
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
        const UINT64 initXmemGen = srv_backing::QueryXMemMappingGenerationSrv();
        srv_backing::UmaTextureCoherencyCache::Instance().Upsert(
            outResource.Get(),
            srv_backing::UmaTextureCoherencyEntry{
                desc.titleAddr,
                static_cast<UINT64>(layout.totalSizeBytes),
                initDigestLo,
                initDigestHi,
                uploadedMinMip,
                uploadedAny,
                hasInitDigest,
                isPinned,
                resolvedScarlettDesc,
                initFrame,
                allocatedBaseMip,
                curXcrdapiEpoch,
                initXmemGen,
                minResidentMip,
                heldBytes});
        const bool needsActiveRecheck =
            (allocatedBaseMip > minResidentMip) || !uploadedAny || (uploadedMinMip > minResidentMip);
        if (needsActiveRecheck || isPoolBStreaming) {
            const UINT64 aliasVa = TranslateScarlettUmaAlias(desc.titleAddr);
            srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                srv_backing::StreamingRecheckEntry{
                    this,
                    outResource.Get(),
                    desc.titleAddr,
                    (aliasVa != 0ull && aliasVa != desc.titleAddr) ? aliasVa : 0ull,
                    static_cast<UINT64>(layout.totalSizeBytes),
                    lookupKey,
                    minResidentMip,
                    allocatedBaseMip,
                    curXcrdapiEpoch,
                    initXmemGen,
                    ::GetTickCount64(),
                    isBcCreateFmt,
                    heldBytes,
                    0u,
                    (!needsActiveRecheck && initFrame != 0ull)
                        ? (initFrame + kPostUploadRecheckDelays[0])
                        : 0ull,
                    !needsActiveRecheck});
        }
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

bool ScarlettSrvBackingResolver::ResolveUmaTextureByNative(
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
