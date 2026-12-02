#include "../scarlett_descriptor_bridge.h"
#include "../view_reconcile/packed_hdr_backing.h"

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
        *device_.Get(), resource, desc, reconciled, DXGI_FORMAT_UNKNOWN, &result,
        /*allowCrossFormatSrvBacking=*/true);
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
    ComPtr<ID3D12Resource> packedHdrTwin;
    if (result.requiresCrossFormatSrvBacking) {
        // A typed null keeps the shader's return type when the twin cannot be allocated.
        bool usedDirectCast = false;
        resource = view_reconcile_detail::TryResolvePackedHdrSrvBacking(
            *device_.Get(), resource, reconciled.Format, packedHdrTwin, usedDirectCast) ? packedHdrTwin.Get() : nullptr;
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
    const bool needsShadow = NeedsUavShadow(resDesc, desc, uavDiag);

    if (!needsShadow) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effectiveDesc =
            ClampUavDescToResource(resDesc, desc, clampedDesc);
        return WriteWithNativeCpu<&ID3D12Device::CreateUnorderedAccessView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, outNativeCpu, resource, counter, effectiveDesc);
    }

    ComPtr<ID3D12Resource> shadow;
    D3D12_UNORDERED_ACCESS_VIEW_DESC storage{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowDesc = nullptr;
    UINT stride = 0u;
    bool reinterpretedHalf = false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC rawSnapshot{};
    const bool hasRawSnapshot = rawDesc && view_reconcile_detail::ReadDescSafe(rawDesc, rawSnapshot);
    if ((rawDesc && !hasRawSnapshot) ||
        !PrepareUavShadow(resDesc, hasRawSnapshot ? &rawSnapshot : nullptr, desc, counter, shadow, storage,
                         shadowDesc, stride, false, reinterpretedHalf)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto entry = BuildUavShadowEntry(std::move(shadow), resource, resDesc,
        hasRawSnapshot ? &rawSnapshot : desc, shadowDesc);
    return WriteUavWithShadow(dest, std::move(entry), counter, shadowDesc, outNativeCpu, stride);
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
        *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled, DXGI_FORMAT_UNKNOWN, &srvDiag,
        /*allowCrossFormatSrvBacking=*/true);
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

    const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = srvDiag.requiresCrossFormatSrvBacking
        ? *effDesc : MakeNullSrvDesc(sr->PlannedNativeDesc(), effDesc);
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
    if (!span.heap) {
        return E_INVALIDARG;
    }
    if (!CanMirror(span)) {
        return E_ACCESSDENIED;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
    std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
    ClearPendingRawSlot(*span.heap, span.index);
    span.heap->InvalidateWriteMemo(span.index);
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
    const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
    std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
    ClearPendingRawSlot(*span.heap, span.index);
    span.heap->InvalidateWriteMemo(span.index);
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
    std::unique_lock<std::recursive_mutex> viewLock;
    if (span.heap->viewStripes_) {
        viewLock = std::unique_lock(span.heap->ViewStripe(span.index).mutex);
        (void)ResetNativeViewLocked(*span.heap, span.index);
        span.heap->SetEncodedStride(span.index, 0u);
    }
    ClearPendingRawSlot(*span.heap, span.index);
    span.heap->ClearSlotViewMetadata(span.index);
    span.heap->InvalidateWriteMemo(span.index);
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
            if (!WriteCpuMirrorSlotToken(heap, span.index, *mirrorTokenOverride)) {
                return false;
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
    const bool hasSigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire) != nullptr;
    const UINT sigSpanCount = (hasSigs && span.index < heap.lastSyncedTokenSigCount_)
        ? (std::min)(span.count, heap.lastSyncedTokenSigCount_ - span.index)
        : 0u;
    const auto isLazyPlaceholderKind = [](uint8_t tokKind) noexcept {
        return tokKind == kCpuMirrorKindLazySrv || tokKind == kCpuMirrorKindLazyUav;
    };
    if (mirrorTokenOverride != nullptr && span.count == 1u) {
        const uint8_t tokKind = UnpackKind(mirrorTokenOverride->kindAndGen);
        const bool isLazyPlaceholder = isLazyPlaceholderKind(tokKind);
        if (sigSpanCount >= 1u) {
            // Keep the synced signature for lazy placeholders so background bindless scans
            // do not eagerly materialize unreferenced lazy resources; table binding checks
            // kSlotStateLazyPlaceholder and materializes them on first GPU use.
            const uint64_t publishedSig =
                (tokKind == kCpuMirrorKindDeferredUmaTex)
                    ? 0ull
                    : ComputeCpuMirrorTokenSig(*mirrorTokenOverride);
            heap.StoreLastSyncedTokenSig(span.index, publishedSig);
        }
        heap.ClearDeferredTexPending(span.index);
        heap.initialized_[span.index].store(
            isLazyPlaceholder ? Heap::kSlotStateLazyPlaceholder : Heap::kSlotStateNative,
            std::memory_order_release);
    } else if (zeroMirrorAlias) {
        for (UINT i = 0u; i < sigSpanCount; ++i) {
            heap.StoreLastSyncedTokenSig(span.index + i, 0ull);
        }
        for (UINT i = 0u; i < span.count; ++i) {
            heap.ClearDeferredTexPending(span.index + i);
            heap.initialized_[span.index + i].store(Heap::kSlotStateNative, std::memory_order_release);
        }
    } else if (rawMirrorSource != nullptr &&
               heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
               heap.cpuRanges_[0].increment >= sizeof(SamplerMirrorToken)) {
        const UINT inc = heap.cpuRanges_[0].increment;
        const auto* srcBytes = static_cast<const uint8_t*>(rawMirrorSource);
        for (UINT i = 0u; i < sigSpanCount; ++i) {
            const UINT slot = span.index + i;
            SamplerMirrorToken tok{};
            if (descriptor_bridge_detail::SehCopyMemory(
                    &tok, srcBytes + SIZE_T{i} * inc, sizeof(SamplerMirrorToken)) &&
                tok.magic == kSamplerMirrorTokenMagic) {
                heap.StoreLastSyncedTokenSig(slot, ComputeSamplerMirrorTokenSig(tok));
            } else {
                heap.StoreLastSyncedTokenSig(slot, 0ull);
            }
        }
        for (UINT i = 0u; i < span.count; ++i) {
            heap.ClearDeferredTexPending(span.index + i);
            heap.initialized_[span.index + i].store(Heap::kSlotStateNative, std::memory_order_release);
        }
    } else if (rawMirrorSource != nullptr && heap.cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
        const UINT inc = heap.cpuRanges_[0].increment;
        const auto* srcBytes = static_cast<const uint8_t*>(rawMirrorSource);
        for (UINT i = 0u; i < span.count; ++i) {
            const UINT slot = span.index + i;
            uint8_t slotState = Heap::kSlotStateNative;
            uint64_t slotSig = 0ull;
            CpuMirrorToken tok{};
            if (descriptor_bridge_detail::SehCopyMemory(
                    &tok, srcBytes + SIZE_T{i} * inc, sizeof(CpuMirrorToken)) &&
                tok.magic == kCpuMirrorTokenMagic) {
                const uint8_t tokKind = UnpackKind(tok.kindAndGen);
                if (isLazyPlaceholderKind(tokKind)) {
                    slotState = Heap::kSlotStateLazyPlaceholder;
                    slotSig = ComputeCpuMirrorTokenSig(tok);
                } else if (tokKind != kCpuMirrorKindDeferredUmaTex) {
                    slotSig = ComputeCpuMirrorTokenSig(tok);
                }
            }
            if (i < sigSpanCount) {
                heap.StoreLastSyncedTokenSig(slot, slotSig);
            }
            heap.ClearDeferredTexPending(slot);
            heap.initialized_[slot].store(slotState, std::memory_order_release);
        }
    } else {
        for (UINT i = 0u; i < sigSpanCount; ++i) {
            heap.StoreLastSyncedTokenSig(span.index + i, 0ull);
        }
        for (UINT i = 0u; i < span.count; ++i) {
            heap.ClearDeferredTexPending(span.index + i);
            heap.initialized_[span.index + i].store(Heap::kSlotStateNative, std::memory_order_release);
        }
    }
    return true;
}

} // namespace pc_compat
