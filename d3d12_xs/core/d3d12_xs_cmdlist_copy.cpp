#include "cmdlist/cmdlist_core_internal.h"
#include "binding/root_buffer_range.h"
#include "translated_gfx/direct_bindless_shadow_sync.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_memory_domains.h"
#include "../memory/scarlett_texture_readback.h"
#include "../scarlett_native_transfers.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_resource_bridge.h"
#include "../srv_backing/srv_backing_formats.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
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
bool TryCopyUmaBufferFromCpu(
    ScarlettCommandList* self,
    void* side,
    ScarlettResource* dstProxy,
    const ScarlettResource::NativeBufferBinding& dstBinding,
    UINT64 destOffset,
    ScarlettResource* srcProxy,
    const ScarlettResource::NativeBufferBinding& srcBinding,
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
    UINT64 copyBytes,
    const std::shared_ptr<const PredicatedBufferCopyResult>& predicateResult) noexcept;
HRESULT MirrorUmaCpuToCpu(
    UINT64 rawDstBase, UINT64 dstOffset, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept;
bool IsUmaBackedCopyRange(UINT64 address, UINT64 bytes) noexcept;
void NoteBufGpuSrc() noexcept;
void NoteTexSubSrc() noexcept;
void NoteTexGpuSrc() noexcept;
void NoteCopyMem() noexcept;
bool HotDebugTraceEnabled() noexcept;

} // namespace copy_detail

namespace {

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
            // An untracked COMMON-rest texture uses COPY-queue promotion.
            // Do not imprint the DIRECT/COMPUTE copy state on this queue.
            if (owner.titleListType == D3D12_COMMAND_LIST_TYPE_COPY && !owner.textureStates.IsTracked(res)) {
                return;
            }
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
            const HRESULT retainHr = cmdlist_core_detail::RetainTransferResourcesDedup(self->owner,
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
    outHr = cmdlist_core_detail::RetainTransferResourcesDedup(*self, copyResources);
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
    D3D12_RESOURCE_BARRIER scratchState{};
    scratchState.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    scratchState.Transition = {
        tmpTex.Get(), tmpLoc.SubresourceIndex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list.ResourceBarrier(1u, &scratchState);

    const D3D12_BOX tmpBox{0u, 0u, 0u, copyW, copyH, copyD};
    list.CopyTextureRegion(&dstLoc, dstX, dstY, dstZ, &tmpLoc, &tmpBox);
    // DIRECT queues do not decay this ordinary texture after an explicit
    // transition to COPY_SOURCE. A closed title list may replay against
    // the same scratch, so leave it in the COMMON state required on entry.
    scratchState.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    scratchState.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list.ResourceBarrier(1u, &scratchState);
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

// A first-touch standalone backing holds only the CPU snapshot taken at
// materialization. An intersecting materialized projected sibling owns GPU
// rows that this snapshot cannot represent, so callers must fail instead of
// silently copying the standalone native as an ordinary source.
bool HasIntersectingMaterializedProjectedSibling(
    ScarlettCommandList* self, UINT64 rangeStart, UINT64 rangeBytes,
    const ID3D12Resource* excludeNative) noexcept
{
    if (!self || !self->resourceRegistry || !excludeNative ||
        rangeStart < 0x10000ull || rangeBytes == 0ull ||
        rangeBytes > UINT64_MAX - rangeStart) {
        return false;
    }
    std::vector<pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry> siblings;
    if (FAILED(self->resourceRegistry->CollectOverlappingBufferAliases(
            rangeStart, rangeBytes, excludeNative, siblings))) {
        // A failed registry query must not pass as an empty result.
        return true;
    }
    for (const auto& sibling : siblings) {
        if (sibling.isProjectedBuffer && sibling.native.Get() != nullptr) return true;
    }
    return false;
}

UINT CopySubresourceCount(const ScarlettCommandList& self, ID3D12Resource& resource,
                          const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return 0u;
    auto* device = self.cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> owner;
    if (!device && SUCCEEDED(resource.GetDevice(IID_PPV_ARGS(owner.GetAddressOf())))) {
        device = owner.Get();
    }
    if (!device) return 0u;

    // The native resource description supplies the actual mip and array counts.
    // Ask the existing format policy for the plane count before recording copies.
    const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
    const UINT planes = pc_compat::scarlett_format_policy_detail::QueryFormatPlaneCount(*device, desc.Format);
    return desc.MipLevels * slices * planes;
}

// Buffer-mediated CopyTextureRegion for incompatible desktop formats that share
// identical block/element storage size (e.g. BC3 <-> BC7, BC1 <-> BC4, BC7 <-> R32G32B32A32_UINT,
// R32_UINT <-> R9G9B9E5_SHAREDEXP). Copies src subresource region -> transient DEFAULT
// staging buffer -> dst subresource at (dstX, dstY, dstZ).
HRESULT RecordBufferMediatedTextureRegionCopy(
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
    bool wholeResource = false) noexcept
{
    if (!self || !self->desktop || !dstNative || !srcNative ||
        dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        dstDesc.SampleDesc.Count > 1u || srcDesc.SampleDesc.Count > 1u ||
        dstSub >= CopySubresourceCount(*self, *dstNative, dstDesc) ||
        srcSub >= CopySubresourceCount(*self, *srcNative, srcDesc)) {
        return DXGI_ERROR_UNSUPPORTED;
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
        return DXGI_ERROR_UNSUPPORTED;
    }
    UINT dstBlockBytes = 0u, dstBlockDim = 1u;
    UINT srcBlockBytes = 0u, srcBlockDim = 1u;
    if (!GetTextureCopyBlockMetrics(dstCopyFmt, dstBlockBytes, dstBlockDim) ||
        !GetTextureCopyBlockMetrics(srcCopyFmt, srcBlockBytes, srcBlockDim) ||
        dstBlockBytes != srcBlockBytes) {
        return DXGI_ERROR_UNSUPPORTED;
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
        if (effBox.left >= effBox.right || effBox.top >= effBox.bottom || effBox.front >= effBox.back ||
            effBox.right > alignUpU32(srcMipW, srcBlockDim) ||
            effBox.bottom > alignUpU32(srcMipH, srcBlockDim) || effBox.back > srcMipD ||
            (effBox.left % srcBlockDim) != 0u || (effBox.top % srcBlockDim) != 0u) {
            return E_INVALIDARG;
        }
    } else {
        effBox = D3D12_BOX{
            0u, 0u, 0u,
            alignUpU32(srcMipW, srcBlockDim),
            alignUpU32(srcMipH, srcBlockDim),
            srcMipD};
    }
    if ((dstX % dstBlockDim) != 0u || (dstY % dstBlockDim) != 0u) {
        return E_INVALIDARG;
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
    const UINT dstAlignedW = alignUpU32(dstMipW, dstBlockDim);
    const UINT dstAlignedH = alignUpU32(dstMipH, dstBlockDim);
    if (dstX > dstAlignedW || dstY > dstAlignedH || dstZ > dstMipD ||
        dstFootprintW > dstAlignedW - dstX || dstFootprintH > dstAlignedH - dstY ||
        copyD > dstMipD - dstZ) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    // A whole copy must fill each destination subresource in storage units.
    // For BC/linear pairs the texel dimensions can legitimately differ.
    if (wholeResource && (dstFootprintW != dstAlignedW || dstFootprintH != dstAlignedH || copyD != dstMipD)) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    const UINT64 rowBytes = UINT64{blocksX} * UINT64{dstBlockBytes};
    const UINT64 rowPitch64 = (rowBytes + 255ull) & ~255ull;
    if (rowPitch64 == 0ull || rowPitch64 > UINT_MAX) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const UINT64 totalRows = UINT64{blocksY} * UINT64{copyD};
    constexpr UINT64 kMaxCrossFmtStagingBytes = 64ull * 1024ull * 1024ull;
    if (totalRows == 0ull || rowPitch64 > kMaxCrossFmtStagingBytes / totalRows) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const UINT64 totalBytes = rowPitch64 * totalRows;

    ID3D12Device* dev = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (!dev) {
        const HRESULT deviceHr = self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf()));
        if (FAILED(deviceHr)) return deviceHr;
        dev = fetchedDev.Get();
    }
    if (!dev) {
        return E_FAIL;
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
    if (FAILED(createHr)) return createHr;
    if (!tmpBuf) return E_OUTOFMEMORY;

    ID3D12Resource* const retainArr[3] = {dstNative, srcNative, tmpBuf.Get()};
    const HRESULT retainHr = cmdlist_core_detail::RetainTransferResourcesDedup(*self, retainArr);
    if (FAILED(retainHr)) return retainHr;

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
            return syncHr;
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

    return S_OK;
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
        return SUCCEEDED(RecordBufferMediatedTextureRegionCopy(
            self, side, sibNative, sibDesc, sibSub, x, y, z,
            dstNative, dstDesc, srcSub, box));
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
        bool copiedSubresourceZero = false;
        if (wholeResource) {
            const UINT commonMips = (std::min)(dstMips, sibMips);
            const UINT commonSlices = (std::min)(dstSlices, sibSlices);
            for (UINT slice = 0u; slice < commonSlices; ++slice) {
                for (UINT mip = 0u; mip < commonMips; ++mip) {
                    const UINT srcSub = slice * dstMips + mip;
                    const UINT sibSub = slice * sibMips + mip;
                    if (mirrorSubresource(sibNative, sibDesc, sibSub, srcSub, 0u, 0u, 0u, nullptr)) {
                        anyCopied = true;
                        copiedSubresourceZero |= sibSub == 0u;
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
                copiedSubresourceZero = anyCopied && sibSub == 0u;
            }
        }
        if (anyCopied) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(sibNative, 0ull, UINT64_MAX);
            if (self->titleListType != D3D12_COMMAND_LIST_TYPE_COPY || copiedSubresourceZero) {
                pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(self->mappedTexReadbackWrites, sibNative);
            }
        }
    }
}

void NoteMappedTextureRegionCopy(
    ScarlettCommandList& list, const D3D12_TEXTURE_COPY_LOCATION& dst) noexcept
{
    // Mapped texture snapshots cover subresource 0. For COPY queues this must
    // describe an actual write to that subresource, not just another mip.
    if (list.titleListType == D3D12_COMMAND_LIST_TYPE_COPY &&
        (dst.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX || dst.SubresourceIndex != 0u)) return;
    pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(list.mappedTexReadbackWrites, dst.pResource);
}

void CopyTextureRegionCommon(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION* dest,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source,
    const D3D12_BOX* sourceBox,
    UINT /*flags*/,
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
    if (boxOk && dstOk && srcOk && dstSnap.pResource && srcSnap.pResource && hasBox &&
        (boxSnap.left >= boxSnap.right || boxSnap.top >= boxSnap.bottom || boxSnap.front >= boxSnap.back)) {
        // An empty source box is a no-op, independent of the entry point.
        return;
    }

    HRESULT hr = E_INVALIDARG;
    ID3D12Resource* dstNative = nullptr;
    ID3D12Resource* srcNative = nullptr;
    if (dstOk && srcOk && boxOk &&
        dstSnap.pResource && srcSnap.pResource) {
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
            if (dstProxy && dstProxy->ActiveCpuAddress() &&
                copy_detail::TryRecordPlacedReadback(self, side, dstSnap, dstX, dstY, dstZ,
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
                SUCCEEDED(GetBufferBackingHeapProperties(*dstNative, &dstHeap, nullptr)) &&
                !IsUploadHeapType(dstHeap.Type) &&
                (dstSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                 dstSnap.SubresourceIndex < CopySubresourceCount(*self, *dstNative, dstDesc));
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
                    if (!srcProxy->HasBufferProjection()) {
                        // First-touch materialization selected an independent
                        // backing. Its snapshot cannot represent rows owned by
                        // an intersecting materialized projected sibling.
                        UINT64 srcRangeOffset = 0ull;
                        UINT64 srcRangeBytes = srcProxy->ScarlettDesc().Width;
                        if (srcSnap.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
                            const auto& footprint = srcSnap.PlacedFootprint.Footprint;
                            srcRangeOffset = srcSnap.PlacedFootprint.Offset;
                            UINT blockBytes = 0u;
                            UINT blockDim = 1u;
                            if (GetTextureCopyBlockMetrics(footprint.Format, blockBytes, blockDim) &&
                                footprint.RowPitch != 0u && footprint.Depth != 0u) {
                                const UINT64 rowBytes =
                                    ((footprint.Width + blockDim - 1u) / blockDim) * blockBytes;
                                const UINT64 totalRows =
                                    ((footprint.Height + blockDim - 1u) / blockDim) *
                                    static_cast<UINT64>(footprint.Depth);
                                if (rowBytes != 0ull && rowBytes <= footprint.RowPitch &&
                                    totalRows != 0ull &&
                                    totalRows - 1ull <= (UINT64_MAX - rowBytes) / footprint.RowPitch) {
                                    srcRangeBytes =
                                        (totalRows - 1ull) * footprint.RowPitch + rowBytes;
                                }
                            }
                        }
                        const UINT64 logicalWidth = srcProxy->ScarlettDesc().Width;
                        const UINT64 titleBase = srcProxy->TitleAddress();
                        if (titleBase != 0ull && srcRangeOffset < logicalWidth &&
                            srcRangeOffset <= UINT64_MAX - titleBase) {
                            srcRangeBytes = (std::min)(srcRangeBytes, logicalWidth - srcRangeOffset);
                            if (HasIntersectingMaterializedProjectedSibling(
                                    self, titleBase + srcRangeOffset, srcRangeBytes, srcNative)) {
                                self->RecordFailure(opName, slot, caller, DXGI_ERROR_UNSUPPORTED,
                                                    dstX, dstY, dstZ);
                                return;
                            }
                        }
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
                        SUCCEEDED(GetBufferBackingHeapProperties(*srcNative, &srcHeap, nullptr)) &&
                        srcHeap.Type != D3D12_HEAP_TYPE_READBACK &&
                        (srcSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                         srcSnap.SubresourceIndex < CopySubresourceCount(*self, *srcNative, srcDesc));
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
                            if (SUCCEEDED(hr)) {
                                NoteMappedTextureRegionCopy(*self, dstNativeLoc);
                            }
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
                        const auto srcDesc = srcNative->GetDesc();
                        const DXGI_FORMAT srcFmt = (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                            ? srcNativeLoc.PlacedFootprint.Footprint.Format
                            : srcDesc.Format;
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
                            if (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                                dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                                const auto srcInfo = pc_compat::native_transfer::detail::ClassifyCopyFormat(srcFmt);
                                const auto dstInfo = pc_compat::native_transfer::detail::ClassifyCopyFormat(dstFmt);
                                const bool linear = srcInfo.blockDim == 1u && dstInfo.blockDim == 1u;
                                const bool sameBc = srcInfo.blockDim == 4u && srcFmt == dstFmt &&
                                    srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                                    dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                                    srcNativeLoc.SubresourceIndex < UINT(srcDesc.MipLevels) * srcDesc.DepthOrArraySize &&
                                    dstNativeLoc.SubresourceIndex < UINT(dstDesc.MipLevels) * dstDesc.DepthOrArraySize;
                                if (srcInfo.elementBytes && srcInfo.elementBytes == dstInfo.elementBytes &&
                                    (linear || sameBc) && !srcInfo.isDepth && !dstInfo.isDepth &&
                                    srcDesc.SampleDesc.Count == 1u &&
                                    ((srcDesc.Flags | dstDesc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) {
                                    UINT w = 1u, h = 1u, d = 1u;
                                    UINT dstW = 1u, dstH = 1u, dstD = 1u;
                                    ComputeSubresourceMipExtent(srcDesc, srcNativeLoc.SubresourceIndex, w, h, d);
                                    ComputeSubresourceMipExtent(dstDesc, dstNativeLoc.SubresourceIndex, dstW, dstH, dstD);
                                    // Null copies the selected source mip, not the rest of the destination.
                                    // Only synthesize a BC box for whole 4x4 blocks, not mip tails.
                                    if ((!sameBc || ((w | h | dstX | dstY) & 3u) == 0u) &&
                                        dstX <= dstW && dstY <= dstH && dstZ <= dstD &&
                                        w <= dstW - dstX && h <= dstH - dstY && d <= dstD - dstZ) {
                                        if (w == dstW && h == dstH && d == dstD) return nullptr;
                                        outBox = {dstX, dstY, dstZ, dstX + w, dstY + h, dstZ + d};
                                        return &outBox;
                                    }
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
                        const auto* const nativeSourceBox = hasBox ? &boxSnap : nullptr;
                        const bool allowNativeNv12Readback = !dstProxy && !srcProxy && !usedCpuStagedSrc &&
                            dstHeap.Type == D3D12_HEAP_TYPE_READBACK && self->cachedDesktopDevice &&
                            pc_compat::native_transfer::detail::IsNv12WholePlaneReadback(
                                dstNativeLoc, dstDesc, srcNativeLoc, srcDesc, dstX, dstY, dstZ, nativeSourceBox);
                        const bool planeFootprint = allowNativeNv12Readback ||
                            pc_compat::native_transfer::detail::UsesDepthStencilPlaneFootprint(
                                dstNativeLoc.Type, dstFmt, srcNativeLoc.Type, srcFmt);
                        // Recorder validates the exact native plane footprint before it records anything.
                        if (!planeFootprint &&
                            !pc_compat::native_transfer::detail::AreTextureRegionCopyFormatsCompatible(dstFmt, srcFmt)) {
                            hr = DXGI_ERROR_UNSUPPORTED;
                            if (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                                srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                                hr = RecordBufferMediatedTextureRegionCopy(
                                    self, side, dstNative, dstDesc, dstNativeLoc.SubresourceIndex,
                                    dstX, dstY, dstZ, srcNative, srcDesc, srcNativeLoc.SubresourceIndex,
                                    hasBox ? &boxSnap : nullptr);
                            }
                            if (SUCCEEDED(hr)) {
                                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                                NoteMappedTextureRegionCopy(*self, dstNativeLoc);
                                copy_detail::NoteTexSubSrc();
                                D3D12_BOX twinBox{};
                                PropagateCopyToPlacedTwins(
                                    self, side, dstNative, dstDesc, dstNativeLoc.SubresourceIndex,
                                    dstX, dstY, dstZ, computeDstWrittenBox(twinBox), /*wholeResource=*/false);
                            } else {
                                self->RecordFailure(opName, slot, caller, hr, dstX, dstY, dstZ);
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
                                                    srcNativeLoc, nativeSourceBox, allowNativeNv12Readback);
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
                            NoteMappedTextureRegionCopy(*self, dstNativeLoc);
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
        self->RecordFailure(opName, slot, caller, hr, dstX, dstY, dstZ);
    }
}

HRESULT RecordWholeTextureCopy(
    ScarlettCommandList& self, ID3D12Resource& dst, ID3D12Resource& src)
{
    const auto dstDesc = dst.GetDesc();
    const auto srcDesc = src.GetDesc();
    D3D12_HEAP_PROPERTIES dstHeap{}, srcHeap{};
    const bool heapsOk = SUCCEEDED(dst.GetHeapProperties(&dstHeap, nullptr)) && !IsUploadHeapType(dstHeap.Type) &&
        SUCCEEDED(src.GetHeapProperties(&srcHeap, nullptr)) && srcHeap.Type != D3D12_HEAP_TYPE_READBACK;
    if (!heapsOk || dstDesc.Dimension != srcDesc.Dimension ||
        dstDesc.DepthOrArraySize != srcDesc.DepthOrArraySize || dstDesc.MipLevels != srcDesc.MipLevels ||
        dstDesc.SampleDesc.Count != srcDesc.SampleDesc.Count) {
        return E_INVALIDARG;
    }
    void* const side = copy_detail::SideStateFor(&self);
    if (!pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(dstDesc.Format, srcDesc.Format)) {
        const UINT subCount = CopySubresourceCount(self, dst, dstDesc);
        if (dstDesc.SampleDesc.Count != 1u || subCount == 0u ||
            subCount != CopySubresourceCount(self, src, srcDesc)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        for (UINT sub = 0u; sub < subCount; ++sub) {
            const HRESULT hr = RecordBufferMediatedTextureRegionCopy(
                &self, side, &dst, dstDesc, sub, 0u, 0u, 0u, &src, srcDesc, sub, nullptr, /*wholeResource=*/true);
            // Earlier subresources can already be recorded. Returning failure
            // prevents submission of the partially recorded whole copy.
            if (FAILED(hr)) return hr;
        }
        self.NotifyIndirectClampBarrierOrWrite(&dst);
        GpuWrittenResourceTracker::Instance().MarkWritten(&dst);
        pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(self.mappedTexReadbackWrites, &dst);
        PropagateCopyToPlacedTwins(&self, side, &dst, dstDesc, 0u, 0u, 0u, 0u, nullptr, /*wholeResource=*/true);
        return S_OK;
    }
    if (dstDesc.Width != srcDesc.Width || dstDesc.Height != srcDesc.Height) {
        return E_INVALIDARG;
    }
    TrackedCopyBarrierContext barrierCtx{self};
    if (self.textureStates.IsTracked(&dst) || copy_detail::HasClearRestoreTag(&dst, side)) {
        barrierCtx.AddTransition(&dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, side);
    }
    if (self.textureStates.IsTracked(&src) || copy_detail::HasClearRestoreTag(&src, side)) {
        barrierCtx.AddTransition(&src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, side);
    }
    const HRESULT hr = pc_compat::native_transfer::Recorder(
        *self.desktop.Get(), self.transferResources,
        barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
        barrierCtx.HasWork() ? &barrierCtx : nullptr, self.cachedDesktopDevice.Get()).CopyResource(&dst, &src);
    barrierCtx.Restore(self.desktop.Get());
    if (SUCCEEDED(hr)) {
        self.NotifyIndirectClampBarrierOrWrite(&dst);
        GpuWrittenResourceTracker::Instance().MarkWritten(&dst);
        pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(self.mappedTexReadbackWrites, &dst);
        PropagateCopyToPlacedTwins(&self, side, &dst, dstDesc, 0u, 0u, 0u, 0u, nullptr, /*wholeResource=*/true);
    }
    return hr;
}

void CopyResourceCommon(
    ScarlettCommandList* self,
    ID3D12Resource* dest,
    ID3D12Resource* source,
    UINT flags,
    bool isFlagsVariant,
    void* caller)
{
    if (!self || FAILED(self->recordingStatus)) return;
    const char* const opName = isFlagsVariant ? "CopyResourceFlagsX" : "CopyResourceX";
    const UINT slot = isFlagsVariant ? 0x2B0u : 0x88u;
    if (self->closed) {
        self->RecordFailure(opName, slot, caller, DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(dest), TraceArgValue(source), flags);
        return;
    }

    HRESULT hr = E_INVALIDARG;
    const auto* const dstProxy = ScarlettResource::TryFromResource(dest);
    const auto* const srcProxy = ScarlettResource::TryFromResource(source);
    if (dest && source) {
        const auto dstDesc = dstProxy ? dstProxy->ScarlettDesc() : dest->GetDesc();
        const auto srcDesc = srcProxy ? srcProxy->ScarlettDesc() : source->GetDesc();
        const bool dstBuffer = dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        const bool srcBuffer = srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        if (dstBuffer && srcBuffer && dstDesc.Width && dstDesc.Width == srcDesc.Width) {
            // Copy the entire title extent, which can occupy only part of the desktop allocation.
            hr = self->RecordBufferCopy(dest, 0ull, source, 0ull, dstDesc.Width);
        } else if (!dstBuffer && !srcBuffer) {
            copy_detail::PrepareTransfers(self);
            auto* const dstMat = ScarlettResource::UnwrapIfMaterialized(dest);
            auto* const srcMat = ScarlettResource::UnwrapIfMaterialized(source);
            if (dest == source || (dstMat && dstMat == srcMat)) {
                if (dstMat) GpuWrittenResourceTracker::Instance().MarkWritten(dstMat);
                return;
            }
            auto* const dstNative = dstMat ? dstMat : ScarlettResource::Unwrap(dest);
            auto* const srcNative = srcMat ? srcMat : ScarlettResource::Unwrap(source);
            if (dstNative && srcNative) {
                if (dstNative == srcNative) {
                    GpuWrittenResourceTracker::Instance().MarkWritten(dstNative);
                    return;
                }
                hr = RecordWholeTextureCopy(*self, *dstNative, *srcNative);
            }
        }
    }
    if (FAILED(hr)) {
        self->RecordFailure(opName, slot, caller, hr, TraceArgValue(dest), TraceArgValue(source), flags);
    }
}

HRESULT RecordNativeBufferCopy(
    ScarlettCommandList* self, cmdlist_core_detail::CommandListCoreSideState* side,
    ID3D12Resource* dest, UINT64 destOffset, ID3D12Resource* dstNat, UINT64 destGpuOffset,
    ID3D12Resource* srcNat, UINT64 sourceGpuOffset, UINT64 bytes,
    bool requireCpuPublication = false)
{
    const bool predicated = side && side->predicationBuffer;
    const auto finishCopy = [&]() noexcept -> HRESULT {
        const auto predicateResult = self->MarkBufferCopyWrite(
            dstNat, destGpuOffset, destGpuOffset + bytes, predicated);
        if (FAILED(self->recordingStatus)) return self->recordingStatus;
        translated_gfx_detail::NoteDirectBindlessKnownBufWrite();
        self->NotifyIndirectClampBarrierOrWrite(dstNat);
        if (requireCpuPublication) {
            // Publish ordered UMA copies even when they exceed the heuristic
            // threshold for optional ordinary buffer readbacks.
            for (UINT64 copied = 0ull; copied < bytes;) {
                const UINT64 chunk = (std::min)(bytes - copied, static_cast<UINT64>(UINT_MAX));
                const cmdlist_core_detail::BufferReadbackOptions options{
                    .predicatedCopy = predicated, .predicateResult = predicateResult,
                    .requirePublication = true};
                if (!cmdlist_core_detail::TryQueueBufferCpuReadback(
                        self, side, dest, dstNat, destOffset + copied, destGpuOffset + copied, chunk, options)) {
                    return FAILED(self->recordingStatus) ? self->recordingStatus : E_FAIL;
                }
                copied += chunk;
            }
        } else {
            copy_detail::TryQueueBufferReadback(
                self, side, dest, dstNat, destOffset, destGpuOffset, bytes, predicateResult);
        }
        copy_detail::NoteBufGpuSrc();
        return S_OK;
    };
    if (dstNat == srcNat) {
        if (destGpuOffset == sourceGpuOffset) return S_OK;
        if (bytes > 0ull) {
            // D3D12 forbids CopyBufferRegion with pDstBuffer == pSrcBuffer even for non-overlapping ranges.
            // Stage GPU-to-GPU self-copies through a temporary DEFAULT buffer.
            HRESULT selfHr = DXGI_ERROR_UNSUPPORTED;
            const auto desc = dstNat->GetDesc();
            if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                destGpuOffset > desc.Width || bytes > desc.Width - destGpuOffset ||
                sourceGpuOffset > desc.Width || bytes > desc.Width - sourceGpuOffset) {
                return E_INVALIDARG;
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
                            selfHr = cmdlist_core_detail::RetainTransferResourcesDedup(*self, copies);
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
                        return finishCopy();
                    }
                }
            }
            return selfHr;
        }
    }
    TrackedCopyBarrierContext barrierCtx{*self};
    if (bytes > 0ull) {
        using cmdlist_core_detail::HeapTransitionClass;
        const auto dstClass = cmdlist_core_detail::QueryHeapTransitionClassCached(dstNat, side);
        const auto srcClass = cmdlist_core_detail::QueryHeapTransitionClassCached(srcNat, side);
        if (dstClass == HeapTransitionClass::Upload || srcClass == HeapTransitionClass::Readback) {
            // Upload heaps are GPU copy sources and readback heaps are destinations.
            return E_INVALIDARG;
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
        .CopyNativeBufferRegion(dstNat, destGpuOffset, srcNat, sourceGpuOffset, bytes);
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (bytes > 0ull) {
            return finishCopy();
        }
        self->NotifyIndirectClampBarrierOrWrite(dstNat);
    }
    return hr;
}

struct CopyMemoryRejection {
    const char* operation = nullptr;
    // Read only when operation is present. Populate on a rejected copy.
    UINT64 sourceToken;
    UINT64 destinationToken;
    UINT64 sourceBegin;
    UINT64 sourceEnd;
    UINT64 gpuBegin;
    UINT64 gpuEnd;
};

bool IsWritablePrivateCopyRange(UINT64 begin, UINT64 bytes) noexcept
{
    void* allocation = nullptr;
    for (UINT64 cursor = begin; cursor < begin + bytes;) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &region, sizeof(region)) ||
            region.State != MEM_COMMIT || region.Type != MEM_PRIVATE ||
            !scarlett_inplace_detail::IsPageWritable(region.Protect)) return false;
        if (!allocation) allocation = region.AllocationBase;
        if (allocation != region.AllocationBase) return false;
        cursor = reinterpret_cast<UINT64>(region.BaseAddress) + region.RegionSize;
    }
    return true;
}

HRESULT InspectUnregisteredCopyWindows(const ScarlettResourceAddressRegistry* registry,
    const ScarlettUnregisteredCopy& copy, UINT64& generation,
    std::vector<XMemCompatPhysicalAliasQuery>& windows,
    std::vector<ReadbackPublicationRange>* physicalReads) noexcept
try {
    const auto module = GetModuleHandleW(L"xmem.dll");
    if (!module) return DXGI_ERROR_UNSUPPORTED;
    const auto queryLayout = reinterpret_cast<decltype(&XMemCompatQueryPhysicalLayoutBatch)>(
        GetProcAddress(module, "XMemCompatQueryPhysicalLayoutBatch"));
    const auto queryAliases = reinterpret_cast<decltype(&XMemCompatQueryPhysicalAliasesBatch)>(
        GetProcAddress(module, "XMemCompatQueryPhysicalAliasesBatch"));
    windows.assign({{copy.sourceVa, copy.bytes}, {copy.destinationVa, copy.bytes}});
    std::vector<XMemCompatPhysicalLayoutSpan> layout;
    std::vector<XMemCompatPhysicalAliasSlice> slices;
    HRESULT hr = mapped_identity::ReadPhysicalBatch(queryLayout, windows, layout, slices, generation);
    if (FAILED(hr)) return hr;
    const auto& source = slices[0];
    UINT64 covered = 0ull;
    for (const auto& span : std::span(layout).subspan(source.firstSpan, source.spanCount)) {
        if (!span.firstPfn || !(span.flags & XMEM_COMPAT_PHYSICAL_LAYOUT_CPU_COMMITTED) ||
            span.sourceOffset != covered || span.cpuVa != copy.sourceVa + covered) return DXGI_ERROR_UNSUPPORTED;
        covered += span.bytes;
        if (physicalReads) AppendReadbackPhysicalRange(*physicalReads, span.firstPfn, span.cpuVa, span.bytes);
    }
    if (covered != copy.bytes) return DXGI_ERROR_UNSUPPORTED;
    const auto& destination = slices[1];
    for (const auto& span : std::span(layout).subspan(destination.firstSpan, destination.spanCount)) {
        if (span.firstPfn) return DXGI_ERROR_UNSUPPORTED;
    }

    std::vector<XMemCompatPhysicalAliasSpan> aliases;
    hr = mapped_identity::ReadPhysicalBatch(queryAliases, windows, aliases, slices, generation);
    if (FAILED(hr)) return hr;
    for (const auto& alias : aliases) windows.push_back({alias.aliasVa, alias.bytes});
    if (!registry) return S_OK;

    // Existing projections can contain the latest bytes on a backing other
    // than the CPU pages. This includes deferred buffer registrations.
    return registry->WithBufferAliasReadView(
        [](const ScarlettResourceAddressRegistry::BufferAliasReadView& view, void* context) noexcept -> HRESULT {
            const auto& ranges = *static_cast<const std::vector<XMemCompatPhysicalAliasQuery>*>(context);
            for (const auto& range : ranges) {
                if (view.HasResourceOverlap(range.startTitleVa, range.startTitleVa + range.totalBytes)) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
            }
            return S_OK;
        }, &windows);
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
  catch (const std::length_error&) { return E_OUTOFMEMORY; }

void DescribeUnregisteredXmemCopy(const ScarlettResourceAddressRegistry* registry,
    UINT64 sourceVa, UINT64 destinationVa, UINT64 bytes, char* details, size_t capacity) noexcept
{
    // Inspect both exact byte ranges under one mapping generation. A zero VA
    // lookup token does not establish that a physical alias is unregistered.
    const auto module = GetModuleHandleW(L"xmem.dll");
    if (!module || !sourceVa || !destinationVa || bytes > UINT64_MAX - sourceVa ||
        bytes > UINT64_MAX - destinationVa) return;
    const auto queryLayout = reinterpret_cast<decltype(&XMemCompatQueryPhysicalLayoutBatch)>(
        GetProcAddress(module, "XMemCompatQueryPhysicalLayoutBatch"));
    const auto queryAliases = reinterpret_cast<decltype(&XMemCompatQueryPhysicalAliasesBatch)>(
        GetProcAddress(module, "XMemCompatQueryPhysicalAliasesBatch"));
    const XMemCompatPhysicalAliasQuery windows[]{{sourceVa, bytes}, {destinationVa, bytes}};
    std::vector<XMemCompatPhysicalLayoutSpan> layout;
    std::vector<XMemCompatPhysicalAliasSpan> aliases;
    std::vector<XMemCompatPhysicalAliasSlice> layoutSlices, aliasSlices;
    UINT64 generation = 0ull;
    HRESULT hr = mapped_identity::ReadPhysicalBatch(queryLayout, windows, layout, layoutSlices, generation);
    if (SUCCEEDED(hr)) hr = mapped_identity::ReadPhysicalBatch(queryAliases, windows, aliases, aliasSlices, generation);
    if (FAILED(hr)) {
        std::snprintf(details, capacity, "xmemLayoutHr=0x%08lX", static_cast<DWORD>(hr));
        return;
    }
    struct Observation {
        UINT64 committedBytes = 0ull;
        UINT64 firstPfn = 0ull;
        bool hasRegisteredAlias = false;
    } observed[2];
    for (size_t i = 0; i < std::size(windows); ++i) {
        const auto& slice = layoutSlices[i];
        for (const auto& span : std::span(layout).subspan(slice.firstSpan, slice.spanCount)) {
            if (!span.firstPfn || !(span.flags & XMEM_COMPAT_PHYSICAL_LAYOUT_CPU_COMMITTED)) continue;
            if (!observed[i].firstPfn) observed[i].firstPfn = span.firstPfn;
            observed[i].committedBytes += span.bytes;
        }
        const auto& aliasSlice = aliasSlices[i];
        for (const auto& alias : std::span(aliases).subspan(aliasSlice.firstSpan, aliasSlice.spanCount)) {
            if (!registry) break;
            if (registry->HasOverlappingBufferAlias(alias.aliasVa, alias.bytes, nullptr) ||
                registry->HasForeignTextureInRange(0ull, 0ull, alias.aliasVa, alias.aliasVa + alias.bytes)) {
                observed[i].hasRegisteredAlias = true;
                break;
            }
        }
    }
    UINT64 confirmed = 0ull;
    if (!mapped_identity::TryGetStableMappingGeneration(confirmed) || confirmed != generation) {
        std::snprintf(details, capacity, "xmemLayoutChanged=1");
        return;
    }
    std::snprintf(details, capacity,
        "srcToken=0x0 dstToken=0x0 xmemGen=%llu srcPhys=0x%llX/0x%llX/%u/%u dstPhys=0x%llX/0x%llX/%u/%u",
        generation, observed[0].firstPfn, observed[0].committedBytes,
        aliasSlices[0].spanCount, static_cast<UINT>(observed[0].hasRegisteredAlias),
        observed[1].firstPfn, observed[1].committedBytes,
        aliasSlices[1].spanCount, static_cast<UINT>(observed[1].hasRegisteredAlias));
}

HRESULT TryRecordRegisteredCopyMemory(
    ScarlettCommandList* self, UINT64 destinationVa, UINT64 sourceVa, UINT64 bytes,
    CopyMemoryRejection& rejection)
{
    using Registry = ScarlettResourceAddressRegistry;
    auto* const registry = self->resourceRegistry.get();
    if (!registry || !destinationVa || !sourceVa ||
        bytes > UINT64_MAX - destinationVa || bytes > UINT64_MAX - sourceVa) return S_FALSE;

    constexpr Registry::ResolveOptions options{D3D12_RESOURCE_DIMENSION_BUFFER, true, true};
    Registry::ResolvedEntry source{}, destination{};
    const bool hasSource = registry->ResolveAny(sourceVa, source, options);
    const bool hasDestination = registry->ResolveAny(destinationVa, destination, options);
    const auto reject = [&](const char* operation, HRESULT hr) noexcept {
        // Capture the exact lookup and ownership observations that rejected the
        // copy. A new lookup from the logger could observe a different mapping.
        rejection = {operation, hasSource ? source.token : 0ull, hasDestination ? destination.token : 0ull};
        return hr;
    };
    if (!hasSource && !hasDestination) {
        // A range can start in CPU-only memory and end in a registered
        // resource. No partial byte range can enter the record-time copy.
        const auto overlapsRegistered = [&](UINT64 address) noexcept {
            return registry->HasOverlappingBufferAlias(address, bytes, nullptr) ||
                registry->HasForeignTextureInRange(0ull, 0ull, address, address + bytes);
        };
        if (overlapsRegistered(sourceVa)) {
            return reject("CopyMemoryToMemoryX: source-range-overlap", E_NOTIMPL);
        }
        if (overlapsRegistered(destinationVa)) {
            return reject("CopyMemoryToMemoryX: destination-range-overlap", E_NOTIMPL);
        }
        return S_FALSE;
    }
    if (!hasSource) {
        return reject("CopyMemoryToMemoryX: source-unregistered", E_NOTIMPL);
    }
    if (!hasDestination) {
        return reject("CopyMemoryToMemoryX: destination-unregistered", E_NOTIMPL);
    }
    if (source.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return reject("CopyMemoryToMemoryX: source-not-buffer", E_NOTIMPL);
    }
    if (destination.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return reject("CopyMemoryToMemoryX: destination-not-buffer", E_NOTIMPL);
    }
    ScarlettResource::MaterializeRegisteredBuffer(*registry, sourceVa, source);
    ScarlettResource::MaterializeRegisteredBuffer(*registry, destinationVa, destination);
    const auto fits = [&](const Registry::ResolvedEntry& entry) noexcept {
        return bytes <= binding_common::RootBufferRemaining(
                   entry.desc, entry.offset, entry.backingBytes, entry.nativeBaseOffset) &&
            entry.offset <= entry.scarlettDesc.Width && bytes <= entry.scarlettDesc.Width - entry.offset;
    };
    if (!source.native || !destination.native) {
        return reject(!source.native ? "CopyMemoryToMemoryX: source-native-missing" :
            "CopyMemoryToMemoryX: destination-native-missing", E_INVALIDARG);
    }
    if (!fits(source)) {
        return reject("CopyMemoryToMemoryX: source-range-uncovered", E_INVALIDARG);
    }
    if (!fits(destination)) {
        return reject("CopyMemoryToMemoryX: destination-span-short", E_INVALIDARG);
    }

    auto* const sourceProxy = ScarlettResource::TryFromResource(source.proxy.Get());
    auto* const destinationProxy = ScarlettResource::TryFromResource(destination.proxy.Get());
    const auto bindingMatches = [&](ScarlettResource* proxy, const Registry::ResolvedEntry& entry) noexcept {
        if (!proxy) return registry->IsNativeBindingCurrent(entry.native.Get(), entry.token);
        const auto binding = proxy->SnapshotNativeBufferBinding();
        return binding.token == entry.token && binding.titleAddress == entry.baseAddress &&
            binding.native.Get() == entry.native.Get() && binding.origin.value_or(0ull) == entry.nativeBaseOffset;
    };
    if (!bindingMatches(sourceProxy, source)) {
        return reject("CopyMemoryToMemoryX: source-binding-changed", HRESULT_FROM_WIN32(ERROR_RETRY));
    }
    if (!bindingMatches(destinationProxy, destination)) {
        return reject("CopyMemoryToMemoryX: destination-binding-stale", HRESULT_FROM_WIN32(ERROR_RETRY));
    }
    const UINT64 srcNativeOffset = source.nativeBaseOffset + source.offset;
    const UINT64 dstNativeOffset = destination.nativeBaseOffset + destination.offset;
    if (source.native.Get() == destination.native.Get() && srcNativeOffset == dstNativeOffset) return S_OK;

    if (sourceProxy && sourceProxy->ActiveCpuAddress()) {
        // A GPU copy must not overwrite changes in a CPU-owned shadow, and
        // the ordinary copy's CPU path can publish the destination too early.
        // Use the native shadow only when the whole source interval is owned
        // by the GPU. Mixed ownership needs an ordered refresh of its gaps.
        std::vector<GpuWrittenResourceTracker::ByteRange> writes;
        bool whole = false;
        const HRESULT hr = GpuWrittenResourceTracker::Instance().GetRangeSnapshot(source.native.Get(), writes, whole);
        if (FAILED(hr)) return reject("CopyMemoryToMemoryX: ownership-query-failed", hr);
        const auto first = std::upper_bound(writes.begin(), writes.end(), srcNativeOffset,
            [](UINT64 offset, const auto& range) noexcept { return offset < range.end; });
        if (!whole && (first == writes.end() || first->begin > srcNativeOffset ||
                first->end < srcNativeOffset + bytes)) {
            const HRESULT rejected = reject("CopyMemoryToMemoryX: source-ownership-gap", E_NOTIMPL);
            rejection.sourceBegin = srcNativeOffset;
            rejection.sourceEnd = srcNativeOffset + bytes;
            if (first != writes.end()) {
                rejection.gpuBegin = first->begin;
                rejection.gpuEnd = first->end;
            }
            return rejected;
        }
    }

    copy_detail::PrepareTransfers(self);
    auto* const side = cmdlist_core_detail::FindSideState(self);
    return RecordNativeBufferCopy(self, side, destination.proxy.Get(), destination.offset,
        destination.native.Get(), dstNativeOffset, source.native.Get(), srcNativeOffset, bytes,
        destinationProxy && destinationProxy->ActiveCpuAddress());
}

HRESULT TryRecordUnregisteredXmemCopy(ScarlettCommandList& list, const ScarlettUnregisteredCopy& copy)
try
{
    std::vector<XMemCompatPhysicalAliasQuery> windows;
    UINT64 generation = 0ull;
    HRESULT hr = ValidateUnregisteredCopyWindows(list, copy, generation, windows);
    if (FAILED(hr)) return hr;
    const auto overlapsPriorWrite = [&](const auto& window) noexcept {
        const UINT64 end = window.startTitleVa + window.totalBytes;
        return std::any_of(list.deferredCompletionWrites.begin(), list.deferredCompletionWrites.end(), [&](const auto& write) {
            const UINT64 wordBytes = write.isDword ? sizeof(UINT32) : sizeof(UINT64);
            return write.address < end && (write.address >= window.startTitleVa ||
                window.startTitleVa - write.address < wordBytes);
        });
    };
    const bool needsEarlierPublication = std::any_of(windows.begin(), windows.end(), overlapsPriorWrite);

    mapped_identity::PhysicalLayoutLease sourceLease;
    hr = mapped_identity::AcquireDirectPhysicalLayoutLease(std::span(windows).first(1u), generation, sourceLease);
    if (FAILED(hr)) return hr;

    ComPtr<ID3D12Device> device = list.cachedDesktopDevice;
    if (!device) {
        hr = list.desktop->GetDevice(IID_PPV_ARGS(&device));
        if (FAILED(hr)) return hr;
    }
    auto desc = D3D12_RESOURCE_DESC{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, copy.bytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ScarlettZeroCopyBufferBinding destination;
    hr = TryOpenScarlettInPlaceBuffer(*device.Get(), reinterpret_cast<const void*>(copy.destinationVa), desc,
        &destination, nullptr, true, {}, L"Scarlett CopyMemory destination", false, SIZE_MAX);
    if (FAILED(hr)) return hr;
    const auto module = GetModuleHandleW(L"xmem.dll");
    const auto open = module ? reinterpret_cast<decltype(&XMemCompatOpenLeasedPhysicalView)>(
        GetProcAddress(module, "XMemCompatOpenLeasedPhysicalView")) : nullptr;
    if (!open) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);

    struct SourceRun {
        ScarlettZeroCopyBufferBinding binding;
        SIZE_T bytes = 0u;
    };
    std::vector<SourceRun> sources;
    for (SIZE_T copied = 0u; copied < copy.bytes;) {
        void* view = nullptr;
        SIZE_T offset = 0u, bytes = 0u;
        hr = open(sourceLease.get(), 0u, copied, &view, &offset, &bytes);
        if (FAILED(hr)) return hr;
        ComPtr<InPlaceBackingLease> backing;
        backing.Attach(new (std::nothrow) InPlaceBackingLease(view));
        if (!backing) {
            UnmapViewOfFile(view);
            return E_OUTOFMEMORY;
        }
        auto& run = sources.emplace_back();
        desc.Width = bytes;
        hr = TryOpenScarlettInPlaceBuffer(*device.Get(), static_cast<const std::byte*>(view) + offset, desc,
            &run.binding, nullptr, false, {}, L"Scarlett CopyMemory source", false, SIZE_MAX, std::move(backing));
        if (FAILED(hr)) return hr;
        run.bytes = bytes;
        copied += bytes;
    }

    if (needsEarlierPublication) {
        // A deferred scalar can land only once its native prefix retires.
        // Preserve this order even when the source is accessed through an alias.
        if (list.standardView || list.externalNativeUsedInRecording) return DXGI_ERROR_UNSUPPORTED;
        auto* const side = cmdlist_core_detail::GetOrCreateSideState(&list);
        if (!side) return E_OUTOFMEMORY;
        hr = cmdlist_core_detail::SealValuePrefix(&list, *side);
        if (FAILED(hr)) return hr;
    }

    // Validate and retain all operands before recording any part of the
    // transfer. Only the imported private views are pinned by the driver.
    list.recordedJoinedLayouts.reserve(list.recordedJoinedLayouts.size() + 1u);
    list.recordedUnregisteredCopies.reserve(list.recordedUnregisteredCopies.size() + 1u);
    if (list.transferResources.max_size() - list.transferResources.size() <= sources.size()) return E_OUTOFMEMORY;
    list.transferResources.reserve(list.transferResources.size() + sources.size() + 1u);
    copy_detail::PrepareTransfers(&list);
    if (FAILED(list.recordingStatus)) return list.recordingStatus;
    auto* const dst = destination.Resource();
    list.transferResources.emplace_back(dst);
    for (const auto& run : sources) list.transferResources.emplace_back(run.binding.Resource());
    auto* const desktop = list.desktop.Get();
    using cmdlist_core_detail::CommonCopyBarrierContext;
    CommonCopyBarrierContext destinationBarriers{};
    destinationBarriers.AddKnownTransition(dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    CommonCopyBarrierContext::PreSync(desktop, dst, false, &destinationBarriers);
    UINT64 dstOffset = destination.ByteOffsetInResource();
    for (const auto& run : sources) {
        auto* const src = run.binding.Resource();
        CommonCopyBarrierContext sourceBarriers{};
        sourceBarriers.AddKnownTransition(src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        CommonCopyBarrierContext::PreSync(desktop, src, true, &sourceBarriers);
        desktop->CopyBufferRegion(dst, dstOffset, src, run.binding.ByteOffsetInResource(), run.bytes);
        sourceBarriers.Restore(desktop);
        dstOffset += run.bytes;
    }
    destinationBarriers.Restore(desktop);
    list.recordedJoinedLayouts.push_back(std::move(sourceLease));
    list.recordedUnregisteredCopies.push_back(copy);
    list.NotifyIndirectClampBarrierOrWrite(nullptr);
    copy_detail::NoteBufGpuSrc();
    return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
  catch (const std::length_error&) { return E_OUTOFMEMORY; }

} // namespace

HRESULT ValidateUnregisteredCopyWindows(const ScarlettCommandList& list, const ScarlettUnregisteredCopy& copy,
    UINT64& generation, std::vector<XMemCompatPhysicalAliasQuery>& windows,
    std::vector<ReadbackPublicationRange>* physicalReads) noexcept
{
    if (!copy.sourceVa || !copy.destinationVa || !copy.bytes || copy.bytes > UINT64_MAX - copy.sourceVa ||
        copy.bytes > UINT64_MAX - copy.destinationVa || !IsWritablePrivateCopyRange(copy.destinationVa, copy.bytes)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const auto& registry = list.recordingOwner ? list.recordingOwner->resourceRegistry : list.resourceRegistry;
    const HRESULT hr = InspectUnregisteredCopyWindows(registry.get(), copy, generation, windows, physicalReads);
    if (FAILED(hr)) return hr;
    for (const auto& window : windows) {
        if (list.translatedPageDirectory && list.translatedPageDirectory->HasRawArenaOverlap(
                window.startTitleVa, window.totalBytes)) return DXGI_ERROR_UNSUPPORTED;
    }
    return S_OK;
}

std::shared_ptr<const PredicatedBufferCopyResult> ScarlettCommandList::MarkBufferCopyWrite(
    ID3D12Resource* native, UINT64 begin, UINT64 end, bool conditional) noexcept
{
    auto& tracker = GpuWrittenResourceTracker::Instance();
    if (IsWritableBufferUseTracked(native)) {
        const size_t originalSize = writableBufferOwnership.size();
        try {
            static thread_local std::vector<GpuWrittenResourceTracker::ByteRange> ranges;
            if (tracker.QueryClippedGpuWritableSubranges(native, begin, end, ranges)) {
                auto predicate = conditional ? cmdlist_core_detail::PreparePredicatedBufferCopyResult(*this) : nullptr;
                if (conditional && !predicate) {
                    RecordFailure("PredicatedBufferCopyResult", 0u, nullptr, E_OUTOFMEMORY, begin, end);
                    return {};
                }
                for (const auto& range : ranges)
                    writableBufferOwnership.push_back({native, {range.begin, range.end},
                        conditional ? WritableBufferOwner::PredicatedGpu : WritableBufferOwner::Gpu, predicate});
                if (predicate) predicate->RecordExecuted(*desktop.Get());
                tracker.MarkRecordedWrite(native, begin, end);
                return predicate;
            }
        } catch (...) {
            writableBufferOwnership.resize(originalSize);
            if (conditional) {
                RecordFailure("PredicatedBufferCopyResult", 0u, nullptr, E_OUTOFMEMORY, begin, end);
                return {};
            }
            // Keep ordinary recording semantics. Missing ownership metadata
            // makes this allocation unavailable for migration.
        }
    }
    tracker.MarkWritten(native, begin, end);
    return {};
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyBufferRegionX(
    ScarlettCommandList* self, ID3D12Resource* dest, UINT64 destOffset,
    ID3D12Resource* source, UINT64 sourceOffset, UINT64 bytes)
{
    if (FAILED(self->recordingStatus)) return;
    void* const caller = _ReturnAddress();
    const HRESULT hr = self->closed ? DXGI_ERROR_INVALID_CALL
                                   : self->RecordBufferCopy(dest, destOffset, source, sourceOffset, bytes);
    if (FAILED(hr)) {
        self->RecordFailure("CopyBufferRegionX", 0x78, caller, hr, destOffset, sourceOffset, bytes);
    }
}

HRESULT ScarlettCommandList::RecordBufferCopy(
    ID3D12Resource* dest, UINT64 destOffset, ID3D12Resource* source, UINT64 sourceOffset, UINT64 bytes)
{
    if (!dest || !source) return E_INVALIDARG;
    auto* const self = this;
    auto* const dstProxy = ScarlettResource::TryFromResource(dest);
    auto* const srcProxy = ScarlettResource::TryFromResource(source);
    const auto logicalRangeFits = [bytes](const ScarlettResource* proxy, UINT64 offset) noexcept {
        if (!proxy) return true;
        const auto& desc = proxy->ScarlettDesc();
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            offset <= desc.Width && bytes <= desc.Width - offset;
    };
    if (!logicalRangeFits(dstProxy, destOffset) || !logicalRangeFits(srcProxy, sourceOffset)) return E_INVALIDARG;
    if (dest == source && destOffset == sourceOffset) return S_OK;
    copy_detail::PrepareTransfers(self);

    ScarlettResource::NativeBufferBinding dstBinding;
    if (dstProxy) {
        dstBinding = dstProxy->AcquireNativeBufferBinding();
    } else {
        dstBinding.native = dest;
    }
    auto* const dstNat = dstBinding.native.Get();
    if (!dstNat) return E_INVALIDARG;
    ScarlettResource::NativeBufferBinding srcBinding;
    if (!srcProxy) {
        srcBinding.native = source;
    } else if (srcProxy == dstProxy) {
        srcBinding = dstBinding;
    } else if (srcProxy->MayMaterializeProjectedBuffer()) {
        // A deferred alias can expose GPU-owned bytes through another view.
        srcBinding = srcProxy->AcquireNativeBufferBinding();
        if (!srcBinding.native) return E_INVALIDARG;
        if (!srcBinding.origin && bytes != 0ull) {
            // A missing origin makes TranslateRange succeed without proving
            // ownership. An independent backing snapshot cannot represent
            // rows owned by an intersecting materialized projected sibling.
            const UINT64 titleBase = srcProxy->TitleAddress();
            if (titleBase != 0ull && sourceOffset <= UINT64_MAX - titleBase &&
                HasIntersectingMaterializedProjectedSibling(
                    self, titleBase + sourceOffset, bytes, srcBinding.native.Get())) {
                return DXGI_ERROR_UNSUPPORTED;
            }
        }
    } else {
        srcBinding = srcProxy->SnapshotNativeBufferBinding();
    }
    UINT64 destGpuOffset = destOffset;
    if (!dstBinding.TranslateRange(destGpuOffset, bytes)) return E_INVALIDARG;
    auto* const side = static_cast<cmdlist_core_detail::CommandListCoreSideState*>(copy_detail::SideStateFor(self));
    HRESULT cpuCopyHr = S_OK;
    if (copy_detail::TryCopyUmaBufferFromCpu(
            self, side, dstProxy, dstBinding, destOffset, srcProxy, srcBinding, sourceOffset, bytes, cpuCopyHr)) {
        if (SUCCEEDED(cpuCopyHr)) {
            self->NotifyIndirectClampBarrierOrWrite(dstNat);
            translated_gfx_detail::NoteDirectBindlessKnownBufWrite();
        }
        return cpuCopyHr;
    }
    if (!srcBinding.native && srcProxy) {
        // Only the GPU path needs an ordinary lazy CPU upload buffer materialized.
        srcBinding = srcProxy->AcquireNativeBufferBinding();
    }
    auto* const srcNat = srcBinding.native.Get();
    UINT64 sourceGpuOffset = sourceOffset;
    if (!srcNat || !srcBinding.TranslateRange(sourceGpuOffset, bytes)) return E_INVALIDARG;
    return RecordNativeBufferCopy(self, side, dest, destOffset, dstNat, destGpuOffset,
        srcNat, sourceGpuOffset, bytes);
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
                    pc_compat::Trace("[pc_compat] ResolveSubresourceX format guard rejected dstFmt=%u srcFmt=%u req=%u (sample=%llu)",
                                     static_cast<UINT>(dstDesc.Format), static_cast<UINT>(srcDesc.Format),
                                     static_cast<UINT>(format), static_cast<unsigned long long>(sample));
                }
                // The resolve cannot write the destination on this adapter.
                // Surface the failure at Close before any native resolve is recorded.
                self->RecordFailure("ResolveSubresourceX", 0x98, _ReturnAddress(), DXGI_ERROR_UNSUPPORTED,
                                    destSubresource, sourceSubresource, static_cast<UINT>(format));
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
        bool resolvedViaRegion = false;
        if (useResolveRegion && self->desktop) {
            ComPtr<ID3D12GraphicsCommandList1> list1;
            if (SUCCEEDED(self->desktop.As(&list1)) && list1) {
                resolvedViaRegion = true;
                ID3D12Resource* const resolveResources[]{dstNative, srcNative};
                hr = cmdlist_core_detail::RetainTransferResourcesDedup(*self, resolveResources);
                if (SUCCEEDED(hr)) {
                    hr = TrackedCopyBarrierContext::PreSync(self->desktop.Get(), srcNative, true, &barrierCtx);
                }
                if (SUCCEEDED(hr)) {
                    list1->ResolveSubresourceRegion(
                        dstNative, destSubresource, 0u, 0u,
                        srcNative, sourceSubresource, &resolveSrcRect,
                        resolvedFormat, D3D12_RESOLVE_MODE_AVERAGE);
                }
            }
        }
        if (!resolvedViaRegion) {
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
                if (self->titleListType != D3D12_COMMAND_LIST_TYPE_COPY) {
                    pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(self->mappedTexReadbackWrites, dstNat);
                }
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
    HRESULT hr = S_OK;
    CopyMemoryRejection rejection;
    bool rejectedUnregisteredXmem = false;
    if (sizeInBytes != 0ull) {
        hr = TryRecordRegisteredCopyMemory(self, dstAddress, srcAddress, sizeInBytes, rejection);
        if (hr == S_FALSE) {
            // Only proven CPU-only spans can publish during recording.
            if (copy_detail::IsUmaBackedCopyRange(srcAddress, sizeInBytes)) {
                hr = TryRecordUnregisteredXmemCopy(*self, {srcAddress, dstAddress, sizeInBytes});
                if (FAILED(hr)) {
                    rejection = {"CopyMemoryToMemoryX: source-xmem-range"};
                    rejectedUnregisteredXmem = true;
                }
            } else if (copy_detail::IsUmaBackedCopyRange(dstAddress, sizeInBytes)) {
                rejection = {"CopyMemoryToMemoryX: destination-xmem-range"};
                hr = E_NOTIMPL;
                rejectedUnregisteredXmem = true;
            } else {
                hr = copy_detail::MirrorUmaCpuToCpu(dstAddress, 0ull, srcAddress, 0ull, sizeInBytes);
                if (SUCCEEDED(hr)) {
                    ++self->cpuCopyMutationEpoch;
                    self->NotifyIndirectClampBarrierOrWrite(nullptr);
                }
            }
        }
    }
    if (FAILED(hr)) {
        const char* operation = rejection.operation ? rejection.operation : "CopyMemoryToMemoryX";
        char details[192]{};
        if (rejection.operation) {
            const int len = std::snprintf(details, sizeof(details), "srcToken=0x%llX dstToken=0x%llX",
                static_cast<unsigned long long>(rejection.sourceToken),
                static_cast<unsigned long long>(rejection.destinationToken));
            if (rejection.sourceEnd > rejection.sourceBegin && len > 0 &&
                static_cast<size_t>(len) < sizeof(details)) {
                std::snprintf(details + len, sizeof(details) - static_cast<size_t>(len),
                    " sourceNative=[0x%llX,0x%llX) firstGpuRange=[0x%llX,0x%llX)",
                    static_cast<unsigned long long>(rejection.sourceBegin),
                    static_cast<unsigned long long>(rejection.sourceEnd),
                    static_cast<unsigned long long>(rejection.gpuBegin),
                    static_cast<unsigned long long>(rejection.gpuEnd));
            }
        }
        if (rejectedUnregisteredXmem) {
            DescribeUnregisteredXmemCopy(self->resourceRegistry.get(), srcAddress, dstAddress, sizeInBytes,
                details, sizeof(details));
        }
        self->RecordFailure(operation, 0x1F0, _ReturnAddress(), hr, dstAddress, srcAddress, sizeInBytes, details);
    }
    copy_detail::NoteCopyMem();
    static std::atomic<UINT64> copyMemCount{0};
    UINT64 sample = 0;
    if (copy_detail::HotDebugTraceEnabled() && ShouldSampleTrace(copyMemCount, sample)) {
        pc_compat::Trace("[pc_compat] Scarlett CopyMemoryToMemoryX dst=0x%llX src=0x%llX bytes=0x%llX flags=0x%X hr=0x%08lX (sample=%llu)",
                         static_cast<unsigned long long>(dstAddress),
                         static_cast<unsigned long long>(srcAddress),
                         static_cast<unsigned long long>(sizeInBytes),
                         flags, static_cast<unsigned long>(hr),
                         static_cast<unsigned long long>(sample));
    }
}

} // namespace pc_compat::d3d12_internal
