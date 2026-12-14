#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_resource_registry.h"
#include "../uma_upload/uma_upload_layout.h"
#include "../uma_upload/uma_upload_memory.h"
#include "../view_reconcile/packed_hdr_backing.h"

namespace pc_compat {
namespace {

// Cheap on the common nonempty path. Descriptor inputs may be title pointers, so the
// classification and the snapshot of a matching request need the same SEH guard.
template<class Desc>
bool ReadExplicitEmptyRawView(const Desc* desc, Desc& snapshot) noexcept
{
    if (!desc) return false;
    __try {
        if (!IsExplicitEmptyRawBufferView(*desc)) return false;
        snapshot = *desc;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return IsExplicitEmptyRawBufferView(snapshot);
}

constexpr bool IsIntegerSrvFormatForLazyNeutral(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_UINT:    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT:       case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:     case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_UINT:       case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_UINT:          case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UINT:         case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_UINT:          case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT:           case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return true;
    default:
        return false;
    }
}

bool TryBuildNeutralLazyTexSrvDesc(
    const D3D12_RESOURCE_DESC& plannedDesc,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* effDesc,
    D3D12_SHADER_RESOURCE_VIEW_DESC& outDesc) noexcept
{
    outDesc = {};
    if (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        plannedDesc.SampleDesc.Count > 1u ||
        (effDesc && effDesc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER)) {
        return false;
    }
    const DXGI_FORMAT fmt = (effDesc && effDesc->Format != DXGI_FORMAT_UNKNOWN)
        ? effDesc->Format : plannedDesc.Format;
    if (IsIntegerSrvFormatForLazyNeutral(fmt)) {
        return false;
    }
    D3D12_SRV_DIMENSION dim = (effDesc && effDesc->ViewDimension != D3D12_SRV_DIMENSION_UNKNOWN)
        ? effDesc->ViewDimension : D3D12_SRV_DIMENSION_UNKNOWN;
    if (dim == D3D12_SRV_DIMENSION_UNKNOWN) {
        if (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
            dim = (plannedDesc.DepthOrArraySize > 1u)
                ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
        } else if (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            dim = D3D12_SRV_DIMENSION_TEXTURE3D;
        } else {
            dim = (plannedDesc.DepthOrArraySize > 1u)
                ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
        }
    }
    if (dim == D3D12_SRV_DIMENSION_TEXTURE2DMS || dim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
        return false;
    }
    outDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    outDesc.ViewDimension = dim;
    outDesc.Shader4ComponentMapping = (effDesc && effDesc->Shader4ComponentMapping != 0u)
        ? effDesc->Shader4ComponentMapping : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:        outDesc.Texture1D = {0u, 1u, 0.0f}; return true;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:   outDesc.Texture1DArray = {0u, 1u, 0u, 1u, 0.0f}; return true;
    case D3D12_SRV_DIMENSION_TEXTURE2D:        outDesc.Texture2D = {0u, 1u, 0u, 0.0f}; return true;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:   outDesc.Texture2DArray = {0u, 1u, 0u, 1u, 0u, 0.0f}; return true;
    case D3D12_SRV_DIMENSION_TEXTURE3D:        outDesc.Texture3D = {0u, 1u, 0.0f}; return true;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:      outDesc.TextureCube = {0u, 1u, 0.0f}; return true;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: outDesc.TextureCubeArray = {0u, 1u, 0u, 1u, 0.0f}; return true;
    default:                                   return false;
    }
}

// A 3D exact-base redirect reinterprets the source payload through the
// target's logical layout. Without tracked GPU writes proving the target
// native already holds texels written under its own layout, the layouts
// must be explicitly equal. D3D12_TEXTURE_LAYOUT_UNKNOWN on either side is
// treated as different: ResolveScarlettSwizzleMode only infers a mode for
// UNKNOWN descriptors (a policy for new UAV writes, a 4KB_S fallback for
// read-only volumes), so inferred equality is not proof the payloads share
// an address equation. Non-3D dimensions are unaffected.
bool Is3dLayoutRedirectAdmissible(const D3D12_RESOURCE_DESC& srcDesc,
                                   const D3D12_RESOURCE_DESC& dstDesc,
                                   bool dstGpuWritten) noexcept
{
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return true;
    if (dstGpuWritten) return true;
    if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) return false;
    if (srcDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        dstDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        return false;
    }
    const XG_SWIZZLE_MODE srcMode = ResolveScarlettSwizzleMode(srcDesc);
    return srcMode != XG_SWIZZLE_MODE_INVALID &&
        srcMode == ResolveScarlettSwizzleMode(dstDesc);
}

} // namespace

bool ScarlettDescriptorBridge::IsPlacedGpuAliasSrvCandidate(const ScarlettResource& resource) noexcept
{
    const auto& desc = resource.ScarlettDesc();
    constexpr auto kGpuWriteFlags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return resource.TitleAddress() != 0ull &&
        desc.Dimension != D3D12_RESOURCE_DIMENSION_UNKNOWN &&
        desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        desc.SampleDesc.Count == 1u && (desc.Flags & kGpuWriteFlags) == 0;
}

bool ScarlettDescriptorBridge::ResolvePlacedGpuAliasTargetForSrv(
    ScarlettResource* sr,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    ComPtr<ScarlettResource>& outProxy,
    ComPtr<ID3D12Resource>& outNative,
    bool* outHasCoLocatedTexture,
    DXGI_FORMAT* outCrossFormatTwinFormat,
    UINT* outPackedAliasBackingMips) const noexcept
{
    outProxy.Reset();
    outNative.Reset();
    if (outHasCoLocatedTexture) *outHasCoLocatedTexture = false;
    if (outCrossFormatTwinFormat) *outCrossFormatTwinFormat = DXGI_FORMAT_UNKNOWN;
    if (outPackedAliasBackingMips) *outPackedAliasBackingMips = 0u;
    if (!sr || !IsPlacedGpuAliasSrvCandidate(*sr)) return false;
    const UINT64 titleAddr = sr->TitleAddress();
    const D3D12_RESOURCE_DESC& sDesc = sr->ScarlettDesc();
    const auto* const reg = resourceRegistry_.get();
    if (!reg) return false;
    ID3D12Resource* const selfNative = sr->NativeResourceIfMaterialized();
    if (selfNative && GpuWrittenResourceTracker::Instance().IsRangeWritten(selfNative, 0ull, UINT64_MAX)) {
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
    const bool hasDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawDesc);
    if (desc && !hasDesc) return false;
    if (hasDesc && (rawDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS ||
                    rawDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY)) {
        return false;
    }
    const DXGI_FORMAT desiredFmt = srv_backing::TranslateScarlettSrvFormat(
        (hasDesc && rawDesc.Format != DXGI_FORMAT_UNKNOWN) ? rawDesc.Format : sDesc.Format);
    if (IsDepthStencilDxgiFormat(desiredFmt) || srv_backing::IsPlanarDepthStencilSrvFormat(desiredFmt)) {
        return false;
    }
    ScarlettResourceAddressRegistry::ResolvedEntry target{};
    bool coLocatedPrimary = false;
    bool found = reg->ResolveExactBaseGpuTarget(
        titleAddr, sDesc.Dimension, sDesc.Width, sDesc.Height,
        sDesc.DepthOrArraySize, sDesc.MipLevels, target,
        outHasCoLocatedTexture ? &coLocatedPrimary : nullptr, sr, selfNative);
    bool coLocatedAlias = false;
    if (!found) {
        const UINT64 aliasedAddr = TranslateScarlettUmaAlias(titleAddr);
        if (aliasedAddr != 0ull && aliasedAddr != titleAddr) {
            found = reg->ResolveExactBaseGpuTarget(
                aliasedAddr, sDesc.Dimension, sDesc.Width, sDesc.Height,
                sDesc.DepthOrArraySize, sDesc.MipLevels, target,
                outHasCoLocatedTexture ? &coLocatedAlias : nullptr, sr, selfNative);
        }
    }
    if (outHasCoLocatedTexture && (coLocatedPrimary || coLocatedAlias)) {
        *outHasCoLocatedTexture = true;
    }
    if (!found || target.proxy.Get() == sr ||
        (selfNative && target.native.Get() == selfNative) ||
        target.desc.SampleDesc.Count > 1u || IsDepthStencilDxgiFormat(target.desc.Format)) {
        return false;
    }
    if (sDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        ID3D12Resource* targetNativeForProof = target.native.Get();
        if (!targetNativeForProof && target.proxy) {
            if (auto* const targetProxy = ScarlettResource::TryFromResource(target.proxy.Get())) {
                targetNativeForProof = targetProxy->NativeResourceIfMaterialized();
            }
        }
        const bool targetGpuWritten = targetNativeForProof &&
            GpuWrittenResourceTracker::Instance().IsRangeWritten(targetNativeForProof, 0ull, UINT64_MAX);
        if (!Is3dLayoutRedirectAdmissible(sDesc, target.scarlettDesc, targetGpuWritten)) {
            return false;
        }
    }
    const DXGI_FORMAT gpuTitleFmt = srv_backing::TranslateScarlettSrvFormat(target.scarlettDesc.Format);
    const bool castable = (target.native && IsResourcePackedHdrCastable(target.native.Get())) ||
        (!target.native && target.proxy &&
         ScarlettResource::IsResourceOrProxyPackedHdrCastable(target.proxy.Get()));
    const auto hdrMode = view_reconcile_detail::ClassifyPackedHdrSrv(
        target.desc.Format, gpuTitleFmt, desiredFmt,
        castable && view_reconcile_detail::CanCopyPackedHdrSrv(target.desc));
    const bool isPackedRedirect = hdrMode == view_reconcile_detail::PackedHdrSrvMode::DirectCast ||
                                  hdrMode == view_reconcile_detail::PackedHdrSrvMode::BitCopy;
    if (hasDesc && isPackedRedirect &&
        srv_backing::PackedHdrAliasHasDifferentGuestSubresource(target.scarlettDesc, sDesc, rawDesc)) {
        return false;
    }
    const bool compatible =
        hdrMode == view_reconcile_detail::PackedHdrSrvMode::DirectCast ||
        hdrMode == view_reconcile_detail::PackedHdrSrvMode::ColorStandIn ||
        hdrMode == view_reconcile_detail::PackedHdrSrvMode::BitCopy ||
        (hdrMode == view_reconcile_detail::PackedHdrSrvMode::Default &&
         srv_backing::ReconcileTextureSrvFormat(target.desc.Format, desiredFmt) == desiredFmt);
    if (!compatible) {
        // Generic bit copies are confined to known GPU alias-pool views. The
        // lazy materializer can retain the typed twin and sync it before use.
        if (!outCrossFormatTwinFormat || !sr->IsAliasedPoolCandidate() ||
            hdrMode != view_reconcile_detail::PackedHdrSrvMode::Default ||
            (target.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
            !srv_backing::NeedsCrossFormatGpuAliasTwin(target.desc.Format, desiredFmt,
                target.scarlettDesc.Format, target.desc.SampleDesc.Count, /*isGpuWrittenTarget=*/true)) {
            return false;
        }
        *outCrossFormatTwinFormat = desiredFmt;
    }
    if (hasDesc && isPackedRedirect && outPackedAliasBackingMips) {
        *outPackedAliasBackingMips = view_reconcile_detail::EffectiveResourceMipLevels(target.desc);
    }
    outProxy = target.proxy ? ScarlettResource::AcquireFromResource(target.proxy.Get()) : nullptr;
    outNative = std::move(target.native);
    return true;
}

const D3D12_SHADER_RESOURCE_VIEW_DESC* ScarlettDescriptorBridge::PreservePlacedAliasSrvDesc(
    const D3D12_RESOURCE_DESC& origScarlettDesc,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_SHADER_RESOURCE_VIEW_DESC& scratchOut, UINT packedAliasBackingMips) noexcept
{
    // When a read-only placed alias SRV (e.g. R9G9B9E5_SHAREDEXP) is redirected onto
    // a co-located GPU-writable target (e.g. R32_UINT UAV), a null desc or Format=UNKNOWN
    // would inherit the target's format instead of the original alias's format.
    const DXGI_FORMAT origFmt = TranslateScarlettFormatToDesktop(
        origScarlettDesc.Format, ScarlettFormatUse::ShaderResource);
    if (origFmt == DXGI_FORMAT_UNKNOWN) {
        return desc;
    }
    if (!desc) {
        view_reconcile_detail::SynthesizeSrvDesc(origScarlettDesc, origFmt, scratchOut);
        return &scratchOut;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC copied{};
    if (!view_reconcile_detail::ReadDescSafe(desc, copied)) {
        return desc;
    }
    const UINT boundedMips = view_reconcile_detail::BoundPackedAliasAllMipCount(
        origScarlettDesc, packedAliasBackingMips, copied);
    if (!boundedMips && copied.Format != DXGI_FORMAT_UNKNOWN) {
        return desc;
    }
    if (boundedMips) {
        if (copied.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
            copied.Texture2DArray.MipLevels = boundedMips;
        } else {
            copied.Texture2D.MipLevels = boundedMips;
        }
    }
    if (copied.Format == DXGI_FORMAT_UNKNOWN) copied.Format = origFmt;
    scratchOut = copied;
    return &scratchOut;
}

HRESULT ScarlettDescriptorBridge::CreateShaderResourceView(ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    bool skipReconcileForTrustedBuffer, bool allowNativeNv12PlaneSrv)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC input{};
    if (ReadExplicitEmptyRawView(desc, input) &&
        (!resource || resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
        // The caller made an empty view, not a default view. Never materialize, project or retain its backing.
        const auto empty = MakeNullRawBufferSrvDesc(input.Shader4ComponentMapping);
        return Write<&ID3D12Device::CreateShaderResourceView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, {}, nullptr, &empty);
    }
    ScarlettResource* sr = resource ? ScarlettResource::TryFromResource(resource) : nullptr;
    const bool allowExplicitNativeNv12Plane = allowNativeNv12PlaneSrv && !sr;
    ScarlettResource::NativeBufferBinding nativeBinding;
    if (skipReconcileForTrustedBuffer && resource && desc &&
        (!sr || !sr->MayMaterializeProjectedBuffer())) {
        if (sr) nativeBinding = sr->SnapshotNativeBufferBinding();
        if (!nativeBinding.origin) {
            return Write<&ID3D12Device::CreateShaderResourceView>(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, {},
                nativeBinding.native ? nativeBinding.native.Get() : resource, desc);
        }
    }
    const D3D12_SHADER_RESOURCE_VIEW_DESC* const rawDesc = desc;
    if (sr && sr->IsAliasedPoolCandidate() && IsPlacedGpuAliasSrvCandidate(*sr) &&
        cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
        const bool publishesToken = [&] {
            BridgeSharedLockGuard lock(*this);
            const auto span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1u);
            return span.heap ? span.heap->mirrorXboxCpu_ : IsLooseWritableMirrorDestLocked(dest.ptr);
        }();
        if (publishesToken) {
            // Keep the authored resource in the token. A producer may be
            // registered or replaced at this address after view creation.
            return RecordLazyShaderResourceView(sr, desc, dest);
        }
    }
    ComPtr<ScarlettResource> gpuAliasProxy;
    ComPtr<ID3D12Resource> gpuAliasNative;
    D3D12_SHADER_RESOURCE_VIEW_DESC aliasSrvScratch{};
    UINT packedAliasBackingMips = 0u;
    if (sr && ResolvePlacedGpuAliasTargetForSrv(sr, desc, gpuAliasProxy, gpuAliasNative,
                                               nullptr, nullptr, &packedAliasBackingMips)) {
        desc = PreservePlacedAliasSrvDesc(sr->ScarlettDesc(), desc, aliasSrvScratch, packedAliasBackingMips);
        if (!gpuAliasNative && gpuAliasProxy) {
            return RecordLazyShaderResourceView(gpuAliasProxy.Get(), desc, dest);
        }
        if (gpuAliasNative) {
            sr = gpuAliasProxy.Get();
            resource = gpuAliasProxy ? static_cast<ID3D12Resource*>(gpuAliasProxy.Get())
                                     : gpuAliasNative.Get();
        }
    }
    if (sr && !sr->IsMaterialized()) {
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
            return RecordLazyShaderResourceView(sr, desc, dest);
        }
    }
    if (sr && sr->ScarlettDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        // A first materialization may select a different native origin. Use
        // the original title view before any ordinary desktop reconciliation.
        if (!nativeBinding.native) nativeBinding = sr->AcquireNativeBufferBinding();
        if (!nativeBinding.native) {
            Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return E_OUTOFMEMORY;
        }
        PendingRawMaterializeResult projected{};
        HRESULT hr = PrepareProjectedSrv(nativeBinding, rawDesc, projected);
        if (hr != S_FALSE) {
            if (hr == S_OK) hr = WriteDecodedBufferView(projected, dest);
            if (FAILED(hr)) Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return hr;
        }
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
    ScarlettViewReconcileResult result{};
    desc = ReconcileDesktopSrvDesc(
        *device_.Get(), resource, desc, reconciled, DXGI_FORMAT_UNKNOWN, &result,
        /*allowCrossFormatSrvBacking=*/true, allowExplicitNativeNv12Plane);
    if (result.descReadFailed || (!resource && !desc)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    if (result.unsupportedOnDevice) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    const bool hadInputResource = (resource != nullptr);
    if (sr) {
        if (!nativeBinding.native) nativeBinding = sr->AcquireNativeBufferBinding();
        resource = nativeBinding.native.Get();
    }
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
    return Write<&ID3D12Device::CreateShaderResourceView>(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest,
        {TextureViewTitleAddress(sr)}, resource, desc);
}

HRESULT ScarlettDescriptorBridge::CreateUnorderedAccessView(ID3D12Resource* resource, ID3D12Resource* counter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    const D3D12_RESOURCE_DESC* knownNativeDesc)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC input{};
    if (!counter && ReadExplicitEmptyRawView(desc, input) &&
        (!resource || resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
        const auto empty = MakeNullRawBufferUavDesc();
        return Write<&ID3D12Device::CreateUnorderedAccessView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, {}, nullptr, nullptr, &empty);
    }
    if (!resource && (!desc || counter)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    ScarlettResource* const sr = resource ? ScarlettResource::TryFromResource(resource) : nullptr;
    if (sr && !sr->IsMaterialized()) {
        return RecordLazyUnorderedAccessView(sr, counter, desc, dest);
    }
    auto* original = resource;
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc = desc;
    auto* const counterProxy = ScarlettResource::TryFromResource(counter);
    const auto binding = sr ? sr->AcquireNativeBufferBinding() :
        ScarlettResource::NativeBufferBinding{ComPtr<ID3D12Resource>(resource)};
    const auto counterBinding = counterProxy ? counterProxy->AcquireNativeBufferBinding() :
        ScarlettResource::NativeBufferBinding{ComPtr<ID3D12Resource>(counter)};
    resource = binding.native.Get();
    auto* const nativeCounter = counterBinding.native.Get();
    if ((original && !resource) || (counter && !nativeCounter)) {
        // An explicit null view can only originate from a null resource argument.
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_FAIL;
    }
    if (binding.origin || counterBinding.origin) {
        PendingRawMaterializeResult projected{};
        HRESULT hr = PrepareProjectedUav(binding, counterBinding, rawDesc, projected);
        if (hr != S_FALSE) {
            if (hr == S_OK) hr = WriteDecodedBufferView(projected, dest);
            if (FAILED(hr)) Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
            return hr;
        }
    }
    counter = nativeCounter;
    const D3D12_RESOURCE_DESC resDesc = resource
        ? (knownNativeDesc ? *knownNativeDesc : resource->GetDesc()) : D3D12_RESOURCE_DESC{};
    const bool deferRawBufferAlignment = !counter && resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        (resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
    ScarlettViewReconcileResult uavDiag{};
    desc = ReconcileDesktopUavDesc(
        *device_.Get(), original, rawDesc, reconciled, DXGI_FORMAT_UNKNOWN, &uavDiag, deferRawBufferAlignment);
    if (uavDiag.descReadFailed || (!resource && !desc)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    if (!resource) {
        return Write<&ID3D12Device::CreateUnorderedAccessView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, {}, resource, counter, desc);
    }

    const bool needsShadow = NeedsUavShadow(resDesc, desc, uavDiag);

    if (!needsShadow) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effectiveDesc =
            ClampUavDescToResource(resDesc, desc, clampedDesc);
        return Write<&ID3D12Device::CreateUnorderedAccessView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest,
            {TextureViewTitleAddress(sr)}, resource, counter, effectiveDesc);
    }

    ComPtr<ID3D12Resource> shadow;
    D3D12_UNORDERED_ACCESS_VIEW_DESC storage{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowDesc = nullptr;
    UINT stride = 0u;
    bool reinterpretedHalf = false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC rawSnapshot{};
    const bool hasRawSnapshot = rawDesc && view_reconcile_detail::ReadDescSafe(rawDesc, rawSnapshot);
    if ((rawDesc && !hasRawSnapshot) ||
        !PrepareUavShadow(resource, resDesc, hasRawSnapshot ? &rawSnapshot : nullptr, desc, counter, shadow, storage,
                         shadowDesc, stride, false, reinterpretedHalf)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto entry = BuildUavShadowEntry(std::move(shadow), resource, resDesc,
        hasRawSnapshot ? &rawSnapshot : desc, shadowDesc);
    entry.projection.titleVa = TextureViewTitleAddress(sr);
    return WriteUavWithShadow(dest, std::move(entry), counter, shadowDesc, stride);
}

namespace {

// Shared tail of RecordLazyShaderResourceView and RecordLazyUnorderedAccessView:
// bridge shared lock, heap lookup, loose mirror token publication, and the
// registered-slot initialization and publish sequence. The SRV/UAV-specific
// token intern, native-view build, and lazy-slot storage are caller callbacks;
// every callback is defined in a member function so it can reach bridge state.
template<class WithBridgeLockFn, class FindSpanFn, class HasHeapFn, class IsLooseFn,
         class InternFn, class NoteLooseFn, class CanMirrorFn, class WithViewStripeFn,
         class ClearPendingFn, class InvalidateMemoFn, class ResetNativeFn, class SetStrideFn,
         class BuildFn, class CopyRawTwinFn, class MirrorEnabledFn, class PublishFn,
         class FinishFn>
HRESULT RecordLazyViewCommon(
    SIZE_T destPtr, UINT encodedStride,
    WithBridgeLockFn&& withBridgeLock,
    FindSpanFn&& findSpan,
    HasHeapFn&& hasHeap,
    IsLooseFn&& isLooseWritableMirrorDest,
    InternFn&& internToken,
    NoteLooseFn&& noteLooseWrite,
    CanMirrorFn&& canMirror,
    WithViewStripeFn&& withViewStripe,
    ClearPendingFn&& clearPendingRawSlot,
    InvalidateMemoFn&& invalidateWriteMemo,
    ResetNativeFn&& resetNativeView,
    SetStrideFn&& setEncodedStride,
    BuildFn&& buildNativeView,
    CopyRawTwinFn&& copyNullRawTwin,
    MirrorEnabledFn&& cpuMirrorEnabled,
    PublishFn&& publish,
    FinishFn&& finishRecord)
{
    return withBridgeLock([&]() -> HRESULT {
        const auto span = findSpan();
        if (!hasHeap(span)) {
            if (!isLooseWritableMirrorDest(destPtr)) {
                return E_INVALIDARG;
            }
            ScarlettDescriptorBridge::CpuMirrorToken mirrorTok{};
            if (!internToken(mirrorTok)) {
                return E_OUTOFMEMORY;
            }
            if (!descriptor_bridge_detail::SehCopyMemory(
                    reinterpret_cast<void*>(destPtr), &mirrorTok, sizeof(mirrorTok))) {
                return E_INVALIDARG;
            }
            noteLooseWrite();
            return S_OK;
        }
        if (!canMirror(span)) {
            return E_ACCESSDENIED;
        }
        return withViewStripe(span, [&]() -> HRESULT {
            clearPendingRawSlot(span);
            invalidateWriteMemo(span);
            resetNativeView(span);
            setEncodedStride(span, encodedStride);
            buildNativeView(span);
            copyNullRawTwin(span);
            if (cpuMirrorEnabled(span)) {
                ScarlettDescriptorBridge::CpuMirrorToken mirrorTok{};
                const bool hasTok = internToken(mirrorTok);
                if (!publish(span, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                    return E_ACCESSDENIED;
                }
            } else if (!publish(span, nullptr, false)) {
                return E_ACCESSDENIED;
            }
            finishRecord(span);
            return S_OK;
        });
    });
}

} // namespace

HRESULT ScarlettDescriptorBridge::RecordLazyShaderResourceView(ScarlettResource* sr,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!sr) {
        return E_INVALIDARG;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC rawCopy{};
    const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
    if (hasRawDesc && IsExplicitEmptyRawBufferView(rawCopy) &&
        sr->PlannedNativeDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        const auto empty = MakeNullRawBufferSrvDesc(rawCopy.Shader4ComponentMapping);
        return Write<&ID3D12Device::CreateShaderResourceView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, {}, nullptr, &empty);
    }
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
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_OUTOFMEMORY;
    }
    lazySlot.hasRawDesc = hasRawDesc;
    if (hasRawDesc) {
        lazySlot.rawDesc = rawCopy;
    }

    const D3D12_RESOURCE_DESC plannedDesc = sr->PlannedNativeDesc();
    const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = srvDiag.requiresCrossFormatSrvBacking
        ? *effDesc : MakeNullSrvDesc(plannedDesc, effDesc);
    D3D12_SHADER_RESOURCE_VIEW_DESC neutralLazySrv{};
    ID3D12Resource* neutralLazyRes = nullptr;
    if (TryBuildNeutralLazyTexSrvDesc(plannedDesc, effDesc, neutralLazySrv)) {
        neutralLazyRes = ResolveNeutralDeferredTexResource(
            neutralLazySrv.ViewDimension, neutralLazySrv.Format);
    }
    return RecordLazyViewCommon(
        dest.ptr, ViewStride(effDesc),
        /*withBridgeLock=*/[&](auto&& body) -> HRESULT {
            BridgeSharedLockGuard lock(*this);
            return body();
        },
        /*findSpan=*/[&] {
            return FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        },
        /*hasHeap=*/[&](const auto& span) { return span.heap != nullptr; },
        /*isLooseWritableMirrorDest=*/[&](SIZE_T destAddress) {
            return IsLooseWritableMirrorDestLocked(destAddress);
        },
        /*internToken=*/[&](CpuMirrorToken& mirrorTok) {
            return InternLazySrvMirrorToken(
                lazySlot.resourceHandle, hasRawDesc ? &rawCopy : nullptr, ViewStride(effDesc), mirrorTok);
        },
        /*noteLooseWrite=*/[&] {
            if (PhaseProfileRuntimeEnabled()) {
                cpuMirrorStats_.xrayLooseMirrorWrites.fetch_add(1ull, std::memory_order_relaxed);
            }
        },
        /*canMirror=*/[&](const auto& span) { return CanMirror(span); },
        /*withViewStripe=*/[&](const auto& span, auto&& body) -> HRESULT {
            std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
            return body();
        },
        /*clearPendingRawSlot=*/[&](const auto& span) {
            ClearPendingRawSlot(*span.heap, span.index);
        },
        /*invalidateWriteMemo=*/[&](const auto& span) {
            span.heap->InvalidateWriteMemo(span.index);
        },
        /*resetNativeView=*/[&](const auto& span) {
            (void)ResetNativeViewLocked(*span.heap, span.index);
        },
        /*setEncodedStride=*/[&](const auto& span, UINT stride) {
            span.heap->SetEncodedStride(span.index, stride);
        },
        /*buildNativeView=*/[&](const auto& span) {
            const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
            if (neutralLazyRes != nullptr) {
                device_->CreateShaderResourceView(neutralLazyRes, &neutralLazySrv, nativeSlot);
            } else {
                device_->CreateShaderResourceView(nullptr, &nullSrv, nativeSlot);
            }
        },
        /*copyNullRawTwin=*/[&](const auto& span) {
            if (span.heap->HasRawTwinStaging()) {
                CopyNullRawTwinToHandle(*span.heap, span.heap->RawTwinStagingCpuAt(span.index));
            }
        },
        /*cpuMirrorEnabled=*/[&](const auto& span) {
            return cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_;
        },
        /*publish=*/[&](const auto& span, const CpuMirrorToken* mirrorTok, bool zeroMirrorAlias) {
            return Publish(span, mirrorTok, zeroMirrorAlias);
        },
        /*finishRecord=*/[&](const auto& span) {
            std::unique_lock heapLock(span.heap->heapMutex_);
            if (span.heap->EraseUavShadowLocked(span.index)) {
                span.heap->SyncUavShadowCountLocked();
            }
            if (!span.heap->lazyUavSlots_.empty()) {
                span.heap->lazyUavSlots_.erase(span.index);
            }
            span.heap->lazySrvSlots_[span.index] = std::move(lazySlot);
            span.heap->SyncLazySlotCountsLocked(span.index < span.heap->DirectVisibleCount());
            span.heap->SetMetaBit(span.index);
        });
}

HRESULT ScarlettDescriptorBridge::RecordLazyUnorderedAccessView(ScarlettResource* sr, ID3D12Resource* counter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!sr) {
        return E_INVALIDARG;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC rawCopy{};
    const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
    if (!counter && hasRawDesc && IsExplicitEmptyRawBufferView(rawCopy) &&
        sr->PlannedNativeDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        const auto empty = MakeNullRawBufferUavDesc();
        return Write<&ID3D12Device::CreateUnorderedAccessView>(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest, {}, nullptr, nullptr, &empty);
    }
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
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        return E_OUTOFMEMORY;
    }
    if (counter) {
        if (auto* csr = ScarlettResource::TryFromResource(counter);
            csr && (!csr->IsMaterialized() || csr->HasBufferProjection())) {
            lazySlot.counterHandle = csr->GetLazyHandle();
            if (!lazySlot.counterHandle) {
                Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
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
    return RecordLazyViewCommon(
        dest.ptr, ViewStride(effDesc),
        /*withBridgeLock=*/[&](auto&& body) -> HRESULT {
            BridgeSharedLockGuard lock(*this);
            return body();
        },
        /*findSpan=*/[&] {
            return FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
        },
        /*hasHeap=*/[&](const auto& span) { return span.heap != nullptr; },
        /*isLooseWritableMirrorDest=*/[&](SIZE_T destAddress) {
            return IsLooseWritableMirrorDestLocked(destAddress);
        },
        /*internToken=*/[&](CpuMirrorToken& mirrorTok) {
            return InternLazyUavMirrorToken(
                lazySlot.resourceHandle, lazySlot.counterHandle, lazySlot.eagerCounter.Get(),
                hasRawDesc ? &rawCopy : nullptr, ViewStride(effDesc), mirrorTok);
        },
        /*noteLooseWrite=*/[&] {
            if (PhaseProfileRuntimeEnabled()) {
                cpuMirrorStats_.xrayLooseMirrorWrites.fetch_add(1ull, std::memory_order_relaxed);
            }
        },
        /*canMirror=*/[&](const auto& span) { return CanMirror(span); },
        /*withViewStripe=*/[&](const auto& span, auto&& body) -> HRESULT {
            std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
            return body();
        },
        /*clearPendingRawSlot=*/[&](const auto& span) {
            ClearPendingRawSlot(*span.heap, span.index);
        },
        /*invalidateWriteMemo=*/[&](const auto& span) {
            span.heap->InvalidateWriteMemo(span.index);
        },
        /*resetNativeView=*/[&](const auto& span) {
            (void)ResetNativeViewLocked(*span.heap, span.index);
        },
        /*setEncodedStride=*/[&](const auto& span, UINT stride) {
            span.heap->SetEncodedStride(span.index, stride);
        },
        /*buildNativeView=*/[&](const auto& span) {
            const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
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
        },
        /*copyNullRawTwin=*/[&](const auto& span) {
            if (span.heap->HasRawTwinStaging()) {
                CopyNullRawTwinToHandle(*span.heap, span.heap->RawTwinStagingCpuAt(span.index));
            }
        },
        /*cpuMirrorEnabled=*/[&](const auto& span) {
            return cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_;
        },
        /*publish=*/[&](const auto& span, const CpuMirrorToken* mirrorTok, bool zeroMirrorAlias) {
            return Publish(span, mirrorTok, zeroMirrorAlias);
        },
        /*finishRecord=*/[&](const auto& span) {
            std::unique_lock heapLock(span.heap->heapMutex_);
            if (span.heap->EraseUavShadowLocked(span.index)) {
                span.heap->SyncUavShadowCountLocked();
            }
            if (!span.heap->lazySrvSlots_.empty()) {
                span.heap->lazySrvSlots_.erase(span.index);
            }
            span.heap->lazyUavSlots_[span.index] = std::move(lazySlot);
            span.heap->SyncLazySlotCountsLocked(span.index < span.heap->DirectVisibleCount());
            span.heap->SetMetaBit(span.index);
        });
}

HRESULT ScarlettDescriptorBridge::WriteConstantBufferViewImpl(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    UINT64 cbvTitleAddr,
    UINT cbvTitleSize,
    CbvSnapshotPtr snapshot)
{
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
    if (!span.heap) {
        if (!IsLooseWritableMirrorDestLocked(dest.ptr)) {
            return E_INVALIDARG;
        }
        bool writeOk = false;
        if (desc != nullptr && desc->BufferLocation != 0ull) {
            const CpuMirrorToken cbvTok = BuildCbvMirrorToken(*desc, cbvTitleAddr, cbvTitleSize);
            writeOk = descriptor_bridge_detail::SehCopyMemory(
                reinterpret_cast<void*>(dest.ptr), &cbvTok, sizeof(cbvTok));
        } else {
            writeOk = descriptor_bridge_detail::SehZeroMemory(
                reinterpret_cast<void*>(dest.ptr), sizeof(CpuMirrorToken));
        }
        if (!writeOk) {
            return E_INVALIDARG;
        }
        if (PhaseProfileRuntimeEnabled()) {
            cpuMirrorStats_.xrayLooseMirrorWrites.fetch_add(1ull, std::memory_order_relaxed);
        }
        return S_OK;
    }
    if (!CanMirror(span)) {
        return E_ACCESSDENIED;
    }
    std::shared_ptr<const NativeView> explicitNullCbv;
    constexpr uint64_t kExplicitNullCbvKey = kUniqueNativeViewKeyBit | 1ull;
    if (!desc && span.heap->viewStripes_) {
        try {
            // Keep the API-authored null distinct from zero mirror bytes left
            // by an unknown native slot or a failed token publication.
            static const auto nullView = [] {
                auto view = std::make_shared<NativeView>();
                // Distinguish this proof from the generic unkeyed NativeView
                // marker in the non-token lease and descriptor-copy caches.
                view->key = kExplicitNullCbvKey;
                return view;
            }();
            explicitNullCbv = nullView;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }
    std::unique_lock<std::recursive_mutex> viewLock;
    if (span.heap->viewStripes_) {
        auto& stripe = span.heap->ViewStripe(span.index);
        viewLock = std::unique_lock(stripe.mutex);
        if (snapshot) {
            if (desc != nullptr &&
                desc->BufferLocation != 0ull &&
                desc->BufferLocation == snapshot->desc.BufferLocation &&
                desc->SizeInBytes == snapshot->desc.SizeInBytes &&
                span.heap->slotQuickKeys_[span.index].load(std::memory_order_acquire) == snapshot->desc.BufferLocation &&
                !span.heap->IsDirty(span.index) &&
                span.heap->initialized_[span.index].load(std::memory_order_acquire) == Heap::kSlotStateNative &&
                !span.heap->HasMetaBit(span.index) &&
                span.heap->GetSlotEncodedStride(span.index) == 0u &&
                (span.heap->pendingRawDirtyCount_.load(std::memory_order_acquire) == 0ull ||
                 !span.heap->IsPendingRawDirty(span.index))) {
                const auto existing = stripe.views.find(span.index);
                if (existing != stripe.views.end() && existing->second &&
                    existing->second->cbvSnapshot.get() == snapshot.get()) {
                    bool canDedup = false;
                    if (!span.heap->mirrorXboxCpu_) {
                        canDedup = true;
                    } else if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                               span.heap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
                        const CpuMirrorToken cbvTok = BuildCbvMirrorToken(*desc, cbvTitleAddr, cbvTitleSize);
                        CpuMirrorToken curTok{};
                        if (ReadCpuMirrorSlotToken(*span.heap, span.index, curTok) &&
                            std::memcmp(&curTok, &cbvTok, sizeof(cbvTok)) == 0) {
                            if (span.heap->IsShaderVisible() && span.index < span.heap->DirectVisibleCount()) {
                                auto* const sigs = span.heap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                                const uint64_t expectedSig = (cbvTitleSize != 0u)
                                    ? ComputeCbvStateSig(cbvTok, *desc)
                                    : ComputeCpuMirrorTokenSig(cbvTok);
                                canDedup = (sigs != nullptr &&
                                            span.index < span.heap->lastSyncedTokenSigCount_ &&
                                            sigs[span.index].load(std::memory_order_acquire) == expectedSig);
                            } else {
                                canDedup = true;
                            }
                        }
                    }
                    if (canDedup) {
                        if (span.heap->deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) {
                            span.heap->ClearDeferredTexPending(span.index);
                        }
                        return S_OK;
                    }
                }
            }
            try {
                auto view = std::make_shared<NativeView>();
                view->cbvSnapshot = std::move(snapshot);
                const uint64_t key = view->cbvSnapshot->desc.BufferLocation;
                view->key = key;
                view->cbvTitleAddr = cbvTitleAddr;
                view->cbvTitleSize = cbvTitleSize;
                if (cbvTitleAddr != 0ull && cbvTitleSize != 0u) {
                    view->cbvContentHash = HashCbvTitleBytes(cbvTitleAddr, cbvTitleSize);
                }
                (void)StoreNativeViewLocked(*span.heap, span.index, std::move(view));
                span.heap->slotQuickKeys_[span.index].store(key, std::memory_order_release);
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
        } else {
            const auto existing = explicitNullCbv ? stripe.views.find(span.index) : stripe.views.end();
            if (explicitNullCbv && existing != stripe.views.end() &&
                existing->second == explicitNullCbv &&
                span.heap->slotQuickKeys_[span.index].load(std::memory_order_acquire) == kExplicitNullCbvKey &&
                !span.heap->IsDirty(span.index) &&
                span.heap->initialized_[span.index].load(std::memory_order_acquire) == Heap::kSlotStateNative &&
                !span.heap->HasMetaBit(span.index) &&
                span.heap->GetSlotEncodedStride(span.index) == 0u &&
                (span.heap->pendingRawDirtyCount_.load(std::memory_order_acquire) == 0ull ||
                 !span.heap->IsPendingRawDirty(span.index))) {
                bool canNullDedup = false;
                if (!span.heap->mirrorXboxCpu_) {
                    canNullDedup = true;
                } else if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                           span.heap->mirrorRangeValidated_ &&
                           span.heap->cpuRanges_[0].increment == sizeof(CpuMirrorToken)) {
                    uint64_t aliasWords[4]{};
                    std::memcpy(aliasWords,
                                reinterpret_cast<const void*>(
                                    static_cast<SIZE_T>(span.heap->cpuRanges_[0].At(span.index))),
                                sizeof(aliasWords));
                    if ((aliasWords[0] | aliasWords[1] | aliasWords[2] | aliasWords[3]) == 0ull) {
                        if (span.heap->IsShaderVisible() && span.index < span.heap->DirectVisibleCount()) {
                            auto* const sigs = span.heap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                            canNullDedup = (sigs != nullptr &&
                                            span.index < span.heap->lastSyncedTokenSigCount_ &&
                                            sigs[span.index].load(std::memory_order_acquire) == 0ull);
                        } else {
                            canNullDedup = true;
                        }
                    }
                }
                if (canNullDedup) {
                    if (span.heap->deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) {
                        span.heap->ClearDeferredTexPending(span.index);
                    }
                    return S_OK;
                }
            }
            (void)ResetNativeViewLocked(*span.heap, span.index);
        }
        span.heap->SetEncodedStride(span.index, 0u);
    } else if (snapshot) {
        return E_UNEXPECTED;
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
            published = Publish(span, &cbvTok, false);
        } else {
            published = Publish(span, nullptr, true);
        }
    } else {
        published = Publish(span);
    }
    if (!published) {
        return E_ACCESSDENIED;
    }
    if (explicitNullCbv) {
        try {
            (void)StoreNativeViewLocked(*span.heap, span.index, std::move(explicitNullCbv));
            span.heap->slotQuickKeys_[span.index].store(kExplicitNullCbvKey, std::memory_order_release);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }
    return S_OK;
}

bool ScarlettDescriptorBridge::Publish(const Span& span,
    const CpuMirrorToken* mirrorTokenOverride,
    bool zeroMirrorAlias,
    const void* rawMirrorSource,
    bool rawMirrorSourceValidated) const
{
    Heap& heap = *span.heap;
    heap.BumpTableMutationGen(span.index, span.count);
    void* aliasDst = nullptr;
    if (heap.mirrorXboxCpu_) {
        const auto& alias = heap.cpuRanges_[0];
        const SIZE_T totalBytes = SIZE_T{alias.increment} * span.count;
        const void* nativeSrc = reinterpret_cast<const void*>(heap.CpuAt(span.index).ptr);
        aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(span.index)));
        const bool useTokenOverride =
            (mirrorTokenOverride != nullptr && span.count == 1u && alias.increment >= sizeof(CpuMirrorToken));
        if (useTokenOverride) {
            if (!WriteCpuMirrorSlotToken(heap, span.index, *mirrorTokenOverride)) {
                return false;
            }
        } else if (zeroMirrorAlias) {
            if (heap.mirrorRangeValidated_) {
                std::memset(aliasDst, 0, totalBytes);
            } else if (!descriptor_bridge_detail::SehZeroMemory(aliasDst, totalBytes)) {
                return false;
            }
        } else if (rawMirrorSource != nullptr) {
            if (heap.mirrorRangeValidated_ && rawMirrorSourceValidated) {
                std::memcpy(aliasDst, rawMirrorSource, totalBytes);
            } else if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, rawMirrorSource, totalBytes)) {
                return false;
            }
        } else {
            if (!descriptor_bridge_detail::SehCopyMemory(aliasDst, nativeSrc, totalBytes)) {
                return false;
            }
        }
    }
    if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        heap.samplerMirrorHash0_.store(0ull, std::memory_order_release);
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
    // Track the native version in CPU staging heaps as well. Both can be
    // sources of a descriptor copy after the title writes their mirror directly.
    auto* sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
    if (!sigs && heap.mirrorXboxCpu_ && cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
        sigs = heap.EnsureLastSyncedTokenSigs();
    }
    const UINT sigSpanCount = (sigs != nullptr && span.index < heap.lastSyncedTokenSigCount_)
        ? (std::min)(span.count, heap.lastSyncedTokenSigCount_ - span.index)
        : 0u;
    const auto isLazyPlaceholderKind = [](uint8_t tokKind) noexcept {
        return tokKind == kCpuMirrorKindLazySrv || tokKind == kCpuMirrorKindLazyUav;
    };
    const bool hasPendingDeferredTex =
        (heap.deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) ||
        (heap.deferredTexNoAccessCount_.load(std::memory_order_acquire) != 0ull);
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
            heap.StoreLastSyncedTokenSigNoClear(span.index, publishedSig);
        }
        if (hasPendingDeferredTex) {
            heap.ClearDeferredTexPending(span.index);
        }
        heap.initialized_[span.index].store(
            isLazyPlaceholder ? Heap::kSlotStateLazyPlaceholder : Heap::kSlotStateNative,
            std::memory_order_release);
    } else if (zeroMirrorAlias) {
        if (sigSpanCount == 1u) {
            auto* const nz = heap.lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
            const UINT w = span.index >> 6u;
            const uint64_t bit = uint64_t{1} << (span.index & 63u);
            if (sigs[span.index].load(std::memory_order_acquire) != 0ull ||
                (nz && w < heap.lastSyncedTokenNonZeroWords_ &&
                 (nz[w].load(std::memory_order_acquire) & bit) != 0ull)) {
                heap.StoreLastSyncedTokenSigNoClear(span.index, 0ull);
            }
        } else if (sigSpanCount > 1u) {
            for (UINT i = 0u; i < sigSpanCount; ++i) {
                sigs[span.index + i].store(0ull, std::memory_order_release);
            }
            heap.FinalizeLastSyncedTokenNonZeroRange(span.index, sigSpanCount);
        }
        for (UINT i = 0u; i < span.count; ++i) {
            if (hasPendingDeferredTex) {
                heap.ClearDeferredTexPending(span.index + i);
            }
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
            bool ok = false;
            if (heap.mirrorRangeValidated_ && rawMirrorSourceValidated) {
                std::memcpy(&tok, srcBytes + SIZE_T{i} * inc, sizeof(SamplerMirrorToken));
                ok = true;
            } else {
                ok = descriptor_bridge_detail::SehCopyMemory(
                    &tok, srcBytes + SIZE_T{i} * inc, sizeof(SamplerMirrorToken));
            }
            const uint64_t s = (ok && tok.magic == kSamplerMirrorTokenMagic)
                ? ComputeSamplerMirrorTokenSig(tok)
                : 0ull;
            sigs[slot].store(s, std::memory_order_release);
        }
        if (sigSpanCount > 0u) {
            heap.FinalizeLastSyncedTokenNonZeroRange(span.index, sigSpanCount);
        }
        for (UINT i = 0u; i < span.count; ++i) {
            if (hasPendingDeferredTex) {
                heap.ClearDeferredTexPending(span.index + i);
            }
            heap.initialized_[span.index + i].store(Heap::kSlotStateNative, std::memory_order_release);
        }
    } else if (rawMirrorSource != nullptr && heap.cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
        const UINT inc = heap.cpuRanges_[0].increment;
        const auto* srcBytes = static_cast<const uint8_t*>(rawMirrorSource);
        const bool batchSigs = (sigSpanCount > 1u);
        auto applyRawToken = [&](UINT i, const CpuMirrorToken& tok, bool validRead) noexcept {
            const UINT slot = span.index + i;
            uint8_t slotState = Heap::kSlotStateNative;
            uint64_t slotSig = 0ull;
            if (validRead && tok.magic == kCpuMirrorTokenMagic) {
                const uint8_t tokKind = UnpackKind(tok.kindAndGen);
                if (isLazyPlaceholderKind(tokKind)) {
                    slotState = Heap::kSlotStateLazyPlaceholder;
                    slotSig = ComputeCpuMirrorTokenSig(tok);
                } else if (tokKind != kCpuMirrorKindDeferredUmaTex) {
                    slotSig = ComputeCpuMirrorTokenSig(tok);
                }
            }
            if (i < sigSpanCount) {
                if (batchSigs) {
                    sigs[slot].store(slotSig, std::memory_order_release);
                } else {
                    heap.StoreLastSyncedTokenSigNoClear(slot, slotSig);
                }
            }
            if (hasPendingDeferredTex) {
                heap.ClearDeferredTexPending(slot);
            }
            heap.initialized_[slot].store(slotState, std::memory_order_release);
        };
        if (heap.mirrorRangeValidated_ && rawMirrorSourceValidated && inc == sizeof(CpuMirrorToken)) {
            const auto* directTokens = static_cast<const CpuMirrorToken*>(
                (aliasDst != nullptr) ? aliasDst : rawMirrorSource);
            for (UINT i = 0u; i < span.count; ++i) {
                applyRawToken(i, directTokens[i], true);
            }
        } else if (inc == sizeof(CpuMirrorToken) && span.count > 1u) {
            constexpr UINT kBatchSlots = 64u;
            CpuMirrorToken batch[kBatchSlots];
            for (UINT off = 0u; off < span.count; off += kBatchSlots) {
                const UINT chunk = (std::min)(kBatchSlots, span.count - off);
                if (descriptor_bridge_detail::SehCopyMemory(
                        batch, srcBytes + SIZE_T{off} * sizeof(CpuMirrorToken),
                        SIZE_T{chunk} * sizeof(CpuMirrorToken))) {
                    for (UINT k = 0u; k < chunk; ++k) {
                        applyRawToken(off + k, batch[k], true);
                    }
                } else {
                    for (UINT k = 0u; k < chunk; ++k) {
                        CpuMirrorToken tok{};
                        const bool ok = descriptor_bridge_detail::SehCopyMemory(
                            &tok, srcBytes + SIZE_T{off + k} * sizeof(CpuMirrorToken),
                            sizeof(CpuMirrorToken));
                        applyRawToken(off + k, tok, ok);
                    }
                }
            }
        } else {
            for (UINT i = 0u; i < span.count; ++i) {
                CpuMirrorToken tok{};
                const bool ok = descriptor_bridge_detail::SehCopyMemory(
                    &tok, srcBytes + SIZE_T{i} * inc, sizeof(CpuMirrorToken));
                applyRawToken(i, tok, ok);
            }
        }
        if (batchSigs) {
            heap.FinalizeLastSyncedTokenNonZeroRange(span.index, sigSpanCount);
        }
    } else {
        if (sigSpanCount == 1u) {
            heap.StoreLastSyncedTokenSigNoClear(span.index, 0ull);
        } else if (sigSpanCount > 1u) {
            for (UINT i = 0u; i < sigSpanCount; ++i) {
                sigs[span.index + i].store(0ull, std::memory_order_release);
            }
            heap.FinalizeLastSyncedTokenNonZeroRange(span.index, sigSpanCount);
        }
        for (UINT i = 0u; i < span.count; ++i) {
            if (hasPendingDeferredTex) {
                heap.ClearDeferredTexPending(span.index + i);
            }
            heap.initialized_[span.index + i].store(Heap::kSlotStateNative, std::memory_order_release);
        }
    }
    return true;
}

} // namespace pc_compat
