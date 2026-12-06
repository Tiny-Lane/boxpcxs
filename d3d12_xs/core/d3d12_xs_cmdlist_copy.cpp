#include "cmdlist/cmdlist_core_internal.h"
#include "translated_gfx/direct_bindless_shadow_sync.h"
#include "../memory/scarlett_memory_domains.h"
#include "../scarlett_native_transfers.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../srv_backing/srv_backing_formats.h"

#include <atomic>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {

namespace copy_detail {

void PrepareTransfers(ScarlettCommandList* self) noexcept;
void* SideStateFor(const ScarlettCommandList* list) noexcept;
void FlushPendingBarriers(ScarlettCommandList* self, void* side) noexcept;
D3D12_COMMAND_LIST_TYPE CachedListType(ScarlettCommandList* self) noexcept;
bool IsUploadOrReadbackHeap(ID3D12Resource* resource, void* side) noexcept;
bool IsBufferCached(ID3D12Resource* resource, void* side) noexcept;
bool HasClearRestoreTag(ID3D12Resource* resource, void* side) noexcept;
bool CanTransitionCopyResource(ID3D12Resource* resource, void* side) noexcept;
UINT MaxTextureSubresources(const D3D12_RESOURCE_DESC& desc) noexcept;
void RetainTransferResource(std::vector<ComPtr<ID3D12Resource>>& retained, ID3D12Resource* resource) noexcept;
bool TryCopyUmaBufferFromCpu(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* dest,
    UINT64 destOffset,
    ID3D12Resource* source,
    UINT64 sourceOffset,
    UINT64 bytes,
    HRESULT& outHr) noexcept;
bool TryRecordPlacedReadback(
    ScarlettCommandList* list,
    void* side,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION& source,
    const D3D12_BOX* sourceBox,
    HRESULT& hr) noexcept;
bool TryStageUmaPlacedTexture(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION& rawSrcLoc,
    D3D12_TEXTURE_COPY_LOCATION& outStagedLoc,
    ComPtr<ID3D12Resource>& outStagingKeepAlive,
    UINT64 checkedProjectedSpan) noexcept;
void TryQueueBufferReadback(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 dstGpuOffset,
    UINT64 copyBytes) noexcept;
bool MirrorUmaCpuToCpu(
    UINT64 rawDstBase, UINT64 dstOffset, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept;
void NoteBufGpuSrc() noexcept;
void NoteTexSubSrc() noexcept;
void NoteTexGpuSrc() noexcept;
void NoteCopyMem() noexcept;
bool HotDebugTraceEnabled() noexcept;

} // namespace copy_detail

namespace {

HRESULT RetainCopyResources(std::vector<ComPtr<ID3D12Resource>>& retained,
                            std::span<ID3D12Resource* const> resources) noexcept
{
    const auto initialCount = retained.size();
    try {
        for (auto* resource : resources) {
            constexpr size_t kRecentLimit = 16u;
            const auto count = retained.size();
            const auto first = count > kRecentLimit ? count - kRecentLimit : 0u;
            auto index = count;
            while (index > first && retained[index - 1u].Get() != resource) {
                --index;
            }
            if (index == first) {
                retained.emplace_back(resource);
            }
        }
    } catch (...) {
        retained.resize(initialCount);
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

struct TrackedCopyBarrierContext : cmdlist_core_detail::CommonCopyBarrierContext {
    ScarlettCommandList& owner;
    CommandListTextureStates::StateRequest textures[2]{};
    UINT textureCount = 0u;

    explicit TrackedCopyBarrierContext(ScarlettCommandList& list) noexcept : owner(list) {}

    bool HasWork() const noexcept { return count != 0u || textureCount != 0u; }

    void AddTransition(
        ID3D12Resource* res, UINT subresource, D3D12_RESOURCE_STATES copyState,
        void* side = nullptr,
        D3D12_RESOURCE_STATES previous = D3D12_RESOURCE_STATE_COMMON) noexcept
    {
        if (!res) return;
        if (!copy_detail::IsBufferCached(res, side)) {
            if (textureCount < std::size(textures) && copy_detail::CanTransitionCopyResource(res, side)) {
                textures[textureCount++] = {res, subresource, copyState};
            }
            return;
        }
        CommonCopyBarrierContext::AddTransition(res, subresource, copyState,
            static_cast<cmdlist_core_detail::CommandListCoreSideState*>(side), previous);
    }

    static HRESULT PreSync(
        ID3D12GraphicsCommandList* list, ID3D12Resource* resource, bool readSource, void* ctx) noexcept
    {
        auto* self = static_cast<TrackedCopyBarrierContext*>(ctx);
        if (self && list && !self->emitted) {
            // PreSync runs before the recorder retains the copy operands.
            // Keep any resource named by barriers alive even if the copy fails.
            ID3D12Resource* barrierResources[4]{};
            for (UINT i = 0u; i < self->count; ++i) {
                barrierResources[i] = self->pre[i].Transition.pResource;
            }
            for (UINT i = 0u; i < self->textureCount; ++i) {
                barrierResources[self->count + i] = self->textures[i].resource;
            }
            const HRESULT retainHr = RetainCopyResources(self->owner.transferResources,
                std::span(barrierResources).first(self->count + self->textureCount));
            if (FAILED(retainHr)) return retainHr;

            if (self->textureCount) {
                auto* device = self->owner.cachedDesktopDevice.Get();
                ComPtr<ID3D12Device> deviceHold;
                if (!device) {
                    const HRESULT hr = list->GetDevice(IID_PPV_ARGS(deviceHold.GetAddressOf()));
                    if (FAILED(hr)) return hr;
                    device = deviceHold.Get();
                }
                if (!device) return E_POINTER;
                const HRESULT hr = self->owner.textureStates.EnsureBatch(
                    *list, *device, std::span(self->textures).first(self->textureCount));
                if (FAILED(hr)) return hr;
            }
            const HRESULT hr = CommonCopyBarrierContext::PreSync(list, resource, readSource,
                static_cast<CommonCopyBarrierContext*>(self));
            self->emitted = SUCCEEDED(hr);
            return hr;
        }
        return S_OK;
    }

    void Restore(ID3D12GraphicsCommandList* list) noexcept
    {
        if (!list || !emitted) return;
        CommonCopyBarrierContext::Restore(list);
        emitted = false;
        // Alias SRV consumers can discover a source lazily after this copy.
        // Their state lookup only accepts a uniform state across the texture.
        for (UINT i = 0u; i < textureCount; ++i) {
            auto* const resource = textures[i].resource;
            if (owner.textureStates.HasMixedState(resource)) {
                owner.textureStates.RestoreResource(*list, resource);
            }
        }
    }
};

bool StageIntraSubresourceTextureCopy(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* resource,
    const D3D12_RESOURCE_DESC& desc,
    const D3D12_TEXTURE_COPY_LOCATION& dstLoc,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION& srcLoc,
    const D3D12_BOX* sourceBox,
    HRESULT& outHr) noexcept
{
    outHr = DXGI_ERROR_UNSUPPORTED;
    if (!self || !self->desktop || !resource ||
        desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        !copy_detail::CanTransitionCopyResource(resource, side)) {
        return false;
    }
    D3D12_BOX srcBoxEff{};
    if (sourceBox) {
        srcBoxEff = *sourceBox;
    } else {
        const UINT mipLevels = desc.MipLevels > 0u ? static_cast<UINT>(desc.MipLevels) : 1u;
        const UINT mip = srcLoc.SubresourceIndex % mipLevels;
        const UINT mipW = static_cast<UINT>((std::max)(UINT64{1}, desc.Width >> mip));
        const UINT mipH = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
            ? 1u
            : (std::max)(1u, desc.Height >> mip);
        const UINT mipD = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? (std::max)(1u, static_cast<UINT>(desc.DepthOrArraySize) >> mip)
            : 1u;
        srcBoxEff = D3D12_BOX{0u, 0u, 0u, mipW, mipH, mipD};
    }
    if (srcBoxEff.left >= srcBoxEff.right ||
        srcBoxEff.top >= srcBoxEff.bottom ||
        srcBoxEff.front >= srcBoxEff.back) {
        outHr = E_INVALIDARG;
        return false;
    }
    const UINT copyW = srcBoxEff.right - srcBoxEff.left;
    const UINT copyH = srcBoxEff.bottom - srcBoxEff.top;
    const UINT copyD = srcBoxEff.back - srcBoxEff.front;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && copyD > UINT16_MAX) {
        outHr = E_INVALIDARG;
        return false;
    }

    ID3D12Device* dev = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (!dev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
        dev = fetchedDev.Get();
    }
    if (!dev) {
        return false;
    }

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC tmpDesc{};
    tmpDesc.Dimension = desc.Dimension;
    tmpDesc.Width = copyW;
    tmpDesc.Height = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : copyH;
    tmpDesc.DepthOrArraySize = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? static_cast<UINT16>(copyD)
        : static_cast<UINT16>(1u);
    tmpDesc.MipLevels = 1u;
    tmpDesc.Format = desc.Format;
    tmpDesc.SampleDesc = desc.SampleDesc;
    tmpDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    tmpDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> tmpTex;
    outHr = dev->CreateCommittedResource(
        &defHeap, D3D12_HEAP_FLAG_NONE, &tmpDesc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tmpTex.GetAddressOf()));
    if (FAILED(outHr)) {
        return false;
    }
    if (!tmpTex) {
        outHr = E_FAIL;
        return false;
    }

    // Keep both resources alive even if recording stops after the first copy.
    ID3D12Resource* const copyResources[]{resource, tmpTex.Get()};
    outHr = RetainCopyResources(self->transferResources, copyResources);
    if (FAILED(outHr)) {
        return false;
    }

    auto& list = *self->desktop.Get();
    auto& textureStates = self->textureStates;
    const UINT subresource = srcLoc.SubresourceIndex;
    outHr = textureStates.Ensure(list, *dev, *resource, subresource, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (FAILED(outHr)) {
        return false;
    }

    D3D12_TEXTURE_COPY_LOCATION tmpLoc{};
    tmpLoc.pResource = tmpTex.Get();
    tmpLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    tmpLoc.SubresourceIndex = 0u;
    // The private scratch subresource promotes from COMMON to COPY_DEST.
    list.CopyTextureRegion(&tmpLoc, 0u, 0u, 0u, &srcLoc, &srcBoxEff);

    outHr = textureStates.Ensure(list, *dev, *resource, subresource, D3D12_RESOURCE_STATE_COPY_DEST);
    if (FAILED(outHr)) {
        textureStates.RestoreResource(list, resource);
        return false;
    }
    D3D12_RESOURCE_BARRIER scratchToSource{};
    scratchToSource.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    scratchToSource.Transition = {
        tmpTex.Get(), tmpLoc.SubresourceIndex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list.ResourceBarrier(1u, &scratchToSource);

    const D3D12_BOX tmpBox{0u, 0u, 0u, copyW, copyH, copyD};
    list.CopyTextureRegion(&dstLoc, dstX, dstY, dstZ, &tmpLoc, &tmpBox);
    if (textureStates.HasMixedState(resource) || !copy_detail::HasClearRestoreTag(resource, side)) {
        textureStates.RestoreResource(list, resource);
    }
    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(resource, 0ull, UINT64_MAX);
    copy_detail::NoteTexSubSrc();
    outHr = S_OK;
    return true;
}

DXGI_FORMAT ResolveConcreteTextureCopyFormat(DXGI_FORMAT fmt) noexcept
{
    if (!pc_compat::IsTypelessDxgiFormat(fmt)) {
        return fmt;
    }
    switch (fmt) {
    case DXGI_FORMAT_R32_TYPELESS:            return DXGI_FORMAT_R32_UINT;
    case DXGI_FORMAT_R32G32_TYPELESS:         return DXGI_FORMAT_R32G32_UINT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:   return DXGI_FORMAT_R32G32B32A32_UINT;
    case DXGI_FORMAT_R16_TYPELESS:            return DXGI_FORMAT_R16_UINT;
    case DXGI_FORMAT_R16G16_TYPELESS:         return DXGI_FORMAT_R16G16_UINT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:   return DXGI_FORMAT_R16G16B16A16_UINT;
    case DXGI_FORMAT_R8_TYPELESS:             return DXGI_FORMAT_R8_UINT;
    case DXGI_FORMAT_R8G8_TYPELESS:           return DXGI_FORMAT_R8G8_UINT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:       return DXGI_FORMAT_R8G8B8A8_UINT;
    default:                                  return pc_compat::DefaultTypedFormatForTypeless(fmt);
    }
}

bool GetTextureCopyBlockMetrics(DXGI_FORMAT fmt, UINT& outBlockBytes, UINT& outBlockDim) noexcept
{
    outBlockBytes = 0u;
    outBlockDim = 1u;
    if (fmt == DXGI_FORMAT_UNKNOWN || pc_compat::IsDepthStencilDxgiFormat(fmt) ||
        fmt == DXGI_FORMAT_R24G8_TYPELESS || fmt == DXGI_FORMAT_R32G8X24_TYPELESS ||
        fmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || fmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
        fmt == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || fmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) {
        return false;
    }
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        outBlockBytes = 8u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        outBlockBytes = 16u;
        outBlockDim = 4u;
        return true;
    default:
        outBlockBytes = pc_compat::GetUncompressedDxgiFormatBytes(fmt);
        outBlockDim = 1u;
        return outBlockBytes != 0u;
    }
}

void ComputeSubresourceMipExtent(
    const D3D12_RESOURCE_DESC& desc, UINT subresource,
    UINT& outW, UINT& outH, UINT& outD) noexcept
{
    const UINT mips = desc.MipLevels > 0u ? static_cast<UINT>(desc.MipLevels) : 1u;
    const UINT mip = subresource % mips;
    outW = static_cast<UINT>((std::max)(UINT64{1}, desc.Width >> mip));
    outH = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
        ? 1u
        : (std::max)(1u, desc.Height >> mip);
    outD = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? (std::max)(1u, static_cast<UINT>(desc.DepthOrArraySize) >> mip)
        : 1u;
}

// The Gen9 GDK permits 256-byte title offsets. The desktop recorder still
// requires D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT for its native locations.
constexpr UINT64 kScarlettTexturePlacementAlignment = 256ull;

struct ProjectedTextureSource {
    UINT64 nativeOffset = 0ull;
    UINT64 footprintSpan = 0ull;
    bool useNative = false;
};

HRESULT CheckProjectedTextureSource(
    const pc_compat::ScarlettResource& source,
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& placed,
    const D3D12_RESOURCE_DESC& destination, UINT subresource,
    UINT dstX, UINT dstY, UINT dstZ, const D3D12_BOX* sourceBox,
    ProjectedTextureSource& result) noexcept
{
    const auto& footprint = placed.Footprint;
    UINT blockBytes = 0u, blockDim = 1u, dstBlockBytes = 0u, dstBlockDim = 1u;
    const UINT arraySize = destination.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
        ? 1u : destination.DepthOrArraySize;
    if (destination.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || destination.SampleDesc.Count != 1u ||
        subresource >= destination.MipLevels * arraySize ||
        (destination.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        !GetTextureCopyBlockMetrics(footprint.Format, blockBytes, blockDim) ||
        !GetTextureCopyBlockMetrics(destination.Format, dstBlockBytes, dstBlockDim) ||
        blockBytes != dstBlockBytes || blockDim != dstBlockDim ||
        !pc_compat::native_transfer::detail::AreTextureRegionCopyFormatsCompatible(destination.Format, footprint.Format) ||
        placed.Offset % kScarlettTexturePlacementAlignment != 0ull ||
        footprint.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT != 0u ||
        !footprint.Width || !footprint.Height || !footprint.Depth) {
        return E_INVALIDARG;
    }

    const auto blocks = [blockDim](UINT texels) noexcept {
        return (static_cast<UINT64>(texels) + blockDim - 1u) / blockDim;
    };
    const UINT64 rowBytes = blocks(footprint.Width) * blockBytes;
    const UINT64 rowsPerSlice = blocks(footprint.Height);
    const UINT64 totalRows = rowsPerSlice * footprint.Depth;
    const UINT64 pitch = footprint.RowPitch;
    if (rowBytes > pitch || totalRows - 1ull > (UINT64_MAX - rowBytes) / pitch) {
        return E_INVALIDARG;
    }
    result.footprintSpan = (totalRows - 1ull) * pitch + rowBytes;
    result.nativeOffset = placed.Offset;
    const UINT64 logicalWidth = source.ScarlettDesc().Width;
    if (placed.Offset > logicalWidth || result.footprintSpan > logicalWidth - placed.Offset ||
        !source.TranslateBufferRange(result.nativeOffset, result.footprintSpan)) {
        return E_INVALIDARG;
    }

    UINT dstWidth = 0u, dstHeight = 0u, dstDepth = 0u;
    ComputeSubresourceMipExtent(destination, subresource, dstWidth, dstHeight, dstDepth);
    const D3D12_BOX box = sourceBox ? *sourceBox :
        D3D12_BOX{0u, 0u, 0u, footprint.Width, footprint.Height, footprint.Depth};
    const UINT copyWidth = box.right - box.left;
    const UINT copyHeight = box.bottom - box.top;
    if (box.right > footprint.Width || box.bottom > footprint.Height || box.back > footprint.Depth ||
        dstX >= dstWidth || dstY >= dstHeight || dstZ >= dstDepth ||
        copyWidth > dstWidth - dstX || copyHeight > dstHeight - dstY || box.back - box.front > dstDepth - dstZ ||
        box.left % blockDim != 0u || box.top % blockDim != 0u ||
        dstX % blockDim != 0u || dstY % blockDim != 0u ||
        (box.right % blockDim != 0u && box.right != footprint.Width) ||
        (box.bottom % blockDim != 0u && box.bottom != footprint.Height) ||
        (copyWidth % blockDim != 0u && copyWidth != dstWidth - dstX) ||
        (copyHeight % blockDim != 0u && copyHeight != dstHeight - dstY)) {
        return E_INVALIDARG;
    }

    auto* const native = source.NativeResourceIfMaterialized();
    auto& ownership = pc_compat::GpuWrittenResourceTracker::Instance();
    if (!ownership.IsRangeWritten(native, result.nativeOffset, result.footprintSpan)) return S_OK;

    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> ranges;
    bool wholeResource = false;
    const HRESULT snapshot = ownership.GetRangeSnapshot(native, ranges, wholeResource);
    if (FAILED(snapshot)) return snapshot;
    if (wholeResource) {
        result.useNative = true;
        return S_OK;
    }

    // Check the sorted ranges against the requested rows. Padding and the
    // texels outside the box are irrelevant to source selection.
    const UINT64 copiedRowBytes = blocks(copyWidth) * blockBytes;
    const UINT64 xOffset = static_cast<UINT64>(box.left / blockDim) * blockBytes;
    const UINT64 lastRow = blocks(box.bottom);
    auto range = ranges.begin();
    bool hasGpuBytes = false;
    bool hasCpuBytes = false;
    for (UINT slice = box.front; slice < box.back; ++slice) {
        for (UINT64 row = box.top / blockDim; row < lastRow; ++row) {
            const UINT64 begin = result.nativeOffset + (slice * rowsPerSlice + row) * pitch + xOffset;
            const UINT64 end = begin + copiedRowBytes;
            while (range != ranges.end() && range->end <= begin) ++range;
            const bool overlapsGpu = range != ranges.end() && range->begin < end;
            const bool fullyGpu = overlapsGpu && range->begin <= begin && range->end >= end;
            hasGpuBytes |= overlapsGpu;
            hasCpuBytes |= !fullyGpu;
            if (hasGpuBytes && hasCpuBytes) {
                // A single native or CPU copy cannot preserve mixed ownership.
                return DXGI_ERROR_UNSUPPORTED;
            }
        }
    }
    result.useNative = hasGpuBytes;
    return S_OK;
}

// Buffer-mediated CopyTextureRegion for incompatible desktop formats that share
// identical block/element storage size (e.g. BC3 <-> BC7, BC1 <-> BC4, BC7 <-> R32G32B32A32_UINT,
// R32_UINT <-> R9G9B9E5_SHAREDEXP). Copies src subresource region -> transient DEFAULT
// staging buffer -> dst subresource at (dstX, dstY, dstZ).
bool RecordBufferMediatedTextureRegionCopy(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* dstNative,
    const D3D12_RESOURCE_DESC& dstDesc,
    UINT dstSub,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    ID3D12Resource* srcNative,
    const D3D12_RESOURCE_DESC& srcDesc,
    UINT srcSub,
    const D3D12_BOX* sourceBox,
    HRESULT& outHr) noexcept
{
    outHr = DXGI_ERROR_UNSUPPORTED;
    if (!self || !self->desktop || !dstNative || !srcNative ||
        dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        dstDesc.SampleDesc.Count > 1u || srcDesc.SampleDesc.Count > 1u ||
        dstSub >= copy_detail::MaxTextureSubresources(dstDesc) ||
        srcSub >= copy_detail::MaxTextureSubresources(srcDesc)) {
        return false;
    }
    const DXGI_FORMAT dstCopyFmt = ResolveConcreteTextureCopyFormat(dstDesc.Format);
    const DXGI_FORMAT srcCopyFmt = ResolveConcreteTextureCopyFormat(srcDesc.Format);
    DXGI_FORMAT dstScarlettFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT srcScarlettFmt = DXGI_FORMAT_UNKNOWN;
    if (self->resourceRegistry) {
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (self->resourceRegistry->TryPeekByNativeMetadata(dstNative, meta)) {
            dstScarlettFmt = meta.scarlettDesc.Format;
        }
        if (self->resourceRegistry->TryPeekByNativeMetadata(srcNative, meta)) {
            srcScarlettFmt = meta.scarlettDesc.Format;
        }
    }
    if (pc_compat::srv_backing::IsIncompatibleStandInBitCopy(
            dstCopyFmt, dstScarlettFmt, srcCopyFmt, srcScarlettFmt) ||
        pc_compat::srv_backing::IsIncompatibleStandInBitCopy(
            dstDesc.Format, dstScarlettFmt, srcDesc.Format, srcScarlettFmt)) {
        return false;
    }
    UINT dstBlockBytes = 0u, dstBlockDim = 1u;
    UINT srcBlockBytes = 0u, srcBlockDim = 1u;
    if (!GetTextureCopyBlockMetrics(dstCopyFmt, dstBlockBytes, dstBlockDim) ||
        !GetTextureCopyBlockMetrics(srcCopyFmt, srcBlockBytes, srcBlockDim) ||
        dstBlockBytes != srcBlockBytes) {
        return false;
    }

    UINT srcMipW = 1u, srcMipH = 1u, srcMipD = 1u;
    UINT dstMipW = 1u, dstMipH = 1u, dstMipD = 1u;
    ComputeSubresourceMipExtent(srcDesc, srcSub, srcMipW, srcMipH, srcMipD);
    ComputeSubresourceMipExtent(dstDesc, dstSub, dstMipW, dstMipH, dstMipD);

    const auto alignUpU32 = [](UINT v, UINT a) noexcept -> UINT {
        return ((v + a - 1u) / a) * a;
    };
    D3D12_BOX effBox{};
    if (sourceBox) {
        effBox = *sourceBox;
        if (effBox.left >= effBox.right || effBox.top >= effBox.bottom || effBox.front >= effBox.back) {
            return false;
        }
        if ((effBox.left % srcBlockDim) != 0u || (effBox.top % srcBlockDim) != 0u) {
            return false;
        }
    } else {
        effBox = D3D12_BOX{
            0u, 0u, 0u,
            alignUpU32(srcMipW, srcBlockDim),
            alignUpU32(srcMipH, srcBlockDim),
            srcMipD};
    }
    if ((dstX % dstBlockDim) != 0u || (dstY % dstBlockDim) != 0u) {
        return false;
    }

    const UINT srcCopyW = effBox.right - effBox.left;
    const UINT srcCopyH = effBox.bottom - effBox.top;
    const UINT copyD = effBox.back - effBox.front;
    const UINT blocksX = (srcCopyW + srcBlockDim - 1u) / srcBlockDim;
    const UINT blocksY = (srcCopyH + srcBlockDim - 1u) / srcBlockDim;
    const UINT dstFootprintW = blocksX * dstBlockDim;
    const UINT dstFootprintH = blocksY * dstBlockDim;
    const UINT srcFootprintW = blocksX * srcBlockDim;
    const UINT srcFootprintH = blocksY * srcBlockDim;
    if (blocksX == 0u || blocksY == 0u || copyD == 0u ||
        dstX + dstFootprintW > alignUpU32(dstMipW, dstBlockDim) ||
        dstY + dstFootprintH > alignUpU32(dstMipH, dstBlockDim) ||
        dstZ + copyD > dstMipD) {
        return false;
    }

    const UINT64 rowBytes = UINT64{blocksX} * UINT64{dstBlockBytes};
    const UINT64 rowPitch64 = (rowBytes + 255ull) & ~255ull;
    if (rowPitch64 == 0ull || rowPitch64 > UINT_MAX) {
        return false;
    }
    const UINT64 totalRows = UINT64{blocksY} * UINT64{copyD};
    constexpr UINT64 kMaxCrossFmtStagingBytes = 64ull * 1024ull * 1024ull;
    if (totalRows == 0ull || rowPitch64 > kMaxCrossFmtStagingBytes / totalRows) {
        return false;
    }
    const UINT64 totalBytes = rowPitch64 * totalRows;

    ID3D12Device* dev = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (!dev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
        dev = fetchedDev.Get();
    }
    if (!dev) {
        return false;
    }

    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = totalBytes;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufDesc.SampleDesc = {1u, 0u};
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> tmpBuf;
    const HRESULT createHr = dev->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tmpBuf.GetAddressOf()));
    if (FAILED(createHr) || !tmpBuf) {
        outHr = createHr;
        return false;
    }

    ID3D12Resource* const retainArr[3] = {dstNative, srcNative, tmpBuf.Get()};
    if (FAILED(RetainCopyResources(self->transferResources, retainArr))) {
        outHr = E_OUTOFMEMORY;
        return false;
    }

    if (side) {
        copy_detail::FlushPendingBarriers(self, side);
    }
    TrackedCopyBarrierContext barrierCtx{*self};
    if (self->textureStates.IsTracked(dstNative) || copy_detail::HasClearRestoreTag(dstNative, side)) {
        barrierCtx.AddTransition(dstNative, dstSub, D3D12_RESOURCE_STATE_COPY_DEST, side);
    }
    if (self->textureStates.IsTracked(srcNative) || copy_detail::HasClearRestoreTag(srcNative, side)) {
        barrierCtx.AddTransition(srcNative, srcSub, D3D12_RESOURCE_STATE_COPY_SOURCE, side);
    }
    if (barrierCtx.HasWork()) {
        const HRESULT syncHr = TrackedCopyBarrierContext::PreSync(self->desktop.Get(), nullptr, false, &barrierCtx);
        if (FAILED(syncHr)) {
            outHr = syncHr;
            return false;
        }
    }

    D3D12_TEXTURE_COPY_LOCATION srcTexLoc{};
    srcTexLoc.pResource = srcNative;
    srcTexLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcTexLoc.SubresourceIndex = srcSub;

    D3D12_TEXTURE_COPY_LOCATION tmpDstLoc{};
    tmpDstLoc.pResource = tmpBuf.Get();
    tmpDstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    tmpDstLoc.PlacedFootprint.Offset = 0ull;
    tmpDstLoc.PlacedFootprint.Footprint.Format = srcCopyFmt;
    tmpDstLoc.PlacedFootprint.Footprint.Width = srcFootprintW;
    tmpDstLoc.PlacedFootprint.Footprint.Height = srcFootprintH;
    tmpDstLoc.PlacedFootprint.Footprint.Depth = copyD;
    tmpDstLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(rowPitch64);

    D3D12_RESOURCE_BARRIER toDst{};
    toDst.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toDst.Transition = {tmpBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    self->desktop->ResourceBarrier(1u, &toDst);
    self->desktop->CopyTextureRegion(&tmpDstLoc, 0u, 0u, 0u, &srcTexLoc, sourceBox ? &effBox : nullptr);

    D3D12_RESOURCE_BARRIER toSrc{};
    toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toSrc.Transition = {tmpBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    self->desktop->ResourceBarrier(1u, &toSrc);

    D3D12_TEXTURE_COPY_LOCATION tmpSrcLoc = tmpDstLoc;
    tmpSrcLoc.PlacedFootprint.Footprint.Format = dstCopyFmt;
    tmpSrcLoc.PlacedFootprint.Footprint.Width = dstFootprintW;
    tmpSrcLoc.PlacedFootprint.Footprint.Height = dstFootprintH;

    D3D12_TEXTURE_COPY_LOCATION dstTexLoc{};
    dstTexLoc.pResource = dstNative;
    dstTexLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstTexLoc.SubresourceIndex = dstSub;

    self->desktop->CopyTextureRegion(&dstTexLoc, dstX, dstY, dstZ, &tmpSrcLoc, nullptr);

    D3D12_RESOURCE_BARRIER toCommon{};
    toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCommon.Transition = {tmpBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
    self->desktop->ResourceBarrier(1u, &toCommon);
    barrierCtx.Restore(self->desktop.Get());

    outHr = S_OK;
    return true;
}

// Mirrors a completed GPU texture write on dstNative into any sibling placed textures
// registered at the exact same Xbox VA (including cross-BC and fewer-mip placed views)
// so placed views stay coherent without reading stale/zeroed CPU RAM.
void PropagateCopyToPlacedTwins(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* dstNative,
    const D3D12_RESOURCE_DESC& dstDesc,
    UINT dstSub,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_BOX* dstWrittenBox,
    bool wholeResource) noexcept
{
    if (!self || !self->desktop || !self->resourceRegistry || !dstNative ||
        dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        dstDesc.SampleDesc.Count > 1u) {
        return;
    }
    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata dstMeta{};
    if (!self->resourceRegistry->TryPeekByNativeMetadata(dstNative, dstMeta) ||
        dstMeta.baseAddress == 0ull) {
        return;
    }
    std::vector<pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry> siblings;
    self->resourceRegistry->ResolveExactBasePlacedTwins(
        dstMeta.baseAddress, dstDesc.Dimension, dstNative, siblings);
    const UINT64 aliasVa = pc_compat::TranslateScarlettUmaAlias(dstMeta.baseAddress);
    if (aliasVa != 0ull && aliasVa != dstMeta.baseAddress) {
        std::vector<pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry> aliasSibs;
        self->resourceRegistry->ResolveExactBasePlacedTwins(
            aliasVa, dstDesc.Dimension, dstNative, aliasSibs);
        for (auto& s : aliasSibs) {
            bool dup = false;
            for (const auto& existing : siblings) {
                if (existing.native.Get() == s.native.Get()) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                try {
                    siblings.push_back(std::move(s));
                } catch (...) {
                    break;
                }
            }
        }
    }
    if (siblings.empty()) {
        return;
    }

    const UINT dstMips = dstDesc.MipLevels > 0u ? static_cast<UINT>(dstDesc.MipLevels) : 1u;
    const UINT dstSlices = (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (dstDesc.DepthOrArraySize > 0u ? static_cast<UINT>(dstDesc.DepthOrArraySize) : 1u);

    auto mirrorSubresource = [&](ID3D12Resource* sibNative, const D3D12_RESOURCE_DESC& sibDesc,
                                 UINT sibSub, UINT srcSub, UINT x, UINT y, UINT z,
                                 const D3D12_BOX* box) noexcept -> bool {
        if (pc_compat::native_transfer::detail::AreTextureRegionCopyFormatsCompatible(
                sibDesc.Format, dstDesc.Format)) {
            TrackedCopyBarrierContext barrierCtx{*self};
            if (self->textureStates.IsTracked(sibNative) || copy_detail::HasClearRestoreTag(sibNative, side)) {
                barrierCtx.AddTransition(sibNative, sibSub, D3D12_RESOURCE_STATE_COPY_DEST, side);
            }
            if (self->textureStates.IsTracked(dstNative) || copy_detail::HasClearRestoreTag(dstNative, side)) {
                barrierCtx.AddTransition(dstNative, srcSub, D3D12_RESOURCE_STATE_COPY_SOURCE, side);
            }
            D3D12_TEXTURE_COPY_LOCATION sibLoc{};
            sibLoc.pResource = sibNative;
            sibLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            sibLoc.SubresourceIndex = sibSub;
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = dstNative;
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = srcSub;
            const HRESULT copyHr = pc_compat::native_transfer::Recorder(
                                       *self->desktop.Get(), self->transferResources,
                                       barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                                       barrierCtx.HasWork() ? &barrierCtx : nullptr,
                                       self->cachedDesktopDevice.Get())
                                       .CopyTextureRegion(sibLoc, x, y, z, srcLoc, box);
            barrierCtx.Restore(self->desktop.Get());
            return SUCCEEDED(copyHr);
        }
        HRESULT medHr = E_FAIL;
        return RecordBufferMediatedTextureRegionCopy(
            self, side, sibNative, sibDesc, sibSub, x, y, z,
            dstNative, dstDesc, srcSub, box, medHr);
    };

    for (const auto& sib : siblings) {
        ID3D12Resource* const sibNative = sib.native.Get();
        if (!sibNative || sibNative == dstNative) {
            continue;
        }
        const D3D12_RESOURCE_DESC sibDesc = sibNative->GetDesc();
        if (sibDesc.Dimension != dstDesc.Dimension ||
            sibDesc.Width != dstDesc.Width ||
            sibDesc.Height != dstDesc.Height ||
            sibDesc.DepthOrArraySize != dstDesc.DepthOrArraySize ||
            sibDesc.SampleDesc.Count > 1u) {
            continue;
        }
        if (!copy_detail::CanTransitionCopyResource(sibNative, side)) {
            continue;
        }
        const UINT sibMips = sibDesc.MipLevels > 0u ? static_cast<UINT>(sibDesc.MipLevels) : 1u;
        const UINT sibSlices = (sibDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u
            : (sibDesc.DepthOrArraySize > 0u ? static_cast<UINT>(sibDesc.DepthOrArraySize) : 1u);
        bool anyCopied = false;
        if (wholeResource) {
            const UINT commonMips = (std::min)(dstMips, sibMips);
            const UINT commonSlices = (std::min)(dstSlices, sibSlices);
            for (UINT slice = 0u; slice < commonSlices; ++slice) {
                for (UINT mip = 0u; mip < commonMips; ++mip) {
                    const UINT srcSub = slice * dstMips + mip;
                    const UINT sibSub = slice * sibMips + mip;
                    if (mirrorSubresource(sibNative, sibDesc, sibSub, srcSub, 0u, 0u, 0u, nullptr)) {
                        anyCopied = true;
                    }
                }
            }
        } else {
            const UINT mip = dstSub % dstMips;
            const UINT slice = dstSub / dstMips;
            if (mip < sibMips && slice < sibSlices) {
                const UINT sibSub = slice * sibMips + mip;
                anyCopied = mirrorSubresource(
                    sibNative, sibDesc, sibSub, dstSub, dstX, dstY, dstZ, dstWrittenBox);
            }
        }
        if (anyCopied) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(sibNative, 0ull, UINT64_MAX);
        }
    }
}

void CopyTextureRegionCommon(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION* dest,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source,
    const D3D12_BOX* sourceBox,
    UINT flags,
    bool isFlagsVariant,
    void* caller)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    const char* const opName = isFlagsVariant ? "CopyTextureRegionFlagsX" : "CopyTextureRegionX";
    const UINT slot = isFlagsVariant ? 0x2A8u : 0x80u;
    if (self->closed) {
        self->RecordFailure(opName, slot, caller, DXGI_ERROR_INVALID_CALL, dstX, dstY, dstZ);
        return;
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);

    D3D12_TEXTURE_COPY_LOCATION dstSnap{};
    D3D12_TEXTURE_COPY_LOCATION srcSnap{};
    D3D12_BOX boxSnap{};
    const bool dstOk = dest && FastSehCopyCurrentProcessMemory(&dstSnap, dest, sizeof(dstSnap));
    const bool srcOk = source && FastSehCopyCurrentProcessMemory(&srcSnap, source, sizeof(srcSnap));
    const bool hasBox = sourceBox != nullptr;
    const bool boxOk = !hasBox || FastSehCopyCurrentProcessMemory(&boxSnap, sourceBox, sizeof(boxSnap));

    HRESULT hr = E_INVALIDARG;
    ID3D12Resource* dstNative = nullptr;
    ID3D12Resource* srcNative = nullptr;
    if (dstOk && srcOk && boxOk &&
        (!hasBox || (boxSnap.left < boxSnap.right && boxSnap.top < boxSnap.bottom && boxSnap.front < boxSnap.back))) {
        const auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(dstSnap.pResource);
        const auto* const srcProxy = pc_compat::ScarlettResource::TryFromResource(srcSnap.pResource);
        const bool projectedDest = dstProxy && dstProxy->HasBufferProjection();
        bool projectedSource = srcProxy && srcProxy->HasBufferProjection();
        if ((projectedDest && (projectedSource || dstSnap.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ||
                               srcSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)) ||
            (projectedSource && (srcSnap.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ||
                                 dstSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX))) {
            self->RecordFailure(opName, slot, caller, DXGI_ERROR_UNSUPPORTED, dstX, dstY, dstZ);
            return;
        }
        if (projectedDest && dstSnap.PlacedFootprint.Offset % kScarlettTexturePlacementAlignment != 0ull) {
            self->RecordFailure(opName, slot, caller, E_INVALIDARG, dstX, dstY, dstZ);
            return;
        }
        if (dstSnap.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
            srcSnap.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
            // The placed-readback helper uses its own temporary COMMON transitions.
            if (self->desktop && side && srcSnap.pResource &&
                dstSnap.PlacedFootprint.Footprint.Format != DXGI_FORMAT_UNKNOWN) {
                const auto* titleBuffer = pc_compat::ScarlettResource::TryFromResource(dstSnap.pResource);
                if (titleBuffer && titleBuffer->ActiveCpuAddress()) {
                    cmdlist_core_detail::RestoreTrackedTexture(*self,
                        pc_compat::ScarlettResource::UnwrapIfMaterialized(srcSnap.pResource));
                }
            }
            if (copy_detail::TryRecordPlacedReadback(self, side, dstSnap, dstX, dstY, dstZ,
                                                      srcSnap, hasBox ? &boxSnap : nullptr, hr)) {
                if (FAILED(hr)) {
                    self->RecordFailure(
                        isFlagsVariant ? "CopyTextureRegionFlagsX readback" : "CopyTextureRegionX readback",
                        slot, caller, hr, dstX, dstY, dstZ);
                }
                return;
            }
        }
        dstNative = pc_compat::ScarlettResource::Unwrap(dstSnap.pResource);
        if (dstProxy && dstProxy->HasBufferProjection()) {
            // The readback path is responsible for both the native rows and the
            // title CPU mirror. A native-only copy would leave the mirror stale.
            self->RecordFailure(opName, slot, caller, DXGI_ERROR_UNSUPPORTED, dstX, dstY, dstZ);
            return;
        }
        if (dstNative && srcSnap.pResource) {
            const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
            D3D12_HEAP_PROPERTIES dstHeap{};
            const bool dstReady =
                SUCCEEDED(dstNative->GetHeapProperties(&dstHeap, nullptr)) &&
                !IsUploadHeapType(dstHeap.Type) &&
                (dstSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                 dstSnap.SubresourceIndex < copy_detail::MaxTextureSubresources(dstDesc));
            if (dstReady) {
                D3D12_TEXTURE_COPY_LOCATION dstNativeLoc = dstSnap;
                D3D12_TEXTURE_COPY_LOCATION srcNativeLoc = srcSnap;
                dstNativeLoc.pResource = dstNative;
                ProjectedTextureSource projection{};
                if (srcProxy && srcProxy->MayMaterializeProjectedBuffer()) {
                    // A sibling view may already own GPU rows in this source.
                    srcNative = pc_compat::ScarlettResource::Unwrap(srcSnap.pResource);
                    if (!srcNative) {
                        self->RecordFailure(opName, slot, caller, E_INVALIDARG, dstX, dstY, dstZ);
                        return;
                    }
                }
                const auto validateProjection = [&]() -> bool {
                    if (srcSnap.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ||
                        dstSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                        self->RecordFailure(opName, slot, caller, DXGI_ERROR_UNSUPPORTED, dstX, dstY, dstZ);
                        return false;
                    }
                    const HRESULT checked = CheckProjectedTextureSource(*srcProxy, srcSnap.PlacedFootprint,
                        dstDesc, dstSnap.SubresourceIndex, dstX, dstY, dstZ, hasBox ? &boxSnap : nullptr, projection);
                    if (FAILED(checked)) {
                        self->RecordFailure(opName, slot, caller, checked, dstX, dstY, dstZ);
                        return false;
                    }
                    return true;
                };
                projectedSource = srcProxy && srcProxy->HasBufferProjection();
                if (projectedSource && !validateProjection()) return;
                ComPtr<ID3D12Resource> stagedSrcKeepAlive;
                const auto tryStageSource = [&]() {
                    return !projection.useNative && copy_detail::TryStageUmaPlacedTexture(
                        self, srcSnap, srcNativeLoc, stagedSrcKeepAlive, projection.footprintSpan);
                };
                bool usedCpuStagedSrc = tryStageSource();
                if (!usedCpuStagedSrc && !srcNative && (!projectedSource || projection.useNative)) {
                    srcNative = pc_compat::ScarlettResource::Unwrap(srcSnap.pResource);
                    if (!projectedSource && srcProxy && srcProxy->HasBufferProjection()) {
                        projectedSource = true;
                        if (!validateProjection()) return;
                        usedCpuStagedSrc = tryStageSource();
                    }
                }
                if (projectedSource && !projection.useNative && !usedCpuStagedSrc) {
                    // The title mirror owns the requested bytes, so falling back
                    // to its native projection could copy stale data.
                    self->RecordFailure(opName, slot, caller, DXGI_ERROR_UNSUPPORTED, dstX, dstY, dstZ);
                    return;
                }
                bool srcReady = usedCpuStagedSrc;
                if (usedCpuStagedSrc) {
                    srcNative = srcNativeLoc.pResource;
                } else if (srcNative) {
                    const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
                    D3D12_HEAP_PROPERTIES srcHeap{};
                    srcReady =
                        SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
                        srcHeap.Type != D3D12_HEAP_TYPE_READBACK &&
                        (srcSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                         srcSnap.SubresourceIndex < copy_detail::MaxTextureSubresources(srcDesc));
                    srcNativeLoc.pResource = srcNative;
                    if (srcReady && projectedSource) {
                        if (projection.nativeOffset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT != 0ull ||
                            projection.nativeOffset > srcDesc.Width ||
                            projection.footprintSpan > srcDesc.Width - projection.nativeOffset) {
                            self->RecordFailure(opName, slot, caller, DXGI_ERROR_UNSUPPORTED, dstX, dstY, dstZ);
                            return;
                        }
                        srcNativeLoc.PlacedFootprint.Offset = projection.nativeOffset;
                    }
                }
                if (srcReady) {
                    const bool sameSubresource =
                        dstNative == srcNative &&
                        dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                        srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                        dstNativeLoc.SubresourceIndex == srcNativeLoc.SubresourceIndex;
                    if (sameSubresource) {
                        const bool identicalPosition =
                            (!hasBox && dstX == 0u && dstY == 0u && dstZ == 0u) ||
                            (hasBox && boxSnap.left == dstX && boxSnap.top == dstY && boxSnap.front == dstZ);
                        if (identicalPosition) {
                            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                            return;
                        }
                        // Non-identical intra-subresource region copies (e.g. atlas copies)
                        // are valid; stage through a temporary DEFAULT texture because D3D12
                        // forbids simultaneous COPY_SOURCE and COPY_DEST on one subresource.
                        if (StageIntraSubresourceTextureCopy(
                                self, side, dstNative, dstDesc, dstNativeLoc, dstX, dstY, dstZ,
                                srcNativeLoc, hasBox ? &boxSnap : nullptr, hr)) {
                            return;
                        }
                    } else if (dstNative == srcNative &&
                               (dstNativeLoc.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                                srcNativeLoc.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)) {
                        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                        return;
                    } else {
                        const DXGI_FORMAT dstFmt = (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                            ? dstNativeLoc.PlacedFootprint.Footprint.Format
                            : dstDesc.Format;
                        const DXGI_FORMAT srcFmt = (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                            ? srcNativeLoc.PlacedFootprint.Footprint.Format
                            : srcNative->GetDesc().Format;
                        const auto computeDstWrittenBox = [&](D3D12_BOX& outBox) noexcept -> const D3D12_BOX* {
                            if (hasBox) {
                                UINT srcB = 0u, srcDim = 1u, dstB = 0u, dstDim = 1u;
                                const UINT srcW = boxSnap.right - boxSnap.left;
                                const UINT srcH = boxSnap.bottom - boxSnap.top;
                                const UINT copyD = boxSnap.back - boxSnap.front;
                                UINT dstW = srcW;
                                UINT dstH = srcH;
                                if (GetTextureCopyBlockMetrics(ResolveConcreteTextureCopyFormat(srcFmt), srcB, srcDim) &&
                                    GetTextureCopyBlockMetrics(ResolveConcreteTextureCopyFormat(dstFmt), dstB, dstDim) &&
                                    srcDim != dstDim && srcB == dstB) {
                                    dstW = ((srcW + srcDim - 1u) / srcDim) * dstDim;
                                    dstH = ((srcH + srcDim - 1u) / srcDim) * dstDim;
                                }
                                outBox = D3D12_BOX{dstX, dstY, dstZ, dstX + dstW, dstY + dstH, dstZ + copyD};
                                return &outBox;
                            }
                            if (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
                                const auto& fp = srcNativeLoc.PlacedFootprint.Footprint;
                                if (fp.Width > 0u && fp.Height > 0u && fp.Depth > 0u) {
                                    outBox = D3D12_BOX{dstX, dstY, dstZ,
                                                       dstX + fp.Width, dstY + fp.Height, dstZ + fp.Depth};
                                    return &outBox;
                                }
                            }
                            if (dstX == 0u && dstY == 0u && dstZ == 0u) {
                                return nullptr;
                            }
                            UINT mipW = 1u, mipH = 1u, mipD = 1u;
                            ComputeSubresourceMipExtent(dstDesc, dstNativeLoc.SubresourceIndex, mipW, mipH, mipD);
                            if (dstX < mipW && dstY < mipH && dstZ < mipD) {
                                outBox = D3D12_BOX{dstX, dstY, dstZ, mipW, mipH, mipD};
                                return &outBox;
                            }
                            return nullptr;
                        };
                        if (!pc_compat::native_transfer::detail::AreTextureRegionCopyFormatsCompatible(dstFmt, srcFmt)) {
                            const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
                            if (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                                srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                                RecordBufferMediatedTextureRegionCopy(
                                    self, side, dstNative, dstDesc, dstNativeLoc.SubresourceIndex,
                                    dstX, dstY, dstZ, srcNative, srcDesc, srcNativeLoc.SubresourceIndex,
                                    hasBox ? &boxSnap : nullptr, hr)) {
                                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                                copy_detail::NoteTexSubSrc();
                                D3D12_BOX twinBox{};
                                PropagateCopyToPlacedTwins(
                                    self, side, dstNative, dstDesc, dstNativeLoc.SubresourceIndex,
                                    dstX, dstY, dstZ, computeDstWrittenBox(twinBox), /*wholeResource=*/false);
                                return;
                            }
                            static std::atomic<UINT64> s_fmtMismatch{0};
                            UINT64 sample = 0;
                            if (ShouldSampleTrace(s_fmtMismatch, sample)) {
                                pc_compat::Trace("[pc_compat] %s format guard skipped dstFmt=%u srcFmt=%u flags=0x%X (sample=%llu)",
                                                 opName, static_cast<UINT>(dstFmt), static_cast<UINT>(srcFmt),
                                                 flags, static_cast<unsigned long long>(sample));
                            }
                            return;
                        }
                        const UINT dstSub = (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                            ? dstNativeLoc.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        const UINT srcSub = (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                            ? srcNativeLoc.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        TrackedCopyBarrierContext barrierCtx{*self};
                        if (copy_detail::IsBufferCached(dstNative, side) ||
                            self->textureStates.IsTracked(dstNative) ||
                            copy_detail::HasClearRestoreTag(dstNative, side)) {
                            barrierCtx.AddTransition(dstNative, dstSub, D3D12_RESOURCE_STATE_COPY_DEST, side,
                                                     self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
                        }
                        if (!usedCpuStagedSrc &&
                            (copy_detail::IsBufferCached(srcNative, side) ||
                             self->textureStates.IsTracked(srcNative) ||
                             copy_detail::HasClearRestoreTag(srcNative, side))) {
                            barrierCtx.AddTransition(srcNative, srcSub, D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                                     self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
                        }
                        hr = pc_compat::native_transfer::Recorder(
                                 *self->desktop.Get(), self->transferResources,
                                  barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                                 barrierCtx.HasWork() ? &barrierCtx : nullptr,
                                 self->cachedDesktopDevice.Get())
                                 .CopyTextureRegion(dstNativeLoc, dstX, dstY, dstZ,
                                                    srcNativeLoc, hasBox ? &boxSnap : nullptr);
                        barrierCtx.Restore(self->desktop.Get());
                        if (SUCCEEDED(hr)) {
                            if (copy_detail::IsBufferCached(dstNative, side)) {
                                self->NotifyIndirectClampBarrierOrWrite(dstNative);
                            }
                            if (!usedCpuStagedSrc) {
                                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                                if (srcSnap.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                                    copy_detail::NoteTexSubSrc();
                                } else {
                                    copy_detail::NoteTexGpuSrc();
                                }
                            } else {
                                pc_compat::GpuWrittenResourceTracker::Instance().AdvanceWriteEpoch(dstNative);
                            }
                            if (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                                D3D12_BOX twinBox{};
                                PropagateCopyToPlacedTwins(
                                    self, side, dstNative, dstDesc, dstNativeLoc.SubresourceIndex,
                                    dstX, dstY, dstZ, computeDstWrittenBox(twinBox), /*wholeResource=*/false);
                            }
                        }
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        if (!isFlagsVariant) {
            self->RecordFailure(opName, slot, caller, hr, dstX, dstY, dstZ);
        } else {
            static std::atomic<UINT64> s_copyTex2a8Skip{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(s_copyTex2a8Skip, sample)) {
                const UINT_PTR rva = ResolveCallerRva(caller);
                pc_compat::Trace("[pc_compat] Scarlett CopyTextureRegionFlagsX 0x2A8 skipped list=%p "
                                 "rva=0x%llX dst=%p(ok=%u nat=%p) xyz=%u,%u,%u src=%p(ok=%u nat=%p) "
                                 "box=%p flags=0x%X hr=0x%08lX (sample=%llu)",
                                 self, static_cast<unsigned long long>(rva),
                                 dest, dstOk ? 1u : 0u, dstNative,
                                 dstX, dstY, dstZ,
                                 source, srcOk ? 1u : 0u, srcNative,
                                 sourceBox, flags, static_cast<DWORD>(hr),
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void CopyResourceCommon(
    ScarlettCommandList* self,
    ID3D12Resource* dest,
    ID3D12Resource* source,
    UINT flags,
    bool isFlagsVariant,
    void* caller)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    const char* const opName = isFlagsVariant ? "CopyResourceFlagsX" : "CopyResourceX";
    const UINT slot = isFlagsVariant ? 0x2B0u : 0x88u;
    if (self->closed) {
        self->RecordFailure(opName, slot, caller, DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(dest), TraceArgValue(source), flags);
        return;
    }
    const auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(dest);
    const auto* const srcProxy = pc_compat::ScarlettResource::TryFromResource(source);
    const auto copyProjectedBuffer = [&]() -> bool {
        if (!(dstProxy && dstProxy->HasBufferProjection()) && !(srcProxy && srcProxy->HasBufferProjection())) {
            return false;
        }
        // Copy only the title buffer. The desktop allocation can also contain
        // other proxies' data on either side of this view.
        if (dest && source) {
            const auto dstDesc = dstProxy && !dstProxy->NativeResourceIfMaterialized()
                ? dstProxy->ScarlettDesc() : dest->GetDesc();
            const auto srcDesc = srcProxy && !srcProxy->NativeResourceIfMaterialized()
                ? srcProxy->ScarlettDesc() : source->GetDesc();
            if (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && dstDesc.Width != 0ull &&
                dstDesc.Width == srcDesc.Width) {
                ScarlettCommandList::CopyBufferRegionX(self, dest, 0ull, source, 0ull, dstDesc.Width);
                return true;
            }
        }
        self->RecordFailure(opName, slot, caller, E_INVALIDARG, TraceArgValue(dest), TraceArgValue(source), flags);
        return true;
    };
    if (copyProjectedBuffer()) return;
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);

    HRESULT hr = E_INVALIDARG;
    ID3D12Resource* dstNative = nullptr;
    ID3D12Resource* srcNative = nullptr;
    if (dest && source) {
        // Check self-copy without prematurely materializing lazy proxies.
        ID3D12Resource* const dstMat = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest);
        ID3D12Resource* const srcMat = pc_compat::ScarlettResource::UnwrapIfMaterialized(source);
        if (copyProjectedBuffer()) return;
        if (dest == source || (dstMat && dstMat == srcMat)) {
            if (dstMat) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstMat, 0ull, UINT64_MAX);
            }
            return;
        }
        dstNative = pc_compat::ScarlettResource::Unwrap(dest);
        if (copyProjectedBuffer()) return;
        if (dstNative && srcProxy && srcProxy->MayMaterializeProjectedBuffer()) {
            // Choose the logical copy path before a native-sized CPU upload
            // or native whole-resource copy can address the shared backing.
            srcNative = pc_compat::ScarlettResource::Unwrap(source);
            if (!srcNative) {
                self->RecordFailure(opName, slot, caller, E_INVALIDARG, TraceArgValue(dest), TraceArgValue(source), flags);
                return;
            }
            if (copyProjectedBuffer()) return;
        }
    }
    if (dstNative && source) {
        const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
        D3D12_HEAP_PROPERTIES dstHeap{};
        const bool dstHeapOk =
            SUCCEEDED(dstNative->GetHeapProperties(&dstHeap, nullptr)) &&
            !IsUploadHeapType(dstHeap.Type);
        // Attempt CPU-staged UMA buffer copy before Unwrap(source) so lazy
        // staging sources stay unmaterialized instead of bloating L1 VRAM.
        bool handledByCpuCopy = false;
        if (dstHeapOk &&
            dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            dstDesc.Width > 0ull) {
            if (srcProxy) {
                ID3D12Resource* const srcNativeMat = srcProxy->NativeResourceIfMaterialized();
                const D3D12_RESOURCE_DESC srcPreviewDesc =
                    srcNativeMat ? srcNativeMat->GetDesc() : srcProxy->ScarlettDesc();
                const bool previewDimsMatch =
                    srcPreviewDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    srcPreviewDesc.Width == dstDesc.Width &&
                    srcPreviewDesc.Height == dstDesc.Height &&
                    srcPreviewDesc.DepthOrArraySize == dstDesc.DepthOrArraySize &&
                    srcPreviewDesc.MipLevels == dstDesc.MipLevels &&
                    srcPreviewDesc.SampleDesc.Count == dstDesc.SampleDesc.Count;
                if (previewDimsMatch) {
                    HRESULT cpuCopyHr = S_OK;
                    if (copy_detail::TryCopyUmaBufferFromCpu(
                            self, side, dest, 0ull, source, 0ull, dstDesc.Width, cpuCopyHr)) {
                        hr = cpuCopyHr;
                        if (SUCCEEDED(hr)) {
                            self->NotifyIndirectClampBarrierOrWrite(dstNative);
                            if (!dstProxy || !dstProxy->HasBufferProjection()) {
                                auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
                                if (dstProxy && dstProxy->ActiveCpuAddress()) {
                                    tracker.AdvanceWriteEpoch(dstNative);
                                } else {
                                    tracker.MarkWritten(dstNative, 0ull, UINT64_MAX);
                                }
                            }
                        }
                        handledByCpuCopy = true;
                    }
                }
            }
        }
        if (!handledByCpuCopy) {
            if (!srcNative) srcNative = pc_compat::ScarlettResource::Unwrap(source);
            if (copyProjectedBuffer()) return;
            if (srcNative && dstNative == srcNative) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                return;
            }
            if (srcNative) {
                const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
                D3D12_HEAP_PROPERTIES srcHeap{};
                const bool heapsOk =
                    dstHeapOk &&
                    SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
                    srcHeap.Type != D3D12_HEAP_TYPE_READBACK;
                if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                    srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                    !pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                        dstDesc.Format, srcDesc.Format)) {
                    if (heapsOk &&
                        dstDesc.Dimension == srcDesc.Dimension &&
                        dstDesc.DepthOrArraySize == srcDesc.DepthOrArraySize &&
                        dstDesc.MipLevels == srcDesc.MipLevels &&
                        dstDesc.SampleDesc.Count == 1u && srcDesc.SampleDesc.Count == 1u) {
                        const UINT subCount = copy_detail::MaxTextureSubresources(dstDesc);
                        bool allOk = (subCount > 0u);
                        for (UINT sub = 0u; sub < subCount && allOk; ++sub) {
                            HRESULT subHr = E_FAIL;
                            allOk = RecordBufferMediatedTextureRegionCopy(
                                self, side, dstNative, dstDesc, sub, 0u, 0u, 0u,
                                srcNative, srcDesc, sub, nullptr, subHr);
                            hr = subHr;
                        }
                        if (allOk) {
                            self->NotifyIndirectClampBarrierOrWrite(dstNative);
                            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                            PropagateCopyToPlacedTwins(
                                self, side, dstNative, dstDesc, 0u, 0u, 0u, 0u, nullptr, /*wholeResource=*/true);
                            return;
                        }
                    }
                    static std::atomic<UINT64> s_fmtMismatch{0};
                    UINT64 sample = 0;
                    if (ShouldSampleTrace(s_fmtMismatch, sample)) {
                        pc_compat::Trace("[pc_compat] %s format guard skipped dstFmt=%u srcFmt=%u flags=0x%X (sample=%llu)",
                                         opName, static_cast<UINT>(dstDesc.Format), static_cast<UINT>(srcDesc.Format),
                                         flags, static_cast<unsigned long long>(sample));
                    }
                    return;
                }
                const bool dimsMatch =
                    dstDesc.Dimension == srcDesc.Dimension &&
                    dstDesc.Width == srcDesc.Width &&
                    dstDesc.Height == srcDesc.Height &&
                    dstDesc.DepthOrArraySize == srcDesc.DepthOrArraySize &&
                    dstDesc.MipLevels == srcDesc.MipLevels &&
                    dstDesc.SampleDesc.Count == srcDesc.SampleDesc.Count;
                if (heapsOk && dimsMatch) {
                    const UINT64 dstBufferReadbackBytes =
                        (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                         srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                         srcDesc.Width > 0ull)
                            ? dstDesc.Width
                            : 0ull;
                    TrackedCopyBarrierContext barrierCtx{*self};
                    if (copy_detail::IsBufferCached(dstNative, side) ||
                        self->textureStates.IsTracked(dstNative) ||
                        copy_detail::HasClearRestoreTag(dstNative, side)) {
                        barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, side,
                                                 self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
                    }
                    if (copy_detail::IsBufferCached(srcNative, side) ||
                        self->textureStates.IsTracked(srcNative) ||
                        copy_detail::HasClearRestoreTag(srcNative, side)) {
                        barrierCtx.AddTransition(srcNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                                 self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
                    }
                    hr = pc_compat::native_transfer::Recorder(
                             *self->desktop.Get(), self->transferResources,
                              barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                             barrierCtx.HasWork() ? &barrierCtx : nullptr,
                             self->cachedDesktopDevice.Get())
                             .CopyResource(dest, source);
                    barrierCtx.Restore(self->desktop.Get());
                    if (SUCCEEDED(hr)) {
                        self->NotifyIndirectClampBarrierOrWrite(dstNative);
                        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                        if (dstBufferReadbackBytes > 0ull) {
                            copy_detail::TryQueueBufferReadback(self, side, dest, dstNative, 0ull, 0ull, dstBufferReadbackBytes);
                        } else if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                            PropagateCopyToPlacedTwins(
                                self, side, dstNative, dstDesc, 0u, 0u, 0u, 0u, nullptr, /*wholeResource=*/true);
                        }
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        if (!isFlagsVariant) {
            self->RecordFailure(opName, slot, caller, hr,
                                TraceArgValue(dest), TraceArgValue(source));
        } else {
            static std::atomic<UINT64> s_copyRes2b0Skip{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(s_copyRes2b0Skip, sample)) {
                const UINT_PTR rva = ResolveCallerRva(caller);
                pc_compat::Trace("[pc_compat] Scarlett CopyResourceFlagsX 0x2B0 skipped list=%p "
                                 "rva=0x%llX dst=%p(nat=%p) src=%p(nat=%p) flags=0x%X hr=0x%08lX (sample=%llu)",
                                 self, static_cast<unsigned long long>(rva),
                                 dest, dstNative, source, srcNative, flags,
                                 static_cast<DWORD>(hr), static_cast<unsigned long long>(sample));
            }
        }
    }
}

} // namespace

void ScarlettCommandList::MarkBufferCopyWrite(
    ID3D12Resource* native, UINT64 begin, UINT64 end, bool conditional) noexcept
{
    auto& tracker = GpuWrittenResourceTracker::Instance();
    if (IsWritableBufferUseTracked(native)) {
        const size_t originalSize = writableBufferOwnership.size();
        try {
            static thread_local std::vector<GpuWrittenResourceTracker::ByteRange> ranges;
            if (tracker.QueryClippedGpuWritableSubranges(native, begin, end, ranges)) {
                for (const auto& range : ranges)
                    writableBufferOwnership.push_back({native, {range.begin, range.end},
                        conditional ? WritableBufferOwner::Uncertain : WritableBufferOwner::Gpu});
                tracker.MarkRecordedWrite(native, begin, end);
                return;
            }
        } catch (...) {
            writableBufferOwnership.resize(originalSize);
            // Keep ordinary recording semantics. Missing ownership metadata
            // makes this allocation unavailable for migration.
        }
    }
    tracker.MarkWritten(native, begin, end);
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyBufferRegionX(
    ScarlettCommandList* self, ID3D12Resource* dest, UINT64 destOffset,
    ID3D12Resource* source, UINT64 sourceOffset, UINT64 bytes)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    void* const caller = _ReturnAddress();
    const auto fail = [&](HRESULT hr) {
        self->RecordFailure("CopyBufferRegionX", 0x78, caller, hr, destOffset, sourceOffset, bytes);
    };
    if (self->closed) {
        fail(DXGI_ERROR_INVALID_CALL);
        return;
    }
    const auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(dest);
    const auto* const srcProxy = pc_compat::ScarlettResource::TryFromResource(source);
    const auto hasProjection = [&]() noexcept {
        return (dstProxy && dstProxy->HasBufferProjection()) || (srcProxy && srcProxy->HasBufferProjection());
    };
    UINT64 destGpuOffset = destOffset;
    UINT64 sourceGpuOffset = sourceOffset;
    const auto translateBufferRanges = [&]() noexcept {
        destGpuOffset = destOffset;
        sourceGpuOffset = sourceOffset;
        return (!dstProxy || dstProxy->TranslateBufferRange(destGpuOffset, bytes)) &&
               (!srcProxy || srcProxy->TranslateBufferRange(sourceGpuOffset, bytes));
    };
    // Observe any already-published native backing before checking whether
    // two proxies name the same byte range, without realizing a CPU source.
    ID3D12Resource* const dstMat = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest);
    ID3D12Resource* const srcMat = pc_compat::ScarlettResource::UnwrapIfMaterialized(source);
    if (!translateBufferRanges()) {
        fail(E_INVALIDARG);
        return;
    }
    copy_detail::PrepareTransfers(self);
    auto* const side = static_cast<cmdlist_core_detail::CommandListCoreSideState*>(copy_detail::SideStateFor(self));
    const bool predicated = side && side->predicationBuffer;
    const auto noteSelfCopy = [&](ID3D12Resource* native) noexcept {
        if (!hasProjection() && native && bytes > 0ull) {
            const UINT64 markEnd = (bytes > UINT64_MAX - destOffset) ? UINT64_MAX : (destOffset + bytes);
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(native, destOffset, markEnd);
        }
    };
    if (dest && source && (dest == source || (dstMat && dstMat == srcMat)) && destGpuOffset == sourceGpuOffset) {
        noteSelfCopy(dstMat);
        return;
    }
    HRESULT cpuCopyHr = S_OK;
    if (copy_detail::TryCopyUmaBufferFromCpu(self, side, dest, destOffset, source, sourceOffset, bytes, cpuCopyHr)) {
        if (FAILED(cpuCopyHr)) {
            fail(cpuCopyHr);
        } else if (ID3D12Resource* const dstNative = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest)) {
            self->NotifyIndirectClampBarrierOrWrite(dstNative);
            // The staging helper tracks projected writes at their native offsets.
            if (!dstProxy || !dstProxy->HasBufferProjection()) {
                auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
                if (dstProxy && dstProxy->ActiveCpuAddress()) {
                    tracker.AdvanceWriteEpoch(dstNative);
                } else {
                    const UINT64 markEnd = bytes > UINT64_MAX - destOffset ? UINT64_MAX : destOffset + bytes;
                    tracker.MarkWritten(dstNative, destOffset, markEnd);
                }
            }
            translated_gfx_detail::NoteDirectBindlessKnownBufWrite();
        }
        return;
    }
    ID3D12Resource* const dstNat = pc_compat::ScarlettResource::Unwrap(dest);
    ID3D12Resource* const srcNat = pc_compat::ScarlettResource::Unwrap(source);
    // Unwrap can choose a shared native resource and publish a nonzero origin.
    if (!dstNat || !srcNat || !translateBufferRanges()) {
        fail(E_INVALIDARG);
        return;
    }
    if (dstNat == srcNat) {
        if (destGpuOffset == sourceGpuOffset) {
            noteSelfCopy(dstNat);
            return;
        }
        if (bytes > 0ull) {
            // D3D12 forbids CopyBufferRegion with pDstBuffer == pSrcBuffer even for non-overlapping ranges.
            // Stage GPU-to-GPU self-copies through a temporary DEFAULT buffer.
            HRESULT selfHr = DXGI_ERROR_UNSUPPORTED;
            const auto desc = dstNat->GetDesc();
            if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                destGpuOffset > desc.Width || bytes > desc.Width - destGpuOffset ||
                sourceGpuOffset > desc.Width || bytes > desc.Width - sourceGpuOffset) {
                fail(E_INVALIDARG);
                return;
            }
            if (!copy_detail::IsUploadOrReadbackHeap(dstNat, side)) {
                ID3D12Device* dev = self->cachedDesktopDevice.Get();
                ComPtr<ID3D12Device> fetchedDev;
                if (!dev && self->desktop &&
                    SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
                    dev = fetchedDev.Get();
                }
                if (dev) {
                    D3D12_HEAP_PROPERTIES defHeap{};
                    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
                    D3D12_RESOURCE_DESC tmpDesc{};
                    tmpDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    tmpDesc.Width = bytes;
                    tmpDesc.Height = 1u;
                    tmpDesc.DepthOrArraySize = 1u;
                    tmpDesc.MipLevels = 1u;
                    tmpDesc.Format = DXGI_FORMAT_UNKNOWN;
                    tmpDesc.SampleDesc.Count = 1u;
                    tmpDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    ComPtr<ID3D12Resource> tmpBuf;
                    selfHr = dev->CreateCommittedResource(
                        &defHeap, D3D12_HEAP_FLAG_NONE, &tmpDesc,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tmpBuf.GetAddressOf()));
                    if (SUCCEEDED(selfHr)) {
                        if (!tmpBuf) {
                            selfHr = E_OUTOFMEMORY;
                        } else {
                            ID3D12Resource* const copies[]{dstNat, tmpBuf.Get()};
                            selfHr = RetainCopyResources(self->transferResources, copies);
                        }
                    }
                    if (SUCCEEDED(selfHr)) {
                        if (side) {
                            copy_detail::FlushPendingBarriers(self, side);
                        }
                        const auto previous = self->computeRecording.UmaPoolStateBeforeCopy(dstNat);
                        if (previous != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                            D3D12_RESOURCE_BARRIER toSrc{};
                            toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            toSrc.Transition = {
                                dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                previous, D3D12_RESOURCE_STATE_COPY_SOURCE};
                            self->desktop->ResourceBarrier(1u, &toSrc);
                        }
                        self->desktop->CopyBufferRegion(tmpBuf.Get(), 0ull, dstNat, sourceGpuOffset, bytes);
                        D3D12_RESOURCE_BARRIER midBarriers[2]{};
                        UINT midCount = 0u;
                        midBarriers[midCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        midBarriers[midCount].Transition = {
                            tmpBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
                        ++midCount;
                        midBarriers[midCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        midBarriers[midCount].Transition = {
                            dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
                        ++midCount;
                        self->desktop->ResourceBarrier(midCount, midBarriers);
                        self->desktop->CopyBufferRegion(dstNat, destGpuOffset, tmpBuf.Get(), 0ull, bytes);
                        if (previous != D3D12_RESOURCE_STATE_COPY_DEST) {
                            D3D12_RESOURCE_BARRIER toCommon{};
                            toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            toCommon.Transition = {
                                dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COPY_DEST, previous};
                            self->desktop->ResourceBarrier(1u, &toCommon);
                        }
                        self->MarkBufferCopyWrite(dstNat, destGpuOffset, destGpuOffset + bytes, predicated);
                        translated_gfx_detail::NoteDirectBindlessKnownBufWrite();
                        copy_detail::TryQueueBufferReadback(self, side, dest, dstNat, destOffset, destGpuOffset, bytes);
                        copy_detail::NoteBufGpuSrc();
                        self->NotifyIndirectClampBarrierOrWrite(dstNat);
                    }
                }
            }
            if (FAILED(selfHr)) {
                fail(selfHr);
            }
            return;
        }
    }
    TrackedCopyBarrierContext barrierCtx{*self};
    if (bytes > 0ull) {
        using cmdlist_core_detail::HeapTransitionClass;
        const auto dstClass = cmdlist_core_detail::QueryHeapTransitionClassCached(dstNat, side);
        const auto srcClass = cmdlist_core_detail::QueryHeapTransitionClassCached(srcNat, side);
        if (dstClass == HeapTransitionClass::Upload || srcClass == HeapTransitionClass::Readback) {
            // Upload heaps are GPU copy sources and readback heaps are destinations.
            fail(E_INVALIDARG);
            return;
        }
        if (dstClass == HeapTransitionClass::Transitionable) {
            barrierCtx.AddKnownTransition(dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_DEST, self->computeRecording.UmaPoolStateBeforeCopy(dstNat));
        }
        if (srcClass == HeapTransitionClass::Transitionable) {
            barrierCtx.AddKnownTransition(srcNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_SOURCE, self->computeRecording.UmaPoolStateBeforeCopy(srcNat));
        }
    }
    const HRESULT hr = pc_compat::native_transfer::Recorder(*self->desktop.Get(), self->transferResources,
        barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
        barrierCtx.HasWork() ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
        .CopyBufferRegion(dest, destGpuOffset, source, sourceGpuOffset, bytes);
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        self->NotifyIndirectClampBarrierOrWrite(dstNat);
        if (bytes > 0ull) {
            const UINT64 markEnd = bytes > UINT64_MAX - destGpuOffset ? UINT64_MAX : destGpuOffset + bytes;
            self->MarkBufferCopyWrite(dstNat, destGpuOffset, markEnd, predicated);
            translated_gfx_detail::NoteDirectBindlessKnownBufWrite();
            copy_detail::TryQueueBufferReadback(self, side, dest, dstNat, destOffset, destGpuOffset, bytes);
            copy_detail::NoteBufGpuSrc();
        }
    } else {
        fail(hr);
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyTextureRegionX(
    ScarlettCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* sourceBox)
{
    CopyTextureRegionCommon(self, dest, dstX, dstY, dstZ, source, sourceBox, 0u, false, _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyResourceX(
    ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source)
{
    CopyResourceCommon(self, dest, source, 0u, false, _ReturnAddress());
}

// Xbox Scarlett ID3D12GraphicsCommandListX::CopyTextureRegionX lives at vtable +0x2A8.
void STDMETHODCALLTYPE ScarlettCommandList::CopyTextureRegionFlagsX(
    ScarlettCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* sourceBox, UINT flags)
{
    CopyTextureRegionCommon(self, dest, dstX, dstY, dstZ, source, sourceBox, flags, true, _ReturnAddress());
}

// Xbox Scarlett ID3D12GraphicsCommandListX::CopyResourceX lives at vtable +0x2B0.
void STDMETHODCALLTYPE ScarlettCommandList::CopyResourceFlagsX(
    ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source, UINT flags)
{
    CopyResourceCommon(self, dest, source, flags, true, _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::ResolveSubresourceX(
    ScarlettCommandList* self, ID3D12Resource* dest, UINT destSubresource,
    ID3D12Resource* source, UINT sourceSubresource, DXGI_FORMAT format)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);
    TrackedCopyBarrierContext barrierCtx{*self};
    DXGI_FORMAT resolvedFormat =
        pc_compat::TranslateScarlettFormatToDesktop(format, pc_compat::ScarlettFormatUse::RenderTarget);
    ID3D12Resource* const dstNative = (!self->closed && dest) ? pc_compat::ScarlettResource::Unwrap(dest) : nullptr;
    ID3D12Resource* const srcNative = (!self->closed && source) ? pc_compat::ScarlettResource::Unwrap(source) : nullptr;
    if (!self->closed && dstNative && srcNative && dstNative == srcNative) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
        return;
    }
    bool useResolveRegion = false;
    D3D12_RECT resolveSrcRect{};
    if (!self->closed && dstNative && srcNative) {
        const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
        const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
        if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (!pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                    dstDesc.Format, srcDesc.Format)) {
                static std::atomic<UINT64> s_resFmtGuard{0};
                UINT64 sample = 0;
                if (ShouldSampleTrace(s_resFmtGuard, sample)) {
                    pc_compat::Trace("[pc_compat] ResolveSubresourceX format guard skipped dstFmt=%u srcFmt=%u req=%u (sample=%llu)",
                                     static_cast<UINT>(dstDesc.Format), static_cast<UINT>(srcDesc.Format),
                                     static_cast<UINT>(format), static_cast<unsigned long long>(sample));
                }
                return;
            }
            if (resolvedFormat == DXGI_FORMAT_UNKNOWN ||
                !pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                    dstDesc.Format, resolvedFormat)) {
                const DXGI_FORMAT standIn = pc_compat::IsTypelessDxgiFormat(dstDesc.Format)
                    ? pc_compat::ResolveScarlettQueryFormat(dstDesc.Format, false, false)
                    : dstDesc.Format;
                if (standIn != DXGI_FORMAT_UNKNOWN) {
                    resolvedFormat = standIn;
                }
            }
            const UINT dstMips = dstDesc.MipLevels > 0u ? static_cast<UINT>(dstDesc.MipLevels) : 1u;
            const UINT srcMips = srcDesc.MipLevels > 0u ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
            const UINT dstMip = destSubresource % dstMips;
            const UINT srcMip = sourceSubresource % srcMips;
            const UINT64 dstW = (std::max)(1ull, dstDesc.Width >> dstMip);
            const UINT dstH = (std::max)(1u, dstDesc.Height >> dstMip);
            const UINT64 srcW = (std::max)(1ull, srcDesc.Width >> srcMip);
            const UINT srcH = (std::max)(1u, srcDesc.Height >> srcMip);
            if ((dstW != srcW || dstH != srcH) &&
                copy_detail::CachedListType(self) == D3D12_COMMAND_LIST_TYPE_DIRECT &&
                dstDesc.SampleDesc.Count == 1u && srcDesc.SampleDesc.Count > 1u &&
                resolvedFormat != DXGI_FORMAT_UNKNOWN) {
                const UINT copyW = static_cast<UINT>((std::min)(dstW, srcW));
                const UINT copyH = (std::min)(dstH, srcH);
                resolveSrcRect = D3D12_RECT{0, 0, static_cast<LONG>(copyW), static_cast<LONG>(copyH)};
                useResolveRegion = (copyW > 0u && copyH > 0u);
            }
        }
    }
    if (!self->closed && dest && source && dest != source &&
        copy_detail::CachedListType(self) == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (dstNative && (self->textureStates.IsTracked(dstNative) || copy_detail::HasClearRestoreTag(dstNative, side))) {
            barrierCtx.AddTransition(dstNative, destSubresource, D3D12_RESOURCE_STATE_RESOLVE_DEST, side);
        }
        if (srcNative && (self->textureStates.IsTracked(srcNative) || copy_detail::HasClearRestoreTag(srcNative, side))) {
            barrierCtx.AddTransition(srcNative, sourceSubresource, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, side);
        }
    }
    HRESULT hr = DXGI_ERROR_INVALID_CALL;
    if (!self->closed) {
        if (useResolveRegion && self->desktop) {
            ComPtr<ID3D12GraphicsCommandList1> list1;
            if (SUCCEEDED(self->desktop.As(&list1)) && list1) {
                ID3D12Resource* const resolveResources[]{dstNative, srcNative};
                hr = RetainCopyResources(self->transferResources, resolveResources);
                if (SUCCEEDED(hr)) {
                    hr = TrackedCopyBarrierContext::PreSync(self->desktop.Get(), srcNative, true, &barrierCtx);
                }
                if (SUCCEEDED(hr)) {
                    list1->ResolveSubresourceRegion(
                        dstNative, destSubresource, 0u, 0u,
                        srcNative, sourceSubresource, &resolveSrcRect,
                        resolvedFormat, D3D12_RESOLVE_MODE_AVERAGE);
                }
            } else {
                hr = pc_compat::native_transfer::Recorder(
                         *self->desktop.Get(), self->transferResources,
                          barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                         barrierCtx.HasWork() ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
                         .ResolveSubresource(dest, destSubresource, source, sourceSubresource, resolvedFormat);
            }
        } else {
            hr = pc_compat::native_transfer::Recorder(
                     *self->desktop.Get(), self->transferResources,
                      barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                     barrierCtx.HasWork() ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
                     .ResolveSubresource(dest, destSubresource, source, sourceSubresource, resolvedFormat);
        }
    }
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dest) {
            if (ID3D12Resource* const dstNat = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest)) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNat, 0ull, UINT64_MAX);
            }
        }
    } else {
        self->RecordFailure("ResolveSubresourceX", 0x98, _ReturnAddress(), hr,
                            destSubresource, sourceSubresource, static_cast<UINT>(format));
    }
}

// Scarlett ID3D12GraphicsCommandListX::CopyMemoryToMemory lives at vtable +0x1F0.
void STDMETHODCALLTYPE ScarlettCommandList::CopyMemoryToMemoryX(
    ScarlettCommandList* self, UINT64 dstAddress, UINT64 srcAddress, UINT64 sizeInBytes, UINT flags)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("CopyMemoryToMemoryX", 0x1F0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, sizeInBytes);
        return;
    }
    bool copied = false;
    if (dstAddress && srcAddress && sizeInBytes > 0ull && sizeInBytes <= (64ull * 1024ull * 1024ull)) {
        copied = copy_detail::MirrorUmaCpuToCpu(dstAddress, 0ull, srcAddress, 0ull, sizeInBytes);
        if (copied) {
            ++self->cpuCopyMutationEpoch;
            self->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
    }
    copy_detail::NoteCopyMem();
    static std::atomic<UINT64> copyMemCount{0};
    UINT64 sample = 0;
    if (copy_detail::HotDebugTraceEnabled() && ShouldSampleTrace(copyMemCount, sample)) {
        pc_compat::Trace("[pc_compat] Scarlett CopyMemoryToMemoryX dst=0x%llX src=0x%llX bytes=0x%llX flags=0x%X copied=%u (sample=%llu)",
                         static_cast<unsigned long long>(dstAddress),
                         static_cast<unsigned long long>(srcAddress),
                         static_cast<unsigned long long>(sizeInBytes),
                         flags, copied ? 1u : 0u,
                         static_cast<unsigned long long>(sample));
    }
}

} // namespace pc_compat::d3d12_internal
