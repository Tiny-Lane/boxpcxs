#pragma once

#include "rdna2_tiling.h"
#include "rdna2_xor_equations.h"
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace rdna2 {

namespace detail {

constexpr UINT maxUint(UINT a, UINT b) noexcept { return a > b ? a : b; }

} // namespace detail

// ---------------------------------------------------------------------------
// Unified layout validation and diagnostics
// ---------------------------------------------------------------------------

enum class LayoutStatus : uint8_t {
    Ok = 0,
    UnsupportedDimension,
    InvalidWidth,
    InvalidHeight,
    InvalidArrayOrDepth,
    InvalidSampleDesc,
    InvalidMipCount,
    InvalidLayout,
    UnsupportedFormat,
    UnsupportedDepthOrMultiPlane,
    Unsupported1DSwizzle,
    UnsupportedZSwizzleElementSize,
    UnsupportedSwizzle,
    LayoutOverflow,
    InvalidPitch,
    InvalidSubresourceBounds,
};

constexpr const char* layoutStatusReason(LayoutStatus status, bool volume = false) noexcept {
    switch (status) {
    case LayoutStatus::Ok: return "ok";
    case LayoutStatus::UnsupportedDimension: return "unsupported-dimension";
    case LayoutStatus::InvalidWidth: return "width";
    case LayoutStatus::InvalidHeight: return "height";
    case LayoutStatus::InvalidArrayOrDepth: return volume ? "depth" : "array-size";
    case LayoutStatus::InvalidSampleDesc: return "sample-description";
    case LayoutStatus::InvalidMipCount: return "mip-count";
    case LayoutStatus::InvalidLayout: return "invalid-layout";
    case LayoutStatus::UnsupportedFormat: return "unsupported-format";
    case LayoutStatus::UnsupportedDepthOrMultiPlane: return "unsupported-depth-or-multiplane";
    case LayoutStatus::Unsupported1DSwizzle: return "unsupported-1d-swizzle";
    case LayoutStatus::UnsupportedZSwizzleElementSize: return "unsupported-z-swizzle-element-size";
    case LayoutStatus::UnsupportedSwizzle: return "unsupported-swizzle";
    case LayoutStatus::LayoutOverflow: return "layout-overflow";
    case LayoutStatus::InvalidPitch: return "invalid-pitch";
    case LayoutStatus::InvalidSubresourceBounds: return "invalid-subresource-bounds";
    default: return "unknown";
    }
}

constexpr const char* swizzleModeName(XG_SWIZZLE_MODE mode) noexcept {
    switch (mode) {
    case XG_SWIZZLE_MODE_LINEAR: return "LINEAR";
    case XG_SWIZZLE_MODE_256B_S: return "256B_S";
    case XG_SWIZZLE_MODE_256B_D: return "256B_D";
    case XG_SWIZZLE_MODE_256B_R: return "256B_R";
    case XG_SWIZZLE_MODE_4KB_Z: return "4KB_Z";
    case XG_SWIZZLE_MODE_4KB_S: return "4KB_S";
    case XG_SWIZZLE_MODE_4KB_D: return "4KB_D";
    case XG_SWIZZLE_MODE_4KB_R: return "4KB_R";
    case XG_SWIZZLE_MODE_64KB_Z: return "64KB_Z";
    case XG_SWIZZLE_MODE_64KB_S: return "64KB_S";
    case XG_SWIZZLE_MODE_64KB_D: return "64KB_D";
    case XG_SWIZZLE_MODE_64KB_R: return "64KB_R";
    case XG_SWIZZLE_MODE_VAR_Z: return "VAR_Z";
    case XG_SWIZZLE_MODE_VAR_S: return "VAR_S";
    case XG_SWIZZLE_MODE_VAR_D: return "VAR_D";
    case XG_SWIZZLE_MODE_VAR_R: return "VAR_R";
    case XG_SWIZZLE_MODE_64KB_Z_T: return "64KB_Z_T";
    case XG_SWIZZLE_MODE_64KB_S_T: return "64KB_S_T";
    case XG_SWIZZLE_MODE_64KB_D_T: return "64KB_D_T";
    case XG_SWIZZLE_MODE_64KB_R_T: return "64KB_R_T";
    case XG_SWIZZLE_MODE_4KB_Z_X: return "4KB_Z_X";
    case XG_SWIZZLE_MODE_4KB_S_X: return "4KB_S_X";
    case XG_SWIZZLE_MODE_4KB_D_X: return "4KB_D_X";
    case XG_SWIZZLE_MODE_4KB_R_X: return "4KB_R_X";
    case XG_SWIZZLE_MODE_64KB_Z_X: return "64KB_Z_X";
    case XG_SWIZZLE_MODE_64KB_S_X: return "64KB_S_X";
    case XG_SWIZZLE_MODE_64KB_D_X: return "64KB_D_X";
    case XG_SWIZZLE_MODE_64KB_R_X: return "64KB_R_X";
    case XG_SWIZZLE_MODE_VAR_Z_X: return "VAR_Z_X";
    case XG_SWIZZLE_MODE_VAR_S_X: return "VAR_S_X";
    case XG_SWIZZLE_MODE_VAR_D_X: return "VAR_D_X";
    case XG_SWIZZLE_MODE_VAR_R_X: return "VAR_R_X";
    default: return "INVALID";
    }
}

constexpr HRESULT layoutStatusToXgHresult(LayoutStatus status) noexcept {
    switch (status) {
    case LayoutStatus::Ok:
        return S_OK;
    case LayoutStatus::UnsupportedDimension:
    case LayoutStatus::UnsupportedDepthOrMultiPlane:
    case LayoutStatus::Unsupported1DSwizzle:
    case LayoutStatus::UnsupportedZSwizzleElementSize:
    case LayoutStatus::UnsupportedSwizzle:
    case LayoutStatus::LayoutOverflow:
        return E_NOTIMPL;
    default:
        return E_INVALIDARG;
    }
}

constexpr HRESULT layoutStatusToD3dHresult(LayoutStatus status) noexcept {
    switch (status) {
    case LayoutStatus::Ok:
        return S_OK;
    case LayoutStatus::InvalidWidth:
    case LayoutStatus::InvalidHeight:
    case LayoutStatus::InvalidArrayOrDepth:
    case LayoutStatus::InvalidMipCount:
    case LayoutStatus::InvalidPitch:
    case LayoutStatus::InvalidSubresourceBounds:
        return E_INVALIDARG;
    default:
        return DXGI_ERROR_UNSUPPORTED;
    }
}

// Decode an explicit XG_TEXTURE_LAYOUT / D3D12_TEXTURE_LAYOUT value into an
// XG_SWIZZLE_MODE. UNKNOWN (0) and 64KB_UNDEFINED_SWIZZLE (2) depend on the
// resource descriptor and are deliberately rejected here.
constexpr XG_SWIZZLE_MODE decodeExplicitTextureLayout(UINT rawLayout) noexcept {
    if (rawLayout >= kExplicitSwizzleFlag && rawLayout <= XG_TEXTURE_LAYOUT_SWIZZLE_MODE_MASK) {
        return static_cast<XG_SWIZZLE_MODE>(rawLayout & 0x1Fu);
    }
    if (rawLayout == XG_TEXTURE_LAYOUT_ROW_MAJOR) {
        return XG_SWIZZLE_MODE_LINEAR;
    }
    if (rawLayout == XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
        return XG_SWIZZLE_MODE_64KB_S;
    }
    return XG_SWIZZLE_MODE_INVALID;
}

// XGSuggestSwizzleMode is a policy query for callers choosing new layouts.
// A streaming resource descriptor instead describes an existing payload.
constexpr XG_SWIZZLE_MODE suggestXgSwizzle(const XG_RESOURCE_DESC& desc, rdna2::Format format,
                        UINT flags = XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE) noexcept {
    constexpr UINT kDepthStencilBind = 0x40u;
    if (!format.bytes || !format.texels || !desc.Width || !desc.Height ||
        desc.Width > kMaxTextureDimension || desc.Height > kMaxTextureDimension ||
        !desc.ArraySize || desc.ArraySize > kMaxTextureArrayOrDepth ||
        desc.SampleCount != 1u || (desc.BindFlags & kDepthStencilBind)) {
        return XG_SWIZZLE_MODE_LINEAR;
    }

    const bool optimizeMemory = (flags == XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT);
    const bool isTiledLayout =
        (desc.EncodedSwizzle == XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE ||
         desc.EncodedSwizzle == XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE);

    if (desc.Dimension == XG_RESOURCE_DIMENSION_TEXTURE3D) {
        if (isTiledLayout) {
            return XG_SWIZZLE_MODE_64KB_S;
        }
        const auto elementsWide = (desc.Width + format.texels - 1u) / format.texels;
        const auto elementsHigh = (desc.Height + format.texels - 1u) / format.texels;
        const uint64_t bytes = static_cast<uint64_t>(elementsWide) * elementsHigh * desc.ArraySize * format.bytes;
        if (optimizeMemory) {
            if (bytes >= 262144u) return XG_SWIZZLE_MODE_64KB_S;
            if (bytes >= 4096u) return XG_SWIZZLE_MODE_4KB_S;
            if (bytes >= 256u) return XG_SWIZZLE_MODE_256B_S;
            return XG_SWIZZLE_MODE_LINEAR;
        }
        if (bytes >= 65536u) return XG_SWIZZLE_MODE_64KB_S;
        if (bytes >= 4096u) return XG_SWIZZLE_MODE_4KB_S;
        return XG_SWIZZLE_MODE_LINEAR;
    }

    if (desc.Dimension != XG_RESOURCE_DIMENSION_TEXTURE2D) {
        return XG_SWIZZLE_MODE_LINEAR;
    }

    const bool depthStencil =
        ((desc.BindFlags & XG12_RESOURCE_MISC_ALLOW_DEPTH_STENCIL) != 0u) || rdna2::isDepthFormat(desc.Format);
    if (isTiledLayout) {
        // A D32 format alone does not request depth-target layout: the SDK
        // uses ordinary 64KB_D for D32 reserved textures without depth flags.
        const bool depthTarget = depthStencil && (desc.Format != DXGI_FORMAT_D32_FLOAT ||
            (desc.BindFlags & XG12_RESOURCE_MISC_ALLOW_DEPTH_STENCIL));
        if (depthTarget) return XG_SWIZZLE_MODE_64KB_Z;
        return (desc.EncodedSwizzle == XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)
            ? XG_SWIZZLE_MODE_64KB_S
            : XG_SWIZZLE_MODE_64KB_D;
    }

    const auto elementsWide = (desc.Width + format.texels - 1u) / format.texels;
    const auto elementsHigh = (desc.Height + format.texels - 1u) / format.texels;
    const uint64_t bytes = static_cast<uint64_t>(elementsWide) * elementsHigh * format.bytes;
    if (depthStencil) {
        if (optimizeMemory) {
            return (bytes >= 262144u) ? XG_SWIZZLE_MODE_64KB_Z : XG_SWIZZLE_MODE_4KB_Z;
        }
        return (bytes >= 65536u) ? XG_SWIZZLE_MODE_64KB_Z : XG_SWIZZLE_MODE_4KB_Z;
    }
    if (optimizeMemory) {
        if (bytes >= 262144u) return XG_SWIZZLE_MODE_64KB_D;
        if (bytes >= 4096u || format.texels > 1u) return XG_SWIZZLE_MODE_4KB_S;
        if (bytes >= 256u) return XG_SWIZZLE_MODE_256B_D;
        return XG_SWIZZLE_MODE_LINEAR;
    }
    if (bytes >= 65536u) return XG_SWIZZLE_MODE_64KB_D;
    if (bytes >= 4096u || format.texels > 1u) return XG_SWIZZLE_MODE_4KB_S;
    return XG_SWIZZLE_MODE_LINEAR;
}

constexpr bool isVariableSwizzleMode(XG_SWIZZLE_MODE mode) noexcept {
    return (mode >= XG_SWIZZLE_MODE_VAR_Z && mode <= XG_SWIZZLE_MODE_VAR_R) ||
           (mode >= XG_SWIZZLE_MODE_VAR_Z_X && mode <= XG_SWIZZLE_MODE_VAR_R_X);
}

struct ValidatedTextureExtents {
    XG_RESOURCE_DIMENSION dimension = XG_RESOURCE_DIMENSION_UNKNOWN;
    UINT width = 0u;
    UINT height = 0u;
    UINT depthOrArray = 0u;
    UINT slices = 1u;
    UINT mipLevels = 0u;
    UINT maxMips = 0u;
    bool oneDimensional = false;
    bool volume = false;
};

constexpr LayoutStatus validateTextureExtents(
    XG_RESOURCE_DIMENSION dimension,
    uint64_t width,
    UINT height,
    UINT depthOrArray,
    UINT requestedMips,
    UINT sampleCount,
    UINT sampleQuality,
    bool allowZeroSampleCount,
    ValidatedTextureExtents& out) noexcept
{
    out = {};
    const bool oneDimensional = (dimension == XG_RESOURCE_DIMENSION_TEXTURE1D);
    const bool twoDimensional = (dimension == XG_RESOURCE_DIMENSION_TEXTURE2D);
    const bool volume = (dimension == XG_RESOURCE_DIMENSION_TEXTURE3D);
    if (!oneDimensional && !twoDimensional && !volume) {
        return LayoutStatus::UnsupportedDimension;
    }
    const bool validSampleCount = allowZeroSampleCount
        ? (sampleCount <= 1u)
        : (sampleCount == 1u);
    if (!validSampleCount || sampleQuality != 0u) {
        return LayoutStatus::InvalidSampleDesc;
    }
    if (width == 0ull || width > kMaxTextureDimension) {
        return LayoutStatus::InvalidWidth;
    }
    if (height == 0u || height > kMaxTextureDimension || (oneDimensional && height != 1u)) {
        return LayoutStatus::InvalidHeight;
    }
    if (depthOrArray == 0u || depthOrArray > kMaxTextureArrayOrDepth) {
        return LayoutStatus::InvalidArrayOrDepth;
    }
    const UINT w = static_cast<UINT>(width);
    const UINT h = oneDimensional ? 1u : height;
    const UINT maxExtent = detail::maxUint(detail::maxUint(w, h), volume ? depthOrArray : 1u);
    const UINT maxMips = static_cast<UINT>(std::bit_width(maxExtent));
    const UINT mipLevels = requestedMips ? requestedMips : maxMips;
    if (mipLevels == 0u || mipLevels > maxMips || mipLevels > XG_MAX_MIPS) {
        return LayoutStatus::InvalidMipCount;
    }
    out.dimension = dimension;
    out.width = w;
    out.height = h;
    out.depthOrArray = depthOrArray;
    out.slices = volume ? 1u : depthOrArray;
    out.mipLevels = mipLevels;
    out.maxMips = maxMips;
    out.oneDimensional = oneDimensional;
    out.volume = volume;
    return LayoutStatus::Ok;
}

// ---------------------------------------------------------------------------
// Precomputed microtile lookup tables shared by XG and D3D12 CPU transfers
// ---------------------------------------------------------------------------

struct FastPattern2D {
    const Pattern* base{};
    UINT bpe{};
    UINT bpeShift{};
    UINT xShift{};
    UINT yShift{};
    UINT xMask{};
    UINT yMask{};
    UINT tileW{};
    UINT tileH{};
    UINT tileBytes{};
    UINT tileBytesShift{};
    UINT tileBytesMask{};
    UINT contigElems{};
    UINT contigBytes{};
    uint16_t xByte[256]{};
    uint16_t yByte[256]{};
    uint8_t decX[4][16]{};
    uint8_t decY[4][16]{};

    constexpr UINT encodeByte(UINT x, UINT y) const noexcept {
        return static_cast<UINT>(xByte[x]) + static_cast<UINT>(yByte[y]);
    }

    __forceinline void decodeFast(UINT index, UINT& x, UINT& y) const noexcept {
        const UINT n0 = index & 15u;
        const UINT n1 = (index >> 4u) & 15u;
        const UINT n2 = (index >> 8u) & 15u;
        const UINT n3 = (index >> 12u) & 15u;
        x = static_cast<UINT>(decX[0][n0] | decX[1][n1] | decX[2][n2] | decX[3][n3]);
        y = static_cast<UINT>(decY[0][n0] | decY[1][n1] | decY[2][n2] | decY[3][n3]);
    }
};

struct FastPattern3D {
    const Pattern3D* base{};
    UINT bpe{};
    UINT bpeShift{};
    UINT xShift{};
    UINT yShift{};
    UINT zShift{};
    UINT xMask{};
    UINT yMask{};
    UINT zMask{};
    UINT tileW{};
    UINT tileH{};
    UINT tileD{};
    UINT tileBytes{};
    UINT tileBytesShift{};
    UINT tileBytesMask{};
    UINT contigElems{};
    UINT contigBytes{};
    uint16_t xByte[64]{};
    uint16_t yByte[32]{};
    uint16_t zByte[32]{};
    uint8_t decX[4][16]{};
    uint8_t decY[4][16]{};
    uint8_t decZ[4][16]{};

    constexpr UINT encodeByte(UINT x, UINT y, UINT z) const noexcept {
        return static_cast<UINT>(xByte[x]) + static_cast<UINT>(yByte[y]) + static_cast<UINT>(zByte[z]);
    }

    __forceinline void decodeFast(UINT index, UINT& x, UINT& y, UINT& z) const noexcept {
        const UINT n0 = index & 15u;
        const UINT n1 = (index >> 4u) & 15u;
        const UINT n2 = (index >> 8u) & 15u;
        const UINT n3 = (index >> 12u) & 15u;
        x = static_cast<UINT>(decX[0][n0] | decX[1][n1] | decX[2][n2] | decX[3][n3]);
        y = static_cast<UINT>(decY[0][n0] | decY[1][n1] | decY[2][n2] | decY[3][n3]);
        z = static_cast<UINT>(decZ[0][n0] | decZ[1][n1] | decZ[2][n2] | decZ[3][n3]);
    }
};

constexpr FastPattern2D buildFastPattern2D(const Pattern& pat, UINT bpeShift) noexcept {
    FastPattern2D out{};
    out.base = &pat;
    out.bpeShift = bpeShift;
    out.bpe = 1u << bpeShift;
    out.xShift = pat.xCount;
    out.yShift = pat.yCount;
    out.tileW = pat.width();
    out.tileH = pat.height();
    out.xMask = out.tileW - 1u;
    out.yMask = out.tileH - 1u;
    out.tileBytes = out.tileW * out.tileH * out.bpe;
    out.tileBytesShift = out.xShift + out.yShift + bpeShift;
    out.tileBytesMask = out.tileBytes - 1u;

    UINT contigBits = 0u;
    while (contigBits < pat.xCount && pat.xBits[contigBits] == contigBits) {
        ++contigBits;
    }
    out.contigElems = 1u << contigBits;
    out.contigBytes = out.contigElems * out.bpe;

    const UINT maxX = out.tileW <= 256u ? out.tileW : 256u;
    const UINT maxY = out.tileH <= 256u ? out.tileH : 256u;
    for (UINT x = 0u; x < maxX; ++x) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.xCount; ++i) {
            idx |= ((x >> i) & 1u) << pat.xBits[i];
        }
        out.xByte[x] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT y = 0u; y < maxY; ++y) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.yCount; ++i) {
            idx |= ((y >> i) & 1u) << pat.yBits[i];
        }
        out.yByte[y] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT nib = 0u; nib < 4u; ++nib) {
        const UINT shift = nib * 4u;
        for (UINT v = 0u; v < 16u; ++v) {
            const UINT idx = v << shift;
            UINT dx = 0u, dy = 0u;
            pat.decode(idx, dx, dy);
            out.decX[nib][v] = static_cast<uint8_t>(dx);
            out.decY[nib][v] = static_cast<uint8_t>(dy);
        }
    }
    return out;
}

constexpr FastPattern3D buildFastPattern3D(const Pattern3D& pat, UINT bpeShift) noexcept {
    FastPattern3D out{};
    out.base = &pat;
    out.bpeShift = bpeShift;
    out.bpe = 1u << bpeShift;
    out.xShift = pat.xCount;
    out.yShift = pat.yCount;
    out.zShift = pat.zCount;
    out.tileW = pat.width();
    out.tileH = pat.height();
    out.tileD = pat.depth();
    out.xMask = out.tileW - 1u;
    out.yMask = out.tileH - 1u;
    out.zMask = out.tileD - 1u;
    out.tileBytes = pat.elements() * out.bpe;
    out.tileBytesShift = out.xShift + out.yShift + out.zShift + bpeShift;
    out.tileBytesMask = out.tileBytes - 1u;

    UINT contigBits = 0u;
    while (contigBits < pat.xCount && pat.xBits[contigBits] == contigBits) {
        ++contigBits;
    }
    out.contigElems = 1u << contigBits;
    out.contigBytes = out.contigElems * out.bpe;

    const UINT maxX = out.tileW <= 64u ? out.tileW : 64u;
    const UINT maxY = out.tileH <= 32u ? out.tileH : 32u;
    const UINT maxZ = out.tileD <= 32u ? out.tileD : 32u;
    for (UINT x = 0u; x < maxX; ++x) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.xCount; ++i) {
            idx |= ((x >> i) & 1u) << pat.xBits[i];
        }
        out.xByte[x] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT y = 0u; y < maxY; ++y) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.yCount; ++i) {
            idx |= ((y >> i) & 1u) << pat.yBits[i];
        }
        out.yByte[y] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT z = 0u; z < maxZ; ++z) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.zCount; ++i) {
            idx |= ((z >> i) & 1u) << pat.zBits[i];
        }
        out.zByte[z] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT nib = 0u; nib < 4u; ++nib) {
        const UINT shift = nib * 4u;
        for (UINT v = 0u; v < 16u; ++v) {
            const UINT idx = v << shift;
            UINT dx = 0u, dy = 0u, dz = 0u;
            pat.decode(idx, dx, dy, dz);
            out.decX[nib][v] = static_cast<uint8_t>(dx);
            out.decY[nib][v] = static_cast<uint8_t>(dy);
            out.decZ[nib][v] = static_cast<uint8_t>(dz);
        }
    }
    return out;
}

template <const Pattern (&Table)[5]>
constexpr std::array<FastPattern2D, 5> buildFastTable2D() noexcept {
    return {
        buildFastPattern2D(Table[0], 0u),
        buildFastPattern2D(Table[1], 1u),
        buildFastPattern2D(Table[2], 2u),
        buildFastPattern2D(Table[3], 3u),
        buildFastPattern2D(Table[4], 4u),
    };
}

template <const Pattern3D (&Table)[5]>
constexpr std::array<FastPattern3D, 5> buildFastTable3D() noexcept {
    return {
        buildFastPattern3D(Table[0], 0u),
        buildFastPattern3D(Table[1], 1u),
        buildFastPattern3D(Table[2], 2u),
        buildFastPattern3D(Table[3], 3u),
        buildFastPattern3D(Table[4], 4u),
    };
}

inline constexpr auto kFast256B_S = buildFastTable2D<tile256B_S>();
inline constexpr auto kFast256B_D = buildFastTable2D<tile256B_D>();
inline constexpr auto kFast4KiB_S = buildFastTable2D<tile4KiB_S>();
inline constexpr auto kFast4KiB_D = buildFastTable2D<tile4KiB_D>();
inline constexpr auto kFast64KiB_S = buildFastTable2D<tile64KiB_S>();
inline constexpr auto kFast64KiB_D = buildFastTable2D<tile64KiB_D>();

inline constexpr auto kFast256B_3D = buildFastTable3D<tile256B_3D>();
inline constexpr auto kFast4KiB_3D = buildFastTable3D<tile4KiB_3D>();
inline constexpr auto kFast64KiB_3D = buildFastTable3D<tile64KiB_3D>();

constexpr bool validateFastTables() noexcept {
    const auto validChunk = [](UINT c) constexpr noexcept {
        return c == 1u || c == 2u || c == 4u || c == 8u || c == 16u || c == 32u;
    };
    for (size_t i = 0u; i < 5u; ++i) {
        const UINT microW2D = kMicroBlock256_2D[i][0];
        const UINT microW3D = kMicroBlock256_3D[i][0];
        if (!validChunk(kFast256B_S[i].contigBytes) || !validChunk(kFast256B_D[i].contigBytes) ||
            !validChunk(kFast4KiB_S[i].contigBytes) || !validChunk(kFast4KiB_D[i].contigBytes) ||
            !validChunk(kFast64KiB_S[i].contigBytes) || !validChunk(kFast64KiB_D[i].contigBytes) ||
            !validChunk(kFast256B_3D[i].contigBytes) || !validChunk(kFast4KiB_3D[i].contigBytes) ||
            !validChunk(kFast64KiB_3D[i].contigBytes)) {
            return false;
        }
        if ((microW2D % kFast256B_S[i].contigElems) != 0u || (microW2D % kFast256B_D[i].contigElems) != 0u ||
            (microW2D % kFast4KiB_S[i].contigElems) != 0u || (microW2D % kFast4KiB_D[i].contigElems) != 0u ||
            (microW2D % kFast64KiB_S[i].contigElems) != 0u || (microW2D % kFast64KiB_D[i].contigElems) != 0u ||
            (microW3D % kFast256B_3D[i].contigElems) != 0u || (microW3D % kFast4KiB_3D[i].contigElems) != 0u ||
            (microW3D % kFast64KiB_3D[i].contigElems) != 0u) {
            return false;
        }
    }
    return true;
}
static_assert(validateFastTables(), "All RDNA2 fast patterns must have valid aligned chunk sizes");

// Exact additive fast patterns only (never resolves XOR/T or metadata-only Z).
inline constexpr const FastPattern2D* ordinaryFastPattern2D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    if (!isValidElementBytes(bytes)) return nullptr;
    const auto index = static_cast<size_t>(std::countr_zero(bytes));
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S: return &kFast256B_S[index];
    case XG_SWIZZLE_MODE_256B_D: return &kFast256B_D[index];
    case XG_SWIZZLE_MODE_4KB_S: return &kFast4KiB_S[index];
    case XG_SWIZZLE_MODE_4KB_D: return &kFast4KiB_D[index];
    case XG_SWIZZLE_MODE_64KB_S: return &kFast64KiB_S[index];
    case XG_SWIZZLE_MODE_64KB_D: return &kFast64KiB_D[index];
    default: return nullptr;
    }
}

inline constexpr const FastPattern3D* ordinaryFastPattern3D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    if (!isValidElementBytes(bytes)) return nullptr;
    const auto index = static_cast<size_t>(std::countr_zero(bytes));
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S: return &kFast256B_3D[index];
    case XG_SWIZZLE_MODE_4KB_S: return &kFast4KiB_3D[index];
    case XG_SWIZZLE_MODE_64KB_S: return &kFast64KiB_3D[index];
    default: return nullptr;
    }
}

// Block geometry fast patterns (for XOR/T and explicit metadata-only queries).
// Never use these LUTs for additive addressing unless addressKind == Standard.
inline constexpr const FastPattern2D* geometryFastPattern2D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    return ordinaryFastPattern2D(geometryMode2D(mode), bytes);
}

inline constexpr const FastPattern3D* geometryFastPattern3D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    return ordinaryFastPattern3D(geometryMode3D(mode), bytes);
}

// Map a Pattern / Pattern3D table pointer to its precomputed FastPattern table.
inline constexpr const FastPattern2D* fastPattern2DForPattern(const Pattern* pat, UINT bytes) noexcept {
    if (!pat || !isValidElementBytes(bytes)) return nullptr;
    const auto index = static_cast<size_t>(std::countr_zero(bytes));
    if (pat == &tile256B_S[index]) return &kFast256B_S[index];
    if (pat == &tile256B_D[index]) return &kFast256B_D[index];
    if (pat == &tile4KiB_S[index]) return &kFast4KiB_S[index];
    if (pat == &tile4KiB_D[index]) return &kFast4KiB_D[index];
    if (pat == &tile64KiB_S[index]) return &kFast64KiB_S[index];
    if (pat == &tile64KiB_D[index]) return &kFast64KiB_D[index];
    return nullptr;
}

inline constexpr const FastPattern3D* fastPattern3DForPattern(const Pattern3D* pat, UINT bytes) noexcept {
    if (!pat || !isValidElementBytes(bytes)) return nullptr;
    const auto index = static_cast<size_t>(std::countr_zero(bytes));
    if (pat == &tile256B_3D[index]) return &kFast256B_3D[index];
    if (pat == &tile4KiB_3D[index]) return &kFast4KiB_3D[index];
    if (pat == &tile64KiB_3D[index]) return &kFast64KiB_3D[index];
    return nullptr;
}

// Compile-time verification of every Gen9 GF(2) XOR equation against its
// canonical block geometry (uniqueness, element alignment, tile bounds, bijection).
constexpr bool verifyAllGen9XorEquations() noexcept {
    constexpr size_t count = sizeof(kGen9XorEquations) / sizeof(kGen9XorEquations[0]);
    for (size_t i = 0u; i < count; ++i) {
        const auto& eq = kGen9XorEquations[i];
        if ((eq.dimension != XG_RESOURCE_DIMENSION_TEXTURE2D &&
             eq.dimension != XG_RESOURCE_DIMENSION_TEXTURE3D) ||
            !isValidElementBytes(eq.bytes)) {
            return false;
        }
        for (size_t j = i + 1u; j < count; ++j) {
            if (kGen9XorEquations[j].dimension == eq.dimension &&
                kGen9XorEquations[j].bytes == eq.bytes &&
                kGen9XorEquations[j].mode == eq.mode) {
                return false;
            }
        }
        const auto mode = static_cast<XG_SWIZZLE_MODE>(eq.mode);
        const UINT bpeShift = static_cast<UINT>(std::countr_zero(eq.bytes));
        UINT xBits = 0u, yBits = 0u, zBits = 0u, tileBytes = 0u;
        if (eq.dimension == XG_RESOURCE_DIMENSION_TEXTURE2D) {
            const auto* fp = geometryFastPattern2D(mode, eq.bytes);
            if (!fp) return false;
            xBits = fp->xShift;
            yBits = fp->yShift;
            zBits = 0u;
            tileBytes = fp->tileBytes;
        } else {
            const auto* fp = geometryFastPattern3D(mode, eq.bytes);
            if (!fp) return false;
            xBits = fp->xShift;
            yBits = fp->yShift;
            zBits = fp->zShift;
            tileBytes = fp->tileBytes;
        }
        if (tileBytes != 4096u && tileBytes != 65536u) {
            return false;
        }
        const UINT bpeMask = eq.bytes - 1u;
        for (UINT k = 0u; k < 11u; ++k) {
            if (eq.x[k] >= tileBytes || (eq.x[k] & bpeMask) != 0u) return false;
            if (eq.y[k] >= tileBytes || (eq.y[k] & bpeMask) != 0u) return false;
        }
        for (UINT k = 0u; k < 8u; ++k) {
            if (eq.z[k] >= tileBytes || (eq.z[k] & bpeMask) != 0u) return false;
        }
        XorInverse inv{};
        if (!buildXorInverse(eq, bpeShift, xBits, yBits, zBits, inv)) {
            return false;
        }
    }
    return true;
}
static_assert(verifyAllGen9XorEquations(),
              "All Gen9 XOR equations must be unique, aligned, tile-bounded GF(2) bijections");

// ---------------------------------------------------------------------------
// Single authoritative swizzle/addressing plan resolver
// ---------------------------------------------------------------------------

enum class SwizzleAddressKind : uint8_t {
    Unavailable = 0, // layout metadata only; texel addressing/copies must fail
    Linear,
    Standard,        // exact additive microtile bijection
    Xor,             // exact Gen9 GF(2) XOR equation
};

struct SwizzlePlan {
    XG_SWIZZLE_MODE mode = XG_SWIZZLE_MODE_INVALID;
    SwizzleAddressKind addressKind = SwizzleAddressKind::Unavailable;
    const Pattern* pattern2d = nullptr;
    const Pattern3D* pattern3d = nullptr;
    const FastPattern2D* fast2d = nullptr;
    const FastPattern3D* fast3d = nullptr;
    const XorEquation* xorEq = nullptr;
    UINT blockW = 0u;
    UINT blockH = 0u;
    UINT blockD = 1u;
    UINT baseAlignmentBytes = 0u;
    bool thinVolume = false;
    bool tiled = false;
};

// Resolve exact geometry and addressing policy for (dimension, mode, bpe).
// When allowMetadataOnly == false (D3D12 UMA/SRV/detile), ONLY exact verified
// addressable modes succeed; unsupported or layout-only modes fail cleanly.
constexpr LayoutStatus resolveSwizzlePlan(
    XG_RESOURCE_DIMENSION dimension,
    XG_SWIZZLE_MODE mode,
    UINT bytesPerElement,
    bool allowMetadataOnly,
    SwizzlePlan& out) noexcept
{
    out = {};
    const bool oneDimensional = (dimension == XG_RESOURCE_DIMENSION_TEXTURE1D);
    const bool twoDimensional = (dimension == XG_RESOURCE_DIMENSION_TEXTURE2D);
    const bool volume = (dimension == XG_RESOURCE_DIMENSION_TEXTURE3D);
    if (!oneDimensional && !twoDimensional && !volume) {
        return LayoutStatus::UnsupportedDimension;
    }
    if (!isValidElementBytes(bytesPerElement)) {
        return LayoutStatus::UnsupportedFormat;
    }
    if (mode == XG_SWIZZLE_MODE_LINEAR) {
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Linear;
        out.blockW = kLinearAlignment / bytesPerElement;
        out.blockH = 1u;
        out.blockD = 1u;
        out.baseAlignmentBytes = kLinearAlignment;
        out.tiled = false;
        return LayoutStatus::Ok;
    }
    if (static_cast<UINT>(mode) > static_cast<UINT>(XG_SWIZZLE_MODE_VAR_R_X)) {
        return LayoutStatus::UnsupportedSwizzle;
    }
    if (isZOrderMode(mode) && bytesPerElement == 16u) {
        return LayoutStatus::UnsupportedZSwizzleElementSize;
    }

    if (oneDimensional || twoDimensional) {
        // Gen9 RDNA2 / GDKX 261000 treats tiled TEXTURE1D identically to thin
        // TEXTURE2D (height == 1, y == 0) across verified 2D Standard and XOR
        // swizzles, while keeping 4KB_Z / 64KB_Z metadata-only restricted to 2D.
        if (const auto* fp = ordinaryFastPattern2D(mode, bytesPerElement)) {
            out.mode = mode;
            out.addressKind = SwizzleAddressKind::Standard;
            out.fast2d = fp;
            out.pattern2d = fp->base;
            out.blockW = fp->base->pitchWidth;
            out.blockH = fp->base->pitchHeight;
            out.blockD = 1u;
            out.baseAlignmentBytes = fp->tileBytes;
            out.tiled = true;
            return LayoutStatus::Ok;
        }
        if (const auto* eq = xorEquation(XG_RESOURCE_DIMENSION_TEXTURE2D, bytesPerElement, static_cast<UINT>(mode))) {
            const auto* fp = geometryFastPattern2D(mode, bytesPerElement);
            if (!fp) return oneDimensional ? LayoutStatus::Unsupported1DSwizzle : LayoutStatus::UnsupportedSwizzle;
            out.mode = mode;
            out.addressKind = SwizzleAddressKind::Xor;
            out.xorEq = eq;
            out.fast2d = fp;
            out.pattern2d = fp->base;
            out.blockW = fp->base->pitchWidth;
            out.blockH = fp->base->pitchHeight;
            out.blockD = 1u;
            out.baseAlignmentBytes = fp->tileBytes;
            out.tiled = true;
            return LayoutStatus::Ok;
        }
        if (twoDimensional && allowMetadataOnly && (mode == XG_SWIZZLE_MODE_4KB_Z || mode == XG_SWIZZLE_MODE_64KB_Z)) {
            const auto index = static_cast<size_t>(std::countr_zero(bytesPerElement));
            const auto* fp = (mode == XG_SWIZZLE_MODE_4KB_Z) ? &kFast4KiB_S[index] : &kFast64KiB_S[index];
            out.mode = mode;
            out.addressKind = SwizzleAddressKind::Unavailable;
            out.fast2d = fp;
            out.pattern2d = fp->base;
            out.blockW = fp->base->pitchWidth;
            out.blockH = fp->base->pitchHeight;
            out.blockD = 1u;
            out.baseAlignmentBytes = fp->tileBytes;
            out.tiled = true;
            return LayoutStatus::Ok;
        }
        return oneDimensional ? LayoutStatus::Unsupported1DSwizzle : LayoutStatus::UnsupportedSwizzle;
    }

    // Volume (TEXTURE3D).
    if (isThinVolumeMode(mode)) {
        // Gen9 Z_X and R_X volume swizzles are thin: one 2D chain per depth slice.
        const auto* eq = xorEquation(XG_RESOURCE_DIMENSION_TEXTURE2D, bytesPerElement, static_cast<UINT>(mode));
        const auto* fp = geometryFastPattern2D(mode, bytesPerElement);
        if (!eq || !fp) return LayoutStatus::UnsupportedSwizzle;
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Xor;
        out.xorEq = eq;
        out.fast2d = fp;
        out.pattern2d = fp->base;
        out.blockW = fp->base->pitchWidth;
        out.blockH = fp->base->pitchHeight;
        out.blockD = 1u;
        out.baseAlignmentBytes = fp->tileBytes;
        out.thinVolume = true;
        out.tiled = true;
        return LayoutStatus::Ok;
    }
    if (const auto* fp3 = ordinaryFastPattern3D(mode, bytesPerElement)) {
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Standard;
        out.fast3d = fp3;
        out.pattern3d = fp3->base;
        out.blockW = fp3->tileW;
        out.blockH = fp3->tileH;
        out.blockD = fp3->tileD;
        out.baseAlignmentBytes = fp3->tileBytes;
        out.tiled = true;
        return LayoutStatus::Ok;
    }
    if (const auto* eq = xorEquation(XG_RESOURCE_DIMENSION_TEXTURE3D, bytesPerElement, static_cast<UINT>(mode))) {
        const auto* fp3 = geometryFastPattern3D(mode, bytesPerElement);
        if (!fp3) return LayoutStatus::UnsupportedSwizzle;
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Xor;
        out.xorEq = eq;
        out.fast3d = fp3;
        out.pattern3d = fp3->base;
        out.blockW = fp3->tileW;
        out.blockH = fp3->tileH;
        out.blockD = fp3->tileD;
        out.baseAlignmentBytes = fp3->tileBytes;
        out.tiled = true;
        return LayoutStatus::Ok;
    }
    if (allowMetadataOnly && mode == XG_SWIZZLE_MODE_64KB_D_X) {
        // SDK reports layout metadata with EquationIndex = UINT32_MAX for 3D 64KB_D_X at 8B/16B.
        const auto* fp3 = geometryFastPattern3D(mode, bytesPerElement);
        if (!fp3) return LayoutStatus::UnsupportedSwizzle;
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Unavailable;
        out.fast3d = fp3;
        out.pattern3d = fp3->base;
        out.blockW = fp3->tileW;
        out.blockH = fp3->tileH;
        out.blockD = fp3->tileD;
        out.baseAlignmentBytes = fp3->tileBytes;
        out.tiled = true;
        return LayoutStatus::Ok;
    }
    return LayoutStatus::UnsupportedSwizzle;
}

// Gen9 public EquationIndex reported by IXGTextureAddressComputer::GetSwizzlePatternInfo.
constexpr UINT32 swizzleEquationIndex(
    XG_RESOURCE_DIMENSION dimension, XG_SWIZZLE_MODE mode, UINT bpeShift) noexcept
{
    if (bpeShift > 4u) return UINT32_MAX;
    UINT base = UINT32_MAX;
    if (dimension == XG_RESOURCE_DIMENSION_TEXTURE2D) {
        switch (mode) {
        case XG_SWIZZLE_MODE_256B_S: base = 0u; break;
        case XG_SWIZZLE_MODE_256B_D: base = 5u; break;
        case XG_SWIZZLE_MODE_4KB_S: base = 10u; break;
        case XG_SWIZZLE_MODE_4KB_D: base = 15u; break;
        case XG_SWIZZLE_MODE_64KB_S: base = 20u; break;
        case XG_SWIZZLE_MODE_64KB_D: base = 25u; break;
        case XG_SWIZZLE_MODE_64KB_S_T: base = 30u; break;
        case XG_SWIZZLE_MODE_64KB_D_T: base = 35u; break;
        case XG_SWIZZLE_MODE_4KB_S_X: base = 40u; break;
        case XG_SWIZZLE_MODE_4KB_D_X: base = 45u; break;
        case XG_SWIZZLE_MODE_64KB_Z_X: if (bpeShift < 4u) base = 50u; break;
        case XG_SWIZZLE_MODE_64KB_S_X: base = 55u; break;
        case XG_SWIZZLE_MODE_64KB_D_X: base = 60u; break;
        case XG_SWIZZLE_MODE_64KB_R_X: base = 65u; break;
        default: break;
        }
    } else if (dimension == XG_RESOURCE_DIMENSION_TEXTURE3D) {
        switch (mode) {
        case XG_SWIZZLE_MODE_4KB_S: base = 80u; break;
        case XG_SWIZZLE_MODE_64KB_S: base = 85u; break;
        case XG_SWIZZLE_MODE_64KB_S_T: base = 90u; break;
        case XG_SWIZZLE_MODE_4KB_S_X: base = 95u; break;
        case XG_SWIZZLE_MODE_64KB_Z_X: if (bpeShift < 4u) base = 100u; break;
        case XG_SWIZZLE_MODE_64KB_S_X: base = 105u; break;
        case XG_SWIZZLE_MODE_64KB_D_X: if (bpeShift < 3u) base = 110u; break;
        case XG_SWIZZLE_MODE_64KB_R_X: base = 113u; break;
        default: break;
        }
    }
    return (base != UINT32_MAX) ? (base + bpeShift) : UINT32_MAX;
}

// ---------------------------------------------------------------------------
// Authoritative Linear and Tiled mip-chain layout planners
// ---------------------------------------------------------------------------

// Layout math shared by XG's public metadata and D3D12's transfer windows.
// A nominal tail offset is not necessarily a safe start of a physical copy.
constexpr UINT mipElements(UINT dimension, UINT level, UINT texels) noexcept {
    const UINT shifted = level < 32u ? dimension >> level : 0u;
    return ((shifted ? shifted : 1u) + texels - 1u) / texels;
}

constexpr size_t computeTotalSlabs(UINT depthOrArray, UINT blockD) noexcept {
    if (depthOrArray == 0u || blockD == 0u) return 0u;
    return align(static_cast<size_t>(depthOrArray), static_cast<size_t>(blockD)) / static_cast<size_t>(blockD);
}

constexpr bool computeTotalSizeBytes(size_t slabStrideBytes, size_t totalSlabs, size_t& outTotalBytes) noexcept {
    outTotalBytes = 0u;
    if (totalSlabs > 0u && slabStrideBytes > SIZE_MAX / totalSlabs) {
        return false;
    }
    outTotalBytes = slabStrideBytes * totalSlabs;
    return true;
}

struct LinearMipChain {
    LinearMipStorage mips[XG_MAX_MIPS]{};
    size_t sliceStrideBytes = 0u;
    bool valid = false;
};

// Single authoritative Gen9 linear mip-chain planner: smallest mip first,
// ceil-padded mip extents, 256-byte row alignment (or explicit mip0 pitch).
constexpr LinearMipChain planLinearMipChain(
    UINT levels, UINT width, UINT height, Format format,
    UINT explicitMip0PitchBytes = 0u) noexcept
{
    LinearMipChain result{};
    if (levels == 0u || levels > XG_MAX_MIPS ||
        !isValidElementBytes(format.bytes) || format.texels == 0u) {
        return result;
    }
    if (explicitMip0PitchBytes != 0u && (explicitMip0PitchBytes % format.bytes) != 0u) {
        return result;
    }
    size_t cursor = 0u;
    for (UINT i = levels; i > 0u; --i) {
        const UINT level = i - 1u;
        const UINT paddedW = paddedMipElements(width, level, format.texels);
        const UINT paddedH = paddedMipElements(height, level, format.texels);
        if (paddedW == 0u || paddedH == 0u) {
            return {};
        }
        const UINT explicitPitch = (level == 0u) ? explicitMip0PitchBytes : 0u;
        const size_t minRowBytes = static_cast<size_t>(paddedW) * format.bytes;
        if (explicitPitch != 0u && explicitPitch < minRowBytes) {
            return {};
        }
        const size_t rowBytes = explicitPitch
            ? static_cast<size_t>(explicitPitch)
            : align(minRowBytes, kLinearAlignment);
        if (rowBytes == 0u || static_cast<size_t>(paddedH) > SIZE_MAX / rowBytes) {
            return {};
        }
        const size_t sliceBytes = rowBytes * static_cast<size_t>(paddedH);
        if (sliceBytes > SIZE_MAX - cursor) {
            return {};
        }
        const UINT pitchElements = static_cast<UINT>(rowBytes / format.bytes);
        result.mips[level] = LinearMipStorage{pitchElements, paddedH, cursor, sliceBytes};
        cursor += sliceBytes;
    }
    result.sliceStrideBytes = cursor;
    result.valid = true;
    return result;
}

struct TiledMipStorage {
    UINT pitchElements = 0u;
    UINT paddedHeight = 0u;
    MipTailLocation tailLocation{};
    size_t offsetBytes = 0u;
    size_t nominalSliceBytes = 0u;
};
struct TiledMipChain {
    MipTailPlan tail{};
    TiledMipStorage mips[XG_MAX_MIPS]{};
    size_t slabStrideBytes = 0u;
    bool valid = false;
};

// Inputs have already been validated by the respective descriptor frontends.
// For thick layouts a slab spans blockD depth slices.
constexpr TiledMipChain planTiledMipChain(
    UINT levels, UINT width, UINT height, Format format,
    UINT blockW, UINT blockH, UINT blockD, bool thick, bool volume,
    XG_SWIZZLE_MODE mode) noexcept
{
    TiledMipChain result{};
    if (levels == 0u || levels > XG_MAX_MIPS ||
        !isValidElementBytes(format.bytes) || format.texels == 0u ||
        blockW == 0u || blockH == 0u || blockD == 0u) {
        return result;
    }
    UINT paddedW[XG_MAX_MIPS]{}, paddedH[XG_MAX_MIPS]{};
    for (UINT level = 0u; level < levels; ++level) {
        paddedW[level] = paddedMipElements(width, level, format.texels);
        paddedH[level] = paddedMipElements(height, level, format.texels);
    }
    const size_t tileBytes = size_t(blockW) * blockH * blockD * format.bytes;
    if (tileBytes == 0u || !std::has_single_bit(tileBytes)) {
        return result;
    }
    const UINT blockLog2 = static_cast<UINT>(std::countr_zero(tileBytes));
    const UINT bpeShift = static_cast<UINT>(std::countr_zero(format.bytes));
    result.tail = planMipTail(levels, paddedW, paddedH, blockLog2, blockW, blockH,
                              bpeShift, thick, volume, mode);
    size_t cursor = 0u;
    if (result.tail.first < levels) {
        cursor = tileBytes;
        UINT pitch = result.tail.width, heightElements = result.tail.height;
        for (UINT level = result.tail.first; level < levels; ++level) {
            auto& mip = result.mips[level];
            mip.pitchElements = pitch;
            mip.paddedHeight = heightElements;
            mip.tailLocation = mipTailLocation(result.tail, level, blockLog2, bpeShift);
            mip.offsetBytes = mip.tailLocation.offsetBytes;
            mip.nominalSliceBytes = size_t(pitch) * heightElements * format.bytes;
            pitch = (pitch >> 1u) > result.tail.microW ? pitch >> 1u : result.tail.microW;
            heightElements = (heightElements >> 1u) > result.tail.microH
                ? heightElements >> 1u : result.tail.microH;
        }
    }
    for (UINT i = result.tail.first; i > 0u; --i) {
        const UINT level = i - 1u;
        auto& mip = result.mips[level];
        const UINT w = levels == 1u ? mipElements(width, level, format.texels) : paddedW[level];
        const UINT h = levels == 1u ? mipElements(height, level, format.texels) : paddedH[level];
        mip.pitchElements = static_cast<UINT>(align(w, blockW));
        mip.paddedHeight = static_cast<UINT>(align(h, blockH));
        mip.offsetBytes = cursor;
        const size_t rowBytes = static_cast<size_t>(mip.pitchElements) * format.bytes;
        if (rowBytes == 0u || static_cast<size_t>(mip.paddedHeight) > SIZE_MAX / rowBytes) {
            return {};
        }
        mip.nominalSliceBytes = rowBytes * static_cast<size_t>(mip.paddedHeight);
        if (mip.nominalSliceBytes > SIZE_MAX / blockD) {
            return {};
        }
        const size_t mipSlabBytes = mip.nominalSliceBytes * blockD;
        if (mipSlabBytes > SIZE_MAX - cursor) {
            return {};
        }
        cursor += mipSlabBytes;
    }
    result.slabStrideBytes = cursor;
    result.valid = true;
    return result;
}

} // namespace rdna2
