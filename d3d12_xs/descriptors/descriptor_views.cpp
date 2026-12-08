#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_srv_backing.h"
#include "../core/uma/uma_buffer_refresh.h"
#include "../memory/scarlett_backing_budget.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../uma_upload/uma_upload_memory.h"
#include "../srv_backing/srv_backing_layout.h"
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

namespace pc_compat {

bool ScarlettDescriptorBridge::NeedsUavShadow(
    const D3D12_RESOURCE_DESC& resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    const ScarlettViewReconcileResult& diagnostics) noexcept
{
    return !(resource.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        diagnostics.requiresTypelessResource || diagnostics.unsupportedOnDevice ||
        resource.SampleDesc.Count > 1u ||
        (resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         desc && desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
         desc->Texture2DArray.ArraySize != UINT_MAX &&
         UINT64{desc->Texture2DArray.FirstArraySlice} + desc->Texture2DArray.ArraySize >
             resource.DepthOrArraySize);
}

bool ScarlettDescriptorBridge::PrepareUavShadow(
    ID3D12Resource* sourceNative,
    const D3D12_RESOURCE_DESC& resDesc, const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* reconciled, ID3D12Resource*& counter,
    ComPtr<ID3D12Resource>& shadow, D3D12_UNORDERED_ACCESS_VIEW_DESC& storage,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC*& desc, UINT& stride,
    bool halfView, bool& reinterpretedHalf) const noexcept
{
    const DXGI_FORMAT requestedViewFmt = rawDesc
        ? TranslateScarlettFormatToDesktop(rawDesc->Format, ScarlettFormatUse::UnorderedAccess)
        : DXGI_FORMAT_UNKNOWN;
    const UINT reqPlaneSlice = rawDesc
        ? ExtractUavPlaneSlice(*rawDesc)
        : (reconciled ? ExtractUavPlaneSlice(*reconciled) : 0u);

    D3D12_RESOURCE_DESC shadowDesc = resDesc;
    shadowDesc.Alignment = 0;
    shadowDesc.SampleDesc = {1u, 0u};
    shadowDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        shadowDesc.Format = DXGI_FORMAT_UNKNOWN;
        shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    } else {
        shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        shadowDesc.Format = MapShadowUavResourceFormat(shadowDesc.Format, requestedViewFmt, reqPlaneSlice);
        if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            reconciled && reconciled->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
            const UINT64 requestedCount = reconciled->Texture2DArray.ArraySize == UINT_MAX
                ? 1ull
                : (std::max)(UINT64{1u}, UINT64{reconciled->Texture2DArray.ArraySize});
            const UINT64 slices = UINT64{reconciled->Texture2DArray.FirstArraySlice} + requestedCount;
            if (slices > shadowDesc.DepthOrArraySize && slices <= 2048ull) {
                shadowDesc.DepthOrArraySize = static_cast<UINT16>(slices);
            }
        }
    }

    shadow.Reset();
    if (sourceNative && shadowTwinLifeGuard_) {
        shadow = memory::ResourceAliasManager::Instance().GetOrCreateShadowUavTwin(
            device_.Get(), shadowTwinLifeGuard_, ScarlettVramBudget::GetPrimaryInstance(),
            sourceNative, shadowDesc);
    }
    if (!shadow) {
        const D3D12_HEAP_PROPERTIES defaultHeap{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
        const D3D12_RESOURCE_STATES shadowInitialState =
            (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                ? D3D12_RESOURCE_STATE_COMMON
                : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const HRESULT createHr = device_->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &shadowDesc, shadowInitialState,
            nullptr, IID_PPV_ARGS(shadow.GetAddressOf()));
        if (FAILED(createHr) || !shadow ||
            FAILED(ScarlettBackingBudgetTag::AttachGpuWriteTracking(shadow.Get()))) {
            return false;
        }
        static_cast<void>(shadow->SetName(L"Scarlett UAV shadow"));
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC shadowInputDesc{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowRawInput = rawDesc;
    if (rawDesc) {
        shadowInputDesc = *rawDesc;
        shadowInputDesc.Format = MapShadowUavViewFormat(requestedViewFmt, reqPlaneSlice, resDesc.Format);
        shadowRawInput = &shadowInputDesc;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC shadowReconciled{};
    ScarlettViewReconcileResult shadowDiag{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc = ReconcileDesktopUavDesc(
        *device_.Get(), shadow.Get(), shadowRawInput, shadowReconciled, DXGI_FORMAT_UNKNOWN, &shadowDiag);
    if (shadowDiag.descReadFailed || shadowDiag.unsupportedOnDevice) {
        return false;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC clampedShadowDesc{};
    shadowUavDesc = ClampUavDescToResource(shadow->GetDesc(), shadowUavDesc, clampedShadowDesc);

    if (counter &&
        (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
         !shadowUavDesc || shadowUavDesc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
         shadowUavDesc->Buffer.StructureByteStride == 0u ||
         !(counter->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        counter = nullptr;
    }
    stride = ViewStride(shadowUavDesc);
    reinterpretedHalf = false;
    if (halfView && shadowUavDesc) {
        if (shadowUavDesc != &clampedShadowDesc) {
            clampedShadowDesc = *shadowUavDesc;
        }
        HalfViewReinterpretInfo halfInfo{};
        reinterpretedHalf = TryReinterpretBufferUavForHalfView(clampedShadowDesc, &halfInfo);
        if (reinterpretedHalf) {
            shadowUavDesc = &clampedShadowDesc;
            stride = halfInfo.encodedStride;
        }
    }
    if (counter == nullptr && shadowUavDesc != nullptr) {
        if (shadowUavDesc != &clampedShadowDesc) {
            clampedShadowDesc = *shadowUavDesc;
        }
        if (TryConvertStructuredBufferUavToRaw(clampedShadowDesc)) {
            shadowUavDesc = &clampedShadowDesc;
        }
    }
    if (shadowUavDesc) {
        storage = *shadowUavDesc;
    }
    desc = shadowUavDesc ? &storage : nullptr;
    return true;
}


D3D12_SHADER_RESOURCE_VIEW_DESC ScarlettDescriptorBridge::NormalizeSrvDesc(const D3D12_SHADER_RESOURCE_VIEW_DESC& src) noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC out{};
    out.Format = src.Format;
    out.ViewDimension = src.ViewDimension;
    out.Shader4ComponentMapping = src.Shader4ComponentMapping;
    switch (src.ViewDimension) {
        case D3D12_SRV_DIMENSION_BUFFER:
            // Copy field-by-field so internal struct tail padding stays zeroed.
            out.Buffer.FirstElement = src.Buffer.FirstElement;
            out.Buffer.NumElements = src.Buffer.NumElements;
            out.Buffer.StructureByteStride = src.Buffer.StructureByteStride;
            out.Buffer.Flags = src.Buffer.Flags;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE1D:
            out.Texture1D = src.Texture1D;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
            out.Texture1DArray = src.Texture1DArray;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2D:
            out.Texture2D = src.Texture2D;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            out.Texture2DArray = src.Texture2DArray;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMS:
            out.Texture2DMS = src.Texture2DMS;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
            out.Texture2DMSArray = src.Texture2DMSArray;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE3D:
            out.Texture3D = src.Texture3D;
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE:
            out.TextureCube = src.TextureCube;
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
            out.TextureCubeArray = src.TextureCubeArray;
            break;
        case D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE:
            out.RaytracingAccelerationStructure = src.RaytracingAccelerationStructure;
            break;
        default:
            break;
    }
    return out;
}

D3D12_UNORDERED_ACCESS_VIEW_DESC ScarlettDescriptorBridge::NormalizeUavDesc(const D3D12_UNORDERED_ACCESS_VIEW_DESC& src) noexcept
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC out{};
    out.Format = src.Format;
    out.ViewDimension = src.ViewDimension;
    switch (src.ViewDimension) {
        case D3D12_UAV_DIMENSION_BUFFER:
            // Copy field-by-field so internal struct tail padding stays zeroed.
            out.Buffer.FirstElement = src.Buffer.FirstElement;
            out.Buffer.NumElements = src.Buffer.NumElements;
            out.Buffer.StructureByteStride = src.Buffer.StructureByteStride;
            out.Buffer.CounterOffsetInBytes = src.Buffer.CounterOffsetInBytes;
            out.Buffer.Flags = src.Buffer.Flags;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1D:
            out.Texture1D = src.Texture1D;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            out.Texture1DArray = src.Texture1DArray;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            out.Texture2D = src.Texture2D;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            out.Texture2DArray = src.Texture2DArray;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DMS:
            out.Texture2DMS = src.Texture2DMS;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DMSARRAY:
            out.Texture2DMSArray = src.Texture2DMSArray;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE3D:
            out.Texture3D = src.Texture3D;
            break;
        default:
            break;
    }
    return out;
}

bool ScarlettDescriptorBridge::Is8BitStencilOrUavFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return true;
    default:
        return false;
    }
}

bool ScarlettDescriptorBridge::IsExplicitDepthStencilFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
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
        return true;
    default:
        return false;
    }
}

bool ScarlettDescriptorBridge::HasStencilPlaneFormat(DXGI_FORMAT format) noexcept
{
    return format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
        format == DXGI_FORMAT_R32G8X24_TYPELESS ||
        format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
        format == DXGI_FORMAT_R24G8_TYPELESS;
}

bool ScarlettDescriptorBridge::AreCopyCompatibleTextureFormats(DXGI_FORMAT a, DXGI_FORMAT b) noexcept
{
    if (a == b && a != DXGI_FORMAT_UNKNOWN) {
        return true;
    }
    const DXGI_FORMAT fa = GetDxgiTypelessFamily(a);
    const DXGI_FORMAT fb = GetDxgiTypelessFamily(b);
    return fa != DXGI_FORMAT_UNKNOWN && fa == fb;
}

ScarlettDescriptorBridge::UavShadowEntry ScarlettDescriptorBridge::BuildUavShadowEntry(
        ComPtr<ID3D12Resource> shadowResource,
        ID3D12Resource* sourceNativeResource,
        const D3D12_RESOURCE_DESC& srcDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* origUavDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc) noexcept
{
    UavShadowEntry entry{};
    entry.shadowResource = std::move(shadowResource);
    entry.sourceNativeResource = sourceNativeResource;
    entry.sourceFormat = srcDesc.Format;
    const D3D12_RESOURCE_DESC shDesc =
        entry.shadowResource ? entry.shadowResource->GetDesc() : D3D12_RESOURCE_DESC{};
    entry.shadowFormat = shDesc.Format;
    entry.shadowViewFormat = shadowUavDesc ? shadowUavDesc->Format : shDesc.Format;
    const bool hasStencilPlane = HasStencilPlaneFormat(srcDesc.Format);
    entry.isDepthStencil =
        ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) ||
        IsExplicitDepthStencilFormat(srcDesc.Format);
    if (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return entry;
    }
    UINT mipSlice = 0u;
    UINT arraySlice = 0u;
    UINT arraySliceCount = 1u;
    UINT plane = 0u;
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* dimDesc = origUavDesc ? origUavDesc : shadowUavDesc;
    if (dimDesc) {
        switch (dimDesc->ViewDimension) {
        case D3D12_UAV_DIMENSION_TEXTURE1D:
            mipSlice = dimDesc->Texture1D.MipSlice;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            mipSlice = dimDesc->Texture1DArray.MipSlice;
            arraySlice = dimDesc->Texture1DArray.FirstArraySlice;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            mipSlice = dimDesc->Texture2D.MipSlice;
            plane = dimDesc->Texture2D.PlaneSlice;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            mipSlice = dimDesc->Texture2DArray.MipSlice;
            arraySlice = dimDesc->Texture2DArray.FirstArraySlice;
            plane = dimDesc->Texture2DArray.PlaneSlice;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE3D:
            mipSlice = dimDesc->Texture3D.MipSlice;
            break;
        default:
            break;
        }
    }
    if (hasStencilPlane && plane == 0u && origUavDesc && Is8BitStencilOrUavFormat(origUavDesc->Format)) {
        plane = 1u;
    }
    if (!hasStencilPlane) {
        plane = 0u;
    }
    const auto* const rangeDesc = shadowUavDesc ? shadowUavDesc : dimDesc;
    if (rangeDesc && rangeDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY) {
        arraySliceCount = rangeDesc->Texture1DArray.ArraySize;
    } else if (rangeDesc && rangeDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
        arraySliceCount = rangeDesc->Texture2DArray.ArraySize;
    }
    const UINT srcMips = srcDesc.MipLevels ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
    const UINT srcArray = (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (srcDesc.DepthOrArraySize ? static_cast<UINT>(srcDesc.DepthOrArraySize) : 1u);
    if (mipSlice >= srcMips) {
        mipSlice = srcMips - 1u;
    }
    if (arraySlice >= srcArray) {
        arraySlice = srcArray - 1u;
    }
    entry.plane = plane;
    entry.subresource = mipSlice + arraySlice * srcMips + plane * srcMips * srcArray;
    if (entry.shadowResource) {
        const UINT shMips = shDesc.MipLevels ? static_cast<UINT>(shDesc.MipLevels) : 1u;
        const UINT shArray = (shDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u
            : (shDesc.DepthOrArraySize ? static_cast<UINT>(shDesc.DepthOrArraySize) : 1u);
        const UINT shMip = (std::min)(mipSlice, shMips - 1u);
        const UINT shSlice = (std::min)(arraySlice, shArray - 1u);
        entry.shadowSubresource = shMip + shSlice * shMips;
        entry.arraySliceCount = (std::min)({arraySliceCount, srcArray - arraySlice, shArray - shSlice});
    }
    return entry;
}

Microsoft::WRL::ComPtr<ID3D12Resource> ScarlettDescriptorBridge::CreateStencilCopyStagingBuffer(UINT64 minBytes) const noexcept
{
    if (!device_ || minBytes == 0ull || minBytes > (std::numeric_limits<UINT64>::max)() - 65535ull) {
        return {};
    }
    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = (minBytes + 65535ull) & ~65535ull;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc = {1u, 0u};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device_->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(buffer.GetAddressOf())))) {
        return {};
    }
    return buffer;
}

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
            outView.firstArraySlice = entry.firstArraySlice;
            outView.arraySize = entry.arraySize;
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
        if (entry.resource) {
            slot.heap->clearViewCount_.store(1u, std::memory_order_release);
        }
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
    outView.firstArraySlice = entry.firstArraySlice;
    outView.arraySize = entry.arraySize;
    return S_OK;
}

bool ScarlettDescriptorBridge::RecordUavShadowSyncImpl(
    ID3D12GraphicsCommandList* list,
    const UavShadowEntry& entry,
    bool isPreSync,
    D3D12_RESOURCE_STATES sourceCurrentState,
    D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive,
    bool* outClobberedGraphicsAndHeaps,
    std::span<const D3D12_RESOURCE_STATES> sourceSubresourceStates) const noexcept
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
    const bool gotSrcHeap = SUCCEEDED(GetBufferBackingHeapProperties(*srcRes, &srcHeapProps, nullptr));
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
            d3d12_internal::RecordDeferredOrImmediateBufferGpuWrite(srcRes, srcOff, endOff);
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
    const UINT srcPlaneStride = srcMips * srcArray;
    const UINT srcTotalSubres = srcPlaneStride * srcPlanes;
    const UINT shMips = shadowDesc.MipLevels ? static_cast<UINT>(shadowDesc.MipLevels) : 1u;
    const UINT shArray = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (shadowDesc.DepthOrArraySize ? static_cast<UINT>(shadowDesc.DepthOrArraySize) : 1u);
    const UINT shTotalSubres = shMips * shArray;
    if (entry.subresource >= srcTotalSubres || entry.shadowSubresource >= shTotalSubres ||
        (!sourceSubresourceStates.empty() && sourceSubresourceStates.size() < srcTotalSubres)) {
        return false;
    }
    if (entry.arraySliceCount > 1u) {
        const UINT srcStartSlice = (entry.subresource % srcPlaneStride) / srcMips;
        const UINT shStartSlice = entry.shadowSubresource / shMips;
        if (entry.arraySliceCount > srcArray - srcStartSlice ||
            entry.arraySliceCount > shArray - shStartSlice) {
            if (entry.isDepthStencil) {
                ScarlettDepthPlaneBlitPass::RecordBlitFailureTelemetry();
            }
            return false;
        }
        // Mips are contiguous within each array slice, not across slices.
        UavShadowEntry slice = entry;
        slice.arraySliceCount = 1u;
        for (UINT i = 0u; i < entry.arraySliceCount; ++i) {
            slice.subresource = entry.subresource + i * srcMips;
            slice.shadowSubresource = entry.shadowSubresource + i * shMips;
            if (!RecordUavShadowSyncImpl(list, slice, isPreSync, sourceCurrentState,
                    shadowCurrentState, outKeepAlive, outClobberedGraphicsAndHeaps,
                    sourceSubresourceStates)) {
                return false;
            }
        }
        return true;
    }

    if (!sourceSubresourceStates.empty()) {
        sourceCurrentState = sourceSubresourceStates[entry.subresource];
    }
    if (entry.isDepthStencil) {
        constexpr D3D12_RESOURCE_STATES kDirectOnlyDepthStates =
            D3D12_RESOURCE_STATE_DEPTH_WRITE |
            D3D12_RESOURCE_STATE_DEPTH_READ |
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (list->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE &&
            static_cast<UINT>(sourceCurrentState & kDirectOnlyDepthStates) != 0u) {
            ScarlettDepthPlaneBlitPass::RecordBlitFailureTelemetry();
            return false;
        }
        const bool floatDepthFootprint = entry.plane == 0u &&
            (srcDesc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
             srcDesc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) &&
            GetDxgiTypelessFamily(shadowDesc.Format) == DXGI_FORMAT_R32_TYPELESS;
        if (!HasStencilPlaneFormat(srcDesc.Format)) {
            // Single-plane depth textures (D32_FLOAT/R32_TYPELESS, D16_UNORM/R16_TYPELESS)
            // are copy-compatible with their typeless colour twin via CopyTextureRegion below.
        } else if (entry.plane == 0u && !floatDepthFootprint) {
            if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
                entry.subresource >= srcPlaneStride ||
                !outClobberedGraphicsAndHeaps) {
                ScarlettDepthPlaneBlitPass::RecordBlitFailureTelemetry();
                return false;
            }
            auto blitPass = ScarlettDepthPlaneBlitPass::AcquireForDevice(device_.Get());
            if (!blitPass) {
                ScarlettDepthPlaneBlitPass::RecordBlitFailureTelemetry();
                return false;
            }
            if (isPreSync) {
                return blitPass->RecordD24Seed(
                    list, srcRes, shadowRes, entry.subresource, entry.shadowSubresource,
                    entry.shadowViewFormat, sourceCurrentState, shadowCurrentState,
                    outKeepAlive, outClobberedGraphicsAndHeaps);
            }
            // The internal DSV reads stencil while replacing depth.
            const auto stencilState = sourceSubresourceStates.empty() ? sourceCurrentState
                : sourceSubresourceStates[entry.subresource + srcPlaneStride];
            if (!blitPass->RecordBlit(
                    list, srcRes, shadowRes, entry.subresource, entry.shadowSubresource,
                    entry.shadowViewFormat, sourceCurrentState, shadowCurrentState, outKeepAlive, stencilState)) {
                return false;
            }
            GpuWrittenResourceTracker::Instance().MarkWritten(srcRes, 0ull, UINT64_MAX);
            *outClobberedGraphicsAndHeaps = true;
            return true;
        } else if ((entry.plane != 1u && !floatDepthFootprint) ||
                   srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            ScarlettDepthPlaneBlitPass::RecordBlitFailureTelemetry();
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
            // One placed layout for both copies. Depth-stencil planes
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
                if (floatDepthFootprint) {
                    ScarlettDepthPlaneBlitPass::RecordSinglePlaneCopyTelemetry();
                } else {
                    ScarlettDepthPlaneBlitPass::RecordStencilCopyTelemetry();
                }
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

void ScarlettDescriptorBridge::TrackDeferredVaSlot(UINT64 titleVa, uint64_t heapId, UINT slot,
                                                  uint64_t pendingSeq, uint64_t tokenSig) const noexcept
{
    if (titleVa == 0ull || (heapId == 0ull && pendingSeq == 0ull) ||
        (pendingSeq == 0ull && tokenSig == 0ull)) {
        return;
    }
    // Pending tokens already carry a globally tracked write sequence.
    // Do not create a second reference for the same write's signature.
    if (pendingSeq != 0ull) {
        tokenSig = 0ull;
    }
    const DeferredVaSlotRef ref{heapId, slot, pendingSeq, tokenSig};
    auto& shard = deferredVaShards_[DeferredVaShardIndex(titleVa)];
    {
        std::shared_lock readLock(shard.lock);
        const auto it = shard.index.find(titleVa);
        if (it != shard.index.end() && it->second.find(ref) != it->second.end()) {
            return;
        }
    }
    try {
        std::unique_lock lock(shard.lock);
        // Multiple bindless heaps can reference the same texture. Deduplicate without
        // dropping live references or scanning every existing slot for this address.
        const auto [it, insertedKey] = shard.index.try_emplace(titleVa);
        it->second.insert(ref);
        if (insertedKey) {
            deferredVaSlotCount_.fetch_add(1ull, std::memory_order_release);
        }
    } catch (const std::bad_alloc&) {
    }
}

namespace {

bool ShardCoversPendingRawRangeLocked(
    const std::map<UINT64, UINT64>& spans, UINT64 start, UINT64 end) noexcept
{
    auto it = spans.upper_bound(start);
    if (it == spans.begin()) {
        return false;
    }
    --it;
    return it->second >= end;
}

bool ShardOverlapsPendingRawRangeLocked(
    const std::map<UINT64, UINT64>& spans, bool overflowed, UINT64 start, UINT64 end) noexcept
{
    if (overflowed) {
        return true;
    }
    if (spans.empty()) {
        return false;
    }
    auto it = spans.lower_bound(start);
    if (it != spans.end() && it->first < end) {
        return true;
    }
    if (it != spans.begin()) {
        --it;
        if (it->second > start) {
            return true;
        }
    }
    return false;
}

} // namespace

void ScarlettDescriptorBridge::BumpPendingRawInvalidationEpoch() const noexcept
{
    vaGlobalClearEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
    vaInvalidationEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
    vaTopologyEpoch_.fetch_add(1ull, std::memory_order_release);
    if (PhaseProfileRuntimeEnabled()) {
        cpuMirrorStats_.xrayVaInvGlobalCnt.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void ScarlettDescriptorBridge::TrackPendingRawVaAddress(
    UINT64 va, uint16_t ownerShard, uint64_t expectedOwnerEpoch) const noexcept
{
    if (va == 0ull || expectedOwnerEpoch == 0ull) {
        return;
    }
    if (!IsPendingRawGuardCurrent(ownerShard, expectedOwnerEpoch)) {
        return;
    }
    const size_t vaShardIdx = PendingRawVaShardIndex(va);
    const bool selfOwned = (ownerShard == static_cast<uint16_t>(vaShardIdx));
    const uint64_t gEpoch = expectedOwnerEpoch >> 32u;
    const uint64_t sEpoch = expectedOwnerEpoch & 0xFFFFFFFFull;
    const bool memoEligible = selfOwned && ((va >> 48u) == 0ull) &&
        (gEpoch > 0ull) && (gEpoch < 16ull) &&
        (sEpoch > 0ull) && (sEpoch < 4096ull) &&
        (pendingRawVaPointMemo_ != nullptr);
    const uint64_t memoPacked = memoEligible ? ((gEpoch << 60u) | (sEpoch << 48u) | va) : 0ull;
    const size_t memoIdx = memoEligible
        ? (static_cast<size_t>(SplitMix64(va)) & (kPendingRawVaPointMemoSlots - 1u))
        : 0u;
    if (memoEligible &&
        pendingRawVaPointMemo_[memoIdx].load(std::memory_order_acquire) == memoPacked &&
        ReadPendingRawVaEpoch(ownerShard) == expectedOwnerEpoch) {
        return;
    }

    // Shared-lock fast path on a single 1-MiB shard before calling
    // TranslateScarlettUmaAlias(va) (xmem.dll). Because alias is inserted into its
    // shard (with ownerShard set in aliasTargetShards) BEFORE va is inserted into
    // vaShard, seeing [va, va + 1) covered in vaShard guarantees the alias is live too.
    const UINT64 vaEnd = (va == UINT64_MAX) ? UINT64_MAX : (va + 1ull);
    if (selfOwned && vaEnd > va) {
        const PendingRawVaShard& vaShard = pendingRawVaShards_[vaShardIdx];
        std::shared_lock readLock(vaShard.lock);
        const uint64_t curEpoch = ReadPendingRawVaEpoch(ownerShard);
        if (curEpoch != expectedOwnerEpoch) {
            return;
        }
        if (vaShard.spansEpoch == curEpoch &&
            (vaShard.overflowed || ShardCoversPendingRawRangeLocked(vaShard.spans, va, vaEnd))) {
            readLock.unlock();
            if (memoEligible && ReadPendingRawVaEpoch(ownerShard) == expectedOwnerEpoch) {
                pendingRawVaPointMemo_[memoIdx].store(memoPacked, std::memory_order_release);
            }
            return;
        }
    }

    const UINT64 alias = TranslateScarlettUmaAlias(va);

    const auto insertPointIntoShard = [&](UINT64 pt) noexcept -> bool {
        const UINT64 end = (pt == UINT64_MAX) ? UINT64_MAX : (pt + 1ull);
        if (end <= pt) {
            return true;
        }
        const size_t sIdx = PendingRawVaShardIndex(pt);
        PendingRawVaShard& shard = pendingRawVaShards_[sIdx];
        std::unique_lock sLock(shard.lock);
        if (!IsPendingRawGuardCurrent(ownerShard, expectedOwnerEpoch)) {
            return false;
        }
        const uint64_t curShEpoch = ReadPendingRawVaEpoch(static_cast<uint16_t>(sIdx));
        if (shard.spansEpoch != curShEpoch) {
            shard.spans.clear();
            shard.aliasTargetShards.fill(0ull);
            shard.spansEpoch = curShEpoch;
            shard.overflowed = false;
        }
        if (ownerShard < kPendingRawVaShardCount && static_cast<size_t>(ownerShard) != sIdx) {
            shard.aliasTargetShards[ownerShard >> 6u] |= (uint64_t{1} << (ownerShard & 63u));
        }
        const auto markActive = [&]() noexcept {
            if (shard.activeEpoch.load(std::memory_order_relaxed) != curShEpoch) {
                shard.activeEpoch.store(curShEpoch, std::memory_order_release);
            }
        };
        if (shard.overflowed) {
            markActive();
            return true;
        }
        UINT64 segStart = pt;
        UINT64 segEnd = end;
        try {
            auto it = shard.spans.lower_bound(segStart);
            if (it != shard.spans.begin()) {
                auto prev = std::prev(it);
                if (prev->second >= segStart) {
                    if (prev->second >= segEnd) {
                        markActive();
                        return true;
                    }
                    segStart = prev->first;
                    it = shard.spans.erase(prev);
                }
            }
            if (it != shard.spans.end() && it->first == segStart && it->second >= segEnd) {
                markActive();
                return true;
            }
            while (it != shard.spans.end() && it->first <= segEnd) {
                if (it->second > segEnd) {
                    segEnd = it->second;
                }
                it = shard.spans.erase(it);
            }
            if (shard.spans.size() >= kMaxPendingRawVaSpansPerShard) {
                shard.overflowed = true;
                shard.spans.clear();
                markActive();
                return true;
            }
            shard.spans.emplace_hint(it, segStart, segEnd);
            markActive();
        } catch (const std::bad_alloc&) {
            shard.overflowed = true;
            shard.spans.clear();
            markActive();
        }
        return true;
    };

    // Publish physical alias first so no reader sees va in vaShard (or the point memo)
    // before the alias shard is armed with ownerShard in aliasTargetShards.
    if (alias != va && alias != 0ull) {
        if (!insertPointIntoShard(alias)) {
            return;
        }
    }
    if (!insertPointIntoShard(va)) {
        return;
    }
    if (memoEligible && ReadPendingRawVaEpoch(ownerShard) == expectedOwnerEpoch) {
        pendingRawVaPointMemo_[memoIdx].store(memoPacked, std::memory_order_release);
    }
}

UINT64 ScarlettDescriptorBridge::TrackConcretePendingRawVa(
    const PendingRawWriteRequest& request, uint16_t ownerShard, uint64_t expectedOwnerEpoch) const noexcept
{
    // The raw SRV and UAV formats use the same title address field at view+0x28.
    // Registry resolution (ResolveAny / ResolveExactBaseGpuTarget) queries only
    // this exact point address [va, va + 1). Tracking a buffer's full Width
    // allows multi-hundred-MB pool descriptors to cover gigabytes of VA space
    // and trigger false invalidation storms on unrelated allocations inside it.
    const UINT64 va = ExtractPendingRawTitleVa(request.viewBytes, request.viewLen);
    if (va != 0ull) {
        TrackPendingRawVaAddress(va, ownerShard, expectedOwnerEpoch);
    }
    return va;
}

void ScarlettDescriptorBridge::NotifyRegistryVaMutated(
    UINT64 titleVa, UINT64 titleSizeBytes, bool isClear) const noexcept
{
    if (isClear) {
        vaGlobalClearEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
        vaInvalidationEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
        vaTopologyEpoch_.fetch_add(1ull, std::memory_order_release);
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
        if (PhaseProfileRuntimeEnabled()) {
            cpuMirrorStats_.xrayVaInvGlobalCnt.fetch_add(1ull, std::memory_order_relaxed);
        }
        return;
    }
    const UINT64 aliasVa = (titleVa != 0ull) ? TranslateScarlettUmaAlias(titleVa) : 0ull;
    bool invalidatedConcrete = false;
    uint64_t shardsBumped = 0ull;
    if (titleVa != 0ull) {
        const auto invalidateRange = [&](UINT64 baseVa, UINT64 sizeBytes) noexcept {
            if (baseVa == 0ull) {
                return;
            }
            const UINT64 spanLen = (sizeBytes > 0ull) ? sizeBytes : 1ull;
            const UINT64 queryEnd =
                (spanLen > UINT64_MAX - baseVa) ? UINT64_MAX : (baseVa + spanLen);
            const UINT64 firstPage = baseVa >> kPendingRawVaPageShift;
            const UINT64 lastPage = (queryEnd - 1ull) >> kPendingRawVaPageShift;
            const uint64_t pageCount = (lastPage - firstPage) + 1ull;
            const size_t shardCount = (pageCount >= kPendingRawVaShardCount)
                ? kPendingRawVaShardCount
                : static_cast<size_t>(pageCount);
            const size_t startShard = (pageCount >= kPendingRawVaShardCount)
                ? 0u
                : (static_cast<size_t>(firstPage) & (kPendingRawVaShardCount - 1u));
            for (size_t step = 0u; step < shardCount; ++step) {
                const size_t sIdx = (startShard + step) & (kPendingRawVaShardCount - 1u);
                PendingRawVaShard& shard = pendingRawVaShards_[sIdx];
                const uint64_t curShEpoch = ReadPendingRawVaEpoch(static_cast<uint16_t>(sIdx));
                if (shard.activeEpoch.load(std::memory_order_acquire) != curShEpoch) {
                    continue;
                }
                bool overlapped = false;
                {
                    std::shared_lock readLock(shard.lock);
                    if (shard.spansEpoch == curShEpoch &&
                        ShardOverlapsPendingRawRangeLocked(
                            shard.spans, shard.overflowed, baseVa, queryEnd)) {
                        overlapped = true;
                    }
                }
                if (!overlapped) {
                    continue;
                }
                std::unique_lock writeLock(shard.lock);
                const uint64_t lockedShEpoch = ReadPendingRawVaEpoch(static_cast<uint16_t>(sIdx));
                if (shard.spansEpoch != lockedShEpoch ||
                    !ShardOverlapsPendingRawRangeLocked(
                        shard.spans, shard.overflowed, baseVa, queryEnd)) {
                    continue;
                }
                // Bump all alias-linked raw shards atomically before clearing this shard's
                // spans so no aliased descriptor can outlive its alias tracking entry.
                for (size_t w = 0u; w < shard.aliasTargetShards.size(); ++w) {
                    uint64_t bits = shard.aliasTargetShards[w];
                    while (bits != 0ull) {
                        const uint32_t bit = static_cast<uint32_t>(std::countr_zero(bits));
                        bits &= bits - 1ull;
                        const size_t targetShard = (w << 6u) + bit;
                        if (targetShard < kPendingRawVaShardCount && targetShard != sIdx) {
                            pendingRawVaShards_[targetShard].invEpoch.fetch_add(
                                1ull, std::memory_order_acq_rel);
                            ++shardsBumped;
                        }
                    }
                }
                shard.invEpoch.fetch_add(1ull, std::memory_order_acq_rel);
                ++shardsBumped;
                shard.spans.clear();
                shard.aliasTargetShards.fill(0ull);
                shard.overflowed = false;
                shard.spansEpoch = ReadPendingRawVaEpoch(static_cast<uint16_t>(sIdx));
                invalidatedConcrete = true;
            }
        };
        invalidateRange(titleVa, titleSizeBytes);
        if (aliasVa != titleVa && aliasVa != 0ull) {
            invalidateRange(aliasVa, titleSizeBytes);
        }
    }
    vaTopologyEpoch_.fetch_add(1ull, std::memory_order_release);
    if (invalidatedConcrete) {
        vaInvalidationEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
        if (PhaseProfileRuntimeEnabled()) {
            cpuMirrorStats_.xrayVaInvShardCnt.fetch_add(shardsBumped, std::memory_order_relaxed);
        }
    }
}

UINT ScarlettDescriptorBridge::NotifyTitleVaResourceCreated(
    UINT64 titleVa, UINT64 titleSizeBytes, bool skipRegistryMutationNotify) noexcept
try
{
    if (!skipRegistryMutationNotify) {
        NotifyRegistryVaMutated(titleVa, titleSizeBytes, false);
    }
    if (titleVa == 0ull || deferredVaSlotCount_.load(std::memory_order_acquire) == 0ull) {
        return 0u;
    }
    // Detach only the affected VA nodes across overlapping 64-KiB page shards.
    std::map<UINT64, std::unordered_set<DeferredVaSlotRef, DeferredVaSlotRefHash>> refs;
    {
        size_t firstShard = 0u;
        size_t shardCount = kDeferredVaShardCount;
        if (titleSizeBytes == 0ull) {
            firstShard = DeferredVaShardIndex(titleVa);
            shardCount = 1u;
        } else {
            const UINT64 firstPage = titleVa >> kDeferredVaPageShift;
            const UINT64 endVa = (titleVa <= UINT64_MAX - titleSizeBytes)
                ? (titleVa + titleSizeBytes - 1ull) : UINT64_MAX;
            const UINT64 lastPage = endVa >> kDeferredVaPageShift;
            if (lastPage >= firstPage && (lastPage - firstPage) < (kDeferredVaShardCount - 1u)) {
                firstShard = static_cast<size_t>(firstPage & (kDeferredVaShardCount - 1u));
                shardCount = static_cast<size_t>((lastPage - firstPage) + 1ull);
            }
        }
        uint64_t removedKeys = 0ull;
        for (size_t step = 0u; step < shardCount; ++step) {
            auto& shard = deferredVaShards_[(firstShard + step) & (kDeferredVaShardCount - 1u)];
            {
                std::shared_lock readLock(shard.lock);
                auto it = shard.index.lower_bound(titleVa);
                if (it == shard.index.end() ||
                    !(titleSizeBytes == 0ull ? it->first == titleVa :
                        it->first - titleVa < titleSizeBytes)) {
                    continue;
                }
            }
            std::unique_lock lock(shard.lock);
            auto it = shard.index.lower_bound(titleVa);
            while (it != shard.index.end() &&
                   (titleSizeBytes == 0ull ? it->first == titleVa :
                       it->first - titleVa < titleSizeBytes)) {
                refs.insert(shard.index.extract(it++));
                ++removedKeys;
            }
        }
        if (removedKeys != 0ull) {
            uint64_t cur = deferredVaSlotCount_.load(std::memory_order_acquire);
            while (!deferredVaSlotCount_.compare_exchange_weak(
                cur, (cur > removedKeys) ? (cur - removedKeys) : 0ull,
                std::memory_order_acq_rel, std::memory_order_acquire)) {}
        }
    }
    if (refs.empty()) {
        return 0u;
    }
    UINT invalidated = 0u;
    std::vector<std::pair<UINT64, DeferredVaSlotRef>> retrackRefs;
    {
        BridgeSharedLockGuard lock(*this);
        for (const auto& [va, slots] : refs) {
            for (const DeferredVaSlotRef& ref : slots) {
                bool touched = ref.pendingSeq != 0ull && pendingRawHistory_.ResetToPending(ref.pendingSeq);
                Heap* const heap = ref.heapId != 0ull ? FindHeapByIdLocked(ref.heapId) : nullptr;
                if (heap && ref.slot < heap->LogicalCount() && heap->viewStripes_ && heap->pendingRawStripes_) {
                    // A stale VA reference must not invalidate the slot's newer view.
                    // Mirror tokens may have been copied from another heap or slot.
                    std::shared_ptr<const NativeView> displaced;
                    {
                        std::lock_guard viewLock(heap->ViewStripe(ref.slot).mutex);
                        std::unique_lock pendingLock(heap->PendingRawStripe(ref.slot).lock);
                        Heap::PendingRawSlot* const pslot = heap->GetPendingRawSlot(ref.slot);
                        const bool localMatch = ref.pendingSeq != 0ull && pslot &&
                            pslot->state != Heap::kPendingStateEmpty && pslot->seq == ref.pendingSeq;
                        bool slotMatches = localMatch;
                        if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                            heap->mirrorXboxCpu_ && heap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
                            CpuMirrorToken token{};
                            slotMatches = ReadCpuMirrorSlotToken(*heap, ref.slot, token) &&
                                token.magic == kCpuMirrorTokenMagic &&
                                (ref.tokenSig != 0ull
                                    ? ComputeCpuMirrorTokenSig(token) == ref.tokenSig
                                    : ref.pendingSeq != 0ull && IsPendingRawToken(token) &&
                                        token.view.reserved == ref.pendingSeq);
                        }
                        if (slotMatches) {
                            if (localMatch) {
                                pslot->state = Heap::kPendingStatePending;
                                pslot->cachedMirrorToken = CpuMirrorToken{};
                                pslot->SetMaterializedEpoch(0ull);
                                heap->SetPendingRawDirty(ref.slot);
                            }
                            // Invalidate native readiness as well as the token signature. A
                            // concurrent copy may resolve the pending token before the next
                            // drain, but must not make the old native slot appear reusable.
                            heap->initialized_[ref.slot].store(
                                localMatch ? Heap::kSlotStatePendingRaw : Heap::kSlotStateUninitialized,
                                std::memory_order_release);
                            heap->SetEncodedStride(ref.slot, 0u);
                            displaced = ResetNativeViewLocked(*heap, ref.slot);
                            pendingLock.unlock();
                            heap->ClearSlotViewMetadata(ref.slot);
                            heap->ClearDeferredTexPending(ref.slot);
                            heap->StoreLastSyncedTokenSig(ref.slot, 0ull);
                            heap->InvalidateWriteMemo(ref.slot);
                            if (heap->mirrorXboxCpu_ && ref.slot < heap->DirectVisibleCount()) {
                                heap->EnqueueVaRebindDirtySlot(ref.slot);
                            }
                            if (!skipRegistryMutationNotify) {
                                try {
                                    retrackRefs.emplace_back(va, ref);
                                } catch (const std::bad_alloc&) {
                                }
                            }
                            touched = true;
                        }
                    }
                    displaced.reset();
                }
                if (touched) {
                    ++invalidated;
                }
            }
        }
    }
    // Keep live matched streaming slots registered so multi-stage committed mip upgrades
    // (e.g. mip 4 -> mip 2 -> mip 0) rebind cleanly without stranding bindless slots.
    if (!retrackRefs.empty()) {
        try {
            uint64_t addedKeys = 0ull;
            for (const auto& [va, ref] : retrackRefs) {
                auto& shard = deferredVaShards_[DeferredVaShardIndex(va)];
                std::unique_lock lock(shard.lock);
                const auto [it, insertedKey] = shard.index.try_emplace(va);
                it->second.insert(ref);
                if (insertedKey) ++addedKeys;
            }
            if (addedKeys != 0ull) {
                deferredVaSlotCount_.fetch_add(addedKeys, std::memory_order_release);
            }
        } catch (const std::bad_alloc&) {
        }
    }
    if (invalidated > 0u) {
        if (overflowDescriptorCachePtr_.load(std::memory_order_acquire) != nullptr) {
            std::unordered_set<uint32_t> resetContentIds;
            try {
                for (const auto& [va, slots] : refs) {
                    (void)va;
                    for (const DeferredVaSlotRef& ref : slots) {
                        const uint32_t cid = static_cast<uint32_t>(ref.pendingSeq >> 32u);
                        if (cid != 0u) resetContentIds.insert(cid);
                    }
                }
            } catch (const std::bad_alloc&) {
            }
            InvalidateOverflowPendingContentIds(resetContentIds, titleVa, titleSizeBytes);
        }
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    return invalidated;
}
catch (const std::bad_alloc&) {
    // The temporary index may need a sentinel allocation on MSVC; if that
    // fails, no source node has been removed.
    return 0u;
}

UINT ScarlettDescriptorBridge::RefreshResourceMinLodClamp(
    ID3D12Resource* resource,
    UINT prevMappedBaseMip,
    UINT newMappedBaseMip) const noexcept
{
    if (!device_ || !resource || prevMappedBaseMip == newMappedBaseMip) {
        return 0u;
    }
    // Evict cached overflow descriptors referencing this reserved texture so subsequent
    // overflow binds recreate SRVs with the updated ResourceMinLODClamp.
    static_cast<void>(PurgeOverflowResource(resource, nullptr));
    if (nativeViewResIndexTotal_.load(std::memory_order_acquire) == 0ull) {
        return 0u;
    }
    std::vector<NativeViewResIndexEntry> entries;
    BridgeSharedLockGuard bridgeLock(*this);
    {
        auto& shard = NativeViewResIndexShardFor(resource);
        std::shared_lock idxLock(shard.lock);
        const auto& index = NativeViewResources(shard, resource);
        const auto idxIt = index.find(resource);
        if (idxIt == index.end()) {
            return 0u;
        }
        try {
            const NativeViewSlotSet& slotSet = idxIt->second;
            if (slotSet.large) {
                entries.reserve(slotSet.large->size());
                for (const auto& item : *slotSet.large) {
                    entries.push_back(item);
                }
            } else {
                entries.assign(
                    slotSet.inlineItems.begin(),
                    slotSet.inlineItems.begin() + static_cast<std::ptrdiff_t>(slotSet.smallCount));
            }
        } catch (...) {
            return 0u;
        }
    }
    if (entries.empty()) {
        return 0u;
    }
    const float prevFloor = static_cast<float>(prevMappedBaseMip);
    const float newFloor = static_cast<float>(newMappedBaseMip);
    const auto updateMinLod = [prevFloor, newFloor](D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept -> bool {
        auto apply = [prevFloor, newFloor](float& lod) noexcept -> bool {
            const float target = (lod <= prevFloor + 0.001f)
                ? newFloor
                : (std::max)(lod, newFloor);
            if (target == lod) {
                return false;
            }
            lod = target;
            return true;
        };
        switch (desc.ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE1D:        return apply(desc.Texture1D.ResourceMinLODClamp);
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:   return apply(desc.Texture1DArray.ResourceMinLODClamp);
        case D3D12_SRV_DIMENSION_TEXTURE2D:        return apply(desc.Texture2D.ResourceMinLODClamp);
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:   return apply(desc.Texture2DArray.ResourceMinLODClamp);
        case D3D12_SRV_DIMENSION_TEXTURE3D:        return apply(desc.Texture3D.ResourceMinLODClamp);
        case D3D12_SRV_DIMENSION_TEXTURECUBE:      return apply(desc.TextureCube.ResourceMinLODClamp);
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: return apply(desc.TextureCubeArray.ResourceMinLODClamp);
        default:                                   return false;
        }
    };

    UINT updatedCount = 0u;
    for (const auto& ref : entries) {
        Heap* const heapPtr = ref.heap;
        const UINT slot = ref.slot;
        if (!heapPtr || !heapPtr->viewStripes_ || slot >= heapPtr->LogicalCount()) {
            continue;
        }
        Heap& heap = *heapPtr;
        std::shared_ptr<const NativeView> displaced;
        {
            auto& stripe = heap.ViewStripe(slot);
            std::lock_guard viewLock(stripe.mutex);
            const auto viewIt = stripe.views.find(slot);
            if (viewIt == stripe.views.end() || !viewIt->second) {
                continue;
            }
            const NativeView& cur = *viewIt->second;
            if (cur.unordered || cur.resource.Get() != resource) {
                continue;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC updatedSrv = cur.srv;
            if (!updateMinLod(updatedSrv)) {
                continue;
            }
            WriteDeferredSrvToSlotLocked(heap, slot, resource, updatedSrv);
            try {
                auto nextView = std::make_shared<NativeView>(cur);
                nextView->srv = updatedSrv;
                displaced = CommitNativeViewSlotLocked(heap, slot, viewIt, std::move(nextView));
                ++updatedCount;
            } catch (const std::bad_alloc&) {
            }
        }
        displaced.reset();
    }
    return updatedCount;
}

bool ScarlettDescriptorBridge::PurgeNativeViewResource(
    ID3D12Resource* resource,
    bool allowComDeref,
    bool enqueueRebind,
    UINT64 projectionToken) const noexcept
{
    if (!resource && !projectionToken) {
        return false;
    }
    ID3D12Resource* const unwrapped =
        allowComDeref ? ScarlettResource::UnwrapIfMaterialized(resource) : nullptr;
    bool purgedAny = PurgeOverflowResource(resource, unwrapped);
    if (nativeViewResIndexTotal_.load(std::memory_order_acquire) == 0ull) {
        return purgedAny;
    }
    const bool isColdStaticEvict =
        !enqueueRebind && pc_compat::srv_backing::IsColdStaticSlabEvictionInProgress();
    const UINT64 slabBytes = pc_compat::srv_backing::GetUmaBufferSlabBytes();
    // Adaptive whole-slab sparsity ceiling: 75% (3 MiB) of slab when no dynamic slabs are
    // detached (preserving R24 hero character torso/hair/mesh compaction while still
    // reclaiming >= 25% per rotation), tightening to 50% (2 MiB) under spill pressure.
    UINT64 maxColdStaticCompactBytes = 0ull;
    if (isColdStaticEvict) {
        const auto slabStats = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
        maxColdStaticCompactBytes = (slabStats.detachedSlabs == 0ull)
            ? ((slabBytes * 3ull) >> 2u)
            : (slabBytes >> 1u);
    }
    constexpr UINT64 kAlwaysCompactSmallDirectBufBytes = 64ull * 1024ull;
    constexpr UINT64 kMaxSmallDirectCompactBytes = 1024ull * 1024ull;
    const auto isTitleVaUnmapped = [](UINT64 titleVa) noexcept -> bool {
        if (titleVa < 0x10000ull) {
            return false;
        }
        uma_upload_detail::InvalidateUmaIntervalCacheSlot(titleVa);
        const UINT64 aliasVa = TranslateScarlettUmaAlias(titleVa);
        if (aliasVa >= 0x10000ull && aliasVa != titleVa) {
            uma_upload_detail::InvalidateUmaIntervalCacheSlot(aliasVa);
        }
        return !uma_upload::FastIsUmaRangeReadableZeroExcept(titleVa, 1u);
    };
    const auto computeDirectBufViewBytes = [](const NativeView& v) noexcept -> UINT64 {
        if (v.unordered) {
            const auto& b = v.uav.Buffer;
            const UINT elemBytes = (b.Flags & D3D12_BUFFER_UAV_FLAG_RAW)
                ? 4u
                : (b.StructureByteStride != 0u
                       ? b.StructureByteStride
                       : srv_backing::TypedBufferElementBytes(v.uav.Format));
            return static_cast<UINT64>(b.NumElements) *
                static_cast<UINT64>(elemBytes != 0u ? elemBytes : 4u);
        }
        const auto& b = v.srv.Buffer;
        const UINT elemBytes = (b.Flags & D3D12_BUFFER_SRV_FLAG_RAW)
            ? 4u
            : (b.StructureByteStride != 0u
                   ? b.StructureByteStride
                   : srv_backing::TypedBufferElementBytes(v.srv.Format));
        return static_cast<UINT64>(b.NumElements) *
            static_cast<UINT64>(elemBytes != 0u ? elemBytes : 4u);
    };
    static thread_local bool tlInColdCompactRebind = false;
    std::array<const ID3D12Resource*, 2u> targets{};
    size_t targetCount = 0u;
    targets[targetCount++] = resource;
    if (unwrapped && unwrapped != resource) {
        targets[targetCount++] = unwrapped;
    }
    for (size_t t = 0u; t < targetCount; ++t) {
        const ID3D12Resource* const key = targets[t];
        const auto removeIndexEntry = [&](Heap* heap, UINT slot) noexcept {
            if (projectionToken) RemoveNativeViewProjectionLocked(projectionToken, heap, slot);
            else RemoveNativeViewIndexEntryLocked(key, heap, slot);
        };
        // Pre-scan whole slab sparsity BEFORE compacting any slot so dense slabs
        // exceeding maxColdStaticCompactBytes never trigger partial-prefix churn.
        bool allowSlabCompaction = false;
        if (isColdStaticEvict && !tlInColdCompactRebind && !projectionToken &&
            maxColdStaticCompactBytes > 0ull) {
            std::vector<NativeViewResIndexEntry> preScanSlots;
            {
                BridgeSharedLockGuard preLock(*this);
                {
                    auto& shard = NativeViewResIndexShardFor(key);
                    std::shared_lock idxLock(shard.lock);
                    const auto& map = NativeViewResources(shard, key);
                    if (const auto it = map.find(key); it != map.end()) {
                        try { it->second.CopyAll(preScanSlots); } catch (...) { preScanSlots.clear(); }
                    }
                }
                UINT64 totalMappedLiveDirectBytes = 0ull;
                bool exceededBudget = false;
                for (const auto& entry : preScanSlots) {
                    Heap* const hp = entry.heap;
                    const UINT sl = entry.slot;
                    if (!hp || !hp->viewStripes_ || !hp->mirrorXboxCpu_ ||
                        sl >= hp->DirectVisibleCount()) {
                        continue;
                    }
                    auto& st = hp->ViewStripe(sl);
                    std::lock_guard vl(st.mutex);
                    const auto vit = st.views.find(sl);
                    if (vit == st.views.end() || !vit->second) continue;
                    const NativeView& v = *vit->second;
                    if (v.unordered || v.srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) continue;
                    if (v.resource.Get() != key && v.counter.Get() != key &&
                        v.viewAddressSource.Get() != key) {
                        continue;
                    }
                    if (isTitleVaUnmapped(v.umaBackingTitleVa)) {
                        continue;
                    }
                    const UINT64 vBytes = computeDirectBufViewBytes(v);
                    if (vBytes == 0ull) continue;
                    if (vBytes > maxColdStaticCompactBytes ||
                        totalMappedLiveDirectBytes > (maxColdStaticCompactBytes - vBytes)) {
                        exceededBudget = true;
                        break;
                    }
                    totalMappedLiveDirectBytes += vBytes;
                }
                allowSlabCompaction = !exceededBudget && totalMappedLiveDirectBytes > 0ull;
            }
        }
        struct CompactNowEntry {
            Heap* heap = nullptr;
            UINT slot = 0u;
            bool isSmallDirectBuf = false;
            UINT64 umaBackingTitleVa = 0ull;
        };
        UINT64 compactedDirectBytes = 0ull;
        UINT64 smallCompactedDirectBytes = 0ull;
        std::vector<CompactNowEntry> compactNowSlots;
        std::vector<std::shared_ptr<const NativeView>> keptForCompact;
        for (;;) {
            std::array<NativeViewResIndexEntry, 64u> batch{};
            size_t batchCount = 0u;
            bool more = false;
            std::array<std::shared_ptr<const NativeView>, 64u> toRelease{};
            size_t releaseCount = 0u;
            {
                BridgeSharedLockGuard bridgeLock(*this);
                {
                    auto& shard = projectionToken ? NativeViewProjectionIndexShardFor(projectionToken) :
                        NativeViewResIndexShardFor(key);
                    std::shared_lock idxLock(shard.lock);
                    const auto collectSlots = [&](const auto& index, auto identity) noexcept {
                        const auto it = index.find(identity);
                        if (it != index.end()) batchCount = it->second.CopyBatch(batch.data(), batch.size(), more);
                    };
                    if (projectionToken) collectSlots(shard.projectedEntries, projectionToken);
                    else collectSlots(NativeViewResources(shard, key), key);
                }
                if (batchCount == 0u) {
                    break;
                }
                bool madeProgress = false;
                for (size_t i = 0u; i < batchCount; ++i) {
                    Heap* const heapPtr = batch[i].heap;
                    const UINT slot = batch[i].slot;
                    if (!heapPtr || !heapPtr->viewStripes_ || slot >= heapPtr->LogicalCount()) {
                        removeIndexEntry(heapPtr, slot);
                        madeProgress = true;
                        continue;
                    }
                    Heap& heap = *heapPtr;
                    auto& stripe = heap.ViewStripe(slot);
                    std::lock_guard viewLock(stripe.mutex);
                    const auto viewIt = stripe.views.find(slot);
                    if (viewIt == stripe.views.end() || !viewIt->second) {
                        removeIndexEntry(heapPtr, slot);
                        madeProgress = true;
                        continue;
                    }
                    const NativeView& view = *viewIt->second;
                    const bool matches = projectionToken
                        ? view.projection.token == projectionToken || view.projection.counterToken == projectionToken :
                        view.resource.Get() == key || view.counter.Get() == key || view.viewAddressSource.Get() == key;
                    if (!matches) {
                        removeIndexEntry(heapPtr, slot);
                        madeProgress = true;
                        continue;
                    }
                    std::shared_ptr<const NativeView> removed = ResetNativeViewLocked(heap, slot);
                    const bool isDirectTexSrv =
                        (slot < heap.DirectVisibleCount() && !removed->unordered &&
                         removed->srv.ViewDimension >= D3D12_SRV_DIMENSION_TEXTURE1D &&
                         removed->srv.ViewDimension <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY);
                    const bool isDirectBufView =
                        (slot < heap.DirectVisibleCount() &&
                         (removed->unordered
                              ? (removed->uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER)
                              : (removed->srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER)));
                    const UINT64 directBufViewBytes = isDirectBufView
                        ? computeDirectBufViewBytes(*removed)
                        : 0ull;
                    const bool slotTitleVaUnmapped =
                        isDirectBufView && isTitleVaUnmapped(removed->umaBackingTitleVa);
                    // Whole-slab sparse copying-compaction for cold static slabs within
                    // maxColdStaticCompactBytes, PLUS unconditional atomic compaction of
                    // small (<= 64 KiB, up to 1 MiB/slab) live mapped direct-bindless buffer
                    // SRVs on BOTH dense cold static slabs and detached dynamic UMA slabs so
                    // shader metadata buffers (e.g. Hi-Z dimensions at RawViewsBase=500000)
                    // are never overwritten with a NULL descriptor or locked behind
                    // ComputeEvictedTokenSig + EvictedDirectOriginSlotHint.
                    const bool eligibleDirectBufCompact =
                        !enqueueRebind && !tlInColdCompactRebind && !projectionToken &&
                        slabBytes != 0ull && isDirectBufView && !removed->unordered &&
                        !slotTitleVaUnmapped && heap.mirrorXboxCpu_ &&
                        directBufViewBytes > 0ull &&
                        (isColdStaticEvict || removed->umaBackingTitleVa >= 0x10000ull);
                    const bool isSmallDirectBuf =
                        eligibleDirectBufCompact &&
                        directBufViewBytes <= kAlwaysCompactSmallDirectBufBytes;
                    bool compactColdStaticBuf = false;
                    bool countedAsSmallCompact = false;
                    if (allowSlabCompaction && eligibleDirectBufCompact &&
                        directBufViewBytes <= maxColdStaticCompactBytes &&
                        compactedDirectBytes <= (maxColdStaticCompactBytes - directBufViewBytes)) {
                        compactColdStaticBuf = true;
                    } else if (isSmallDirectBuf &&
                               smallCompactedDirectBytes <=
                                   (kMaxSmallDirectCompactBytes - directBufViewBytes)) {
                        compactColdStaticBuf = true;
                        countedAsSmallCompact = true;
                    }
                    bool deferredAtomicSwap = false;
                    if (compactColdStaticBuf) {
                        try {
                            compactNowSlots.push_back(CompactNowEntry{
                                heapPtr, slot, isSmallDirectBuf, removed->umaBackingTitleVa});
                            keptForCompact.push_back(removed);
                            if (countedAsSmallCompact) {
                                smallCompactedDirectBytes += directBufViewBytes;
                            } else {
                                compactedDirectBytes += directBufViewBytes;
                            }
                            deferredAtomicSwap = true;
                        } catch (...) {
                            if (compactNowSlots.size() > keptForCompact.size()) {
                                compactNowSlots.pop_back();
                            }
                            compactColdStaticBuf = false;
                        }
                    }
                    if (deferredAtomicSwap) {
                        // Keep the old valid descriptor live in cpuRanges_[2] (backed by
                        // keptForCompact + caller ComPtr) until immediate atomic overwrite
                        // right after this loop; clear token sig so SyncDirectMirroredSlot
                        // unconditionally replaces it with the new slab's SRV.
                        heap.ClearSlotViewMetadata(slot);
                        heap.StoreLastSyncedTokenSig(slot, 0ull);
                        heap.InvalidateWriteMemo(slot);
                        purgedAny = true;
                        madeProgress = true;
                        continue;
                    }
                    if (isDirectTexSrv) {
                        // Install the 1x1 neutral gray placeholder instead of black NULL
                        // while the evicted texture awaits revival or rebind.
                        DeferredUmaTexMirrorDesc neutralMeta{};
                        neutralMeta.viewDim = removed->srv.ViewDimension;
                        neutralMeta.viewFmt = removed->srv.Format;
                        neutralMeta.shader4ComponentMapping = removed->srv.Shader4ComponentMapping;
                        const D3D12_SHADER_RESOURCE_VIEW_DESC neutralSrv =
                            MakeNullDeferredTexSrvDesc(neutralMeta);
                        ID3D12Resource* const neutralRes =
                            ResolveNeutralDeferredTexResource(neutralSrv.ViewDimension, neutralSrv.Format);
                        WriteDeferredSrvToSlotLocked(heap, slot, neutralRes, neutralSrv);
                    } else {
                        ClearNativeViewSlot(heap, slot);
                    }
                    heap.ClearSlotViewMetadata(slot);
                    heap.SetEncodedStride(slot, 0u);
                    heap.initialized_[slot].store(
                        isDirectTexSrv ? Heap::kSlotStateDeferredPlaceholder : Heap::kSlotStateUninitialized,
                        std::memory_order_release);
                    const bool rebindDirectBuf = enqueueRebind && isDirectBufView && !slotTitleVaUnmapped;
                    if (!enqueueRebind && (isDirectTexSrv || isDirectBufView)) {
                        // Mark only the token whose descriptor was cold-evicted (LRU texture,
                        // >4 MiB upload buffer, dense static overflow, unmapped zombie, or
                        // detached dynamic slab). ComputeEvictedTokenSig prevents rolling scan
                        // from ping-ponging cold/unmapped slots.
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
                        if (isDirectBufView && !slotTitleVaUnmapped && evictedSig != 0ull &&
                            heap.mirrorXboxCpu_ && slot < heap.DirectVisibleCount()) {
                            // Cold-rotated static overflow and >slabBytes (>4 MiB) umaBuffers_
                            // LRU evictions mark only the demand-revival origin bit (never
                            // background revival, preventing rebind <-> bufUp ping-pong).
                            if (isColdStaticEvict || (slabBytes != 0ull && directBufViewBytes > slabBytes)) {
                                SetEvictedDirectOriginSlotHint(slot);
                            } else {
                                SetEvictedDirectBufSlotHint(slot);
                            }
                        }
                        heap.ClearDeferredTexPending(slot);
                    } else {
                        heap.StoreLastSyncedTokenSig(slot, 0ull);
                    }
                    heap.InvalidateWriteMemo(slot);
                    if (rebindDirectBuf) {
                        if (heap.mirrorXboxCpu_) {
                            heap.EnqueueVaRebindDirtySlot(slot);
                        }
                        if (Heap::PendingRawSlot* ps = heap.GetPendingRawSlot(slot);
                            ps && ps->state != Heap::kPendingStateEmpty) {
                            heap.SetPendingRawDirty(slot);
                        }
                    } else if (enqueueRebind && isDirectTexSrv) {
                        if (heap.mirrorXboxCpu_) {
                            heap.EnqueueVaRebindDirtySlot(slot);
                        } else if (heap.GetPendingRawSlot(slot)) {
                            heap.SetDeferredTexPending(slot);
                        }
                    }
                    toRelease[releaseCount++] = std::move(removed);
                    purgedAny = true;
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
        if (!compactNowSlots.empty()) {
            struct ScopedCompactRebindGuard {
                bool prev = false;
                ScopedCompactRebindGuard() noexcept : prev(tlInColdCompactRebind) { tlInColdCompactRebind = true; }
                ~ScopedCompactRebindGuard() noexcept { tlInColdCompactRebind = prev; }
            } rebindGuard;
            BridgeSharedLockGuard rebindLock(*this);
            const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
            for (const auto& entry : compactNowSlots) {
                Heap* const heapPtr = entry.heap;
                const UINT slot = entry.slot;
                if (!heapPtr ||
                    std::find(viewHeaps.begin(), viewHeaps.end(), heapPtr) == viewHeaps.end() ||
                    slot >= heapPtr->DirectVisibleCount()) {
                    continue;
                }
                Heap& heap = *heapPtr;
                CpuMirrorToken tok{};
                const bool readOk = ReadCpuMirrorSlotToken(heap, slot, tok);
                bool replacedOk = false;
                if (readOk && tok.magic == kCpuMirrorTokenMagic) {
                    const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
                    replacedOk = SyncDirectMirroredSlot(
                        heap, slot, tok, /*allowForceCbvRestage=*/false, sig, 0ull,
                        /*rematerializeIfUninit=*/true, /*allowDeferredTexCreate=*/false);
                }
                if (!replacedOk) {
                    // Never leave oldSlab dangling in live cpuRanges_[2] when re-materialization
                    // fails or the token changed/cleared. Check that no concurrent writer already
                    // installed a new NativeView before clearing.
                    auto& stripe = heap.ViewStripe(slot);
                    std::lock_guard vl(stripe.mutex);
                    if (stripe.views.find(slot) == stripe.views.end()) {
                        const uint8_t curState =
                            heap.initialized_[slot].load(std::memory_order_acquire);
                        if (curState == Heap::kSlotStatePendingRaw) {
                            // A concurrent pending-raw write staged a new descriptor without
                            // overwriting cpuRanges_[2] yet: scrub oldSlab to NULL while
                            // preserving kSlotStatePendingRaw so pending drain still commits it.
                            if (heap.nullDescriptor_.ptr) {
                                if (slot < heap.DirectVisibleCount()) {
                                    device_->CopyDescriptorsSimple(
                                        1u, {static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))},
                                        heap.nullDescriptor_, heap.type_);
                                    if (heap.HasRawTwinSlot(slot)) {
                                        CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                                    }
                                }
                                device_->CopyDescriptorsSimple(
                                    1u, heap.CpuAt(slot), heap.nullDescriptor_, heap.type_);
                                if (heap.HasRawTwinStaging()) {
                                    CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                                }
                            }
                            heap.SetEncodedStride(slot, 0u);
                            heap.InvalidateWriteMemo(slot);
                        } else if (curState == Heap::kSlotStateNative ||
                                   curState == Heap::kSlotStateLazyPlaceholder) {
                            ClearNativeViewSlot(heap, slot);
                            heap.SetEncodedStride(slot, 0u);
                            heap.initialized_[slot].store(
                                Heap::kSlotStateUninitialized, std::memory_order_release);
                            if (readOk && tok.magic == kCpuMirrorTokenMagic) {
                                if (entry.isSmallDirectBuf &&
                                    !isTitleVaUnmapped(entry.umaBackingTitleVa)) {
                                    // Transient rebind failure (e.g. concurrent syncEpochChanged)
                                    // on a live mapped small direct-bindless buffer SRV: leave sig
                                    // cleared and enqueue immediate vaRebindDirty retry instead of
                                    // permanently stamping ComputeEvictedTokenSig.
                                    heap.StoreLastSyncedTokenSig(slot, 0ull);
                                    heap.EnqueueVaRebindDirtySlot(slot);
                                } else {
                                    const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
                                    heap.StoreLastSyncedTokenSig(slot, ComputeEvictedTokenSig(sig));
                                    SetEvictedDirectOriginSlotHint(slot);
                                }
                            }
                        }
                    }
                }
            }
        }
        keptForCompact.clear();
    }
    return purgedAny;
}

UINT ScarlettDescriptorBridge::PurgeUnmappedNativeViews(
    const std::pair<UINT64, UINT64>* ranges,
    size_t count) noexcept
try
{
    if (!ranges || count == 0u || nativeViewUmaTitleVaTotal_.load(std::memory_order_acquire) == 0ull) {
        return 0u;
    }
    const auto vaInRanges = [ranges, count](UINT64 va) noexcept -> bool {
        for (size_t i = 0u; i < count; ++i) {
            if (va >= ranges[i].first && va < ranges[i].second) {
                return true;
            }
        }
        return false;
    };
    std::vector<NativeViewResIndexEntry> candidates;
    for (size_t r = 0u; r < count; ++r) {
        const UINT64 rStart = ranges[r].first;
        const UINT64 rEnd = ranges[r].second;
        if (rEnd <= rStart || rEnd <= 0x10000ull) continue;
        const UINT64 firstPage = rStart >> kUmaTitleVaShardShift;
        const UINT64 lastPage = (rEnd - 1ull) >> kUmaTitleVaShardShift;
        const uint64_t pageCount = (lastPage - firstPage) + 1ull;
        const size_t shardCount = (pageCount >= kUmaTitleVaShardCount)
            ? kUmaTitleVaShardCount
            : static_cast<size_t>(pageCount);
        const size_t startShard = (pageCount >= kUmaTitleVaShardCount)
            ? 0u
            : static_cast<size_t>(firstPage & (kUmaTitleVaShardCount - 1u));
        for (size_t step = 0u; step < shardCount; ++step) {
            auto& shard = nativeViewUmaTitleVaIndex_[(startShard + step) & (kUmaTitleVaShardCount - 1u)];
            std::shared_lock lock(shard.lock);
            for (auto it = shard.index.lower_bound(rStart); it != shard.index.end() && it->first < rEnd; ++it) {
                it->second.CopyAll(candidates);
            }
        }
    }
    if (candidates.empty()) {
        return 0u;
    }
    UINT purgedCount = 0u;
    ScopedEvictionEpochBatch epochBatch;
    std::vector<std::shared_ptr<const NativeView>> toRelease;
    toRelease.reserve(candidates.size());
    {
        BridgeSharedLockGuard bridgeLock(*this);
        const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
        for (const auto& entry : candidates) {
            Heap* const heapPtr = entry.heap;
            const UINT slot = entry.slot;
            if (!heapPtr ||
                std::find(viewHeaps.begin(), viewHeaps.end(), heapPtr) == viewHeaps.end() ||
                !heapPtr->viewStripes_ || slot >= heapPtr->LogicalCount()) {
                continue;
            }
            Heap& heap = *heapPtr;
            auto& stripe = heap.ViewStripe(slot);
            std::lock_guard viewLock(stripe.mutex);
            const auto viewIt = stripe.views.find(slot);
            if (viewIt == stripe.views.end() || !viewIt->second) {
                continue;
            }
            const UINT64 viewVa = viewIt->second->umaBackingTitleVa;
            if (viewVa < 0x10000ull || !vaInRanges(viewVa)) {
                continue;
            }
            // Invalidate any stale Tier-2 TLS interval cache slot for this just-unmapped VA
            // (and its UMA alias if distinct) before re-probing readability so decommitted or
            // unmapped pages are never masked.
            uma_upload_detail::InvalidateUmaIntervalCacheSlot(viewVa);
            const UINT64 aliasVa = TranslateScarlettUmaAlias(viewVa);
            if (aliasVa >= 0x10000ull && aliasVa != viewVa) {
                uma_upload_detail::InvalidateUmaIntervalCacheSlot(aliasVa);
            }
            if (uma_upload::FastIsUmaRangeReadableZeroExcept(viewVa, 1u)) {
                continue;
            }
            std::shared_ptr<const NativeView> removed = ResetNativeViewLocked(heap, slot);
            const bool isDirectTexSrv =
                (slot < heap.DirectVisibleCount() && !removed->unordered &&
                 removed->srv.ViewDimension >= D3D12_SRV_DIMENSION_TEXTURE1D &&
                 removed->srv.ViewDimension <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY);
            if (isDirectTexSrv) {
                DeferredUmaTexMirrorDesc neutralMeta{};
                neutralMeta.viewDim = removed->srv.ViewDimension;
                neutralMeta.viewFmt = removed->srv.Format;
                neutralMeta.shader4ComponentMapping = removed->srv.Shader4ComponentMapping;
                const D3D12_SHADER_RESOURCE_VIEW_DESC neutralSrv =
                    MakeNullDeferredTexSrvDesc(neutralMeta);
                ID3D12Resource* const neutralRes =
                    ResolveNeutralDeferredTexResource(neutralSrv.ViewDimension, neutralSrv.Format);
                WriteDeferredSrvToSlotLocked(heap, slot, neutralRes, neutralSrv);
            } else {
                ClearNativeViewSlot(heap, slot);
            }
            heap.ClearSlotViewMetadata(slot);
            heap.SetEncodedStride(slot, 0u);
            heap.initialized_[slot].store(
                isDirectTexSrv ? Heap::kSlotStateDeferredPlaceholder : Heap::kSlotStateUninitialized,
                std::memory_order_release);
            // Stamp ComputeEvictedTokenSig if mirror token still matches so rolling scan
            // does not immediately re-materialize the unmapped zombie slot.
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
            heap.InvalidateWriteMemo(slot);
            toRelease.push_back(std::move(removed));
            ++purgedCount;
        }
    }
    toRelease.clear();
    return purgedCount;
}
catch (...)
{
    return 0u;
}

HRESULT ScarlettDescriptorBridge::RestageCbv(UINT64 srcAddr, UINT srcSize,
    D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc, CbvSnapshotPtr& outSnapshot) const noexcept
{
    outDesc = {};
    outSnapshot.reset();
    if (!srcAddr || !srcSize) return E_INVALIDARG;
    std::shared_lock lock(cbvRestageLock_);
    if (auto fn = cbvRestageFn_.load(std::memory_order_relaxed)) {
        const HRESULT hr = fn(cbvRestageCtx_, srcAddr, srcSize, outDesc, outSnapshot);
        if (FAILED(hr)) return hr;
        return outSnapshot && outSnapshot->backing && IsValidCbvDesc(outDesc) &&
            outSnapshot->desc.BufferLocation == outDesc.BufferLocation &&
            outSnapshot->desc.SizeInBytes == outDesc.SizeInBytes ? S_OK : E_FAIL;
    }
    return StageUnalignedCbvToScratch(srcAddr, srcSize, outDesc, outSnapshot) ? S_OK : E_FAIL;
}

namespace {

#if defined(_M_X64) || defined(__x86_64__)
static bool HasCbvAvx2Runtime() noexcept
{
    static const bool s_hasAvx2 = []() noexcept -> bool {
        int cpuInfo[4]{};
        __cpuid(cpuInfo, 0);
        if (cpuInfo[0] < 7) return false;
        __cpuid(cpuInfo, 1);
        const bool osxsave = (cpuInfo[2] & (1 << 27)) != 0;
        const bool avx = (cpuInfo[2] & (1 << 28)) != 0;
        if (!osxsave || !avx) return false;
        const unsigned long long xcr0 = _xgetbv(0);
        if ((xcr0 & 0x6ull) != 0x6ull) return false;
        __cpuidex(cpuInfo, 7, 0);
        return (cpuInfo[1] & (1 << 5)) != 0;
    }();
    return s_hasAvx2;
}

__declspec(noinline) static void CbvZeroUpperAvx2NoInline() noexcept
{
    _mm256_zeroupper();
}

__declspec(noinline) static UINT HashCbvSpanAvx2Core(
    const uint8_t* ptr, UINT n, uint64_t& h0, uint64_t& h1) noexcept
{
    const __m256i kMul0 = _mm256_set1_epi64x(static_cast<long long>(0x9E3779B185EBCA87ull));
    const __m256i kMul1 = _mm256_set1_epi64x(static_cast<long long>(0xC2B2AE3D27D4EB4Full));
    __m256i v0 = _mm256_set_epi64x(
        static_cast<long long>(h1 ^ 0xD6E8FEB86659FD93ull),
        static_cast<long long>(h0 ^ 0xA0761D6478BD642Full),
        static_cast<long long>(h1),
        static_cast<long long>(h0));
    __m256i v1 = _mm256_set_epi64x(
        static_cast<long long>(h0 ^ 0x243F6A8885A308D3ull),
        static_cast<long long>(h1 ^ 0x13198A2E03707344ull),
        static_cast<long long>(h0 ^ 0xA4093822299F31D0ull),
        static_cast<long long>(h1 ^ 0x082EFA98EC4E6C89ull));
    __m256i v2 = _mm256_xor_si256(v0, kMul0);
    __m256i v3 = _mm256_xor_si256(v1, kMul1);
    UINT p = 0u;
    for (; p + 128u <= n; p += 128u) {
        if (p + 512u < n) {
            _mm_prefetch(reinterpret_cast<const char*>(ptr + p + 512u), _MM_HINT_T0);
        }
        const __m256i d0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + p + 0u));
        const __m256i d1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + p + 32u));
        const __m256i d2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + p + 64u));
        const __m256i d3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + p + 96u));
        v0 = _mm256_xor_si256(v0, d0);
        v1 = _mm256_xor_si256(v1, d1);
        v2 = _mm256_xor_si256(v2, d2);
        v3 = _mm256_xor_si256(v3, d3);
        v0 = _mm256_add_epi64(_mm256_mul_epu32(v0, kMul0), _mm256_srli_epi64(v0, 32));
        v1 = _mm256_add_epi64(_mm256_mul_epu32(v1, kMul1), _mm256_srli_epi64(v1, 32));
        v2 = _mm256_add_epi64(_mm256_mul_epu32(v2, kMul0), _mm256_srli_epi64(v2, 32));
        v3 = _mm256_add_epi64(_mm256_mul_epu32(v3, kMul1), _mm256_srli_epi64(v3, 32));
    }
    const __m256i f0 = _mm256_xor_si256(v0, _mm256_shuffle_epi32(v2, _MM_SHUFFLE(1, 0, 3, 2)));
    const __m256i f1 = _mm256_add_epi64(v1, _mm256_shuffle_epi32(v3, _MM_SHUFFLE(2, 3, 0, 1)));
    alignas(32) uint64_t lanes[8]{};
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes + 0u), f0);
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes + 4u), f1);
    _mm256_zeroupper();
    const uint64_t a = lanes[0] ^ std::rotl(lanes[1], 19) ^ std::rotl(lanes[2], 37) ^ std::rotl(lanes[3], 53);
    const uint64_t b = lanes[4] ^ std::rotl(lanes[5], 23) ^ std::rotl(lanes[6], 41) ^ std::rotl(lanes[7], 59);
    h0 = std::rotl(h0 ^ a, 27) * 0x9E3779B185EBCA87ull;
    h1 = std::rotl(h1 + b, 29) * 0xC2B2AE3D27D4EB4Full;
    return p;
}
#endif

static bool SehHashCbvSpan(const uint8_t* ptr, UINT n, uint64_t& h0, uint64_t& h1) noexcept
{
#if defined(_M_X64) || defined(__x86_64__)
    const bool useAvx2 = (n >= 128u) && HasCbvAvx2Runtime();
#endif
    __try {
        UINT p = 0u;
#if defined(_M_X64) || defined(__x86_64__)
        if (useAvx2) {
            p = HashCbvSpanAvx2Core(ptr, n, h0, h1);
        } else if (n >= 64u) {
            uint64_t c0 = h0;
            uint64_t c1 = h1;
            uint64_t c2 = h0 ^ 0xD6E8FEB86659FD93ull;
            uint64_t c3 = h1 ^ 0xA0761D6478BD642Full;
            for (; p + 64u <= n; p += 64u) {
                uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                uint64_t w4 = 0ull, w5 = 0ull, w6 = 0ull, w7 = 0ull;
                std::memcpy(&w0, ptr + p + 0u, 8u);
                std::memcpy(&w1, ptr + p + 8u, 8u);
                std::memcpy(&w2, ptr + p + 16u, 8u);
                std::memcpy(&w3, ptr + p + 24u, 8u);
                std::memcpy(&w4, ptr + p + 32u, 8u);
                std::memcpy(&w5, ptr + p + 40u, 8u);
                std::memcpy(&w6, ptr + p + 48u, 8u);
                std::memcpy(&w7, ptr + p + 56u, 8u);
                c0 = _mm_crc32_u64(c0, w0);
                c1 = _mm_crc32_u64(c1, w1);
                c2 = _mm_crc32_u64(c2, w2);
                c3 = _mm_crc32_u64(c3, w3);
                c0 = _mm_crc32_u64(c0, w4);
                c1 = _mm_crc32_u64(c1, w5);
                c2 = _mm_crc32_u64(c2, w6);
                c3 = _mm_crc32_u64(c3, w7);
            }
            const uint64_t lo64 = (c0 & 0xFFFFFFFFull) | ((c2 & 0xFFFFFFFFull) << 32u);
            const uint64_t hi64 = (c1 & 0xFFFFFFFFull) | ((c3 & 0xFFFFFFFFull) << 32u);
            h0 = std::rotl(h0 ^ lo64, 27) * 0x9E3779B185EBCA87ull;
            h1 = std::rotl(h1 + hi64, 29) * 0xC2B2AE3D27D4EB4Full;
        }
#endif
        for (; p + 16u <= n; p += 16u) {
            uint64_t w0 = 0ull, w1 = 0ull;
            std::memcpy(&w0, ptr + p, 8u);
            std::memcpy(&w1, ptr + p + 8u, 8u);
            h0 = std::rotl(h0 ^ w0, 27) * 0x9E3779B185EBCA87ull;
            h1 = std::rotl(h1 + w1, 29) * 0xC2B2AE3D27D4EB4Full;
        }
        if (p < n) {
            uint64_t tail0 = 0ull, tail1 = 0ull;
            const UINT rem = n - p;
            std::memcpy(&tail0, ptr + p, (std::min)(rem, 8u));
            if (rem > 8u) {
                std::memcpy(&tail1, ptr + p + 8u, rem - 8u);
            }
            h0 = std::rotl(h0 ^ tail0, 27) * 0x9E3779B185EBCA87ull;
            h1 = std::rotl(h1 + tail1, 29) * 0xC2B2AE3D27D4EB4Full;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
#if defined(_M_X64) || defined(__x86_64__)
        if (useAvx2) CbvZeroUpperAvx2NoInline();
#endif
        return false;
    }
}

} // namespace

uint64_t ScarlettDescriptorBridge::HashCbvCpuBytesDirect(
    UINT64 titleAddr, UINT64 cpuAddr, UINT titleSize) noexcept
{
    if (titleAddr < 0x10000ull || cpuAddr < 0x10000ull || titleSize == 0u) {
        return 0ull;
    }
    constexpr UINT kMaxCbvBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
    const UINT copySize = (std::min)(titleSize, kMaxCbvBytes);
    if (cpuAddr > UINT64_MAX - copySize) {
        return 0ull;
    }
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ uint64_t{copySize};
    uint64_t h1 = 0xBF58476D1CE4E5B9ull ^ titleAddr;
    if (!SehHashCbvSpan(
            reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(cpuAddr)), copySize, h0, h1)) {
        return 0ull;
    }
    const uint64_t digest = SplitMix64(h0 ^ SplitMix64(h1));
    return (digest != 0ull) ? digest : 1ull;
}

uint64_t ScarlettDescriptorBridge::HashCbvTitleBytes(
    UINT64 titleAddr, UINT titleSize, bool* outUsedAlias) noexcept
{
    if (outUsedAlias) {
        *outUsedAlias = false;
    }
    if (titleAddr < 0x10000ull || titleSize == 0u) {
        return 0ull;
    }
    constexpr UINT kMaxCbvBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
    const UINT copySize = (std::min)(titleSize, kMaxCbvBytes);
    if (titleAddr > UINT64_MAX - copySize) {
        return 0ull;
    }
    const uint64_t initH0 = 0x9E3779B97F4A7C15ull ^ uint64_t{copySize};
    const uint64_t initH1 = 0xBF58476D1CE4E5B9ull ^ titleAddr;
    uint64_t h0 = initH0;
    uint64_t h1 = initH1;
    const UINT64 lastAddr = titleAddr + UINT64{copySize} - 1ull;

    // Pre-translate GPU-alias and reject uncommitted XMem pages via TLS cache
    // BEFORE reading so GPU-alias or freed CBVs never trigger kernel SEH faults.
    srv_backing::uma_page_cache_detail::PageQueryResult firstRes{};
    if (srv_backing::uma_page_cache_detail::QueryUmaPageCached(titleAddr, /*allow4kLookup=*/true, firstRes)) {
        if (firstRes.state == MEM_RESERVE) {
            return 0ull;
        }
        const bool singleCachedPage = firstRes.coversFull64k
            ? ((titleAddr >> 16u) == (lastAddr >> 16u))
            : ((titleAddr >> 12u) == (lastAddr >> 12u));
        if (singleCachedPage) {
            const UINT64 cpuAddr = (firstRes.state == MEM_COMMIT)
                ? static_cast<UINT64>(static_cast<INT64>(titleAddr) + firstRes.cpuDelta)
                : titleAddr;
            if (cpuAddr < 0x10000ull || cpuAddr > UINT64_MAX - copySize) {
                return 0ull;
            }
            if (outUsedAlias && cpuAddr != titleAddr) {
                *outUsedAlias = true;
            }
            if (!SehHashCbvSpan(
                    reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(cpuAddr)), copySize, h0, h1)) {
                return 0ull;
            }
        } else {
            // Multi-page CBV: verify all pages are committed and check if cpuDelta is uniform.
            bool uniformDelta = true;
            const DWORD baseState = firstRes.state;
            const INT64 baseDelta = (baseState == MEM_COMMIT) ? firstRes.cpuDelta : 0ll;
            UINT64 cur = titleAddr;
            while (cur <= lastAddr) {
                srv_backing::uma_page_cache_detail::PageQueryResult pgRes{};
                if (!srv_backing::uma_page_cache_detail::QueryUmaPageCached(cur, /*allow4kLookup=*/true, pgRes)) {
                    uniformDelta = false;
                    break;
                }
                if (pgRes.state == MEM_RESERVE) {
                    return 0ull;
                }
                const INT64 d = (pgRes.state == MEM_COMMIT) ? pgRes.cpuDelta : 0ll;
                if (pgRes.state != baseState || d != baseDelta) {
                    uniformDelta = false;
                }
                const UINT64 stepMask = pgRes.coversFull64k ? 0xFFFFull : 0xFFFull;
                const UINT64 nextPage = (cur | stepMask) + 1ull;
                if (nextPage <= cur) break;
                cur = nextPage;
            }
            if (uniformDelta) {
                const UINT64 cpuAddr = (baseState == MEM_COMMIT)
                    ? static_cast<UINT64>(static_cast<INT64>(titleAddr) + baseDelta)
                    : titleAddr;
                if (cpuAddr < 0x10000ull || cpuAddr > UINT64_MAX - copySize) {
                    return 0ull;
                }
                if (outUsedAlias && cpuAddr != titleAddr) {
                    *outUsedAlias = true;
                }
                if (!SehHashCbvSpan(
                        reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(cpuAddr)), copySize, h0, h1)) {
                    return 0ull;
                }
            } else {
                UINT off = 0u;
                while (off < copySize) {
                    const UINT64 curAddr = titleAddr + UINT64{off};
                    srv_backing::uma_page_cache_detail::PageQueryResult pgRes{};
                    UINT64 cpuChunk = curAddr;
                    UINT chunkLen = copySize - off;
                    if (srv_backing::uma_page_cache_detail::QueryUmaPageCached(curAddr, /*allow4kLookup=*/true, pgRes)) {
                        if (pgRes.state == MEM_RESERVE) {
                            return 0ull;
                        }
                        const UINT64 stepMask = pgRes.coversFull64k ? 0xFFFFull : 0xFFFull;
                        const UINT64 remInPage = ((curAddr | stepMask) - curAddr) + 1ull;
                        if (remInPage < UINT64{chunkLen}) {
                            chunkLen = static_cast<UINT>(remInPage);
                        }
                        if (pgRes.state == MEM_COMMIT) {
                            cpuChunk = static_cast<UINT64>(static_cast<INT64>(curAddr) + pgRes.cpuDelta);
                        }
                    }
                    if (cpuChunk < 0x10000ull || cpuChunk > UINT64_MAX - chunkLen) {
                        return 0ull;
                    }
                    if (outUsedAlias && cpuChunk != curAddr) {
                        *outUsedAlias = true;
                    }
                    if (!SehHashCbvSpan(
                            reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(cpuChunk)), chunkLen, h0, h1)) {
                        return 0ull;
                    }
                    off += chunkLen;
                }
            }
        }
    } else {
        if (!SehHashCbvSpan(
                reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(titleAddr)), copySize, h0, h1)) {
            const UINT64 alias = TranslateScarlettUmaAlias(titleAddr);
            h0 = initH0;
            h1 = initH1;
            if (alias >= 0x10000ull && alias != titleAddr && alias <= UINT64_MAX - copySize &&
                SehHashCbvSpan(
                    reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(alias)), copySize, h0, h1)) {
                if (outUsedAlias) {
                    *outUsedAlias = true;
                }
            } else {
                return 0ull;
            }
        }
    }
    const uint64_t out = SplitMix64(h0 ^ SplitMix64(h1));
    return (out == 0ull) ? 1ull : out;
}

bool ScarlettDescriptorBridge::StageUnalignedCbvToScratch(UINT64 srcAddr,
    UINT srcSize, D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc,
    CbvSnapshotPtr& outSnapshot) const noexcept
{
    outDesc = {};
    outSnapshot.reset();
    if (!device_ || !srcAddr || !srcSize) return false;
    constexpr UINT kAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    constexpr UINT kMaxCbvBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
    const UINT copySize = (std::min)(srcSize, kMaxCbvBytes);
    if (srcAddr > UINT64_MAX - copySize) return false;
    const UINT alignedSize = (copySize + kAlignment - 1u) & ~(kAlignment - 1u);
    // Standalone bridge without a staging callback: retain this dedicated
    // immutable upload resource through the same snapshot ownership contract.
    try {
        auto snapshot = std::make_shared<CbvSnapshot>();
        auto resource = std::make_shared<ComPtr<ID3D12Resource>>();
        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, alignedSize, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        if (FAILED(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(resource->GetAddressOf()))))
            return false;
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0, 0};
        if (FAILED((*resource)->Map(0, &noRead, &mapped)) || !mapped) return false;
        const bool ok = descriptor_bridge_detail::SehCopyMemory(
            mapped, reinterpret_cast<const void*>(static_cast<uintptr_t>(srcAddr)), copySize);
        if (ok && alignedSize > copySize)
            std::memset(static_cast<std::byte*>(mapped) + copySize, 0, alignedSize - copySize);
        const D3D12_RANGE written{0, ok ? alignedSize : 0u};
        (*resource)->Unmap(0, &written);
        if (!ok) return false;
        snapshot->desc = {(*resource)->GetGPUVirtualAddress(), alignedSize};
        if (!IsValidCbvDesc(snapshot->desc)) return false;
        snapshot->backing = std::move(resource);
        outDesc = snapshot->desc;
        outSnapshot = std::move(snapshot);
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace pc_compat
