#pragma once

#include "../../xg_xs/rdna2_tiling.h"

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
    if (raw >= 0x100u && raw <= 0x11Bu) {
        return static_cast<XG_SWIZZLE_MODE>(raw - 0x100u);
    }
    switch (layout) {
    case D3D12_TEXTURE_LAYOUT_ROW_MAJOR:
        return XG_SWIZZLE_MODE_LINEAR;
    case D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE:
        return XG_SWIZZLE_MODE_64KB_S;
    case D3D12_TEXTURE_LAYOUT_UNKNOWN:
    default:
        return XG_SWIZZLE_MODE_LINEAR;
    }
}

// Descriptor-aware swizzle resolution for ComputeScarlettTextureLayout.
// Keeps ROW_MAJOR strictly linear, preserves explicit 0x100..0x11B / 64KB_STANDARD_SWIZZLE
// modes, and resolves D3D12_TEXTURE_LAYOUT_UNKNOWN consistently with srv_backing::ResolveSwizzleMode.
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
        return XG_SWIZZLE_MODE_64KB_R;
    }
    return XG_SWIZZLE_MODE_4KB_S;
}

namespace uma_upload_detail {

inline constexpr UINT kMaxTextureDimension = 16384u;
inline constexpr UINT kMaxTextureArrayOrDepth = 2048u;
inline constexpr UINT kLinearRowAlignment = 256u;
inline constexpr UINT k4KbMipTailTileBytes = 4096u;
inline constexpr UINT kMipTailTileBytes = 65536u;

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

inline const rdna2::Pattern* PatternFor2D(XG_SWIZZLE_MODE mode, UINT bytesPerElement) noexcept
{
    if (!bytesPerElement || !std::has_single_bit(bytesPerElement) || bytesPerElement > 16u) {
        return nullptr;
    }
    const UINT index = static_cast<UINT>(std::countr_zero(bytesPerElement));
    if (rdna2::isXorSwizzleMode(mode)) {
        rdna2::logUnsupportedXorSwizzleMode(mode, false, bytesPerElement);
    }
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S:
        return &rdna2::tile256B_S[index];
    case XG_SWIZZLE_MODE_256B_D:
    case XG_SWIZZLE_MODE_256B_R:
        return &rdna2::tile256B_D[index];
    case XG_SWIZZLE_MODE_4KB_Z:
    case XG_SWIZZLE_MODE_4KB_S:
    case XG_SWIZZLE_MODE_4KB_Z_X:
    case XG_SWIZZLE_MODE_4KB_S_X:
        return &rdna2::tile4KiB_S[index];
    case XG_SWIZZLE_MODE_4KB_D:
    case XG_SWIZZLE_MODE_4KB_R:
    case XG_SWIZZLE_MODE_4KB_D_X:
    case XG_SWIZZLE_MODE_4KB_R_X:
        return &rdna2::tile4KiB_D[index];
    case XG_SWIZZLE_MODE_64KB_Z:
    case XG_SWIZZLE_MODE_64KB_S:
    case XG_SWIZZLE_MODE_64KB_Z_T:
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_Z_X:
    case XG_SWIZZLE_MODE_64KB_S_X:
        return &rdna2::tile64KiB_S[index];
    case XG_SWIZZLE_MODE_64KB_D:
    case XG_SWIZZLE_MODE_64KB_R:
    case XG_SWIZZLE_MODE_64KB_D_T:
    case XG_SWIZZLE_MODE_64KB_R_T:
    case XG_SWIZZLE_MODE_64KB_D_X:
    case XG_SWIZZLE_MODE_64KB_R_X:
        return &rdna2::tile64KiB_D[index];
    default:
        return nullptr;
    }
}

inline const rdna2::Pattern3D* PatternFor3D(XG_SWIZZLE_MODE mode, UINT bytesPerElement) noexcept
{
    if (!bytesPerElement || !std::has_single_bit(bytesPerElement) || bytesPerElement > 16u) {
        return nullptr;
    }
    const UINT index = static_cast<UINT>(std::countr_zero(bytesPerElement));
    if (rdna2::isXorSwizzleMode(mode)) {
        rdna2::logUnsupportedXorSwizzleMode(mode, true, bytesPerElement);
    }
    // Thick 3D modes (_S / _D) use 3D microtiles with block[2] > 1.
    // Thin 3D modes (_Z / _R, e.g. 64KB_Z_X / 64KB_R_X) return nullptr here so
    // ComputeScarlettTextureLayout selects PatternFor2D with block[2] == 1.
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S:
    case XG_SWIZZLE_MODE_256B_D:
        return &rdna2::tile256B_3D[index];
    case XG_SWIZZLE_MODE_4KB_S:
    case XG_SWIZZLE_MODE_4KB_D:
    case XG_SWIZZLE_MODE_4KB_S_X:
    case XG_SWIZZLE_MODE_4KB_D_X:
        return &rdna2::tile4KiB_3D[index];
    case XG_SWIZZLE_MODE_64KB_S:
    case XG_SWIZZLE_MODE_64KB_D:
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_D_T:
    case XG_SWIZZLE_MODE_64KB_S_X:
    case XG_SWIZZLE_MODE_64KB_D_X:
        return &rdna2::tile64KiB_3D[index];
    default:
        return nullptr;
    }
}

inline constexpr bool IsZOrderSwizzleMode(XG_SWIZZLE_MODE mode) noexcept
{
    return mode == XG_SWIZZLE_MODE_4KB_Z || mode == XG_SWIZZLE_MODE_4KB_Z_X ||
           mode == XG_SWIZZLE_MODE_64KB_Z || mode == XG_SWIZZLE_MODE_64KB_Z_T ||
           mode == XG_SWIZZLE_MODE_64KB_Z_X;
}

inline constexpr bool IsThick3DSwizzleMode(XG_SWIZZLE_MODE mode) noexcept
{
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S:
    case XG_SWIZZLE_MODE_256B_D:
    case XG_SWIZZLE_MODE_4KB_S:
    case XG_SWIZZLE_MODE_4KB_D:
    case XG_SWIZZLE_MODE_4KB_S_X:
    case XG_SWIZZLE_MODE_4KB_D_X:
    case XG_SWIZZLE_MODE_64KB_S:
    case XG_SWIZZLE_MODE_64KB_D:
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_D_T:
    case XG_SWIZZLE_MODE_64KB_S_X:
    case XG_SWIZZLE_MODE_64KB_D_X:
        return true;
    default:
        return false;
    }
}

inline constexpr UINT ElementsForMip(UINT dimension, UINT level, UINT texelsPerElement) noexcept
{
    const UINT mipExtent = (level >= 32u) ? 1u : (std::max)(1u, dimension >> level);
    return (mipExtent + texelsPerElement - 1u) / texelsPerElement;
}

inline constexpr D3D12_HEAP_PROPERTIES UploadHeapProperties() noexcept
{
    return {D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
}

inline bool IsCopyQueueCompatibleState(D3D12_RESOURCE_STATES state) noexcept
{
    return state == D3D12_RESOURCE_STATE_COMMON ||
           state == D3D12_RESOURCE_STATE_COPY_DEST ||
           state == D3D12_RESOURCE_STATE_COPY_SOURCE;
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

struct ScarlettTextureLayout {
    D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    XG_SWIZZLE_MODE swizzleMode = XG_SWIZZLE_MODE_LINEAR;
    rdna2::Format format{};
    const rdna2::Pattern* pattern2d = nullptr;
    const rdna2::Pattern3D* pattern3d = nullptr;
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
};

// Compute exact Xbox Scarlett RDNA2 UMA layout matching project/pc_compat/xg_xs/xg_xs.cpp.
inline HRESULT ComputeScarlettTextureLayout(const D3D12_RESOURCE_DESC& scarlettDesc,
                                            ScarlettTextureLayout& outLayout) noexcept
{
    constexpr UINT kMicroBlock256_2D[5][2] = {
        {16u, 16u}, {16u, 8u}, {8u, 8u}, {8u, 4u}, {4u, 4u}
    };
    constexpr UINT kMicroBlock256_3D[5][3] = {
        {8u, 4u, 8u}, {4u, 4u, 8u}, {4u, 4u, 4u}, {4u, 2u, 4u}, {2u, 2u, 4u}
    };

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
    const bool thick3d = volume && uma_upload_detail::IsThick3DSwizzleMode(mode);
    const rdna2::Pattern* pattern2d = (mode != XG_SWIZZLE_MODE_LINEAR && !thick3d)
        ? uma_upload_detail::PatternFor2D(mode, format.bytes)
        : nullptr;
    const rdna2::Pattern3D* pattern3d = (mode != XG_SWIZZLE_MODE_LINEAR && thick3d)
        ? uma_upload_detail::PatternFor3D(mode, format.bytes)
        : nullptr;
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
    outLayout.width = width;
    outLayout.height = height;
    outLayout.slices = slices;
    outLayout.mipLevels = mipLevels;
    outLayout.firstTailMip = mipLevels;
    outLayout.baseAlignmentBytes = baseAlignmentBytes;
    outLayout.volume = volume;

    const UINT mip0W = (width + format.texels - 1u) / format.texels;
    const UINT mip0H = (height + format.texels - 1u) / format.texels;
    UINT paddedW[XG_MAX_MIPS]{};
    UINT paddedH[XG_MAX_MIPS]{};
    for (UINT level = 0u; level < mipLevels; ++level) {
        auto& mip = outLayout.mips[level];
        mip.widthElements = uma_upload_detail::ElementsForMip(width, level, format.texels);
        mip.heightElements = uma_upload_detail::ElementsForMip(height, level, format.texels);
        paddedW[level] = (mip0W + ((1u << level) - 1u)) >> level;
        paddedH[level] = (mip0H + ((1u << level) - 1u)) >> level;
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
        const UINT blockLog2 = static_cast<UINT>(std::countr_zero(tileSize));
        const UINT bpeShift = static_cast<UINT>(std::countr_zero(format.bytes));
        const UINT blockW = pattern3d ? pattern3d->width() : pattern2d->pitchWidth;
        const UINT blockH = pattern3d ? pattern3d->height() : pattern2d->pitchHeight;
        const UINT blockD = pattern3d ? pattern3d->depth() : 1u;
        UINT tail = mipLevels;

        if (mipLevels > 1u && blockLog2 >= 12u) {
            UINT tailMaxW = blockW;
            UINT tailMaxH = blockH;
            if (pattern3d) {
                if (blockLog2 % 3u == 0u) {
                    tailMaxH >>= 1u;
                } else if (blockLog2 % 3u == 1u) {
                    tailMaxW >>= 1u;
                }
            } else {
                tailMaxW >>= 1u;
            }
            UINT fixedMaxW = tailMaxW;
            UINT fixedMaxH = tailMaxH;
            if (!volume && uma_upload_detail::IsZOrderSwizzleMode(mode) && bpeShift <= 1u) {
                const UINT microW2 = kMicroBlock256_2D[bpeShift][0];
                const UINT microH2 = kMicroBlock256_2D[bpeShift][1];
                fixedMaxW /= (microW2 / kMicroBlock256_2D[2][0]);
                fixedMaxH /= (microH2 / kMicroBlock256_2D[2][1]);
            }
            const UINT effective = pattern3d ? (blockLog2 - (blockLog2 - 8u) / 3u) : blockLog2;
            const UINT maxInTail = (effective <= 11u) ? (1u + (1u << (effective - 9u))) : (effective - 4u);
            for (UINT level = 0u; level < mipLevels; ++level) {
                if (paddedW[level] <= fixedMaxW && paddedH[level] <= fixedMaxH &&
                    (mipLevels - level) <= maxInTail) {
                    tail = level;
                    break;
                }
            }
            outLayout.firstTailMip = tail;

            if (tail < mipLevels) {
                if (cursor > SIZE_MAX - tileSize) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
                cursor += tileSize;
                const UINT microW = pattern3d ? kMicroBlock256_3D[bpeShift][0] : kMicroBlock256_2D[bpeShift][0];
                const UINT microH = pattern3d ? kMicroBlock256_3D[bpeShift][1] : kMicroBlock256_2D[bpeShift][1];
                UINT pw = tailMaxW;
                UINT ph = tailMaxH;
                for (UINT level = tail; level < mipLevels; ++level) {
                    auto& mip = outLayout.mips[level];
                    const UINT m = maxInTail - 1u - (level - tail);
                    const UINT tailOff = (m > 6u) ? (16u << m) : (m << 8u);
                    UINT tx = 0u;
                    UINT ty = 0u;
                    for (UINT b = 0u; b < 6u; ++b) {
                        tx |= ((tailOff >> (9u + 2u * b)) & 1u) << b;
                        ty |= ((tailOff >> (8u + 2u * b)) & 1u) << b;
                    }
                    if ((blockLog2 & 1u) != 0u) {
                        const UINT tmp = tx;
                        tx = ty;
                        ty = tmp;
                        if ((bpeShift & 1u) != 0u) {
                            ty = (ty << 1u) | (tx & 1u);
                            tx >>= 1u;
                        }
                    }
                    mip.inMipTail = true;
                    mip.tailX = tx * microW;
                    mip.tailY = ty * microH;
                    mip.pitchElements = pw;
                    mip.paddedHeightElements = ph;
                    mip.rowPitchBytes = pw * format.bytes;
                    if (pattern3d) {
                        mip.offsetBytes = 0u;
                        mip.slice2DSizeBytes = tileSize / blockD;
                    } else {
                        mip.offsetBytes = tailOff;
                        const UINT64 slice2D = static_cast<UINT64>(pw) *
                                               static_cast<UINT64>(ph) *
                                               static_cast<UINT64>(format.bytes);
                        if (slice2D > SIZE_MAX) {
                            return DXGI_ERROR_UNSUPPORTED;
                        }
                        mip.slice2DSizeBytes = static_cast<size_t>(slice2D);
                    }
                    const UINT64 fullMipBytes =
                        static_cast<UINT64>(mip.slice2DSizeBytes) * static_cast<UINT64>(mip.paddedDepth);
                    if (fullMipBytes > SIZE_MAX) {
                        return DXGI_ERROR_UNSUPPORTED;
                    }
                    mip.sizeBytes = static_cast<size_t>(fullMipBytes);
                    pw = (std::max)(pw >> 1u, microW);
                    ph = (std::max)(ph >> 1u, microH);
                }
            }
        }

        for (UINT idx = tail; idx > 0u; --idx) {
            const UINT level = idx - 1u;
            auto& mip = outLayout.mips[level];
            mip.inMipTail = false;
            mip.tailX = 0u;
            mip.tailY = 0u;
            const UINT wBasis = (mipLevels == 1u) ? mip.widthElements : paddedW[level];
            const UINT hBasis = (mipLevels == 1u) ? mip.heightElements : paddedH[level];
            mip.pitchElements = static_cast<UINT>(rdna2::align(wBasis, blockW));
            mip.paddedHeightElements = static_cast<UINT>(rdna2::align(hBasis, blockH));
            mip.offsetBytes = cursor;
            const UINT64 slice2D = static_cast<UINT64>(mip.pitchElements) *
                                   static_cast<UINT64>(mip.paddedHeightElements) *
                                   static_cast<UINT64>(format.bytes);
            if (slice2D > SIZE_MAX) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            const UINT64 slabAdvance = slice2D * static_cast<UINT64>(blockD);
            if (slabAdvance > SIZE_MAX || slabAdvance > SIZE_MAX - cursor) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            mip.slice2DSizeBytes = static_cast<size_t>(slice2D);
            cursor += static_cast<size_t>(slabAdvance);
            mip.rowPitchBytes = mip.pitchElements * format.bytes;
            const UINT64 fullMipBytes = static_cast<UINT64>(mip.slice2DSizeBytes) * static_cast<UINT64>(mip.paddedDepth);
            if (fullMipBytes > SIZE_MAX) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            mip.sizeBytes = static_cast<size_t>(fullMipBytes);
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
        for (UINT level = 0u; level < mipLevels; ++level) {
            auto& mip = outLayout.mips[level];
            mip.inMipTail = false;
            mip.tailX = 0u;
            mip.tailY = 0u;
            const size_t rowBytes = size_t(mip.widthElements) * format.bytes;
            mip.pitchElements = static_cast<UINT>(
                rdna2::align(rowBytes, uma_upload_detail::kLinearRowAlignment) / format.bytes);
            mip.paddedHeightElements = mip.heightElements;
            mip.offsetBytes = cursor;
            const UINT64 slice2D = static_cast<UINT64>(mip.pitchElements) *
                                   static_cast<UINT64>(mip.paddedHeightElements) *
                                   static_cast<UINT64>(format.bytes);
            if (slice2D > SIZE_MAX) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            mip.slice2DSizeBytes = static_cast<size_t>(slice2D);
            const UINT64 mipAdvance = slice2D * static_cast<UINT64>(volume ? mip.paddedDepth : 1u);
            if (mipAdvance > SIZE_MAX - cursor) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            cursor += static_cast<size_t>(mipAdvance);
            mip.rowPitchBytes = mip.pitchElements * format.bytes;
            const UINT64 fullMipBytes = static_cast<UINT64>(mip.slice2DSizeBytes) * static_cast<UINT64>(mip.paddedDepth);
            if (fullMipBytes > SIZE_MAX) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            mip.sizeBytes = static_cast<size_t>(fullMipBytes);
        }
    }

    if (slices > 0u && cursor > SIZE_MAX / static_cast<size_t>(slices)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const UINT64 totalBytes = static_cast<UINT64>(cursor) * static_cast<UINT64>(slices);
    if (totalBytes > SIZE_MAX) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    outLayout.arrayStrideBytes = cursor;
    outLayout.totalSizeBytes = static_cast<size_t>(totalBytes);
    return S_OK;
}

inline constexpr UINT ComputeScarlettSubresourceCount(const ScarlettTextureLayout& layout) noexcept
{
    if (layout.mipLevels == 0u || layout.mipLevels > XG_MAX_MIPS) {
        return 0u;
    }
    return layout.volume ? layout.mipLevels : (layout.mipLevels * layout.slices);
}

inline constexpr bool ComputeScarlettSubresourceOffsetBytes(const ScarlettTextureLayout& layout,
                                                            UINT mipLevel,
                                                            UINT arraySlice,
                                                            size_t& outOffsetBytes) noexcept
{
    outOffsetBytes = 0u;
    if (layout.mipLevels == 0u || layout.mipLevels > XG_MAX_MIPS || mipLevel >= layout.mipLevels) {
        return false;
    }
    const UINT validSlices = layout.volume ? 1u : layout.slices;
    if (arraySlice >= validSlices) {
        return false;
    }
    outOffsetBytes = layout.mips[mipLevel].offsetBytes + static_cast<size_t>(arraySlice) * layout.arrayStrideBytes;
    return true;
}

inline constexpr bool ComputeScarlettSubresourceOffsetBytesByIndex(const ScarlettTextureLayout& layout,
                                                                   UINT subresourceIndex,
                                                                   size_t& outOffsetBytes) noexcept
{
    outOffsetBytes = 0u;
    if (layout.mipLevels == 0u || layout.mipLevels > XG_MAX_MIPS) {
        return false;
    }
    const UINT level = subresourceIndex % layout.mipLevels;
    const UINT slice = layout.volume ? 0u : (subresourceIndex / layout.mipLevels);
    if (layout.volume && subresourceIndex >= layout.mipLevels) {
        return false;
    }
    return ComputeScarlettSubresourceOffsetBytes(layout, level, slice, outOffsetBytes);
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
    const UINT fullMips = fullDesc.MipLevels ? static_cast<UINT>(fullDesc.MipLevels) : 1u;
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
