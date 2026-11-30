#include "../scarlett_descriptor_bridge.h"

namespace pc_compat {

bool ScarlettDescriptorBridge::TryReuseIdenticalSrvSlot(SIZE_T destination,
    const void* expectedBytes,
    UINT expectedBytesLen,
    D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
    bool* outMirrored) const
{
    if (outNativeCpu) {
        *outNativeCpu = {};
    }
    if (outMirrored) {
        *outMirrored = false;
    }
    if (!expectedBytes || expectedBytesLen == 0u || expectedBytesLen > 64u) {
        return false;
    }
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
    if (!span.heap) {
        return false;
    }
    const Heap& heap = *span.heap;
    if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
        return false;
    }
    // Validate native bytes and repair the title alias under the same stripe
    // used by descriptor writers. Do not restore a stale alias over a new view.
    std::lock_guard viewLock(heap.ViewStripe(span.index).mutex);
    if (heap.initialized_[span.index].load(std::memory_order_acquire) != Heap::kSlotStateNative ||
        heap.HasMetaBit(span.index) || heap.IsDirty(span.index) || heap.IsPendingRawDirty(span.index)) {
        return false;
    }
    const UINT descBytes = heap.cpuRanges_[1].increment;
    if (descBytes == 0u || descBytes > 64u || expectedBytesLen != descBytes) {
        return false;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(span.index);
    uint8_t curNative[64]{};
    if (!descriptor_bridge_detail::SehCopyMemory(
            curNative, reinterpret_cast<const void*>(nativeSlot.ptr), descBytes)) {
        return false;
    }
    if (std::memcmp(curNative, expectedBytes, descBytes) != 0) {
        return false;
    }
    if (heap.mirrorXboxCpu_) {
        if (!CanMirror(span)) {
            return false;
        }
        void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(heap.cpuRanges_[0].At(span.index)));
        uint8_t curAlias[64]{};
        if (!descriptor_bridge_detail::SehCopyMemory(curAlias, aliasDst, descBytes)) {
            return false;
        }
        if (std::memcmp(curAlias, expectedBytes, descBytes) != 0) {
            if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, expectedBytes, descBytes)) {
                return false;
            }
        }
        if (outMirrored) {
            *outMirrored = true;
        }
    }
    if (outNativeCpu) {
        *outNativeCpu = nativeSlot;
    }
    return true;
}

HRESULT ScarlettDescriptorBridge::WriteSyntheticDescriptor(SIZE_T destination,
    const void* tokenBytes,
    UINT tokenBytesLen,
    D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
    bool* outMirrored,
    UINT encodedStride) noexcept
{
    if (outNativeCpu) {
        *outNativeCpu = {};
    }
    if (outMirrored) {
        *outMirrored = false;
    }
    if (!tokenBytes || tokenBytesLen < synthetic_descriptor::kMinSyntheticBytes) {
        return E_INVALIDARG;
    }
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
    if (!span.heap) {
        return E_INVALIDARG;
    }
    Heap& heap = *span.heap;
    ClearPendingRawSlot(heap, span.index);
    if (!heap.mirrorXboxCpu_) {
        return S_FALSE;
    }
    const UINT stride = heap.cpuRanges_[0].increment;
    if (stride < synthetic_descriptor::kMinSyntheticBytes || stride > 64u || tokenBytesLen < stride) {
        return S_FALSE;
    }
    if (!CanMirror(span)) {
        return E_ACCESSDENIED;
    }
    std::lock_guard viewLock(heap.ViewStripe(span.index).mutex);
    ClearNativeViewSlot(heap, span.index);
    (void)ResetNativeViewLocked(heap, span.index);
    heap.initialized_[span.index].store(Heap::kSlotStateUninitialized, std::memory_order_release);
    heap.SetEncodedStride(span.index, 0u);
    if (heap.HasMetaBit(span.index)) {
        std::unique_lock heapLock(heap.heapMutex_);
        if (!heap.uavShadowSlots_.empty() && heap.EraseUavShadowLocked(span.index)) {
            heap.uavShadowCount_.store(
                static_cast<uint32_t>(heap.uavShadowSlots_.size()), std::memory_order_release);
        }
        if (!heap.lazyUavSlots_.empty() && heap.lazyUavSlots_.erase(span.index) != 0u) {
            heap.lazyUavCount_.store(
                static_cast<uint32_t>(heap.lazyUavSlots_.size()), std::memory_order_release);
        }
        if (!heap.lazySrvSlots_.empty() && heap.lazySrvSlots_.erase(span.index) != 0u) {
            heap.lazySrvCount_.store(
                static_cast<uint32_t>(heap.lazySrvSlots_.size()), std::memory_order_release);
        }
        heap.ClearMetaBit(span.index);
    }
    void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(heap.cpuRanges_[0].At(span.index)));
    if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, tokenBytes, stride)) {
        return E_ACCESSDENIED;
    }
    heap.initialized_[span.index].store(Heap::kSlotStateSynthetic, std::memory_order_release);
    heap.SetEncodedStride(span.index, encodedStride);
    if (auto* sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) {
        if (span.index < heap.lastSyncedTokenSigCount_) {
            sigs[span.index].store(0ull, std::memory_order_release);
        }
    }
    heap.ClearDirectCbvSlotBound(span.index);
    if (outNativeCpu) {
        *outNativeCpu = heap.CpuAt(span.index);
    }
    if (outMirrored) {
        *outMirrored = true;
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::CreateShaderResourceViewWithNativeCpu(ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
    void* outDescBytes,
    UINT outDescMaxBytes,
    UINT* outDescBytesLen,
    bool* outMirrored,
    bool skipReconcileForTrustedBuffer)
{
    if (outNativeCpu) {
        *outNativeCpu = {};
    }
    if (outDescBytesLen) {
        *outDescBytesLen = 0u;
    }
    if (outMirrored) {
        *outMirrored = false;
    }
    if (skipReconcileForTrustedBuffer && resource && desc) {
        return WriteWithNativeOutput<&ID3D12Device::CreateShaderResourceView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, outNativeCpu,
            outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored, resource, desc);
    }
    if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
        const D3D12_RESOURCE_DESC& plannedDesc = sr->PlannedNativeDesc();
        const D3D12_RESOURCE_DESC& scarlettDesc = sr->ScarlettDesc();
        constexpr D3D12_RESOURCE_FLAGS kNativeRtDsFlags =
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        constexpr D3D12_RESOURCE_FLAGS kTitleGpuWriteFlags =
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const bool shouldDefer =
            ((plannedDesc.Flags & kNativeRtDsFlags) != 0) ||
            ((scarlettDesc.Flags & kTitleGpuWriteFlags) != 0) ||
            (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
             sr->EstimatedBytes() >= 256ull * 1024ull);
        if (shouldDefer) {
            return RecordLazyShaderResourceView(
                sr, desc, dest, outNativeCpu, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored);
        }
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
    ScarlettViewReconcileResult result{};
    desc = ReconcileDesktopSrvDesc(
        *device_.Get(), resource, desc, reconciled, DXGI_FORMAT_UNKNOWN, &result);
    if (result.descReadFailed || (!resource && !desc)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    if (result.unsupportedOnDevice) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    const bool hadInputResource = (resource != nullptr);
    resource = ScarlettResource::Unwrap(resource);
    if (hadInputResource && !resource) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_OUTOFMEMORY;
    }
    return WriteWithNativeOutput<&ID3D12Device::CreateShaderResourceView>(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, outNativeCpu,
        outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored, resource, desc);
}

HRESULT ScarlettDescriptorBridge::CreateUnorderedAccessViewWithNativeCpu(ID3D12Resource* resource, ID3D12Resource* counter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
    const D3D12_RESOURCE_DESC* knownNativeDesc)
{
    if (outNativeCpu) {
        *outNativeCpu = {};
    }
    if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
        return RecordLazyUnorderedAccessView(sr, counter, desc, dest, outNativeCpu);
    }
    auto* original = resource;
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc = desc;
    resource = ScarlettResource::Unwrap(resource);
    counter = ScarlettResource::Unwrap(counter);
    if (!resource && (!desc || counter)) {
        return E_INVALIDARG;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
    ScarlettViewReconcileResult uavDiag{};
    desc = ReconcileDesktopUavDesc(*device_.Get(), original, rawDesc, reconciled, DXGI_FORMAT_UNKNOWN, &uavDiag);
    if (uavDiag.descReadFailed || (!resource && !desc)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    if (!resource) {
        return WriteWithNativeCpu<&ID3D12Device::CreateUnorderedAccessView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, outNativeCpu, resource, counter, desc);
    }

    const D3D12_RESOURCE_DESC resDesc = knownNativeDesc ? *knownNativeDesc : resource->GetDesc();
    const bool needsShadow =
        !(resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        uavDiag.requiresTypelessResource ||
        uavDiag.unsupportedOnDevice ||
        resDesc.SampleDesc.Count > 1u ||
        (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         desc && desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
         desc->Texture2DArray.ArraySize != UINT_MAX &&
         (UINT64{desc->Texture2DArray.FirstArraySlice} + UINT64{desc->Texture2DArray.ArraySize}) >
             resDesc.DepthOrArraySize);

    if (!needsShadow) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effectiveDesc =
            ClampUavDescToResource(resDesc, desc, clampedDesc);
        return WriteWithNativeCpu<&ID3D12Device::CreateUnorderedAccessView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, outNativeCpu, resource, counter, effectiveDesc);
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC rawSnapshot{};
    const bool hasRawSnapshot = rawDesc && view_reconcile_detail::ReadDescSafe(rawDesc, rawSnapshot);
    const DXGI_FORMAT requestedViewFmt = hasRawSnapshot
        ? TranslateScarlettFormatToDesktop(rawSnapshot.Format, ScarlettFormatUse::UnorderedAccess)
        : DXGI_FORMAT_UNKNOWN;

    D3D12_RESOURCE_DESC shadowDesc = resDesc;
    shadowDesc.Alignment = 0;
    shadowDesc.SampleDesc = {1u, 0u};
    shadowDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        shadowDesc.Format = DXGI_FORMAT_UNKNOWN;
        shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    } else {
        shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        shadowDesc.Format = MapShadowUavResourceFormat(shadowDesc.Format, requestedViewFmt);
        if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            desc && desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
            const UINT64 requestedCount = desc->Texture2DArray.ArraySize == UINT_MAX
                ? 1ull
                : (std::max)(UINT64{1u}, UINT64{desc->Texture2DArray.ArraySize});
            const UINT64 slices = UINT64{desc->Texture2DArray.FirstArraySlice} + requestedCount;
            if (slices > shadowDesc.DepthOrArraySize && slices <= 2048ull) {
                shadowDesc.DepthOrArraySize = static_cast<UINT16>(slices);
            }
        }
    }

    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
    ComPtr<ID3D12Resource> shadowResource;
    const D3D12_RESOURCE_STATES shadowInitialState =
        (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
            ? D3D12_RESOURCE_STATE_COMMON
            : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const HRESULT createHr = device_->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &shadowDesc, shadowInitialState,
        nullptr, IID_PPV_ARGS(shadowResource.GetAddressOf()));
    if (FAILED(createHr) || !shadowResource) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }

    static_cast<void>(shadowResource->SetName(L"Scarlett UAV shadow"));
    D3D12_UNORDERED_ACCESS_VIEW_DESC shadowInputDesc{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowRawInput = rawDesc;
    if (hasRawSnapshot) {
        shadowInputDesc = rawSnapshot;
        shadowInputDesc.Format = MapShadowUavViewFormat(requestedViewFmt);
        shadowRawInput = &shadowInputDesc;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC shadowReconciled{};
    ScarlettViewReconcileResult shadowDiag{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc = ReconcileDesktopUavDesc(
        *device_.Get(), shadowResource.Get(), shadowRawInput, shadowReconciled, DXGI_FORMAT_UNKNOWN, &shadowDiag);
    if (shadowDiag.descReadFailed || shadowDiag.unsupportedOnDevice) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC clampedShadowDesc{};
    shadowUavDesc = ClampUavDescToResource(shadowResource->GetDesc(), shadowUavDesc, clampedShadowDesc);

    ID3D12Resource* effectiveCounter = counter;
    if (effectiveCounter &&
        (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
         !shadowUavDesc || shadowUavDesc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
         shadowUavDesc->Buffer.StructureByteStride == 0u ||
         !(effectiveCounter->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        effectiveCounter = nullptr;
    }
    const UINT shadowEncodedStride = ViewStride(shadowUavDesc);
    if (effectiveCounter == nullptr && shadowUavDesc != nullptr) {
        if (shadowUavDesc != &clampedShadowDesc) {
            clampedShadowDesc = *shadowUavDesc;
        }
        if (TryConvertStructuredBufferUavToRaw(clampedShadowDesc)) {
            shadowUavDesc = &clampedShadowDesc;
        }
    }
    UavShadowEntry shadowEntry = BuildUavShadowEntry(
        std::move(shadowResource), resource, resDesc,
        hasRawSnapshot ? &rawSnapshot : desc, shadowUavDesc);
    return WriteUavWithShadow(dest, std::move(shadowEntry), effectiveCounter, shadowUavDesc, outNativeCpu, shadowEncodedStride);
}

HRESULT ScarlettDescriptorBridge::RecordLazyShaderResourceView(ScarlettResource* sr,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
    void* outDescBytes,
    UINT outDescMaxBytes,
    UINT* outDescBytesLen,
    bool* outMirrored)
{
    if (outNativeCpu) {
        *outNativeCpu = {};
    }
    if (outDescBytesLen) {
        *outDescBytesLen = 0u;
    }
    if (outMirrored) {
        *outMirrored = false;
    }
    if (!sr) {
        return E_INVALIDARG;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC rawCopy{};
    const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
    if (desc && !hasRawDesc) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
    ScarlettViewReconcileResult srvDiag{};
    const D3D12_SHADER_RESOURCE_VIEW_DESC* effDesc = ReconcileDesktopSrvDesc(
        *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled, DXGI_FORMAT_UNKNOWN, &srvDiag);
    if (srvDiag.descReadFailed) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    if (srvDiag.unsupportedOnDevice) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }

    LazySrvSlot lazySlot{};
    lazySlot.resourceHandle = sr->GetLazyHandle();
    if (!lazySlot.resourceHandle) {
        return E_OUTOFMEMORY;
    }
    lazySlot.hasRawDesc = hasRawDesc;
    if (hasRawDesc) {
        lazySlot.rawDesc = rawCopy;
    }
    lazySlot.materialized = false;

    const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = MakeNullSrvDesc(sr->PlannedNativeDesc(), effDesc);
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
    if (!span.heap) {
        return E_INVALIDARG;
    }
    if (!CanMirror(span)) {
        return E_ACCESSDENIED;
    }
    ClearPendingRawSlot(*span.heap, span.index);
    const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
    std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
    (void)ResetNativeViewLocked(*span.heap, span.index);
    span.heap->SetEncodedStride(span.index, ViewStride(effDesc));
    device_->CreateShaderResourceView(nullptr, &nullSrv, nativeSlot);
    if (span.heap->HasRawTwinStaging()) {
        CopyNullRawTwinToHandle(*span.heap, span.heap->RawTwinStagingCpuAt(span.index));
    }
    if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_) {
        CpuMirrorToken mirrorTok{};
        const bool hasTok = InternLazySrvMirrorToken(
            lazySlot.resourceHandle, hasRawDesc ? &rawCopy : nullptr, ViewStride(effDesc), mirrorTok);
        if (!Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored,
                     hasTok ? &mirrorTok : nullptr, !hasTok)) {
            return E_ACCESSDENIED;
        }
    } else {
        if (!Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored)) {
            return E_ACCESSDENIED;
        }
    }
    {
        std::unique_lock heapLock(span.heap->heapMutex_);
        if (!span.heap->uavShadowSlots_.empty()) {
            if (span.heap->EraseUavShadowLocked(span.index)) {
                span.heap->uavShadowCount_.store(
                    static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
            }
        }
        if (!span.heap->lazyUavSlots_.empty()) {
            if (span.heap->lazyUavSlots_.erase(span.index) != 0u) {
                span.heap->lazyUavCount_.store(
                    static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
            }
        }
        span.heap->lazySrvSlots_[span.index] = std::move(lazySlot);
        span.heap->lazySrvCount_.store(
            static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
        span.heap->SetMetaBit(span.index);
    }
    if (outNativeCpu) {
        *outNativeCpu = nativeSlot;
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::RecordDeferredUmaTextureSrv(
    const DeferredUmaTexMirrorDesc& deferredDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
    uint8_t* outDescBytes,
    UINT outDescMaxBytes,
    UINT* outDescBytesLen,
    bool* outMirrored) noexcept
{
    if (outNativeCpu) {
        *outNativeCpu = {};
    }
    if (outDescBytesLen) {
        *outDescBytesLen = 0u;
    }
    if (outMirrored) {
        *outMirrored = false;
    }
    if (!device_ || deferredDesc.titleAddr == 0ull || deferredDesc.backingBytes == 0ull) {
        return E_INVALIDARG;
    }
    const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = MakeNullDeferredTexSrvDesc(deferredDesc);
    std::shared_ptr<const NativeView> displacedView;
    D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot{};
    uint64_t trackedHeapId = 0ull;
    uint64_t trackedTokenSig = 0ull;
    UINT trackedSlot = 0u;
    HRESULT hr = S_OK;
    {
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        if (!span.heap) {
            return E_INVALIDARG;
        }
        if (!CanMirror(span)) {
            return E_ACCESSDENIED;
        }
        ClearPendingRawSlot(*span.heap, span.index);
        const bool canMirrorToken =
            cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            span.heap->mirrorXboxCpu_ &&
            span.heap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken);
        if (!canMirrorToken) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        CpuMirrorToken mirrorTok{};
        if (!InternDeferredUmaTexMirrorToken(deferredDesc, mirrorTok)) {
            return E_OUTOFMEMORY;
        }
        if (span.heap->HasMetaBit(span.index)) {
            span.heap->InvalidateWriteMemo(span.index);
            std::unique_lock heapLock(span.heap->heapMutex_);
            if (!span.heap->uavShadowSlots_.empty() &&
                span.heap->EraseUavShadowLocked(span.index)) {
                span.heap->uavShadowCount_.store(
                    static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
            }
            if (!span.heap->lazyUavSlots_.empty() &&
                span.heap->lazyUavSlots_.erase(span.index) != 0u) {
                span.heap->lazyUavCount_.store(
                    static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
            }
            if (!span.heap->lazySrvSlots_.empty() &&
                span.heap->lazySrvSlots_.erase(span.index) != 0u) {
                span.heap->lazySrvCount_.store(
                    static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
            }
            span.heap->ClearMetaBit(span.index);
        }
        nativeSlot = span.heap->CpuAt(span.index);
        std::unique_lock<std::recursive_mutex> viewLock;
        if (span.heap->viewStripes_) {
            viewLock = std::unique_lock(span.heap->ViewStripe(span.index).mutex);
            displacedView = ResetNativeViewLocked(*span.heap, span.index);
            span.heap->SetEncodedStride(span.index, 0u);
        }
        device_->CreateShaderResourceView(nullptr, &nullSrv, nativeSlot);
        if (span.heap->HasRawTwinStaging()) {
            CopyNullRawTwinToHandle(*span.heap, span.heap->RawTwinStagingCpuAt(span.index));
        }
        if (!Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored,
                     &mirrorTok, false)) {
            hr = E_ACCESSDENIED;
        } else {
            trackedHeapId = span.heap->heapId_;
            trackedTokenSig = ComputeCpuMirrorTokenSig(mirrorTok);
            trackedSlot = span.index;
        }
    }
    displacedView.reset();
    if (FAILED(hr)) {
        return hr;
    }
    if (trackedHeapId != 0ull) {
        TrackDeferredVaSlot(deferredDesc.titleAddr, trackedHeapId, trackedSlot, 0ull, trackedTokenSig);
    }
    if (outNativeCpu) {
        *outNativeCpu = nativeSlot;
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::RecordLazyUnorderedAccessView(ScarlettResource* sr, ID3D12Resource* counter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu)
{
    if (outNativeCpu) {
        *outNativeCpu = {};
    }
    if (!sr) {
        return E_INVALIDARG;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC rawCopy{};
    const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
    if (desc && !hasRawDesc) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
    ScarlettViewReconcileResult uavDiag{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = ReconcileDesktopUavDesc(
        *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled, DXGI_FORMAT_UNKNOWN, &uavDiag);
    if (uavDiag.descReadFailed) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_INVALIDARG;
    }

    LazyUavSlot lazySlot{};
    lazySlot.resourceHandle = sr->GetLazyHandle();
    if (!lazySlot.resourceHandle) {
        return E_OUTOFMEMORY;
    }
    if (counter) {
        if (auto* csr = ScarlettResource::TryFromResource(counter); csr && !csr->IsMaterialized()) {
            lazySlot.counterHandle = csr->GetLazyHandle();
            if (!lazySlot.counterHandle) {
                return E_OUTOFMEMORY;
            }
        } else {
            lazySlot.eagerCounter = counter;
        }
    }
    lazySlot.hasRawDesc = hasRawDesc;
    if (hasRawDesc) {
        lazySlot.rawDesc = rawCopy;
    }

    const D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav = MakeNullUavDesc(sr->PlannedNativeDesc(), effDesc);
    UINT64 maxTagSlots = 0ull;
    ID3D12Resource* const lazyTagBuf = GetOrCreateLazyUavTagBuffer(maxTagSlots);
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
    if (!span.heap) {
        return E_INVALIDARG;
    }
    if (!CanMirror(span)) {
        return E_ACCESSDENIED;
    }
    ClearPendingRawSlot(*span.heap, span.index);
    const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
    std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
    (void)ResetNativeViewLocked(*span.heap, span.index);
    span.heap->SetEncodedStride(span.index, ViewStride(effDesc));
    if (lazyTagBuf && maxTagSlots > 1ull) {
        uint64_t rawId = nextLazyUavTagSlot_.fetch_add(1ull, std::memory_order_relaxed);
        if (rawId == 0ull) {
            rawId = nextLazyUavTagSlot_.fetch_add(1ull, std::memory_order_relaxed);
        }
        const UINT64 slotId = (rawId < maxTagSlots)
            ? static_cast<UINT64>(rawId)
            : (1ull + ((rawId - 1ull) % (maxTagSlots - 1ull)));
        D3D12_UNORDERED_ACCESS_VIEW_DESC tagUav{};
        tagUav.Format = DXGI_FORMAT_R32_UINT;
        tagUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        tagUav.Buffer.FirstElement = slotId;
        tagUav.Buffer.NumElements = 1u;
        tagUav.Buffer.StructureByteStride = 0u;
        tagUav.Buffer.CounterOffsetInBytes = 0ull;
        tagUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
        device_->CreateUnorderedAccessView(lazyTagBuf, nullptr, &tagUav, nativeSlot);
    } else {
        device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, nativeSlot);
    }
    if (span.heap->HasRawTwinStaging()) {
        CopyNullRawTwinToHandle(*span.heap, span.heap->RawTwinStagingCpuAt(span.index));
    }
    if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_) {
        CpuMirrorToken mirrorTok{};
        const bool hasTok = InternLazyUavMirrorToken(
            lazySlot.resourceHandle, lazySlot.counterHandle, lazySlot.eagerCounter.Get(),
            hasRawDesc ? &rawCopy : nullptr, ViewStride(effDesc), mirrorTok);
        if (!Publish(span, nullptr, 0u, nullptr, nullptr, hasTok ? &mirrorTok : nullptr, !hasTok)) {
            return E_ACCESSDENIED;
        }
    } else {
        if (!Publish(span)) {
            return E_ACCESSDENIED;
        }
    }
    {
        std::unique_lock heapLock(span.heap->heapMutex_);
        if (!span.heap->uavShadowSlots_.empty()) {
            if (span.heap->EraseUavShadowLocked(span.index)) {
                span.heap->uavShadowCount_.store(
                    static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
            }
        }
        if (!span.heap->lazySrvSlots_.empty()) {
            if (span.heap->lazySrvSlots_.erase(span.index) != 0u) {
                span.heap->lazySrvCount_.store(
                    static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
            }
        }
        span.heap->lazyUavSlots_[span.index] = std::move(lazySlot);
        span.heap->lazyUavCount_.store(
            static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
        span.heap->SetMetaBit(span.index);
    }
    if (outNativeCpu) {
        *outNativeCpu = nativeSlot;
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::WriteConstantBufferViewImpl(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
    void* outDescBytes,
    UINT outDescMaxBytes,
    UINT* outDescBytesLen,
    bool* outMirrored,
    UINT64 cbvTitleAddr,
    UINT cbvTitleSize)
{
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
    if (!span.heap) {
        return E_INVALIDARG;
    }
    if (!CanMirror(span)) {
        return E_ACCESSDENIED;
    }
    ClearPendingRawSlot(*span.heap, span.index);
    if (span.heap->HasMetaBit(span.index)) {
        span.heap->InvalidateWriteMemo(span.index);
        std::unique_lock heapLock(span.heap->heapMutex_);
        if (!span.heap->uavShadowSlots_.empty() &&
            span.heap->EraseUavShadowLocked(span.index)) {
            span.heap->uavShadowCount_.store(
                static_cast<uint32_t>(span.heap->uavShadowSlots_.size()), std::memory_order_release);
        }
        if (!span.heap->lazyUavSlots_.empty() &&
            span.heap->lazyUavSlots_.erase(span.index) != 0u) {
            span.heap->lazyUavCount_.store(
                static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
        }
        if (!span.heap->lazySrvSlots_.empty() &&
            span.heap->lazySrvSlots_.erase(span.index) != 0u) {
            span.heap->lazySrvCount_.store(
                static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
        }
        span.heap->ClearMetaBit(span.index);
    }
    std::unique_lock<std::recursive_mutex> viewLock;
    if (span.heap->viewStripes_) {
        viewLock = std::unique_lock(span.heap->ViewStripe(span.index).mutex);
        (void)ResetNativeViewLocked(*span.heap, span.index);
        span.heap->SetEncodedStride(span.index, 0u);
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
    device_->CreateConstantBufferView(desc, nativeSlot);
    if (span.heap->HasRawTwinStaging()) {
        WriteRawTwinCbvToHandles(
            *span.heap, desc, span.heap->RawTwinStagingCpuAt(span.index), {});
    }
    bool published = false;
    if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_) {
        if (desc != nullptr && desc->BufferLocation != 0ull) {
            const CpuMirrorToken cbvTok = BuildCbvMirrorToken(*desc, cbvTitleAddr, cbvTitleSize);
            published = Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored, &cbvTok, false);
        } else {
            published = Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored, nullptr, true);
        }
    } else {
        published = Publish(span, outDescBytes, outDescMaxBytes, outDescBytesLen, outMirrored);
    }
    if (!published) {
        return E_ACCESSDENIED;
    }
    if (outNativeCpu) {
        *outNativeCpu = nativeSlot;
    }
    return S_OK;
}

bool ScarlettDescriptorBridge::Publish(const Span& span,
    void* outCopiedBytes,
    UINT outCopiedMaxBytes,
    UINT* outCopiedBytesLen,
    bool* outMirrored,
    const CpuMirrorToken* mirrorTokenOverride,
    bool zeroMirrorAlias,
    const void* rawMirrorSource) const
{
    if (outCopiedBytesLen) {
        *outCopiedBytesLen = 0u;
    }
    if (outMirrored) {
        *outMirrored = false;
    }
    Heap& heap = *span.heap;
    const bool wantSingleBytes =
        (outCopiedBytes != nullptr && outCopiedMaxBytes > 0u && span.count == 1u);
    if (heap.mirrorXboxCpu_) {
        const auto& alias = heap.cpuRanges_[0];
        const SIZE_T totalBytes = SIZE_T{alias.increment} * span.count;
        const void* nativeSrc = reinterpret_cast<const void*>(heap.CpuAt(span.index).ptr);
        void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(span.index)));
        const bool useTokenOverride =
            (mirrorTokenOverride != nullptr && span.count == 1u && alias.increment >= sizeof(CpuMirrorToken));
        if (useTokenOverride) {
            if (wantSingleBytes) {
                const UINT copyOutLen = (std::min)(alias.increment, outCopiedMaxBytes);
                if (heap.mirrorRangeValidated_) {
                    std::memcpy(outCopiedBytes, nativeSrc, copyOutLen);
                } else if (!descriptor_bridge_detail::SehCopyMemory(outCopiedBytes, nativeSrc, copyOutLen)) {
                    return false;
                }
                if (outCopiedBytesLen) {
                    *outCopiedBytesLen = copyOutLen;
                }
            }
            if (heap.mirrorRangeValidated_ &&
                ((static_cast<UINT64>(reinterpret_cast<uintptr_t>(aliasDst)) & 4095ull) +
                 alias.increment <= 4096ull)) {
                std::memcpy(aliasDst, mirrorTokenOverride, sizeof(CpuMirrorToken));
                if (alias.increment > sizeof(CpuMirrorToken)) {
                    std::memset(static_cast<uint8_t*>(aliasDst) + sizeof(CpuMirrorToken), 0,
                                alias.increment - sizeof(CpuMirrorToken));
                }
            } else {
                if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, mirrorTokenOverride, sizeof(CpuMirrorToken))) {
                    return false;
                }
                if (alias.increment > sizeof(CpuMirrorToken) &&
                    !descriptor_bridge_detail::SehZeroMemory(
                        static_cast<uint8_t*>(aliasDst) + sizeof(CpuMirrorToken),
                        alias.increment - sizeof(CpuMirrorToken))) {
                    return false;
                }
            }
            if (outMirrored) {
                *outMirrored = true;
            }
        } else if (zeroMirrorAlias) {
            if (wantSingleBytes) {
                const UINT copyOutLen = (std::min)(alias.increment, outCopiedMaxBytes);
                if (heap.mirrorRangeValidated_) {
                    std::memcpy(outCopiedBytes, nativeSrc, copyOutLen);
                } else if (!descriptor_bridge_detail::SehCopyMemory(outCopiedBytes, nativeSrc, copyOutLen)) {
                    return false;
                }
                if (outCopiedBytesLen) {
                    *outCopiedBytesLen = copyOutLen;
                }
            }
            if (!descriptor_bridge_detail::SehZeroMemory(aliasDst, totalBytes)) {
                return false;
            }
            if (outMirrored) {
                *outMirrored = true;
            }
        } else if (rawMirrorSource != nullptr) {
            if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, rawMirrorSource, totalBytes)) {
                return false;
            }
            if (outMirrored) {
                *outMirrored = true;
            }
        } else if (wantSingleBytes) {
            const UINT copyOutLen = (std::min)(alias.increment, outCopiedMaxBytes);
            if (alias.increment <= outCopiedMaxBytes) {
                if (heap.mirrorRangeValidated_) {
                    std::memcpy(outCopiedBytes, nativeSrc, alias.increment);
                } else if (!descriptor_bridge_detail::SehCopyMemory(
                               outCopiedBytes, nativeSrc, alias.increment)) {
                    return false;
                }
                if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, outCopiedBytes, alias.increment)) {
                    return false;
                }
            } else {
                if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, nativeSrc, totalBytes)) {
                    return false;
                }
                if (heap.mirrorRangeValidated_) {
                    std::memcpy(outCopiedBytes, nativeSrc, copyOutLen);
                } else if (!descriptor_bridge_detail::SehCopyMemory(outCopiedBytes, nativeSrc, copyOutLen)) {
                    return false;
                }
            }
            if (outCopiedBytesLen) {
                *outCopiedBytesLen = copyOutLen;
            }
            if (outMirrored) {
                *outMirrored = true;
            }
        } else {
            if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, nativeSrc, totalBytes)) {
                return false;
            }
            if (outMirrored) {
                *outMirrored = true;
            }
        }
    } else if (wantSingleBytes) {
        const UINT descBytes = heap.cpuRanges_[1].increment;
        const UINT copyOutLen = (std::min)(descBytes, outCopiedMaxBytes);
        const void* nativeSrc = reinterpret_cast<const void*>(heap.CpuAt(span.index).ptr);
        if (descriptor_bridge_detail::SehCopyMemory(outCopiedBytes, nativeSrc, copyOutLen) &&
            outCopiedBytesLen) {
            *outCopiedBytesLen = copyOutLen;
        }
    }
    if (span.index < heap.DirectVisibleCount()) {
        const UINT count = (std::min)(span.count, heap.DirectVisibleCount() - span.index);
        const auto dest = static_cast<SIZE_T>(heap.cpuRanges_[2].At(span.index));
        device_->CopyDescriptorsSimple(count, {dest}, heap.CpuAt(span.index), heap.type_);
        if (heap.HasRawTwins() && heap.HasRawTwinStaging() &&
            heap.HasRawTwinSlot(span.index + count - 1u)) {
            device_->CopyDescriptorsSimple(
                count, heap.RawTwinVisibleCpuAt(span.index),
                heap.RawTwinStagingCpuAt(span.index), heap.type_);
        }
    }
    heap.ClearDirectCbvSlotBoundRange(span.index, span.count);
    if (auto* sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) {
        const UINT sigSpanCount = (span.index < heap.lastSyncedTokenSigCount_)
            ? (std::min)(span.count, heap.lastSyncedTokenSigCount_ - span.index)
            : 0u;
        if (mirrorTokenOverride != nullptr && span.count == 1u) {
            if (sigSpanCount >= 1u) {
                const uint64_t publishedSig =
                    (UnpackKind(mirrorTokenOverride->kindAndGen) == kCpuMirrorKindDeferredUmaTex)
                        ? 0ull
                        : ComputeCpuMirrorTokenSig(*mirrorTokenOverride);
                heap.StoreLastSyncedTokenSig(span.index, publishedSig);
            }
        } else if (zeroMirrorAlias) {
            for (UINT i = 0u; i < sigSpanCount; ++i) {
                sigs[span.index + i].store(0ull, std::memory_order_release);
            }
        } else if (rawMirrorSource != nullptr && heap.cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
            const UINT inc = heap.cpuRanges_[0].increment;
            const auto* srcBytes = static_cast<const uint8_t*>(rawMirrorSource);
            for (UINT i = 0u; i < sigSpanCount; ++i) {
                const UINT slot = span.index + i;
                CpuMirrorToken tok{};
                if (descriptor_bridge_detail::SehCopyMemory(
                        &tok, srcBytes + SIZE_T{i} * inc, sizeof(CpuMirrorToken)) &&
                    tok.magic == kCpuMirrorTokenMagic &&
                    UnpackKind(tok.kindAndGen) != kCpuMirrorKindDeferredUmaTex) {
                    heap.StoreLastSyncedTokenSig(slot, ComputeCpuMirrorTokenSig(tok));
                } else {
                    sigs[slot].store(0ull, std::memory_order_release);
                }
            }
        }
    }
    for (UINT i = 0; i < span.count; ++i) {
        heap.ClearDeferredTexPending(span.index + i);
        heap.initialized_[span.index + i].store(1u, std::memory_order_release);
    }
    return true;
}

} // namespace pc_compat
