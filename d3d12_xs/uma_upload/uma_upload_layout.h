#pragma once

#include "../../common/rdna2/layout_core.h"

#include <d3d12.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace pc_compat {

static_assert(static_cast<UINT>(D3D12_RESOURCE_DIMENSION_UNKNOWN) == static_cast<UINT>(XG_RESOURCE_DIMENSION_UNKNOWN));
static_assert(static_cast<UINT>(D3D12_RESOURCE_DIMENSION_BUFFER) == static_cast<UINT>(XG_RESOURCE_DIMENSION_BUFFER));
static_assert(static_cast<UINT>(D3D12_RESOURCE_DIMENSION_TEXTURE1D) == static_cast<UINT>(XG_RESOURCE_DIMENSION_TEXTURE1D));
static_assert(static_cast<UINT>(D3D12_RESOURCE_DIMENSION_TEXTURE2D) == static_cast<UINT>(XG_RESOURCE_DIMENSION_TEXTURE2D));
static_assert(static_cast<UINT>(D3D12_RESOURCE_DIMENSION_TEXTURE3D) == static_cast<UINT>(XG_RESOURCE_DIMENSION_TEXTURE3D));

inline constexpr XG_RESOURCE_DIMENSION ToXgResourceDimension(D3D12_RESOURCE_DIMENSION dim) noexcept
{
    switch (dim) {
    case D3D12_RESOURCE_DIMENSION_BUFFER:    return XG_RESOURCE_DIMENSION_BUFFER;
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D: return XG_RESOURCE_DIMENSION_TEXTURE1D;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D: return XG_RESOURCE_DIMENSION_TEXTURE2D;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D: return XG_RESOURCE_DIMENSION_TEXTURE3D;
    default:                                 return XG_RESOURCE_DIMENSION_UNKNOWN;
    }
}

// Describe the actual guest payload. Explicit swizzles retain their address
// equation even when the allocator reserves a larger placement footprint.
inline constexpr XG_SWIZZLE_MODE ResolveScarlettSwizzleMode(
    const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
        (desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN ||
         desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)) {
        // These 1D descriptors are linear in the GDKX 261000 oracle.
        return XG_SWIZZLE_MODE_LINEAR;
    }
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
        desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE) {
        return XG_SWIZZLE_MODE_64KB_S;
    }
    if (desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        return rdna2::decodeExplicitTextureLayout(static_cast<UINT>(desc.Layout));
    }
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        return XG_SWIZZLE_MODE_LINEAR;
    }
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u) {
        return XG_SWIZZLE_MODE_64KB_Z_X;
    }
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0u) {
        return XG_SWIZZLE_MODE_64KB_R_X;
    }
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u) {
        // UAV volumes choose a layout for new GPU writes. Non-writable
        // UNKNOWN volumes may carry pre-tiled 4 KiB archive bytes.
        XG_RESOURCE_DESC volume{};
        volume.Dimension = XG_RESOURCE_DIMENSION_TEXTURE3D;
        volume.Width = desc.Width;
        volume.Height = desc.Height;
        volume.ArraySize = desc.DepthOrArraySize;
        volume.Format = desc.Format;
        volume.SampleCount = desc.SampleDesc.Count ? desc.SampleDesc.Count : 1u;
        if (rdna2::suggestXgSwizzle(volume, rdna2::describe(desc.Format)) == XG_SWIZZLE_MODE_64KB_S) {
            return XG_SWIZZLE_MODE_64KB_S;
        }
    }
    return XG_SWIZZLE_MODE_4KB_S;
}

namespace uma_upload_detail {

inline constexpr bool IsDepthOrMultiPlaneFormat(DXGI_FORMAT format) noexcept
{
    return rdna2::isDepthOrMultiPlaneFormat(format);
}

inline constexpr D3D12_HEAP_PROPERTIES UploadHeapProperties() noexcept
{
    return {D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
}

inline bool IsB4G4R4A4Expansion(DXGI_FORMAT scarlettFormat, DXGI_FORMAT nativeFormat) noexcept
{
    return scarlettFormat == DXGI_FORMAT_B4G4R4A4_UNORM &&
           (nativeFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
            nativeFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
            nativeFormat == DXGI_FORMAT_R8G8B8A8_TYPELESS);
}

inline rdna2::LayoutStatus ResolveTexturePlan(
    const D3D12_RESOURCE_DESC& scarlettDesc, bool allowMetadataOnly,
    rdna2::ValidatedTextureExtents& extents, rdna2::Format& format, rdna2::SwizzlePlan& swizzlePlan) noexcept
{
    const XG_RESOURCE_DIMENSION xgDim = ToXgResourceDimension(scarlettDesc.Dimension);
    if ((scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        IsDepthOrMultiPlaneFormat(scarlettDesc.Format)) {
        return rdna2::LayoutStatus::UnsupportedDepthOrMultiPlane;
    }

    const rdna2::LayoutStatus extStatus = rdna2::validateTextureExtents(
        xgDim, scarlettDesc.Width, scarlettDesc.Height,
        static_cast<UINT>(scarlettDesc.DepthOrArraySize),
        static_cast<UINT>(scarlettDesc.MipLevels),
        scarlettDesc.SampleDesc.Count, scarlettDesc.SampleDesc.Quality,
        /*allowZeroSampleCount=*/true, extents);
    if (extStatus != rdna2::LayoutStatus::Ok) {
        return extStatus;
    }

    format = rdna2::describe(scarlettDesc.Format);
    if (!rdna2::isValidElementBytes(format.bytes) || format.texels == 0u) {
        return rdna2::LayoutStatus::UnsupportedFormat;
    }

    return rdna2::resolveSwizzlePlan(xgDim, ResolveScarlettSwizzleMode(scarlettDesc),
        format.bytes, allowMetadataOnly, swizzlePlan);
}

} // namespace uma_upload_detail

struct ScarlettMipLayout {
    size_t offsetBytes = 0u;
    size_t slice2DSizeBytes = 0u;
    size_t sizeBytes = 0u;
    UINT widthElements = 0u;
    UINT heightElements = 0u;
    UINT pitchElements = 0u;
    UINT paddedHeightElements = 0u;
    UINT rowPitchBytes = 0u;
    UINT realDepth = 1u;
    UINT paddedDepth = 1u;
    bool inMipTail = false;
    UINT tailX = 0u;
    UINT tailY = 0u;
};

// Physical segments belonging to a single subresource. Gaps between segments
// contain other mips; packed staging excludes those gaps.
struct ScarlettSubresourceStorage {
    UINT count = 0u;
    size_t segmentBytes = 0u;
    size_t strideBytes = 0u;

    size_t PackedBytes() const noexcept {
        return count && segmentBytes <= SIZE_MAX / count ? segmentBytes * count : 0u;
    }
    size_t SpanBytes() const noexcept {
        if (!count || !segmentBytes || strideBytes < segmentBytes ||
            (count > 1u && strideBytes > (SIZE_MAX - segmentBytes) / (count - 1u))) return 0u;
        return (count - 1u) * strideBytes + segmentBytes;
    }
};

struct ScarlettTextureLayout {
    D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    XG_SWIZZLE_MODE swizzleMode = XG_SWIZZLE_MODE_LINEAR;
    rdna2::Format format{};
    const rdna2::Pattern* pattern2d = nullptr;
    const rdna2::Pattern3D* pattern3d = nullptr;
    // Geometry is independent of the GF(2) byte-address equation.
    const rdna2::XorEquation* xorEquation = nullptr;
    UINT width = 0u;
    UINT height = 0u;
    UINT slices = 1u;
    UINT mipLevels = 0u;
    UINT firstTailMip = 0u;
    UINT baseAlignmentBytes = 0u;
    bool volume = false;
    size_t arrayStrideBytes = 0u;
    size_t totalSizeBytes = 0u;
    std::array<ScarlettMipLayout, XG_MAX_MIPS> mips{};

    // A linear volume stores a full mip chain per depth slice, like XG.
    size_t LinearDepthStrideBytes(const ScarlettMipLayout& mip) const noexcept {
        return volume ? arrayStrideBytes : mip.slice2DSizeBytes;
    }
    // Transfer only through the last active row of each depth slice. The
    // intervening mip chains are not part of this subresource's payload.
    ScarlettSubresourceStorage LinearTransferStorage(const ScarlettMipLayout& mip) const noexcept {
        const UINT depth = volume ? mip.realDepth : 1u;
        if (!depth || !mip.heightElements || !mip.widthElements || !format.bytes ||
            !mip.rowPitchBytes || size_t(mip.heightElements - 1u) > SIZE_MAX / mip.rowPitchBytes ||
            size_t(mip.widthElements) > SIZE_MAX / format.bytes) return {};
        const size_t rowSpan = size_t(mip.heightElements - 1u) * mip.rowPitchBytes;
        const size_t rowBytes = size_t(mip.widthElements) * format.bytes;
        if (rowBytes > mip.rowPitchBytes || rowBytes > SIZE_MAX - rowSpan) return {};
        const size_t bytes = rowSpan + rowBytes;
        if (bytes > mip.slice2DSizeBytes) return {};
        return {depth, bytes, depth > 1u ? LinearDepthStrideBytes(mip) : bytes};
    }
    size_t LinearReadBytes(const ScarlettMipLayout& mip) const noexcept {
        return LinearTransferStorage(mip).SpanBytes();
    }
    // Shared payload ranges for upload, probing, zero scanning and hashing.
    // Allocation/residency callers deliberately retain SubresourceStorage.
    ScarlettSubresourceStorage TransferStorage(const ScarlettMipLayout& mip) const noexcept {
        return pattern2d || pattern3d ? SubresourceStorage(mip) : LinearTransferStorage(mip);
    }
    ScarlettSubresourceStorage SubresourceStorage(const ScarlettMipLayout& mip) const noexcept {
        const UINT slabDepth = volume && pattern3d ? pattern3d->depth() : 1u;
        if (!slabDepth || mip.slice2DSizeBytes > SIZE_MAX / slabDepth) return {};
        const UINT count = volume ? (mip.realDepth + slabDepth - 1u) / slabDepth : 1u;
        const size_t bytes = mip.slice2DSizeBytes * slabDepth;
        return {count, bytes, count > 1u ? arrayStrideBytes : bytes};
    }
    // The enclosing source window includes gaps, unlike the packed allocation.
    size_t SubresourceBytes(const ScarlettMipLayout& mip) const noexcept {
        return SubresourceStorage(mip).SpanBytes();
    }
    size_t Mip0Bytes() const noexcept {
        return mipLevels ? SubresourceBytes(mips[0]) : 0u;
    }
    // Preserve SRV backing's minimum-residency policy. This is a probe
    // budget, not a promise that every 3D slab is physically contiguous.
    size_t MinResidentBytes() const noexcept {
        if (!mipLevels) return 0u;
        if (mipLevels == 1u) return Mip0Bytes();
        if (!pattern2d && !pattern3d)
            return volume ? Mip0Bytes() : SubresourceBytes(mips[mipLevels - 1u]);
        if (firstTailMip < mipLevels) return baseAlignmentBytes;
        return SubresourceBytes(mips[mipLevels - 1u]);
    }
};

// Canonical D3D12 UMA/SRV layout for verified additive and GF(2) equations.
// Shares extent validation, swizzle resolution, and linear/tiled mip planning
// with xg_xs via common/rdna2/layout_core.h.
inline HRESULT ComputeScarlettTextureLayoutDetailed(const D3D12_RESOURCE_DESC& scarlettDesc,
                                                    ScarlettTextureLayout& outLayout,
                                                    rdna2::LayoutStatus* outStatus) noexcept
{
    outLayout = {};
    const auto fail = [&](rdna2::LayoutStatus status) noexcept -> HRESULT {
        outLayout = {};
        if (outStatus) *outStatus = status;
        return rdna2::layoutStatusToD3dHresult(status);
    };
    if (outStatus) *outStatus = rdna2::LayoutStatus::Ok;

    rdna2::ValidatedTextureExtents extents{};
    rdna2::Format format{};
    rdna2::SwizzlePlan swizzlePlan{};
    // Transfers require an exact address equation. Allocation may use
    // geometry-only modes when XG has layout metadata but no address equation.
    const auto status = uma_upload_detail::ResolveTexturePlan(
        scarlettDesc, false, extents, format, swizzlePlan);
    if (status != rdna2::LayoutStatus::Ok) {
        return fail(status);
    }
    const auto mode = swizzlePlan.mode;

    outLayout.dimension = scarlettDesc.Dimension;
    outLayout.swizzleMode = mode;
    outLayout.format = format;
    outLayout.pattern2d = swizzlePlan.pattern2d;
    outLayout.pattern3d = swizzlePlan.pattern3d;
    outLayout.xorEquation = swizzlePlan.xorEq;
    outLayout.width = extents.width;
    outLayout.height = extents.height;
    outLayout.slices = extents.slices;
    outLayout.mipLevels = extents.mipLevels;
    outLayout.firstTailMip = extents.mipLevels;
    outLayout.baseAlignmentBytes = swizzlePlan.baseAlignmentBytes;
    outLayout.volume = extents.volume;

    for (UINT level = 0u; level < extents.mipLevels; ++level) {
        auto& mip = outLayout.mips[level];
        mip.widthElements = rdna2::mipElements(extents.width, level, format.texels);
        mip.heightElements = rdna2::mipElements(extents.height, level, format.texels);
        const UINT realDepth = extents.volume ? (std::max)(1u, extents.depthOrArray >> level) : extents.slices;
        mip.realDepth = realDepth;
        const UINT ceilDepth = extents.volume
            ? rdna2::paddedMipElements(extents.depthOrArray, level, 1u)
            : extents.slices;
        mip.paddedDepth = swizzlePlan.pattern3d
            ? static_cast<UINT>(rdna2::align(ceilDepth, swizzlePlan.blockD))
            : realDepth;
    }

    size_t slabStrideBytes = 0u;
    if (swizzlePlan.tiled) {
        const size_t tileSize = swizzlePlan.baseAlignmentBytes;
        const auto chain = rdna2::planTiledMipChain(
            extents.mipLevels, extents.width, extents.height, format,
            swizzlePlan.blockW, swizzlePlan.blockH, swizzlePlan.blockD,
            swizzlePlan.pattern3d != nullptr, extents.volume, mode);
        if (!chain.valid) {
            return fail(rdna2::LayoutStatus::LayoutOverflow);
        }
        outLayout.firstTailMip = chain.tail.first;
        slabStrideBytes = chain.slabStrideBytes;
        for (UINT level = 0u; level < extents.mipLevels; ++level) {
            auto& mip = outLayout.mips[level];
            const auto& storage = chain.mips[level];
            mip.inMipTail = level >= chain.tail.first;
            mip.tailX = storage.tailLocation.x;
            mip.tailY = storage.tailLocation.y;
            mip.pitchElements = storage.pitchElements;
            mip.paddedHeightElements = storage.paddedHeight;
            mip.rowPitchBytes = storage.pitchElements * format.bytes;
            // The XG ABI reports nominal tail offsets. XOR and thick volume
            // transfers must instead cover the complete physical tail tile.
            const bool wholeTail = mip.inMipTail && (swizzlePlan.pattern3d || swizzlePlan.xorEq);
            mip.offsetBytes = wholeTail ? 0u : storage.offsetBytes;
            mip.slice2DSizeBytes = wholeTail ? tileSize / swizzlePlan.blockD : storage.nominalSliceBytes;
            if (mip.paddedDepth && mip.slice2DSizeBytes > SIZE_MAX / mip.paddedDepth) {
                return fail(rdna2::LayoutStatus::LayoutOverflow);
            }
            mip.sizeBytes = mip.slice2DSizeBytes * mip.paddedDepth;
        }
    } else {
        // Unified Gen9 linear mip chain (smallest mip first, per slice/depth).
        // Linear volumes reserve base depth for every mip, even as active Z shrinks.
        const auto chain = rdna2::planLinearMipChain(extents.mipLevels, extents.width, extents.height, format, 0u);
        if (!chain.valid) {
            return fail(rdna2::LayoutStatus::LayoutOverflow);
        }
        slabStrideBytes = chain.sliceStrideBytes;
        for (UINT level = 0u; level < extents.mipLevels; ++level) {
            auto& mip = outLayout.mips[level];
            const auto& storage = chain.mips[level];
            mip.pitchElements = storage.pitchElements;
            mip.paddedHeightElements = storage.paddedHeight;
            mip.offsetBytes = storage.offsetBytes;
            mip.slice2DSizeBytes = storage.sliceBytes;
            mip.rowPitchBytes = storage.pitchElements * format.bytes;
            mip.paddedDepth = extents.depthOrArray;
            if (storage.sliceBytes > SIZE_MAX / extents.depthOrArray) {
                return fail(rdna2::LayoutStatus::LayoutOverflow);
            }
            mip.sizeBytes = storage.sliceBytes * extents.depthOrArray;
        }
    }

    const size_t totalSlabs = rdna2::computeTotalSlabs(extents.depthOrArray, swizzlePlan.blockD);
    size_t totalBytes = 0u;
    if (!rdna2::computeTotalSizeBytes(slabStrideBytes, totalSlabs, totalBytes)) {
        return fail(rdna2::LayoutStatus::LayoutOverflow);
    }
    outLayout.arrayStrideBytes = slabStrideBytes;
    outLayout.totalSizeBytes = totalBytes;
    return S_OK;
}

inline HRESULT ComputeScarlettTextureLayout(const D3D12_RESOURCE_DESC& scarlettDesc,
                                            ScarlettTextureLayout& outLayout) noexcept
{
    return ComputeScarlettTextureLayoutDetailed(scarlettDesc, outLayout, nullptr);
}

// The title's tiled allocation covers the same physical payload as upload.
// Legacy 4 KiB volume descriptors can require a larger placement footprint.
inline bool QueryScarlettTiledAllocation(const D3D12_RESOURCE_DESC& desc,
                                         D3D12_RESOURCE_ALLOCATION_INFO& out) noexcept
{
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const bool smallAlignment = desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    const bool small2D = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && smallAlignment;
    if ((!volume && !small2D) || desc.SampleDesc.Count != 1u) {
        return false;
    }
    // RT volumes use the guest's thin tile span for default placement. The
    // desktop validator must receive 4 KiB RT probes with their original alignment.
    if (volume && smallAlignment && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0u) {
        return false;
    }
    rdna2::ValidatedTextureExtents extents{};
    rdna2::Format format{};
    rdna2::SwizzlePlan plan{};
    if (uma_upload_detail::ResolveTexturePlan(desc, true, extents, format, plan) != rdna2::LayoutStatus::Ok ||
        !plan.tiled || (small2D && plan.baseAlignmentBytes != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) ||
        (volume && format.texels != 1u)) {
        return false;
    }

    const UINT64 requestedAlignment = desc.Alignment ? desc.Alignment :
        D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (requestedAlignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
        requestedAlignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) {
        return false;
    }
    const UINT64 mip0Bytes = UINT64(extents.width) * extents.height * extents.depthOrArray * format.bytes;
    const auto chain = rdna2::planTiledMipChain(extents.mipLevels, extents.width, extents.height,
        format, plan.blockW, plan.blockH, plan.blockD, plan.pattern3d != nullptr, volume, plan.mode);
    size_t payloadBytes = 0u;
    if (!chain.valid || !rdna2::computeTotalSizeBytes(chain.slabStrideBytes,
            rdna2::computeTotalSlabs(extents.depthOrArray, plan.blockD), payloadBytes)) {
        return false;
    }
    const UINT64 placement = volume && mip0Bytes > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT
        ? D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT
        : (std::max)(requestedAlignment, UINT64(plan.baseAlignmentBytes));
    if (payloadBytes > UINT64_MAX - (placement - 1u)) return false;
    out = {rdna2::align(payloadBytes, placement), placement};
    return true;
}

// Builds a mip-clamped Scarlett D3D12_RESOURCE_DESC starting at baseMip.
inline constexpr D3D12_RESOURCE_DESC MakeMipClampedScarlettDesc(
    const D3D12_RESOURCE_DESC& fullDesc,
    UINT baseMip) noexcept
{
    if (baseMip == 0u) {
        return fullDesc;
    }
    D3D12_RESOURCE_DESC clamped = fullDesc;
    // D3D12 MipLevels=0 requests a full chain, not a single level.
    const UINT64 maxExtent = (std::max)({fullDesc.Width,
        UINT64(fullDesc.Height),
        fullDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
            ? UINT64(fullDesc.DepthOrArraySize) : 1ull});
    const UINT fullMips = fullDesc.MipLevels ? static_cast<UINT>(fullDesc.MipLevels)
        : (std::max)(1u, static_cast<UINT>(std::bit_width(maxExtent)));
    const UINT shift = (baseMip < fullMips) ? baseMip : (fullMips - 1u);
    clamped.Width = (shift >= 64u) ? 1ull : (std::max)(1ull, fullDesc.Width >> shift);
    clamped.Height = (fullDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
        ? 1u
        : ((shift >= 32u) ? 1u : (std::max)(1u, fullDesc.Height >> shift));
    if (fullDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        const UINT d = (shift >= 32u) ? 1u : (std::max)(1u, static_cast<UINT>(fullDesc.DepthOrArraySize) >> shift);
        clamped.DepthOrArraySize = static_cast<UINT16>(d);
    }
    clamped.MipLevels = static_cast<UINT16>(fullMips - shift);
    return clamped;
}

// Builds a shifted ScarlettTextureLayout for a mip-on-demand clamped texture whose
// native mip 0 corresponds to fullLayout.mips[baseMip]. All offsetBytes and
// arrayStrideBytes remain exact offsets relative to the original full texture base VA.
inline bool MakeMipClampedScarlettLayout(
    const ScarlettTextureLayout& fullLayout,
    UINT baseMip,
    ScarlettTextureLayout& outClamped) noexcept
{
    if (fullLayout.mipLevels == 0u || baseMip >= fullLayout.mipLevels) {
        outClamped = {};
        return false;
    }
    if (baseMip == 0u) {
        outClamped = fullLayout;
        return true;
    }
    outClamped = fullLayout;
    outClamped.width = (baseMip >= 32u) ? 1u : (std::max)(1u, fullLayout.width >> baseMip);
    outClamped.height = (fullLayout.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
        ? 1u
        : ((baseMip >= 32u) ? 1u : (std::max)(1u, fullLayout.height >> baseMip));
    outClamped.mipLevels = fullLayout.mipLevels - baseMip;
    outClamped.firstTailMip = (fullLayout.firstTailMip > baseMip)
        ? (fullLayout.firstTailMip - baseMip)
        : 0u;
    for (UINT m = 0u; m < outClamped.mipLevels; ++m) {
        outClamped.mips[m] = fullLayout.mips[m + baseMip];
    }
    for (UINT m = outClamped.mipLevels; m < XG_MAX_MIPS; ++m) {
        outClamped.mips[m] = ScarlettMipLayout{};
    }
    return true;
}

} // namespace pc_compat
