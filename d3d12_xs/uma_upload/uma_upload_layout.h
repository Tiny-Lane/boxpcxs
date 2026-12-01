#pragma once

#include "../../common/rdna2_layout_core.h"
#include "../../xg_xs/rdna2_xor_equations.h"

#include <d3d12.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace pc_compat {

// Decode Xbox Scarlett D3D12_RESOURCE_DESC::Layout into an XG_SWIZZLE_MODE.
inline constexpr XG_SWIZZLE_MODE DecodeScarlettSwizzleMode(D3D12_TEXTURE_LAYOUT layout) noexcept
{
    const UINT raw = static_cast<UINT>(layout);
    if (raw >= 0x100u && raw <= 0x11Fu) {
        return static_cast<XG_SWIZZLE_MODE>(raw - 0x100u);
    }
    switch (layout) {
    case D3D12_TEXTURE_LAYOUT_ROW_MAJOR:
        return XG_SWIZZLE_MODE_LINEAR;
    case D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE:
        return XG_SWIZZLE_MODE_64KB_S;
    default:
        // UNKNOWN is resolved using the resource descriptor below. An explicit
        // undefined or unrecognised layout must never be interpreted as linear.
        return XG_SWIZZLE_MODE_INVALID;
    }
}

// Descriptor-aware swizzle resolution for ComputeScarlettTextureLayout.
// Keeps ROW_MAJOR strictly linear, preserves explicit 0x100..0x11F / 64KB_STANDARD_SWIZZLE
// modes, and resolves D3D12_TEXTURE_LAYOUT_UNKNOWN for all D3D12 UMA/SRV consumers.
inline constexpr XG_SWIZZLE_MODE ResolveScarlettSwizzleMode(
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const rdna2::Format& format) noexcept
{
    static_cast<void>(format);
    if (scarlettDesc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        return DecodeScarlettSwizzleMode(scarlettDesc.Layout);
    }
    if (scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
        (scarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         scarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
        return XG_SWIZZLE_MODE_LINEAR;
    }
    if ((scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u) {
        return XG_SWIZZLE_MODE_64KB_Z;
    }
    if ((scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0u) {
        return XG_SWIZZLE_MODE_64KB_R_X;
    }
    return XG_SWIZZLE_MODE_4KB_S;
}

namespace uma_upload_detail {

inline constexpr UINT kMaxTextureDimension = 16384u;
inline constexpr UINT kMaxTextureArrayOrDepth = 2048u;
inline constexpr UINT kLinearRowAlignment = rdna2::kLinearAlignment;

inline constexpr bool IsDepthOrMultiPlaneFormat(DXGI_FORMAT format) noexcept
{
    const UINT raw = static_cast<UINT>(format);
    if (raw >= 118u && raw <= 120u) {
        // Xbox Scarlett depth/stencil formats: D16_UNORM_S8_UINT, R16_UNORM_X8_TYPELESS, X16_TYPELESS_G8_UINT.
        return true;
    }
    switch (format) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_D16_UNORM:
        return true;
    default:
        return false;
    }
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
// Linear 1D/2D/3D storage shares XG pitch/offset calculation.
inline HRESULT ComputeScarlettTextureLayout(const D3D12_RESOURCE_DESC& scarlettDesc,
                                            ScarlettTextureLayout& outLayout) noexcept
{
    outLayout = {};
    const bool oneDimensional = scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    const bool twoDimensional = scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    const bool volume = scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (!oneDimensional && !twoDimensional && !volume) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (scarlettDesc.SampleDesc.Count > 1u || scarlettDesc.SampleDesc.Quality != 0u) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if ((scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        uma_upload_detail::IsDepthOrMultiPlaneFormat(scarlettDesc.Format)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (scarlettDesc.Width == 0ull || scarlettDesc.Width > uma_upload_detail::kMaxTextureDimension) {
        return E_INVALIDARG;
    }
    const UINT width = static_cast<UINT>(scarlettDesc.Width);
    const UINT height = oneDimensional ? 1u : scarlettDesc.Height;
    if (height == 0u || height > uma_upload_detail::kMaxTextureDimension ||
        (oneDimensional && scarlettDesc.Height != 1u)) {
        return E_INVALIDARG;
    }
    const UINT depthOrArray = static_cast<UINT>(scarlettDesc.DepthOrArraySize);
    if (depthOrArray == 0u || depthOrArray > uma_upload_detail::kMaxTextureArrayOrDepth) {
        return E_INVALIDARG;
    }

    const rdna2::Format format = rdna2::describe(scarlettDesc.Format);
    if (format.bytes == 0u || !std::has_single_bit(format.bytes) || format.bytes > 16u ||
        format.texels == 0u) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    const UINT maxExtent = (std::max)({width, height, volume ? depthOrArray : 1u});
    const UINT maxMips = static_cast<UINT>(std::bit_width(maxExtent));
    const UINT mipLevels = scarlettDesc.MipLevels ? static_cast<UINT>(scarlettDesc.MipLevels) : maxMips;
    if (mipLevels == 0u || mipLevels > maxMips || mipLevels > XG_MAX_MIPS) {
        return E_INVALIDARG;
    }

    const XG_SWIZZLE_MODE mode = ResolveScarlettSwizzleMode(scarlettDesc, format);
    const bool thinVolume = volume && rdna2::isThinVolumeMode(mode);
    const auto* equation = !oneDimensional ? rdna2::xorEquation(volume && !thinVolume ? 4u : 3u, format.bytes, mode) : nullptr;
    // Only use the equivalent block geometry if an exact XOR equation exists.
    // Ordinary Z/R and unsupported XOR format combinations must not fall back.
    const rdna2::Pattern* pattern2d = (!volume || (thinVolume && equation))
        ? rdna2::ordinaryPattern2D(equation ? rdna2::geometryMode2D(mode) : mode, format.bytes) : nullptr;
    const rdna2::Pattern3D* pattern3d = volume && !thinVolume
        ? rdna2::ordinaryPattern3D(equation ? rdna2::geometryMode3D(mode) : mode, format.bytes) : nullptr;
    if (mode != XG_SWIZZLE_MODE_LINEAR && !pattern2d && !pattern3d) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    const UINT slices = volume ? 1u : depthOrArray;
    const UINT baseAlignmentBytes = pattern3d
        ? pattern3d->elements() * format.bytes
        : (pattern2d ? pattern2d->pitchWidth * pattern2d->pitchHeight * format.bytes
                     : uma_upload_detail::kLinearRowAlignment);

    outLayout.dimension = scarlettDesc.Dimension;
    outLayout.swizzleMode = mode;
    outLayout.format = format;
    outLayout.pattern2d = pattern2d;
    outLayout.pattern3d = pattern3d;
    outLayout.xorEquation = equation;
    outLayout.width = width;
    outLayout.height = height;
    outLayout.slices = slices;
    outLayout.mipLevels = mipLevels;
    outLayout.firstTailMip = mipLevels;
    outLayout.baseAlignmentBytes = baseAlignmentBytes;
    outLayout.volume = volume;

    UINT paddedW[XG_MAX_MIPS]{};
    UINT paddedH[XG_MAX_MIPS]{};
    for (UINT level = 0u; level < mipLevels; ++level) {
        auto& mip = outLayout.mips[level];
        mip.widthElements = rdna2::mipElements(width, level, format.texels);
        mip.heightElements = rdna2::mipElements(height, level, format.texels);
        paddedW[level] = rdna2::paddedMipElements(width, level, format.texels);
        paddedH[level] = rdna2::paddedMipElements(height, level, format.texels);
        const UINT realDepth = volume ? (std::max)(1u, depthOrArray >> level) : slices;
        mip.realDepth = realDepth;
        mip.paddedDepth = pattern3d
            ? static_cast<UINT>(rdna2::align(realDepth, pattern3d->depth()))
            : realDepth;
    }

    const bool isTiled = (pattern2d != nullptr || pattern3d != nullptr);
    size_t cursor = 0u;
    if (isTiled) {
        const size_t tileSize = baseAlignmentBytes;
        const UINT blockW = pattern3d ? pattern3d->width() : pattern2d->pitchWidth;
        const UINT blockH = pattern3d ? pattern3d->height() : pattern2d->pitchHeight;
        const UINT blockD = pattern3d ? pattern3d->depth() : 1u;
        const auto chain = rdna2::planTiledMipChain(mipLevels, width, height, format,
            blockW, blockH, blockD, pattern3d != nullptr, volume, mode);
        outLayout.firstTailMip = chain.tail.first;
        cursor = chain.slabStrideBytes;
        for (UINT level = 0u; level < mipLevels; ++level) {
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
            const bool wholeTail = mip.inMipTail && (pattern3d || equation);
            mip.offsetBytes = wholeTail ? 0u : storage.offsetBytes;
            mip.slice2DSizeBytes = wholeTail ? tileSize / blockD : storage.nominalSliceBytes;
            if (mip.paddedDepth && mip.slice2DSizeBytes > SIZE_MAX / mip.paddedDepth) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            mip.sizeBytes = mip.slice2DSizeBytes * mip.paddedDepth;
        }

        const size_t totalSlabs = pattern3d
            ? (rdna2::align(static_cast<size_t>(depthOrArray), blockD) / blockD)
            : (volume ? static_cast<size_t>(depthOrArray) : static_cast<size_t>(slices));
        if (totalSlabs > 0u && cursor > SIZE_MAX / totalSlabs) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        const UINT64 totalBytes = static_cast<UINT64>(cursor) * static_cast<UINT64>(totalSlabs);
        if (totalBytes > SIZE_MAX) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        outLayout.arrayStrideBytes = cursor;
        outLayout.totalSizeBytes = static_cast<size_t>(totalBytes);
        return S_OK;
    } else {
        // XG stores smallest-first mip chains per array or depth slice.
        // Linear volumes reserve base depth for every mip, even when active Z shrinks.
        for (UINT i = mipLevels; i > 0u; --i) {
            const UINT level = i - 1u;
            auto& mip = outLayout.mips[level];
            const auto storage = rdna2::appendLinearMip(paddedW[level], paddedH[level], format.bytes, 0u, cursor);
            mip.pitchElements = storage.pitchElements;
            mip.paddedHeightElements = storage.paddedHeight;
            mip.offsetBytes = storage.offsetBytes;
            mip.slice2DSizeBytes = storage.sliceBytes;
            mip.rowPitchBytes = storage.pitchElements * format.bytes;
            mip.paddedDepth = depthOrArray;
            if (storage.sliceBytes > SIZE_MAX / depthOrArray) return DXGI_ERROR_UNSUPPORTED;
            mip.sizeBytes = storage.sliceBytes * depthOrArray;
        }
    }

    if (cursor > SIZE_MAX / depthOrArray) return DXGI_ERROR_UNSUPPORTED;
    const UINT64 totalBytes = static_cast<UINT64>(cursor) * depthOrArray;
    if (totalBytes > SIZE_MAX) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    outLayout.arrayStrideBytes = cursor;
    outLayout.totalSizeBytes = static_cast<size_t>(totalBytes);
    return S_OK;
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
