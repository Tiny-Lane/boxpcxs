#include "../scarlett_descriptor_bridge.h"
#include "../core/uma/uma_budget_trim.h"

namespace pc_compat {

HRESULT ScarlettDescriptorBridge::EnsureClearViewMaterialized(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination,
    ScarlettClearView& outView, const char** stage,
    bool requireRestoreCommon)
{
    outView = {};
    std::shared_ptr<ScarlettResourceLazyHandle> lazyHandle;
    D3D12_RENDER_TARGET_VIEW_DESC lazyRtvDesc{};
    D3D12_DEPTH_STENCIL_VIEW_DESC lazyDsvDesc{};
    bool hasLazyDesc = false;

    {
        std::shared_lock lock(mutex_);
        const Span slot = FindCpu(type, destination, 1);
        if (!slot.heap) {
            if (stage) *stage = "handle-outside-heap";
            return E_INVALIDARG;
        }
        if (slot.heap->clearViews_.empty() || !Initialized(*slot.heap, slot.index, 1)) {
            if (stage) *stage = "descriptor-uninitialized";
            return E_INVALIDARG;
        }
        std::shared_lock heapLock(slot.heap->heapMutex_);
        const auto& entry = slot.heap->clearViews_[slot.index];
        if (entry.lazyMaterialized) {
            if (!entry.resource) {
                if (stage) *stage = "resource-metadata-missing";
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (requireRestoreCommon) {
                uint8_t state = entry.clearRestoreCommon;
                if (state == ClearMetadata::kClearRestoreUnknown) {
                    state = ProbeClearRestoreCommon(entry.resource.Get());
                }
                if (state != ClearMetadata::kClearRestoreTrue) {
                    if (stage) *stage = "clear-restore-common-unset";
                    return DXGI_ERROR_UNSUPPORTED;
                }
            }
            outView.resource = entry.resource;
            outView.heap = slot.heap->staging_;
            outView.handle = slot.heap->CpuAt(slot.index);
            outView.format = entry.format;
            outView.mipSlice = entry.mip;
            outView.planeSlice = entry.plane;
            outView.dsvFlags = entry.depthFlags;
            return S_OK;
        }
        lazyHandle = entry.lazyHandle;
        lazyRtvDesc = entry.lazyRtvDesc;
        lazyDsvDesc = entry.lazyDsvDesc;
        hasLazyDesc = entry.hasLazyDesc;
    }

    if (!lazyHandle) {
        if (stage) *stage = "resource-metadata-missing";
        return DXGI_ERROR_UNSUPPORTED;
    }
    ComPtr<ScarlettResource> sr = lazyHandle->AcquireStrong();
    if (!sr) {
        if (stage) *stage = "lazy-resource-expired";
        return DXGI_ERROR_UNSUPPORTED;
    }
    ID3D12Resource* native = sr->EnsureNative();
    if (!native) {
        if (stage) *stage = "lazy-materialize-failed";
        return E_OUTOFMEMORY;
    }

    const D3D12_RESOURCE_DESC nativeDesc = native->GetDesc();
    const bool isRtv = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const D3D12_RESOURCE_FLAGS requiredFlag =
        isRtv ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (!(nativeDesc.Flags & requiredFlag)) {
        if (stage) *stage = "lazy-resource-incompatible";
        return DXGI_ERROR_UNSUPPORTED;
    }

    D3D12_RENDER_TARGET_VIEW_DESC reconciledRtv{};
    const D3D12_RENDER_TARGET_VIEW_DESC* effRtvDesc = nullptr;
    D3D12_DEPTH_STENCIL_VIEW_DESC reconciledDsv{};
    const D3D12_DEPTH_STENCIL_VIEW_DESC* effDsvDesc = nullptr;
    ClearMetadata materializedMeta{};
    if (isRtv) {
        effRtvDesc = ReconcileDesktopRtvDesc(
            *device_.Get(), sr.Get(), hasLazyDesc ? &lazyRtvDesc : nullptr, reconciledRtv);
        materializedMeta = BuildRtvClearMetadata(native, effRtvDesc);
    } else {
        effDsvDesc = ReconcileDesktopDsvDesc(
            *device_.Get(), sr.Get(), hasLazyDesc ? &lazyDsvDesc : nullptr, reconciledDsv);
        materializedMeta = BuildDsvClearMetadata(native, effDsvDesc);
    }

    std::shared_lock lock(mutex_);
    const Span slot = FindCpu(type, destination, 1);
    if (!slot.heap) {
        if (stage) *stage = "handle-outside-heap";
        return E_INVALIDARG;
    }
    if (slot.heap->clearViews_.empty() || !Initialized(*slot.heap, slot.index, 1)) {
        if (stage) *stage = "descriptor-uninitialized";
        return E_INVALIDARG;
    }
    if (!CanMirror(slot)) {
        if (stage) *stage = "mirror-access-denied";
        return E_ACCESSDENIED;
    }
    std::unique_lock heapLock(slot.heap->heapMutex_);
    auto& entry = slot.heap->clearViews_[slot.index];
    if (!entry.lazyMaterialized && entry.lazyHandle == lazyHandle) {
        if (isRtv) {
            device_->CreateRenderTargetView(native, effRtvDesc, slot.heap->CpuAt(slot.index));
        } else {
            device_->CreateDepthStencilView(native, effDsvDesc, slot.heap->CpuAt(slot.index));
        }
        entry = std::move(materializedMeta);
        if (!Publish(slot)) {
            if (stage) *stage = "mirror-publish-failed";
            return E_ACCESSDENIED;
        }
    }
    if (!entry.resource) {
        if (stage) *stage = "resource-metadata-missing";
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (requireRestoreCommon) {
        uint8_t state = entry.clearRestoreCommon;
        if (state == ClearMetadata::kClearRestoreUnknown) {
            state = ProbeClearRestoreCommon(entry.resource.Get());
            entry.clearRestoreCommon = state;
        }
        if (state != ClearMetadata::kClearRestoreTrue) {
            if (stage) *stage = "clear-restore-common-unset";
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    outView.resource = entry.resource;
    outView.heap = slot.heap->staging_;
    outView.handle = slot.heap->CpuAt(slot.index);
    outView.format = entry.format;
    outView.mipSlice = entry.mip;
    outView.planeSlice = entry.plane;
    outView.dsvFlags = entry.depthFlags;
    return S_OK;
}

bool ScarlettDescriptorBridge::RecordUavShadowSyncImpl(
    ID3D12GraphicsCommandList* list,
    const UavShadowEntry& entry,
    bool isPreSync,
    D3D12_RESOURCE_STATES sourceCurrentState,
    D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive,
    bool* outClobberedGraphicsAndHeaps) const noexcept
{
    if (!list || !device_ || !entry.shadowResource || !entry.sourceNativeResource) {
        return false;
    }
    ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
    ID3D12Resource* const shadowRes = entry.shadowResource.Get();
    if (srcRes == shadowRes) {
        return false;
    }
    auto emitTransition = [list](ID3D12Resource* res, UINT subres,
                                 D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
        if (before == after) {
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = subres;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        list->ResourceBarrier(1u, &b);
    };
    auto retainBoth = [&](ID3D12Resource* extra = nullptr) noexcept {
        if (!outKeepAlive) {
            return;
        }
        try {
            outKeepAlive->push_back(entry.shadowResource);
            outKeepAlive->push_back(entry.sourceNativeResource);
            if (extra) {
                outKeepAlive->emplace_back(extra);
            }
        } catch (const std::bad_alloc&) {
        }
    };

    const D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
    const D3D12_RESOURCE_DESC shadowDesc = shadowRes->GetDesc();
    D3D12_HEAP_PROPERTIES srcHeapProps{};
    const bool gotSrcHeap = SUCCEEDED(srcRes->GetHeapProperties(&srcHeapProps, nullptr));
    const bool srcIsUploadHeap = gotSrcHeap &&
        (srcHeapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
         srcHeapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
    const bool srcIsReadbackHeap = gotSrcHeap && srcHeapProps.Type == D3D12_HEAP_TYPE_READBACK;
    // Upload buffers are fixed in GENERIC_READ, which already permits COPY_SOURCE.
    // A writable shadow cannot copy its results back into a fixed-state upload heap.
    if (srcIsReadbackHeap ||
        (srcIsUploadHeap && (!isPreSync || !entry.readOnly ||
                             srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER))) {
        return false;
    }
    if (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (!isPreSync && entry.readOnly) {
            return false;
        }
        const UINT64 srcOff = entry.srcByteOffset;
        if (srcOff >= srcDesc.Width) {
            return false;
        }
        const UINT64 maxCopy = (std::min)(srcDesc.Width - srcOff, shadowDesc.Width);
        const UINT64 copyBytes = (entry.copyByteSize != 0ull)
            ? (std::min)(entry.copyByteSize, maxCopy)
            : maxCopy;
        if (copyBytes == 0ull) {
            return false;
        }
        auto emitTransitionPair = [list](ID3D12Resource* r0, D3D12_RESOURCE_STATES b0, D3D12_RESOURCE_STATES a0,
                                         ID3D12Resource* r1, D3D12_RESOURCE_STATES b1, D3D12_RESOURCE_STATES a1) noexcept {
            D3D12_RESOURCE_BARRIER barriers[2]{};
            UINT count = 0u;
            if (r0 && b0 != a0) {
                barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barriers[count].Transition.pResource = r0;
                barriers[count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barriers[count].Transition.StateBefore = b0;
                barriers[count].Transition.StateAfter = a0;
                ++count;
            }
            if (r1 && b1 != a1) {
                barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barriers[count].Transition.pResource = r1;
                barriers[count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barriers[count].Transition.StateBefore = b1;
                barriers[count].Transition.StateAfter = a1;
                ++count;
            }
            if (count != 0u) {
                list->ResourceBarrier(count, barriers);
            }
        };
        if (isPreSync) {
            emitTransitionPair(srcIsUploadHeap ? nullptr : srcRes, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE,
                               shadowRes, shadowCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyBufferRegion(shadowRes, 0ull, srcRes, srcOff, copyBytes);
            emitTransitionPair(srcIsUploadHeap ? nullptr : srcRes, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceCurrentState,
                               shadowRes, D3D12_RESOURCE_STATE_COPY_DEST, shadowCurrentState);
        } else {
            emitTransitionPair(shadowRes, shadowCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE,
                               srcRes, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyBufferRegion(srcRes, srcOff, shadowRes, 0ull, copyBytes);
            emitTransitionPair(shadowRes, D3D12_RESOURCE_STATE_COPY_SOURCE, shadowCurrentState,
                               srcRes, D3D12_RESOURCE_STATE_COPY_DEST, sourceCurrentState);
            const UINT64 endOff = (srcOff <= (UINT64_MAX - copyBytes)) ? (srcOff + copyBytes) : UINT64_MAX;
            GpuWrittenResourceTracker::Instance().MarkWritten(srcRes, srcOff, endOff);
        }
        retainBoth();
        return true;
    }
    if (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        srcDesc.Dimension != shadowDesc.Dimension ||
        srcDesc.SampleDesc.Count > 1u || shadowDesc.SampleDesc.Count > 1u) {
        return false;
    }
    const UINT srcMips = srcDesc.MipLevels ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
    const UINT srcArray = (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (srcDesc.DepthOrArraySize ? static_cast<UINT>(srcDesc.DepthOrArraySize) : 1u);
    const UINT srcPlanes = HasStencilPlaneFormat(srcDesc.Format) ? 2u : 1u;
    const UINT srcTotalSubres = srcMips * srcArray * srcPlanes;
    const UINT shMips = shadowDesc.MipLevels ? static_cast<UINT>(shadowDesc.MipLevels) : 1u;
    const UINT shArray = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (shadowDesc.DepthOrArraySize ? static_cast<UINT>(shadowDesc.DepthOrArraySize) : 1u);
    const UINT shTotalSubres = shMips * shArray;
    if (entry.subresource >= srcTotalSubres || entry.shadowSubresource >= shTotalSubres) {
        return false;
    }

    if (entry.isDepthStencil) {
        if (!HasStencilPlaneFormat(srcDesc.Format)) {
            // Single-plane depth textures (D32_FLOAT/R32_TYPELESS, D16_UNORM/R16_TYPELESS)
            // are copy-compatible with their typeless colour twin via CopyTextureRegion below.
        } else if (entry.plane == 0u) {
            if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
                return false;
            }
            if (isPreSync) {
                // Tiled lighting writes plane 0 material classes from scratch via compute UAV
                // and subsequent draws only depth-test against it; register for post-sync blit.
                retainBoth();
                return true;
            }
            if (!outClobberedGraphicsAndHeaps) {
                return false;
            }
            auto blitPass = ScarlettDepthPlaneBlitPass::AcquireForDevice(device_.Get());
            if (!blitPass || !blitPass->RecordBlit(
                    list, srcRes, shadowRes, entry.subresource, entry.shadowSubresource,
                    sourceCurrentState, shadowCurrentState, outKeepAlive)) {
                return false;
            }
            GpuWrittenResourceTracker::Instance().MarkWritten(srcRes, 0ull, UINT64_MAX);
            *outClobberedGraphicsAndHeaps = true;
            return true;
        } else if (entry.plane != 1u || srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return false;
        } else {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT srcFootprint{};
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT shFootprint{};
            UINT64 srcTotalBytes = 0ull;
            UINT64 srcRowBytes = 0ull;
            UINT64 shRowBytes = 0ull;
            device_->GetCopyableFootprints(
                &srcDesc, entry.subresource, 1u, 0ull, &srcFootprint, nullptr, &srcRowBytes, &srcTotalBytes);
            device_->GetCopyableFootprints(
                &shadowDesc, entry.shadowSubresource, 1u, 0ull, &shFootprint, nullptr, &shRowBytes, nullptr);
            if (srcTotalBytes == 0ull || srcTotalBytes == UINT64_MAX ||
                srcRowBytes == 0ull || srcRowBytes != shRowBytes ||
                srcFootprint.Footprint.Format != shFootprint.Footprint.Format ||
                srcFootprint.Footprint.Width != shFootprint.Footprint.Width ||
                srcFootprint.Footprint.Height != shFootprint.Footprint.Height ||
                srcFootprint.Footprint.Depth != shFootprint.Footprint.Depth ||
                srcFootprint.Footprint.RowPitch < shFootprint.Footprint.RowPitch) {
                return false;
            }
            // One R8 staging layout for both copies. Depth-stencil planes
            // can require stricter row alignment than the color twin.
            // Parallel command lists can record in a different order from submission.
            // The submission retains this allocation through both copies.
            ComPtr<ID3D12Resource> stagingBuf = CreateStencilCopyStagingBuffer(srcTotalBytes);
            if (!stagingBuf) {
                return false;
            }
            D3D12_TEXTURE_COPY_LOCATION srcTexLoc{};
            srcTexLoc.pResource = srcRes;
            srcTexLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcTexLoc.SubresourceIndex = entry.subresource;
            D3D12_TEXTURE_COPY_LOCATION shTexLoc{};
            shTexLoc.pResource = shadowRes;
            shTexLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            shTexLoc.SubresourceIndex = entry.shadowSubresource;
            D3D12_TEXTURE_COPY_LOCATION srcBufLoc{};
            srcBufLoc.pResource = stagingBuf.Get();
            srcBufLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcBufLoc.PlacedFootprint = srcFootprint;
            if (isPreSync) {
                emitTransition(srcRes, entry.subresource, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyTextureRegion(&srcBufLoc, 0u, 0u, 0u, &srcTexLoc, nullptr);
                emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                emitTransition(shadowRes, entry.shadowSubresource, shadowCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyTextureRegion(&shTexLoc, 0u, 0u, 0u, &srcBufLoc, nullptr);
                emitTransition(srcRes, entry.subresource, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceCurrentState);
                emitTransition(shadowRes, entry.shadowSubresource, D3D12_RESOURCE_STATE_COPY_DEST, shadowCurrentState);
                emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            } else {
                emitTransition(shadowRes, entry.shadowSubresource,
                               shadowCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyTextureRegion(&srcBufLoc, 0u, 0u, 0u, &shTexLoc, nullptr);
                emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                emitTransition(srcRes, entry.subresource, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
                list->CopyTextureRegion(&srcTexLoc, 0u, 0u, 0u, &srcBufLoc, nullptr);
                emitTransition(shadowRes, entry.shadowSubresource,
                               D3D12_RESOURCE_STATE_COPY_SOURCE, shadowCurrentState);
                emitTransition(srcRes, entry.subresource, D3D12_RESOURCE_STATE_COPY_DEST, sourceCurrentState);
                emitTransition(stagingBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                ScarlettDepthPlaneBlitPass::RecordStencilCopyTelemetry();
                GpuWrittenResourceTracker::Instance().MarkWritten(srcRes, 0ull, UINT64_MAX);
            }
            retainBoth(stagingBuf.Get());
            return true;
        }
    }

    if (!AreCopyCompatibleTextureFormats(srcDesc.Format, shadowDesc.Format)) {
        return false;
    }
    const UINT srcMip = entry.subresource % srcMips;
    const UINT shMip = entry.shadowSubresource % shMips;
    if (srcMip >= 32u || shMip >= 32u) {
        return false;
    }
    const UINT64 srcW = (std::max)(UINT64{1u}, srcDesc.Width >> srcMip);
    const UINT64 shW = (std::max)(UINT64{1u}, shadowDesc.Width >> shMip);
    const UINT srcH = (std::max)(UINT{1u}, srcDesc.Height >> srcMip);
    const UINT shH = (std::max)(UINT{1u}, shadowDesc.Height >> shMip);
    const UINT srcD = (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? (std::max)(UINT{1u}, static_cast<UINT>(srcDesc.DepthOrArraySize) >> srcMip)
        : 1u;
    const UINT shD = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? (std::max)(UINT{1u}, static_cast<UINT>(shadowDesc.DepthOrArraySize) >> shMip)
        : 1u;
    if (srcW != shW || srcH != shH || srcD != shD) {
        return false;
    }
    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = srcRes;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = entry.subresource;
    D3D12_TEXTURE_COPY_LOCATION shLoc{};
    shLoc.pResource = shadowRes;
    shLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    shLoc.SubresourceIndex = entry.shadowSubresource;
    if (isPreSync) {
        emitTransition(srcRes, entry.subresource, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        emitTransition(shadowRes, entry.shadowSubresource, shadowCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyTextureRegion(&shLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        emitTransition(srcRes, entry.subresource, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceCurrentState);
        emitTransition(shadowRes, entry.shadowSubresource, D3D12_RESOURCE_STATE_COPY_DEST, shadowCurrentState);
    } else {
        emitTransition(shadowRes, entry.shadowSubresource, shadowCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        emitTransition(srcRes, entry.subresource, sourceCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyTextureRegion(&srcLoc, 0u, 0u, 0u, &shLoc, nullptr);
        emitTransition(shadowRes, entry.shadowSubresource, D3D12_RESOURCE_STATE_COPY_SOURCE, shadowCurrentState);
        emitTransition(srcRes, entry.subresource, D3D12_RESOURCE_STATE_COPY_DEST, sourceCurrentState);
        GpuWrittenResourceTracker::Instance().MarkWritten(srcRes, 0ull, UINT64_MAX);
        if (entry.isDepthStencil) {
            ScarlettDepthPlaneBlitPass::RecordSinglePlaneCopyTelemetry();
        }
    }
    retainBoth();
    return true;
}

void ScarlettDescriptorBridge::PurgeNativeViewResource(
    ID3D12Resource* resource,
    bool allowComDeref,
    bool enqueueRebind) const noexcept
{
    if (!resource || nativeViewResIndexTotal_.load(std::memory_order_acquire) == 0ull) {
        return;
    }
    ID3D12Resource* const unwrapped =
        allowComDeref ? ScarlettResource::UnwrapIfMaterialized(resource) : nullptr;
    std::array<const ID3D12Resource*, 2u> targets{};
    size_t targetCount = 0u;
    targets[targetCount++] = resource;
    if (unwrapped && unwrapped != resource) {
        targets[targetCount++] = unwrapped;
    }
    for (size_t t = 0u; t < targetCount; ++t) {
        const ID3D12Resource* const key = targets[t];
        for (;;) {
            std::array<NativeViewResIndexEntry, 64u> batch{};
            size_t batchCount = 0u;
            bool more = false;
            std::array<std::shared_ptr<const NativeView>, 64u> toRelease{};
            size_t releaseCount = 0u;
            {
                BridgeSharedLockGuard bridgeLock(*this);
                {
                    auto& shard = NativeViewResIndexShardFor(key);
                    std::shared_lock idxLock(shard.lock);
                    const auto idxIt = shard.entries.find(key);
                    if (idxIt != shard.entries.end()) {
                        batchCount = idxIt->second.CopyBatch(batch.data(), batch.size(), more);
                    }
                }
                if (batchCount == 0u) {
                    break;
                }
                bool madeProgress = false;
                for (size_t i = 0u; i < batchCount; ++i) {
                    Heap* const heapPtr = batch[i].heap;
                    const UINT slot = batch[i].slot;
                    if (!heapPtr || !heapPtr->viewStripes_ || slot >= heapPtr->LogicalCount()) {
                        RemoveNativeViewIndexEntryLocked(key, heapPtr, slot);
                        madeProgress = true;
                        continue;
                    }
                    Heap& heap = *heapPtr;
                    auto& stripe = heap.ViewStripe(slot);
                    std::lock_guard viewLock(stripe.mutex);
                    const auto viewIt = stripe.views.find(slot);
                    if (viewIt == stripe.views.end() || !viewIt->second) {
                        RemoveNativeViewIndexEntryLocked(key, heapPtr, slot);
                        madeProgress = true;
                        continue;
                    }
                    const NativeView& view = *viewIt->second;
                    if (view.resource.Get() != key && view.counter.Get() != key) {
                        RemoveNativeViewIndexEntryLocked(key, heapPtr, slot);
                        madeProgress = true;
                        continue;
                    }
                    std::shared_ptr<const NativeView> removed = std::move(viewIt->second);
                    stripe.views.erase(viewIt);
                    if (slot < heap.DirectVisibleCount() && removed->isBindlessUmaCandidate) {
                        stripe.bufferSrvCount.fetch_sub(1u, std::memory_order_release);
                    }
                    UnindexNativeViewLocked(&heap, slot, *removed);
                    heap.slotQuickKeys_[slot].store(0u, std::memory_order_release);
                    heap.SetDirty(slot, false);
                    ClearNativeViewSlot(heap, slot);
                    heap.SetEncodedStride(slot, 0u);
                    heap.initialized_[slot].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                    const bool isDirectTexSrv =
                        (slot < heap.DirectVisibleCount() && !removed->unordered &&
                         removed->srv.ViewDimension >= D3D12_SRV_DIMENSION_TEXTURE1D &&
                         removed->srv.ViewDimension <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY);
                    if (!enqueueRebind && isDirectTexSrv) {
                        // Mark only the token whose descriptor was evicted. A
                        // CPU copy into this slot may already refer to another view.
                        uint64_t evictedSig = 0ull;
                        CpuMirrorToken token{};
                        if (auto* sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                            sigs && slot < heap.lastSyncedTokenSigCount_ &&
                            ReadCpuMirrorSlotToken(heap, slot, token) &&
                            token.magic == kCpuMirrorTokenMagic) {
                            const uint64_t tokenSig = ComputeCpuMirrorTokenSig(token);
                            if (sigs[slot].load(std::memory_order_acquire) == tokenSig) {
                                evictedSig = ComputeEvictedTokenSig(tokenSig);
                            }
                        }
                        heap.StoreLastSyncedTokenSig(slot, evictedSig);
                        heap.ClearDeferredTexPending(slot);
                        d3d12_internal::cmdlist3d::uma_internal::NoteColdBindlessSlotPurged(
                            (evictedSig != 0ull) ? heap.cpuRanges_[0].At(slot) : 0ull,
                            removed->resource.Get());
                    } else {
                        // Clear lastSyncedTokenSig_[slot] after kSlotStateUninitialized so any
                        // subsequent draw access, vaRebindDirty, or mip-upgrade rebind cleanly
                        // re-materializes the slot instead of permanently leaving it NULL.
                        heap.StoreLastSyncedTokenSig(slot, 0ull);
                    }
                    heap.InvalidateWriteMemo(slot);
                    if (enqueueRebind && isDirectTexSrv) {
                        // A bindless shader can reach this slot without a root-table
                        // lookup. Recheck the original title descriptor before the
                        // heap is submitted again, even if its bytes are unchanged.
                        if (heap.mirrorXboxCpu_) {
                            heap.EnqueueVaRebindDirtySlot(slot);
                        } else if (heap.GetPendingRawSlot(slot)) {
                            heap.SetDeferredTexPending(slot);
                        }
                    }
                    toRelease[releaseCount++] = std::move(removed);
                    madeProgress = true;
                }
                if (!madeProgress) {
                    more = false;
                }
            }
            for (size_t i = 0u; i < releaseCount; ++i) {
                toRelease[i].reset();
            }
            if (!more) {
                break;
            }
        }
    }
}

bool ScarlettDescriptorBridge::StageUnalignedCbvToScratch(UINT64 srcAddr,
    UINT srcSize,
    D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc,
    ComPtr<ID3D12Resource>* outScratchResource) const noexcept
{
    outDesc = {};
    if (outScratchResource) {
        outScratchResource->Reset();
    }
    if (!device_ || srcAddr == 0ull || srcSize == 0u) {
        return false;
    }
    constexpr UINT kAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    constexpr UINT kMaxCbvBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
    const UINT copySize = (std::min)(srcSize, kMaxCbvBytes);
    if (srcAddr > UINT64_MAX - copySize) {
        return false;
    }
    const UINT alignedSize = (copySize + (kAlignment - 1u)) & ~(kAlignment - 1u);
    if (alignedSize == 0u || alignedSize > kMaxCbvBytes || alignedSize > kUnalignedCbvScratchBytes) {
        return false;
    }
    uint8_t* mapped = unalignedCbvScratchMapped_.load(std::memory_order_acquire);
    D3D12_GPU_VIRTUAL_ADDRESS gpuBase = unalignedCbvScratchGpuBase_.load(std::memory_order_acquire);
    if (!mapped || gpuBase == 0ull) {
        std::lock_guard<std::mutex> lock(unalignedCbvScratchMutex_);
        mapped = unalignedCbvScratchMapped_.load(std::memory_order_acquire);
        gpuBase = unalignedCbvScratchGpuBase_.load(std::memory_order_acquire);
        if (!mapped || gpuBase == 0ull) {
            D3D12_HEAP_PROPERTIES heapProps{};
            heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bufDesc{};
            bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bufDesc.Alignment = 0ull;
            bufDesc.Width = kUnalignedCbvScratchBytes;
            bufDesc.Height = 1u;
            bufDesc.DepthOrArraySize = 1u;
            bufDesc.MipLevels = 1u;
            bufDesc.Format = DXGI_FORMAT_UNKNOWN;
            bufDesc.SampleDesc = {1u, 0u};
            bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bufDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
            ComPtr<ID3D12Resource> created;
            if (FAILED(device_->CreateCommittedResource(
                    &heapProps, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
                    nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
                return false;
            }
            void* ptr = nullptr;
            const D3D12_RANGE readRange{0u, 0u};
            if (FAILED(created->Map(0u, &readRange, &ptr)) || !ptr) {
                return false;
            }
            const D3D12_GPU_VIRTUAL_ADDRESS va = created->GetGPUVirtualAddress();
            if (va == 0ull || (va % kAlignment) != 0ull) {
                created->Unmap(0u, nullptr);
                return false;
            }
            static_cast<void>(created->SetName(L"Scarlett unaligned CBV scratch"));
            unalignedCbvScratch_ = std::move(created);
            unalignedCbvScratchGpuBase_.store(va, std::memory_order_release);
            unalignedCbvScratchMapped_.store(static_cast<uint8_t*>(ptr), std::memory_order_release);
            mapped = static_cast<uint8_t*>(ptr);
            gpuBase = va;
        }
    }
    UINT64 sliceOffset = 0ull;
    for (;;) {
        UINT64 cur = unalignedCbvScratchCursor_.load(std::memory_order_relaxed);
        UINT64 off = cur % kUnalignedCbvScratchBytes;
        UINT64 next = cur + alignedSize;
        if (off + alignedSize > kUnalignedCbvScratchBytes) {
            off = 0ull;
            next = (cur - (cur % kUnalignedCbvScratchBytes)) + kUnalignedCbvScratchBytes + alignedSize;
        }
        if (unalignedCbvScratchCursor_.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            sliceOffset = off;
            break;
        }
    }
    const void* srcPtr = reinterpret_cast<const void*>(static_cast<uintptr_t>(srcAddr));
    if (!descriptor_bridge_detail::SehCopyMemory(mapped + sliceOffset, srcPtr, copySize)) {
        return false;
    }
    if (alignedSize > copySize) {
        std::memset(mapped + sliceOffset + copySize, 0, alignedSize - copySize);
    }
    outDesc.BufferLocation = gpuBase + sliceOffset;
    outDesc.SizeInBytes = alignedSize;
    if (outScratchResource) {
        *outScratchResource = unalignedCbvScratch_;
    }
    return true;
}

} // namespace pc_compat
