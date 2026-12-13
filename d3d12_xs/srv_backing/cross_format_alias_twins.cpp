#include "srv_backing_formats.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../memory/scarlett_texture_readback.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../memory/scarlett_physical_budget.h"
#include "../uma_upload/uma_upload_layout.h"
#include "../view_reconcile/desc_synthesis.h"
#include "../view_reconcile/packed_hdr.h"
#include "../core/cmdlist/cmdlist_core_internal.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

namespace pc_compat::srv_backing {
namespace {

using pc_compat::SrwExclusiveGuard;
using pc_compat::SrwSharedGuard;

D3D12_RESOURCE_BARRIER AllSubresourcesTransition(
    ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

// All registered pairs are single-plane. Volume depth is not an array slice.
UINT SinglePlaneSubresourceCount(const D3D12_RESOURCE_DESC& desc) noexcept
{
    const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
    return slices * desc.MipLevels;
}

// Mixed states cannot use an ALL_SUBRESOURCES barrier with a guessed before
// state. Batch just the subresources that do not already allow a copy read.
void TransitionMixedSource(ID3D12GraphicsCommandList& list, ID3D12Resource* source,
    std::span<const D3D12_RESOURCE_STATES> states, bool restore) noexcept
{
    D3D12_RESOURCE_BARRIER barriers[32];
    UINT count = 0u;
    for (UINT sub = 0u; sub < states.size(); ++sub) {
        const auto prior = states[sub];
        if ((prior & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0) continue;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {source, sub,
            restore ? D3D12_RESOURCE_STATE_COPY_SOURCE : prior,
            restore ? prior : D3D12_RESOURCE_STATE_COPY_SOURCE};
        barriers[count++] = barrier;
        if (count == std::size(barriers)) {
            list.ResourceBarrier(count, barriers);
            count = 0u;
        }
    }
    if (count != 0u) list.ResourceBarrier(count, barriers);
}

bool CopyDescsMatch(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) noexcept
{
    return a.Dimension == b.Dimension &&
           a.Width == b.Width &&
           a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize &&
           a.MipLevels == b.MipLevels &&
           a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count &&
           a.SampleDesc.Quality == b.SampleDesc.Quality &&
           a.Layout == b.Layout &&
           a.Flags == b.Flags;
}

bool HasSinglePlane(ID3D12Device* device, DXGI_FORMAT format) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_INFO info{format, 0u};
    return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))) &&
           info.PlaneCount == 1u;
}

bool CanCopyFromState(
    const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state, bool computeList) noexcept
{
    switch (state) {
    case D3D12_RESOURCE_STATE_COPY_DEST:
        return true;
    case D3D12_RESOURCE_STATE_UNORDERED_ACCESS:
        return (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    case D3D12_RESOURCE_STATE_RENDER_TARGET:
        return !computeList && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    case D3D12_RESOURCE_STATE_RESOLVE_DEST:
        return !computeList && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    default: {
        // The remaining supported states are COMMON and combinations of
        // legacy texture read bits legal on this command-list type.
        UINT readable = D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (!computeList) readable |= D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        if ((desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0) {
            readable |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (!computeList) {
                readable |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            }
        }
        return (static_cast<UINT>(state) & ~readable) == 0u;
    }
    }
}

} // namespace

bool PackedHdrAliasHasDifferentGuestSubresource(
    const D3D12_RESOURCE_DESC& writer, const D3D12_RESOURCE_DESC& reader,
    const D3D12_SHADER_RESOURCE_VIEW_DESC& view) noexcept
{
    if (writer.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        reader.Dimension != writer.Dimension || writer.Width != reader.Width ||
        writer.Height != reader.Height || writer.DepthOrArraySize != reader.DepthOrArraySize ||
        rdna2::decodeExplicitTextureLayout(static_cast<UINT>(writer.Layout)) == XG_SWIZZLE_MODE_INVALID ||
        rdna2::decodeExplicitTextureLayout(static_cast<UINT>(reader.Layout)) == XG_SWIZZLE_MODE_INVALID ||
        writer.MipLevels == reader.MipLevels) {
        return false;
    }
    constexpr auto rgb9e5 = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    const auto isWord = [](DXGI_FORMAT fmt) noexcept {
        return fmt == DXGI_FORMAT_R32_UINT || fmt == DXGI_FORMAT_R32_TYPELESS;
    };
    const DXGI_FORMAT writeFormat = TranslateScarlettSrvFormat(writer.Format);
    const DXGI_FORMAT readFormat = TranslateScarlettSrvFormat(reader.Format);
    if (!((isWord(writeFormat) && readFormat == rgb9e5) ||
          (writeFormat == rgb9e5 && isWord(readFormat)))) {
        return false;
    }

    UINT firstMip, mipCount, firstSlice, sliceCount;
    if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY && view.Texture2DArray.PlaneSlice == 0u) {
        const auto& array = view.Texture2DArray;
        firstMip = array.MostDetailedMip;
        mipCount = array.MipLevels;
        firstSlice = array.FirstArraySlice;
        sliceCount = array.ArraySize;
    } else if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
               reader.DepthOrArraySize == 1u && view.Texture2D.PlaneSlice == 0u) {
        firstMip = view.Texture2D.MostDetailedMip;
        mipCount = view.Texture2D.MipLevels;
        firstSlice = 0u;
        sliceCount = 1u;
    } else {
        return false;
    }
    // Bound an authored all-mips view only for a known shorter reader.
    if (mipCount == UINT_MAX) {
        if (!reader.MipLevels) return false;
        mipCount = view_reconcile_detail::BoundPackedAliasAllMipCount(reader, writer.MipLevels, view);
    }
    if (!mipCount || !sliceCount ||
        firstSlice >= reader.DepthOrArraySize || sliceCount > reader.DepthOrArraySize - firstSlice) {
        return false;
    }

    ScarlettTextureLayout writeLayout{}, readLayout{};
    if (ComputeScarlettTextureLayout(writer, writeLayout) != S_OK ||
        ComputeScarlettTextureLayout(reader, readLayout) != S_OK ||
        writeLayout.swizzleMode != readLayout.swizzleMode ||
        writeLayout.xorEquation || readLayout.xorEquation ||
        writeLayout.format.bytes != 4u || readLayout.format.bytes != 4u ||
        writeLayout.format.texels != 1u || readLayout.format.texels != 1u) {
        return false;
    }
    const UINT sharedMipCount = (std::min)(writeLayout.mipLevels, readLayout.mipLevels);
    if (firstMip >= sharedMipCount || mipCount > sharedMipCount - firstMip) {
        return false;
    }
    for (UINT mip = firstMip; mip < firstMip + mipCount; ++mip) {
        const auto& w = writeLayout.mips[mip];
        const auto& r = readLayout.mips[mip];
        // In a standard subresource with the same address equation, the
        // first texel starts at its guest mip/slice base. Don't guess tail coordinates.
        if (w.inMipTail || r.inMipTail) continue;
        const size_t writeBase = w.offsetBytes + size_t(firstSlice) * writeLayout.arrayStrideBytes;
        const size_t readBase = r.offsetBytes + size_t(firstSlice) * readLayout.arrayStrideBytes;
        if (writeBase != readBase ||
            (sliceCount > 1u && writeLayout.arrayStrideBytes != readLayout.arrayStrideBytes)) {
            return true;
        }
    }
    return false;
}

void BuildTextureSrvDesc(const D3D12_RESOURCE_DESC& nativeDesc, DXGI_FORMAT fmt,
                         D3D12_SRV_DIMENSION reqDim, UINT mapping,
                         UINT reqMostDetailedMip, UINT reqMipLevels,
                         UINT reqField18, UINT reqField1C,
                         const std::byte* rawViewBuf,
                         D3D12_SHADER_RESOURCE_VIEW_DESC& outDesc,
                         DXGI_FORMAT originalDesiredFmt) noexcept
{
    outDesc = {};
    outDesc.Format = fmt;
    // R9G9B9E5 has no alpha channel on console (implicit 1.0 in any swizzle lane reading
    // component 3); remap all 4 lanes for any RGB9E5 stand-in backing (R11G11B10F/RGBA16F).
    if (originalDesiredFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        pc_compat::view_reconcile_detail::IsRgb9e5StandInResourceFormat(fmt)) {
        mapping = pc_compat::view_reconcile_detail::MapRgb9e5StandInComponents(mapping);
    }
    outDesc.Shader4ComponentMapping = mapping;

    const UINT nativeMips = nativeDesc.MipLevels ? static_cast<UINT>(nativeDesc.MipLevels) : 1u;
    const UINT nativeArray = nativeDesc.DepthOrArraySize ? static_cast<UINT>(nativeDesc.DepthOrArraySize) : 1u;
    const UINT mostDetailedMip = reqMostDetailedMip < nativeMips ? reqMostDetailedMip : 0u;
    const UINT remainingMips = nativeMips - mostDetailedMip;
    const UINT mipLevels = (reqMipLevels == UINT(-1) || reqMipLevels == 0u || reqMipLevels > remainingMips)
        ? remainingMips
        : reqMipLevels;
    const UINT planeSlice = StencilPlaneSlice(fmt);

    // Normalize view dimension against native sample count & array capacity.
    D3D12_SRV_DIMENSION dim = reqDim;
    const bool isMsaa = nativeDesc.SampleDesc.Count > 1u;
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        dim = (reqDim == D3D12_SRV_DIMENSION_TEXTURE1DARRAY)
            ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
            : D3D12_SRV_DIMENSION_TEXTURE1D;
    } else if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        dim = D3D12_SRV_DIMENSION_TEXTURE3D;
    } else {
        if (isMsaa) {
            dim = (reqDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY || reqDim == D3D12_SRV_DIMENSION_TEXTURE2DARRAY)
                ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY
                : D3D12_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            if (reqDim == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
                dim = D3D12_SRV_DIMENSION_TEXTURE2D;
            } else if (reqDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
                dim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            } else if ((reqDim == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                        reqDim == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) &&
                       (nativeArray < 6u || nativeDesc.Width != nativeDesc.Height)) {
                dim = (nativeArray > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
            }
        }
    }

    outDesc.ViewDimension = dim;
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        outDesc.Texture1D.MostDetailedMip = mostDetailedMip;
        outDesc.Texture1D.MipLevels = mipLevels;
        outDesc.Texture1D.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x18)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
        const UINT firstSlice = reqField18 < nativeArray ? reqField18 : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (reqField1C == 0u || reqField1C > maxSlices) ? maxSlices : reqField1C;
        outDesc.Texture1DArray.MostDetailedMip = mostDetailedMip;
        outDesc.Texture1DArray.MipLevels = mipLevels;
        outDesc.Texture1DArray.FirstArraySlice = firstSlice;
        outDesc.Texture1DArray.ArraySize = arraySize;
        outDesc.Texture1DArray.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x20)) : 0.0f;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        outDesc.Texture2D.MostDetailedMip = mostDetailedMip;
        outDesc.Texture2D.MipLevels = mipLevels;
        outDesc.Texture2D.PlaneSlice = planeSlice;
        outDesc.Texture2D.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x1C)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
        const UINT firstSlice = reqField18 < nativeArray ? reqField18 : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (reqField1C == 0u || reqField1C > maxSlices) ? maxSlices : reqField1C;
        outDesc.Texture2DArray.MostDetailedMip = mostDetailedMip;
        outDesc.Texture2DArray.MipLevels = mipLevels;
        outDesc.Texture2DArray.FirstArraySlice = firstSlice;
        outDesc.Texture2DArray.ArraySize = arraySize;
        outDesc.Texture2DArray.PlaneSlice = planeSlice;
        outDesc.Texture2DArray.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x24)) : 0.0f;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        outDesc.Texture2DMS.UnusedField_NothingToDefine = 0u;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
        const UINT firstSlice = reqMostDetailedMip < nativeArray ? reqMostDetailedMip : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (reqMipLevels == 0u || reqMipLevels > maxSlices) ? maxSlices : reqMipLevels;
        outDesc.Texture2DMSArray.FirstArraySlice = firstSlice;
        outDesc.Texture2DMSArray.ArraySize = arraySize;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        outDesc.Texture3D.MostDetailedMip = mostDetailedMip;
        outDesc.Texture3D.MipLevels = mipLevels;
        outDesc.Texture3D.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x18)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        outDesc.TextureCube.MostDetailedMip = mostDetailedMip;
        outDesc.TextureCube.MipLevels = mipLevels;
        outDesc.TextureCube.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x18)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
        const UINT firstFace = (reqField18 + 6u <= nativeArray) ? reqField18 : 0u;
        const UINT maxCubes = (nativeArray - firstFace) / 6u;
        const UINT numCubes = (reqField1C == 0u || reqField1C > maxCubes) ? (std::max)(1u, maxCubes) : reqField1C;
        outDesc.TextureCubeArray.MostDetailedMip = mostDetailedMip;
        outDesc.TextureCubeArray.MipLevels = mipLevels;
        outDesc.TextureCubeArray.First2DArrayFace = firstFace;
        outDesc.TextureCubeArray.NumCubes = numCubes;
        outDesc.TextureCubeArray.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x20)) : 0.0f;
        break;
    }
    default:
        break;
    }
}

CrossFormatAliasTwinRegistry& CrossFormatAliasTwinRegistry::Instance() noexcept
{
    static auto* s_inst = new CrossFormatAliasTwinRegistry();
    return *s_inst;
}

// The native twin retains this tag for as long as descriptor records and GPU
// work keep the resource alive. The tag never AddRefs its owning twin.
class CrossFormatAliasTwinRegistry::TwinLifetimeTag final
    : public pc_compat::pool_core::RefCountedIUnknownBase<TwinLifetimeTag> {
public:
    TwinLifetimeTag(CrossFormatAliasTwinRegistry& registry, ID3D12Resource* twin) noexcept
        : registry_(registry), twin_(twin) {}

    TwinEntry entry;

private:
    friend class pc_compat::pool_core::RefCountedIUnknownBase<TwinLifetimeTag>;
    ~TwinLifetimeTag() noexcept
    {
        if (entry.identity != 0ull) registry_.OnTwinDestroyed(twin_, entry);
    }

    CrossFormatAliasTwinRegistry& registry_;
    ID3D12Resource* const twin_;
};

const CrossFormatAliasTwinRegistry::CachedTwin* CrossFormatAliasTwinRegistry::FindCachedTwinLocked(
    ID3D12Device* device, ID3D12Resource* source, DXGI_FORMAT format) const noexcept
{
    const auto sourceIt = sourceToTwins_.find(source);
    if (sourceIt != sourceToTwins_.end()) {
        for (const auto& cached : sourceIt->second.cached) {
            if (cached.entry->device == device && cached.entry->twinDesc.Format == format) {
                return &cached;
            }
        }
    }
    return nullptr;
}

bool CrossFormatAliasTwinRegistry::IsTrackedTwin(const ID3D12Resource* res) const noexcept
{
    if (!MayBeTrackedTwin(res)) {
        return false;
    }
    SrwSharedGuard guard(lock_);
    return twinToEntry_.find(res) != twinToEntry_.end();
}

bool CrossFormatAliasTwinRegistry::IsTrackedSource(const ID3D12Resource* res) const noexcept
{
    if (!MayBeTrackedSource(res)) {
        return false;
    }
    SrwSharedGuard guard(lock_);
    const auto it = sourceToTwins_.find(res);
    return it != sourceToTwins_.end() && !it->second.live.empty();
}

CrossFormatAliasTwinStats CrossFormatAliasTwinRegistry::GetStats() const noexcept
{
    CrossFormatAliasTwinStats s{};
    s.created = aliasTwinCreated_.load(std::memory_order_relaxed);
    s.copied = aliasTwinCopied_.load(std::memory_order_relaxed);
    s.skippedClean = aliasTwinSkippedClean_.load(std::memory_order_relaxed);
    s.skippedUnsupported = aliasTwinSkippedUnsupported_.load(std::memory_order_relaxed);
    SrwSharedGuard guard(lock_);
    s.pairSampleCount = pairSampleCount_;
    for (UINT32 i = 0u; i < pairSampleCount_ && i < s.pairSamples.size(); ++i) {
        s.pairSamples[i] = pairSamples_[i];
    }
    return s;
}

bool CrossFormatAliasTwinRegistry::GetOrCreateTwin(
    ID3D12Device* device,
    ID3D12Resource* srcNative,
    const D3D12_RESOURCE_DESC& srcDesc,
    DXGI_FORMAT desiredFmt,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outTwin,
    D3D12_RESOURCE_DESC& outTwinDesc) noexcept
{
    outTwin.Reset();
    outTwinDesc = {};
    if (!device || !srcNative || desiredFmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
        srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        return false;
    }
    if (srcDesc.SampleDesc.Count != 1u || srcDesc.SampleDesc.Quality != 0u ||
        srcDesc.Width == 0ull || srcDesc.Height == 0u ||
        srcDesc.DepthOrArraySize == 0u || srcDesc.MipLevels == 0u ||
        (srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
        !NeedsCrossFormatGpuAliasTwin(srcDesc.Format, desiredFmt, srcDesc.Format, 1u, true)) {
        return false;
    }
    {
        SrwSharedGuard guard(lock_);
        if (const auto* cached = FindCachedTwinLocked(device, srcNative, desiredFmt)) {
            if (!CopyDescsMatch(cached->entry->srcDesc, srcDesc)) {
                return false;
            }
            outTwin = cached->resource;
            outTwinDesc = cached->entry->twinDesc;
            return true;
        }
    }

    // Only the native resource defines the dimensions and layout copied below.
    // A stale planned/title descriptor must not publish a twin for another shape.
    if (!CopyDescsMatch(srcNative->GetDesc(), srcDesc)) {
        return false;
    }
    D3D12_HEAP_PROPERTIES srcHeap{};
    if (SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
        (srcHeap.Type == D3D12_HEAP_TYPE_UPLOAD || srcHeap.Type == D3D12_HEAP_TYPE_READBACK)) {
        return false;
    }

    // Prefer bit-exact unsigned integer footprint formats for typeless sources
    // (e.g. R32_TYPELESS -> R32_UINT instead of R32_FLOAT) so packed R9G9B9E5
    // bit patterns whose upper bits resemble float sNaNs are copied verbatim.
    auto selectBitExactTypelessCopyFmt = [](DXGI_FORMAT fmt) noexcept -> DXGI_FORMAT {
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
        default:                                  return DefaultTypedSrvForTypeless(fmt);
        }
    };
    const DXGI_FORMAT srcCopyFmt = IsTypelessFormat(srcDesc.Format)
        ? selectBitExactTypelessCopyFmt(srcDesc.Format)
        : srcDesc.Format;
    const auto makeCopyDesc = [&](DXGI_FORMAT fmt) noexcept {
        D3D12_RESOURCE_DESC d = srcDesc;
        d.Alignment = 0ull;
        d.Format = fmt;
        d.SampleDesc = {1u, 0u};
        d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        return d;
    };
    const D3D12_RESOURCE_DESC twinDesc = makeCopyDesc(desiredFmt);
    const bool useDirectCopy = view_reconcile_detail::IsDirectTextureCopyPackedHdrPair(
        srcDesc.Format, desiredFmt);
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> srcFootprints, footprints;
    UINT64 totalBytes = 0ull;
    // A whole-resource packed HDR reinterpret uses no staging allocation. A
    // footprint count/byte cap here would incorrectly reject large light atlases.
    if (!useDirectCopy) {
        if (srcCopyFmt == DXGI_FORMAT_UNKNOWN || IsTypelessFormat(srcCopyFmt) ||
            !HasSinglePlane(device, srcDesc.Format) ||
            (srcCopyFmt != srcDesc.Format && !HasSinglePlane(device, srcCopyFmt)) ||
            !HasSinglePlane(device, desiredFmt)) {
            return false;
        }
        const UINT totalSubresources = SinglePlaneSubresourceCount(srcDesc);
        if (totalSubresources > kMaxSubresources) {
            return false;
        }
        const D3D12_RESOURCE_DESC srcCopyDesc = makeCopyDesc(srcCopyFmt);

        try {
            srcFootprints.resize(totalSubresources);
            footprints.resize(totalSubresources);
        } catch (...) {
            return false;
        }
        UINT64 srcTotalBytes = 0ull;
        device->GetCopyableFootprints(
            &srcCopyDesc, 0u, totalSubresources, 0ull, srcFootprints.data(), nullptr, nullptr, &srcTotalBytes);
        device->GetCopyableFootprints(
            &twinDesc, 0u, totalSubresources, 0ull, footprints.data(), nullptr, nullptr, &totalBytes);
        if (totalBytes == 0ull || totalBytes == UINT64_MAX || totalBytes > kMaxStagingBytes ||
            srcTotalBytes != totalBytes) {
            return false;
        }
        for (UINT sub = 0u; sub < totalSubresources; ++sub) {
            const auto& a = srcFootprints[sub];
            const auto& b = footprints[sub];
            if (a.Offset != b.Offset || a.Footprint.Format != srcCopyFmt || b.Footprint.Format != desiredFmt ||
                a.Footprint.Width != b.Footprint.Width || a.Footprint.Height != b.Footprint.Height ||
                a.Footprint.Depth != b.Footprint.Depth || a.Footprint.RowPitch != b.Footprint.RowPitch) {
                return false;
            }
        }
    }
    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    Microsoft::WRL::ComPtr<ID3D12Resource> createdTwin;
    if (FAILED(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(createdTwin.GetAddressOf()))) || !createdTwin) {
        return false;
    }

    constexpr GUID lifetimeTagGuid{0x6b340575, 0x8d33, 0x4e91, {0x83, 0x58, 0x58, 0x0c, 0x7a, 0x22, 0xaf, 0x91}};
    Microsoft::WRL::ComPtr<TwinLifetimeTag> lifetime;
    lifetime.Attach(new (std::nothrow) TwinLifetimeTag(*this, createdTwin.Get()));
    if (!lifetime || FAILED(createdTwin->SetPrivateDataInterface(lifetimeTagGuid, lifetime.Get()))) return false;
    auto& entry = lifetime->entry;
    entry.device = device;
    entry.sourceNative = srcNative;
    entry.srcDesc = srcDesc;
    entry.twinDesc = createdTwin->GetDesc();
    entry.totalStagingBytes = totalBytes;
    entry.useDirectTextureCopy = useDirectCopy;
    entry.sourceFootprints = std::move(srcFootprints);
    entry.twinFootprints = std::move(footprints);
    const D3D12_RESOURCE_ALLOCATION_INFO twinAllocInfo = device->GetResourceAllocationInfo(0u, 1u, &entry.twinDesc);
    const UINT64 twinL1Bytes = (twinAllocInfo.SizeInBytes != 0ull && twinAllocInfo.SizeInBytes != UINT64_MAX)
        ? twinAllocInfo.SizeInBytes : totalBytes;

    SrwExclusiveGuard guard(lock_);
    if (const auto* cached = FindCachedTwinLocked(device, srcNative, desiredFmt)) {
        if (!CopyDescsMatch(cached->entry->srcDesc, srcDesc)) return false;
        outTwin = cached->resource;
        outTwinDesc = cached->entry->twinDesc;
        return true;
    }
    ID3D12Resource* const twinResource = createdTwin.Get();
    auto& tracker = GpuWrittenResourceTracker::Instance();
    const bool firstTwin = sourceToTwins_.find(srcNative) == sourceToTwins_.end();
    if (firstTwin && !tracker.RegisterAliasSource(srcNative)) return false;
    try {
        auto& group = sourceToTwins_[srcNative];
        twinToEntry_.emplace(twinResource, &entry);
        group.live.push_back(&entry);
        group.cached.push_back(CachedTwin{&entry, createdTwin});
    } catch (...) {
        twinToEntry_.erase(twinResource);
        if (const auto sourceIt = sourceToTwins_.find(srcNative); sourceIt != sourceToTwins_.end()) {
            auto& live = sourceIt->second.live;
            if (!live.empty() && live.back() == &entry) live.pop_back();
            if (live.empty()) sourceToTwins_.erase(sourceIt);
        }
        if (firstTwin) tracker.UnregisterAliasSource(srcNative);
        return false;
    }
    entry.cacheOwned = true;
    entry.chargeOwner = PhysicalMemoryAccount::GetPrimaryAccount();
    if (entry.chargeOwner && twinL1Bytes > 0ull) {
        entry.chargeOwner->RecordInternalL1Alloc(twinL1Bytes);
        entry.accountedTwinL1Bytes = twinL1Bytes;
    }
    twinBloomMask_.fetch_or(PointerBloomBits(twinResource), std::memory_order_release);
    sourceBloomMask_.fetch_or(PointerBloomBits(srcNative), std::memory_order_release);
    entry.identity = creationEpoch_.fetch_add(1ull, std::memory_order_release) + 1ull;
    aliasTwinCreated_.fetch_add(1ull, std::memory_order_relaxed);

    const UINT32 sf = static_cast<UINT32>(srcCopyFmt), df = static_cast<UINT32>(desiredFmt);
    const UINT32 sw = static_cast<UINT32>((std::min)(srcDesc.Width, UINT64{UINT32_MAX})), sh = srcDesc.Height;
    bool recordedPair = false;
    for (UINT32 pi = 0u; pi < pairSampleCount_; ++pi) {
        auto& pair = pairSamples_[pi];
        if (pair.srcFmt == sf && pair.dstFmt == df && pair.width == sw && pair.height == sh) {
            ++pair.count;
            recordedPair = true;
            break;
        }
    }
    if (!recordedPair && pairSampleCount_ < pairSamples_.size()) {
        pairSamples_[pairSampleCount_++] = CrossFormatAliasTwinPairSample{sf, df, sw, sh, 1u};
    }
    outTwin = std::move(createdTwin);
    outTwinDesc = entry.twinDesc;
    return true;
}

void CrossFormatAliasTwinRegistry::OnSourceDestroyed(ID3D12Resource* srcNative) noexcept
{
    if (!MayBeTrackedSource(srcNative)) {
        return;
    }
    std::vector<CachedTwin> released;
    {
        SrwExclusiveGuard guard(lock_);
        const auto it = sourceToTwins_.find(srcNative);
        if (it != sourceToTwins_.end()) {
            for (auto& cached : it->second.cached) {
                cached.entry->cacheOwned = false;
            }
            released.swap(it->second.cached);
        }
    }
    // Releasing the cache may invoke OnTwinDestroyed synchronously.
}

void CrossFormatAliasTwinRegistry::OnTwinDestroyed(
    const ID3D12Resource* twin, const TwinEntry& entry) noexcept
{
    const UINT64 totalTrackedL1 = entry.accountedTwinL1Bytes +
        entry.accountedStagingDirectL1Bytes.load(std::memory_order_acquire) +
        entry.accountedStagingComputeL1Bytes.load(std::memory_order_acquire);
    if (totalTrackedL1 > 0ull && entry.chargeOwner) {
        entry.chargeOwner->RecordInternalL1Free(totalTrackedL1);
    }
    SrwExclusiveGuard guard(lock_);
    twinToEntry_.erase(twin);
    const auto sourceIt = sourceToTwins_.find(entry.sourceNative.Get());
    if (sourceIt != sourceToTwins_.end()) {
        auto& live = sourceIt->second.live;
        std::erase(live, &entry);
        if (live.empty()) {
            GpuWrittenResourceTracker::Instance().UnregisterAliasSource(entry.sourceNative.Get());
            sourceToTwins_.erase(sourceIt);
        }
    }
    if (twinToEntry_.empty()) {
        twinBloomMask_.store(0ull, std::memory_order_release);
        sourceBloomMask_.store(0ull, std::memory_order_release);
    }
    // Stale bloom hits while other entries live go through the exact maps.
    creationEpoch_.fetch_add(1ull, std::memory_order_release);
}

void CrossFormatAliasTwinRegistry::MarkSourceWritten(ID3D12Resource* srcNative) noexcept
{
    if (IsTrackedSource(srcNative)) {
        GpuWrittenResourceTracker::Instance().AdvanceWriteEpoch(srcNative);
    }
}

void CrossFormatAliasTwinRegistry::MarkAllActiveSourcesWritten() noexcept
{
    if (HasActiveTwins()) {
        GpuWrittenResourceTracker::Instance().InvalidateUnknownWrites();
    }
    MappedTextureReadbackHub::NoteUnknownTextureUavWrite();
}

void CrossFormatAliasTwinRegistry::OnCommandListClosing(
    ID3D12GraphicsCommandList* desktopList, UINT64 recGen) noexcept
{
    if (!desktopList) {
        return;
    }
    auto& shard = listShards_[MixPointerHash(desktopList) & (kListShardCount - 1u)];
    SrwExclusiveGuard guard(shard.lock);
    const auto it = shard.lists.find(desktopList);
    if (it != shard.lists.end() && it->second.recGen == recGen) {
        shard.lists.erase(it);
    }
}

UINT CrossFormatAliasTwinRegistry::SyncBoundTwins(
    ID3D12Device* expectedDevice,
    ID3D12GraphicsCommandList* desktopList,
    UINT64 recGen,
    ID3D12Resource* const* boundTwinResources,
    UINT boundTwinCount,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outTransferResources,
    ID3D12Resource* const* excludedResources,
    UINT excludedCount,
    StateLookupFn stateLookupFn,
    void* stateLookupCtx,
    RetainExtraFn retainExtraFn,
    void* retainExtraCtx,
    bool predicated) noexcept
{
    if (!boundTwinResources || boundTwinCount == 0u) {
        return 0u;
    }
    return SyncTwins(
        expectedDevice, desktopList, recGen, {boundTwinResources, boundTwinCount},
        outTransferResources, excludedResources, excludedCount,
        stateLookupFn, stateLookupCtx, retainExtraFn, retainExtraCtx, predicated);
}

UINT CrossFormatAliasTwinRegistry::SyncTwins(
    ID3D12Device* expectedDevice,
    ID3D12GraphicsCommandList* desktopList,
    UINT64 recGen,
    std::span<ID3D12Resource* const> rawTwins,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outTransferResources,
    ID3D12Resource* const* excludedResources,
    UINT excludedCount,
    StateLookupFn stateLookupFn,
    void* stateLookupCtx,
    RetainExtraFn retainExtraFn,
    void* retainExtraCtx,
    bool predicated) noexcept
{
    const size_t boundTwinCount = rawTwins.size();
    if (!desktopList || boundTwinCount == 0u || boundTwinCount > UINT_MAX || !HasActiveTwins()) {
        return 0u;
    }
    const D3D12_COMMAND_LIST_TYPE listType = desktopList->GetType();
    const bool isComputeList = listType == D3D12_COMMAND_LIST_TYPE_COMPUTE;
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT && !isComputeList) {
        // Copy, bundle, and video lists do not support this graphics/compute sync path.
        return 0u;
    }

    auto& shard = listShards_[MixPointerHash(desktopList) & (kListShardCount - 1u)];
    OpenListSyncState* listState = nullptr;
    {
        SrwSharedGuard guard(shard.lock);
        const auto it = shard.lists.find(desktopList);
        if (it != shard.lists.end() && it->second.recGen == recGen) {
            listState = &it->second;
        }
    }
    // A shard rehash preserves element addresses. Recording and closing a
    // given native command list are serialized by its owner.
    Microsoft::WRL::ComPtr<ID3D12Device> deviceHold;
    ID3D12Device* device = expectedDevice;
    UINT64 skippedClean = 0ull;
    UINT64 skippedUnsupported = 0ull;
    UINT copiedCount = 0u;
    for (size_t i = 0u; i < boundTwinCount; ++i) {
        ID3D12Resource* const twin = rawTwins[i];
        if (!MayBeTrackedTwin(twin)) {
            continue;
        }

        TwinEntry* entry;
        bool cacheOwned;
        Microsoft::WRL::ComPtr<ID3D12Resource> twinHold;
        {
            SrwSharedGuard guard(lock_);
            const auto it = twinToEntry_.find(twin);
            if (it == twinToEntry_.end()) {
                continue;
            }
            entry = it->second;
            cacheOwned = entry->cacheOwned;
            if (!cacheOwned) {
                ++skippedUnsupported;
                continue;
            }
            // Acquire an active cache reference under the same lock that
            // retires it.
            twinHold = twin;
        }
        if (!device) {
            if (FAILED(desktopList->GetDevice(IID_PPV_ARGS(deviceHold.GetAddressOf())))) {
                break;
            }
            device = deviceHold.Get();
        }
        if (entry->device != device) {
            ++skippedUnsupported;
            continue;
        }

        ID3D12Resource* const source = entry->sourceNative.Get();
        // Read once for both the clean test and the recorded copy. A newer
        // write remains dirty. Detached twins bypass the recording cache.
        const UINT64 targetEpoch = GpuWrittenResourceTracker::Instance().QueryAliasWriteEpoch(source);
        if (cacheOwned && listState) {
            const auto record = listState->synced.find(twin);
            if (record != listState->synced.end() && record->second.identity == entry->identity &&
                record->second.syncedEpoch == targetEpoch) {
                ++skippedClean;
                continue;
            }
        }
        // A gfx attachment can have pending output transitions. Compute can
        // still copy a source before dispatch when it is an upcoming UAV.
        if (stateLookupFn && excludedResources && excludedCount > 0u &&
            std::find(excludedResources, excludedResources + excludedCount, source) !=
                excludedResources + excludedCount) {
            ++skippedUnsupported;
            continue;
        }

        std::span<const D3D12_RESOURCE_STATES> subresources;
        const D3D12_RESOURCE_STATES sourceState = stateLookupFn
            ? stateLookupFn(stateLookupCtx, source, subresources)
            : D3D12_RESOURCE_STATE_COMMON;
        bool hasCommon = sourceState == D3D12_RESOURCE_STATE_COMMON;
        if (subresources.empty()) {
            if (!CanCopyFromState(entry->srcDesc, sourceState, isComputeList)) {
                ++skippedUnsupported;
                continue;
            }
        } else {
            // Validate the entire source before recording anything. A partial or
            // queue-incompatible vector must not alter state or mark the twin clean.
            hasCommon = false;
            if (subresources.size() != SinglePlaneSubresourceCount(entry->srcDesc) ||
                !std::all_of(subresources.begin(), subresources.end(), [&](auto state) noexcept {
                    hasCommon |= state == D3D12_RESOURCE_STATE_COMMON;
                    return CanCopyFromState(entry->srcDesc, state, isComputeList);
                })) {
                ++skippedUnsupported;
                continue;
            }
        }

        const auto makeSubLoc = [](ID3D12Resource* res, UINT sub) noexcept {
            D3D12_TEXTURE_COPY_LOCATION loc{};
            loc.pResource = res;
            loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            loc.SubresourceIndex = sub;
            return loc;
        };
        const auto makeFpLoc = [](ID3D12Resource* res, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) noexcept {
            D3D12_TEXTURE_COPY_LOCATION loc{};
            loc.pResource = res;
            loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            loc.PlacedFootprint = fp;
            return loc;
        };
        const auto emitSourceUavFlushAndBegin = [&](ID3D12Resource* copyDst) noexcept -> bool {
            if ((entry->srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                hasCommon) {
                D3D12_RESOURCE_BARRIER uavFlush{};
                uavFlush.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uavFlush.UAV.pResource = source;
                desktopList->ResourceBarrier(1u, &uavFlush);
            }
            const bool transitionSource = subresources.empty() && (sourceState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
            D3D12_RESOURCE_BARRIER begin[2]{
                AllSubresourcesTransition(copyDst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
            if (transitionSource) {
                begin[1] = AllSubresourcesTransition(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            }
            desktopList->ResourceBarrier(transitionSource ? 2u : 1u, begin);
            if (!subresources.empty()) TransitionMixedSource(*desktopList, source, subresources, false);
            return transitionSource;
        };
        if (entry->useDirectTextureCopy) {
            // D3D12 CopyResource documents this exact 1:1 reinterpret pair:
            // every mip/slice is copied without converting the packed light bits.
            if (outTransferResources &&
                (!pc_compat::d3d12_internal::cmdlist_core_detail::RetainTransferResourceDedup(*outTransferResources, entry->sourceNative.Get()) ||
                 !pc_compat::d3d12_internal::cmdlist_core_detail::RetainTransferResourceDedup(*outTransferResources, twinHold.Get()))) {
                continue;
            }
            if (retainExtraFn) {
                retainExtraFn(retainExtraCtx, source);
                retainExtraFn(retainExtraCtx, twin);
            }
            const bool transitionSource = emitSourceUavFlushAndBegin(twin);
            desktopList->CopyResource(twin, source);
            D3D12_RESOURCE_BARRIER end[2]{
                AllSubresourcesTransition(twin, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)};
            if (transitionSource) {
                end[1] = AllSubresourcesTransition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);
            }
            desktopList->ResourceBarrier(transitionSource ? 2u : 1u, end);
        } else {
            // Separate staging buffers prevent the direct and compute lanes from
            // sharing staging storage. Submission owns ordering of shared textures.
            auto& stagingReady = isComputeList ? entry->stagingReadyCompute : entry->stagingReadyDirect;
            auto& stagingBuffer = isComputeList ? entry->stagingBufferCompute : entry->stagingBufferDirect;
            auto& stagingBytesAcc = isComputeList
                ? entry->accountedStagingComputeL1Bytes
                : entry->accountedStagingDirectL1Bytes;
            if (!stagingReady.load(std::memory_order_acquire)) {
                SrwExclusiveGuard guard(entry->stagingInitLock);
                if (!stagingBuffer) {
                    const D3D12_HEAP_PROPERTIES defaultHeap{
                        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    const D3D12_RESOURCE_DESC desc{
                        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, entry->totalStagingBytes, 1u, 1u, 1u,
                        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                        D3D12_RESOURCE_FLAG_NONE};
                    if (SUCCEEDED(device->CreateCommittedResource(
                            &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                            D3D12_RESOURCE_STATE_COMMON, nullptr,
                            IID_PPV_ARGS(stagingBuffer.GetAddressOf()))) && stagingBuffer) {
                        if (entry->chargeOwner && entry->totalStagingBytes > 0ull) {
                            entry->chargeOwner->RecordInternalL1Alloc(entry->totalStagingBytes);
                            stagingBytesAcc.store(entry->totalStagingBytes, std::memory_order_release);
                        }
                        stagingReady.store(true, std::memory_order_release);
                    }
                }
            }
            if (!stagingReady.load(std::memory_order_acquire)) {
                continue;
            }
            ID3D12Resource* const staging = stagingBuffer.Get();
            if (outTransferResources &&
                (!pc_compat::d3d12_internal::cmdlist_core_detail::RetainTransferResourceDedup(*outTransferResources, entry->sourceNative.Get()) ||
                 !pc_compat::d3d12_internal::cmdlist_core_detail::RetainTransferResourceDedup(*outTransferResources, twinHold.Get()) ||
                 !pc_compat::d3d12_internal::cmdlist_core_detail::RetainTransferResourceDedup(*outTransferResources, stagingBuffer.Get()))) {
                continue;
            }
            if (retainExtraFn) {
                retainExtraFn(retainExtraCtx, source);
                retainExtraFn(retainExtraCtx, twin);
                retainExtraFn(retainExtraCtx, staging);
            }

            const UINT subresourceCount = static_cast<UINT>(entry->sourceFootprints.size());
            const bool transitionSource = emitSourceUavFlushAndBegin(staging);
            for (UINT sub = 0u; sub < subresourceCount; ++sub) {
                const auto src = makeSubLoc(source, sub);
                const auto dst = makeFpLoc(staging, entry->sourceFootprints[sub]);
                desktopList->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
            }

            D3D12_RESOURCE_BARRIER between[3]{
                AllSubresourcesTransition(staging, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE),
                AllSubresourcesTransition(twin, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
            if (transitionSource) {
                between[2] = AllSubresourcesTransition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);
            }
            desktopList->ResourceBarrier(transitionSource ? 3u : 2u, between);

            for (UINT sub = 0u; sub < subresourceCount; ++sub) {
                const auto src = makeFpLoc(staging, entry->twinFootprints[sub]);
                const auto dst = makeSubLoc(twin, sub);
                desktopList->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
            }

            // Twin readers implicitly promote from COMMON. Restore both internal
            // resources to COMMON for the next sync, including on another list.
            const D3D12_RESOURCE_BARRIER end[]{
                AllSubresourcesTransition(twin, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON),
                AllSubresourcesTransition(staging, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON)};
            desktopList->ResourceBarrier(2u, end);
        }
        if (!subresources.empty()) TransitionMixedSource(*desktopList, source, subresources, true);
        ++copiedCount;

        // A predicated copy may be skipped at GPU execution while the title
        // predicate is false. Journaling it as synced would let a later
        // unpredicated draw read a twin that was never updated, so only
        // unpredicated copies enter the clean journal.
        try {
            if (!predicated) {
                if (!listState) {
                    SrwExclusiveGuard guard(shard.lock);
                    auto& state = shard.lists.try_emplace(desktopList).first->second;
                    if (state.recGen != recGen) {
                        state.synced.clear();
                        state.recGen = recGen;
                    }
                    listState = &state;
                }
                listState->synced.insert_or_assign(twin, SyncedTwinRecord{entry->identity, targetEpoch});
            }
        } catch (...) {
            // Recording succeeded. Without a cache entry, the next use will
            // conservatively record another copy.
        }
    }

    if (skippedClean > 0ull) {
        aliasTwinSkippedClean_.fetch_add(skippedClean, std::memory_order_relaxed);
    }
    if (skippedUnsupported > 0ull) {
        aliasTwinSkippedUnsupported_.fetch_add(skippedUnsupported, std::memory_order_relaxed);
    }
    if (copiedCount > 0u) {
        aliasTwinCopied_.fetch_add(copiedCount, std::memory_order_relaxed);
    }
    return copiedCount;
}

} // namespace pc_compat::srv_backing
