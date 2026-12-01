#pragma once

#include "../xg_xs/rdna2_tiling.h"
#include "../xg_xs/rdna2_xor_equations.h"
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace rdna2 {

namespace detail {

constexpr UINT maxUint(UINT a, UINT b) noexcept { return a > b ? a : b; }
constexpr size_t minSize(size_t a, size_t b) noexcept { return a < b ? a : b; }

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
        for (UINT k = 0u; k < 7u; ++k) {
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

    if (oneDimensional) {
        // Only SDK-observed 1D Z_X / R_X have tiled geometry (metadata-only).
        // Never alias 1D resources onto 2D additive or XOR data paths.
        if (allowMetadataOnly && (mode == XG_SWIZZLE_MODE_64KB_Z_X || mode == XG_SWIZZLE_MODE_64KB_R_X)) {
            const auto* fp = geometryFastPattern2D(mode, bytesPerElement);
            if (!fp) return LayoutStatus::Unsupported1DSwizzle;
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
        return LayoutStatus::Unsupported1DSwizzle;
    }

    if (twoDimensional) {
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
            if (!fp) return LayoutStatus::UnsupportedSwizzle;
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
        if (allowMetadataOnly && (mode == XG_SWIZZLE_MODE_4KB_Z || mode == XG_SWIZZLE_MODE_64KB_Z)) {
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
        return LayoutStatus::UnsupportedSwizzle;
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

// ---------------------------------------------------------------------------
// Unified CPU tile / detile / linear subresource transfer core
// ---------------------------------------------------------------------------

// Convert a single 16-bit DXGI_FORMAT_B4G4R4A4_UNORM texel (B=[3:0], G=[7:4],
// R=[11:8], A=[15:12]) into 32-bit DXGI_FORMAT_R8G8B8A8_UNORM bytes.
inline void convertB4G4R4A4ToR8G8B8A8(uint16_t packed, std::byte* dstRgba) noexcept {
    const uint8_t b4 = static_cast<uint8_t>((packed >> 0u) & 0xFu);
    const uint8_t g4 = static_cast<uint8_t>((packed >> 4u) & 0xFu);
    const uint8_t r4 = static_cast<uint8_t>((packed >> 8u) & 0xFu);
    const uint8_t a4 = static_cast<uint8_t>((packed >> 12u) & 0xFu);
    dstRgba[0] = static_cast<std::byte>((r4 << 4u) | r4);
    dstRgba[1] = static_cast<std::byte>((g4 << 4u) | g4);
    dstRgba[2] = static_cast<std::byte>((b4 << 4u) | b4);
    dstRgba[3] = static_cast<std::byte>((a4 << 4u) | a4);
}

template <bool Into>
using TiledBytePtr = std::conditional_t<Into, std::byte*, const std::byte*>;

template <bool Into>
using LinearBytePtr = std::conditional_t<Into, const std::byte*, std::byte*>;

namespace transfer_detail {

template <bool Into, size_t Bytes>
__forceinline void copyFixed(TiledBytePtr<Into> tiledBase, LinearBytePtr<Into> linearBase,
                             size_t tiledOff, size_t linearOff) noexcept {
    if constexpr (Into) {
        std::memcpy(tiledBase + tiledOff, linearBase + linearOff, Bytes);
    } else {
        std::memcpy(linearBase + linearOff, tiledBase + tiledOff, Bytes);
    }
}

template <bool Into, bool ExpandB4G4R4A4>
__forceinline void copyElement(TiledBytePtr<Into> tiledBase, LinearBytePtr<Into> linearBase,
                               size_t tiledOff, size_t linearOff, UINT srcBpe) noexcept {
    if constexpr (!Into && ExpandB4G4R4A4) {
        uint16_t packed = 0u;
        std::memcpy(&packed, tiledBase + tiledOff, sizeof(packed));
        convertB4G4R4A4ToR8G8B8A8(packed, linearBase + linearOff);
    } else {
        switch (srcBpe) {
        case 1u:  copyFixed<Into, 1u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 2u:  copyFixed<Into, 2u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 4u:  copyFixed<Into, 4u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 8u:  copyFixed<Into, 8u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 16u: copyFixed<Into, 16u>(tiledBase, linearBase, tiledOff, linearOff); break;
        default:
            if constexpr (Into) {
                std::memcpy(tiledBase + tiledOff, linearBase + linearOff, srcBpe);
            } else {
                std::memcpy(linearBase + linearOff, tiledBase + tiledOff, srcBpe);
            }
            break;
        }
    }
}

// Overflow-checked validation of a 2D/3D linear buffer footprint.
inline constexpr bool validateLinearSpan(
    UINT widthElements, UINT heightElements, UINT depthSlices,
    UINT elemBytes, size_t rowPitchBytes, size_t slicePitchBytes,
    size_t capacityBytes) noexcept
{
    if (widthElements == 0u || heightElements == 0u || depthSlices == 0u || elemBytes == 0u) {
        return false;
    }
    if (static_cast<size_t>(widthElements) > SIZE_MAX / elemBytes) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(widthElements) * elemBytes;
    if (rowPitchBytes < rowBytes) {
        return false;
    }
    if (static_cast<size_t>(heightElements - 1u) > SIZE_MAX / rowPitchBytes) {
        return false;
    }
    const size_t lastRowOff = static_cast<size_t>(heightElements - 1u) * rowPitchBytes;
    if (rowBytes > SIZE_MAX - lastRowOff) {
        return false;
    }
    if (depthSlices > 1u && slicePitchBytes > SIZE_MAX / static_cast<size_t>(depthSlices - 1u)) {
        return false;
    }
    const size_t lastSliceOff = (depthSlices > 1u)
        ? static_cast<size_t>(depthSlices - 1u) * slicePitchBytes
        : 0u;
    if (lastRowOff + rowBytes > SIZE_MAX - lastSliceOff) {
        return false;
    }
    return (lastSliceOff + lastRowOff + rowBytes) <= capacityBytes;
}

template <bool Into, bool ExpandB4G4R4A4, size_t ChunkBytes>
inline bool copyTiled2DKernel(
    TiledBytePtr<Into> tiledBase, LinearBytePtr<Into> linearBase,
    const FastPattern2D& pat,
    UINT width, UINT height, UINT depthSlices,
    UINT pitchElements, UINT tailX, UINT tailY, bool inMipTail,
    size_t tiledSliceStrideBytes, size_t tiledSliceLimitBytes, size_t tiledCapacityBytes,
    size_t tailBaseBytes, size_t linearRowPitchBytes, size_t linearSlicePitchBytes,
    UINT linearElemBytes) noexcept
{
    const UINT bpe = pat.bpe;
    const UINT contigElems = pat.contigElems;
    const uint16_t* const xByte = pat.xByte;
    const uint16_t* const yByte = pat.yByte;

    if (inMipTail) {
        const bool checkBounds =
            (tailBaseBytes != 0u || tiledSliceLimitBytes != SIZE_MAX || tiledCapacityBytes != SIZE_MAX);
        const bool chunkAligned = !ExpandB4G4R4A4 && ((tailX & (contigElems - 1u)) == 0u);
        const UINT fullChunksX = chunkAligned ? (width & ~(contigElems - 1u)) : 0u;

        for (UINT z = 0u; z < depthSlices; ++z) {
            if (tiledCapacityBytes != SIZE_MAX && tiledSliceStrideBytes > 0u &&
                static_cast<size_t>(z) > tiledCapacityBytes / tiledSliceStrideBytes) {
                return false;
            }
            const size_t srcSliceBase = static_cast<size_t>(z) * tiledSliceStrideBytes;
            const size_t sliceLimit = (tiledCapacityBytes == SIZE_MAX)
                ? tiledSliceLimitBytes
                : detail::minSize(tiledSliceLimitBytes, tiledCapacityBytes - srcSliceBase);
            const size_t linSliceBase = static_cast<size_t>(z) * linearSlicePitchBytes;

            for (UINT y = 0u; y < height; ++y) {
                const size_t yTileOff = static_cast<size_t>(yByte[tailY + y]);
                size_t linOff = linSliceBase + static_cast<size_t>(y) * linearRowPitchBytes;
                if constexpr (!ExpandB4G4R4A4) {
                    for (UINT x = 0u; x < fullChunksX; x += contigElems, linOff += ChunkBytes) {
                        const size_t byteInTile = yTileOff + static_cast<size_t>(xByte[tailX + x]);
                        if (checkBounds) {
                            if (byteInTile < tailBaseBytes) return false;
                            const size_t inSliceOff = byteInTile - tailBaseBytes;
                            if (inSliceOff > sliceLimit || ChunkBytes > sliceLimit - inSliceOff) return false;
                            copyFixed<Into, ChunkBytes>(tiledBase, linearBase, srcSliceBase + inSliceOff, linOff);
                        } else {
                            copyFixed<Into, ChunkBytes>(tiledBase, linearBase, srcSliceBase + byteInTile, linOff);
                        }
                    }
                }
                for (UINT x = fullChunksX; x < width; ++x, linOff += linearElemBytes) {
                    const size_t byteInTile = yTileOff + static_cast<size_t>(xByte[tailX + x]);
                    if (checkBounds) {
                        if (byteInTile < tailBaseBytes) return false;
                        const size_t inSliceOff = byteInTile - tailBaseBytes;
                        if (inSliceOff > sliceLimit || bpe > sliceLimit - inSliceOff) return false;
                        copyElement<Into, ExpandB4G4R4A4>(tiledBase, linearBase, srcSliceBase + inSliceOff, linOff, bpe);
                    } else {
                        copyElement<Into, ExpandB4G4R4A4>(tiledBase, linearBase, srcSliceBase + byteInTile, linOff, bpe);
                    }
                }
            }
        }
        return true;
    }

    const UINT tileW = pat.tileW;
    const UINT tileH = pat.tileH;
    const UINT fullTilesX = width >> pat.xShift;
    const UINT remX = width & pat.xMask;
    const UINT fullTilesY = height >> pat.yShift;
    const UINT remY = height & pat.yMask;
    const UINT totalTilesY = fullTilesY + (remY ? 1u : 0u);
    const UINT tilesPerRow = pitchElements >> pat.xShift;
    const size_t tileRowStrideBytes = static_cast<size_t>(tilesPerRow) << pat.tileBytesShift;
    const size_t tileLinearWBytes = static_cast<size_t>(tileW) * linearElemBytes;
    const UINT remFullChunksX = ExpandB4G4R4A4 ? 0u : (remX & ~(contigElems - 1u));

    for (UINT z = 0u; z < depthSlices; ++z) {
        const size_t sliceTiledBase = static_cast<size_t>(z) * tiledSliceStrideBytes;
        const size_t sliceLinearBase = static_cast<size_t>(z) * linearSlicePitchBytes;

        for (UINT ty = 0u; ty < totalTilesY; ++ty) {
            const UINT rows = (ty < fullTilesY) ? tileH : remY;
            const size_t tileRowBase = sliceTiledBase + static_cast<size_t>(ty) * tileRowStrideBytes;
            const size_t linTileRowBase = sliceLinearBase + static_cast<size_t>(ty) * tileH * linearRowPitchBytes;

            for (UINT tx = 0u; tx < fullTilesX; ++tx) {
                const size_t tileBase = tileRowBase + (static_cast<size_t>(tx) << pat.tileBytesShift);
                const size_t linTileBase = linTileRowBase + static_cast<size_t>(tx) * tileLinearWBytes;
                for (UINT my = 0u; my < rows; ++my) {
                    const size_t tiledY = tileBase + yByte[my];
                    size_t linOff = linTileBase + static_cast<size_t>(my) * linearRowPitchBytes;
                    if constexpr (!ExpandB4G4R4A4) {
                        for (UINT mx = 0u; mx < tileW; mx += contigElems, linOff += ChunkBytes) {
                            copyFixed<Into, ChunkBytes>(tiledBase, linearBase, tiledY + xByte[mx], linOff);
                        }
                    } else {
                        for (UINT mx = 0u; mx < tileW; ++mx, linOff += linearElemBytes) {
                            copyElement<Into, true>(tiledBase, linearBase, tiledY + xByte[mx], linOff, bpe);
                        }
                    }
                }
            }

            if (remX != 0u) {
                const size_t tileBase = tileRowBase + (static_cast<size_t>(fullTilesX) << pat.tileBytesShift);
                const size_t linTileBase = linTileRowBase + static_cast<size_t>(fullTilesX) * tileLinearWBytes;
                for (UINT my = 0u; my < rows; ++my) {
                    const size_t tiledY = tileBase + yByte[my];
                    size_t linOff = linTileBase + static_cast<size_t>(my) * linearRowPitchBytes;
                    if constexpr (!ExpandB4G4R4A4) {
                        for (UINT mx = 0u; mx < remFullChunksX; mx += contigElems, linOff += ChunkBytes) {
                            copyFixed<Into, ChunkBytes>(tiledBase, linearBase, tiledY + xByte[mx], linOff);
                        }
                    }
                    for (UINT mx = remFullChunksX; mx < remX; ++mx, linOff += linearElemBytes) {
                        copyElement<Into, ExpandB4G4R4A4>(tiledBase, linearBase, tiledY + xByte[mx], linOff, bpe);
                    }
                }
            }
        }
    }
    return true;
}

template <bool Into, bool ExpandB4G4R4A4, size_t ChunkBytes>
inline void copyTiled3DKernel(
    TiledBytePtr<Into> tiledBase, LinearBytePtr<Into> linearBase,
    const FastPattern3D& pat,
    UINT width, UINT height, UINT depthSlices,
    UINT pitchElements, UINT tailX, UINT tailY, bool inMipTail,
    size_t tiledSlabStrideBytes, size_t linearRowPitchBytes, size_t linearSlicePitchBytes,
    UINT linearElemBytes) noexcept
{
    const UINT bpe = pat.bpe;
    const UINT contigElems = pat.contigElems;
    const uint16_t* const xByte = pat.xByte;
    const uint16_t* const yByte = pat.yByte;
    const uint16_t* const zByte = pat.zByte;

    const UINT tileW = pat.tileW;
    const UINT tileH = pat.tileH;
    const UINT tileD = pat.tileD;

    if (inMipTail) {
        const bool chunkAligned = !ExpandB4G4R4A4 && ((tailX & (contigElems - 1u)) == 0u);
        const UINT fullChunksX = chunkAligned ? (width & ~(contigElems - 1u)) : 0u;
        for (UINT z = 0u; z < depthSlices; ++z) {
            const size_t slab = static_cast<size_t>(z >> pat.zShift);
            const UINT mz = z & pat.zMask;
            const size_t tiledZ = slab * tiledSlabStrideBytes + zByte[mz];
            const size_t linZ = static_cast<size_t>(z) * linearSlicePitchBytes;
            for (UINT y = 0u; y < height; ++y) {
                const size_t tiledZY = tiledZ + yByte[tailY + y];
                size_t linOff = linZ + static_cast<size_t>(y) * linearRowPitchBytes;
                if constexpr (!ExpandB4G4R4A4) {
                    for (UINT x = 0u; x < fullChunksX; x += contigElems, linOff += ChunkBytes) {
                        copyFixed<Into, ChunkBytes>(tiledBase, linearBase, tiledZY + xByte[tailX + x], linOff);
                    }
                }
                for (UINT x = fullChunksX; x < width; ++x, linOff += linearElemBytes) {
                    copyElement<Into, ExpandB4G4R4A4>(tiledBase, linearBase, tiledZY + xByte[tailX + x], linOff, bpe);
                }
            }
        }
        return;
    }

    const UINT fullTilesX = width >> pat.xShift;
    const UINT remX = width & pat.xMask;
    const UINT fullTilesY = height >> pat.yShift;
    const UINT remY = height & pat.yMask;
    const UINT fullTilesZ = depthSlices >> pat.zShift;
    const UINT remZ = depthSlices & pat.zMask;
    const UINT totalTilesY = fullTilesY + (remY ? 1u : 0u);
    const UINT totalTilesZ = fullTilesZ + (remZ ? 1u : 0u);
    const size_t tilesX = pitchElements >> pat.xShift;
    const size_t tileLinearWBytes = static_cast<size_t>(tileW) * linearElemBytes;
    const UINT remFullChunksX = ExpandB4G4R4A4 ? 0u : (remX & ~(contigElems - 1u));

    for (UINT tz = 0u; tz < totalTilesZ; ++tz) {
        const UINT slices = (tz < fullTilesZ) ? tileD : remZ;
        const size_t tileZBase = static_cast<size_t>(tz) * tiledSlabStrideBytes;
        const size_t linZBase = static_cast<size_t>(tz) * tileD * linearSlicePitchBytes;

        for (UINT ty = 0u; ty < totalTilesY; ++ty) {
            const UINT rows = (ty < fullTilesY) ? tileH : remY;
            const size_t tileZYBase = tileZBase + ((static_cast<size_t>(ty) * tilesX) << pat.tileBytesShift);
            const size_t linZYBase = linZBase + static_cast<size_t>(ty) * tileH * linearRowPitchBytes;

            for (UINT tx = 0u; tx < fullTilesX; ++tx) {
                const size_t tileBase = tileZYBase + (static_cast<size_t>(tx) << pat.tileBytesShift);
                const size_t linTileBase = linZYBase + static_cast<size_t>(tx) * tileLinearWBytes;
                for (UINT mz = 0u; mz < slices; ++mz) {
                    const size_t tiledZ = tileBase + zByte[mz];
                    const size_t linSlice = linTileBase + static_cast<size_t>(mz) * linearSlicePitchBytes;
                    for (UINT my = 0u; my < rows; ++my) {
                        const size_t tiledZY = tiledZ + yByte[my];
                        size_t linOff = linSlice + static_cast<size_t>(my) * linearRowPitchBytes;
                        if constexpr (!ExpandB4G4R4A4) {
                            for (UINT mx = 0u; mx < tileW; mx += contigElems, linOff += ChunkBytes) {
                                copyFixed<Into, ChunkBytes>(tiledBase, linearBase, tiledZY + xByte[mx], linOff);
                            }
                        } else {
                            for (UINT mx = 0u; mx < tileW; ++mx, linOff += linearElemBytes) {
                                copyElement<Into, true>(tiledBase, linearBase, tiledZY + xByte[mx], linOff, bpe);
                            }
                        }
                    }
                }
            }

            if (remX != 0u) {
                const size_t tileBase = tileZYBase + (static_cast<size_t>(fullTilesX) << pat.tileBytesShift);
                const size_t linTileBase = linZYBase + static_cast<size_t>(fullTilesX) * tileLinearWBytes;
                for (UINT mz = 0u; mz < slices; ++mz) {
                    const size_t tiledZ = tileBase + zByte[mz];
                    const size_t linSlice = linTileBase + static_cast<size_t>(mz) * linearSlicePitchBytes;
                    for (UINT my = 0u; my < rows; ++my) {
                        const size_t tiledZY = tiledZ + yByte[my];
                        size_t linOff = linSlice + static_cast<size_t>(my) * linearRowPitchBytes;
                        if constexpr (!ExpandB4G4R4A4) {
                            for (UINT mx = 0u; mx < remFullChunksX; mx += contigElems, linOff += ChunkBytes) {
                                copyFixed<Into, ChunkBytes>(tiledBase, linearBase, tiledZY + xByte[mx], linOff);
                            }
                        }
                        for (UINT mx = remFullChunksX; mx < remX; ++mx, linOff += linearElemBytes) {
                            copyElement<Into, ExpandB4G4R4A4>(tiledBase, linearBase, tiledZY + xByte[mx], linOff, bpe);
                        }
                    }
                }
            }
        }
    }
}

} // namespace transfer_detail

struct LinearTransferDesc {
    UINT widthElements = 0u;
    UINT heightElements = 0u;
    UINT depthSlices = 1u;
    UINT srcElemBytes = 0u;
    UINT linearElemBytes = 0u;
    size_t tiledRowPitchBytes = 0u;
    size_t tiledSliceStrideBytes = 0u;
    size_t linearRowPitchBytes = 0u;
    size_t linearSlicePitchBytes = 0u;
    size_t tiledCapacityBytes = SIZE_MAX;
    size_t linearCapacityBytes = SIZE_MAX;
};

// Trivial locals only (no C++ destructors or allocations), safe under MSVC SEH.
template <bool Into, bool ExpandB4G4R4A4 = false>
inline bool transferLinearSubresource(
    const LinearTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4), "B4G4R4A4 expansion is only valid when detiling");
    if (!tiledBase || !linearBase) return false;
    if constexpr (ExpandB4G4R4A4) {
        if (d.srcElemBytes != 2u || d.linearElemBytes != 4u) return false;
    } else {
        if (d.srcElemBytes != d.linearElemBytes) return false;
    }
    if (!transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.srcElemBytes, d.tiledRowPitchBytes, d.tiledSliceStrideBytes, d.tiledCapacityBytes) ||
        !transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.linearElemBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }

    const size_t srcRowBytes = static_cast<size_t>(d.widthElements) * d.srcElemBytes;
    if constexpr (!ExpandB4G4R4A4) {
        const bool tightRows = (d.linearRowPitchBytes == srcRowBytes && d.tiledRowPitchBytes == srcRowBytes);
        if (tightRows) {
            const size_t activeSliceBytes = static_cast<size_t>(d.heightElements) * srcRowBytes;
            if (d.depthSlices == 1u ||
                (d.linearSlicePitchBytes == activeSliceBytes &&
                 d.tiledSliceStrideBytes == activeSliceBytes)) {
                const size_t totalBytes = static_cast<size_t>(d.depthSlices) * activeSliceBytes;
                if constexpr (Into) {
                    std::memcpy(tiledBase, linearBase, totalBytes);
                } else {
                    std::memcpy(linearBase, tiledBase, totalBytes);
                }
                return true;
            }
            for (UINT z = 0u; z < d.depthSlices; ++z) {
                const size_t tiledOff = static_cast<size_t>(z) * d.tiledSliceStrideBytes;
                const size_t linearOff = static_cast<size_t>(z) * d.linearSlicePitchBytes;
                if constexpr (Into) {
                    std::memcpy(tiledBase + tiledOff, linearBase + linearOff, activeSliceBytes);
                } else {
                    std::memcpy(linearBase + linearOff, tiledBase + tiledOff, activeSliceBytes);
                }
            }
            return true;
        }
        for (UINT z = 0u; z < d.depthSlices; ++z) {
            const size_t tiledSlice = static_cast<size_t>(z) * d.tiledSliceStrideBytes;
            const size_t linearSlice = static_cast<size_t>(z) * d.linearSlicePitchBytes;
            for (UINT y = 0u; y < d.heightElements; ++y) {
                const size_t tiledOff = tiledSlice + static_cast<size_t>(y) * d.tiledRowPitchBytes;
                const size_t linearOff = linearSlice + static_cast<size_t>(y) * d.linearRowPitchBytes;
                if constexpr (Into) {
                    std::memcpy(tiledBase + tiledOff, linearBase + linearOff, srcRowBytes);
                } else {
                    std::memcpy(linearBase + linearOff, tiledBase + tiledOff, srcRowBytes);
                }
            }
        }
        return true;
    } else {
        for (UINT z = 0u; z < d.depthSlices; ++z) {
            const size_t tiledSlice = static_cast<size_t>(z) * d.tiledSliceStrideBytes;
            const size_t linearSlice = static_cast<size_t>(z) * d.linearSlicePitchBytes;
            for (UINT y = 0u; y < d.heightElements; ++y) {
                const size_t tiledRow = tiledSlice + static_cast<size_t>(y) * d.tiledRowPitchBytes;
                const size_t linearRow = linearSlice + static_cast<size_t>(y) * d.linearRowPitchBytes;
                for (UINT x = 0u; x < d.widthElements; ++x) {
                    transfer_detail::copyElement<false, true>(
                        tiledBase, linearBase,
                        tiledRow + static_cast<size_t>(x) * 2u,
                        linearRow + static_cast<size_t>(x) * 4u, 2u);
                }
            }
        }
        return true;
    }
}

struct Tiled2DTransferDesc {
    UINT widthElements = 0u;
    UINT heightElements = 0u;
    UINT depthSlices = 1u;
    UINT pitchElements = 0u;
    UINT paddedHeightElements = 0u;
    UINT linearElemBytes = 0u;
    size_t tiledSliceStrideBytes = 0u;
    size_t tiledSliceLimitBytes = SIZE_MAX;
    size_t tiledCapacityBytes = SIZE_MAX;
    size_t tailBaseBytes = 0u;
    size_t linearRowPitchBytes = 0u;
    size_t linearSlicePitchBytes = 0u;
    size_t linearCapacityBytes = SIZE_MAX;
    UINT tailX = 0u;
    UINT tailY = 0u;
    bool inMipTail = false;
};

template <bool Into, bool ExpandB4G4R4A4 = false>
inline bool transferTiled2DSubresource(
    const FastPattern2D& pat,
    const Tiled2DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4), "B4G4R4A4 expansion is only valid when detiling");
    if (!tiledBase || !linearBase || pat.tileW == 0u || pat.tileH == 0u || pat.tileBytes == 0u) {
        return false;
    }
    if constexpr (ExpandB4G4R4A4) {
        if (pat.bpe != 2u || d.linearElemBytes != 4u) return false;
    } else {
        if (d.linearElemBytes != pat.bpe) return false;
    }
    if (!transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.linearElemBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }

    if (d.inMipTail) {
        if (d.widthElements > pat.tileW || d.heightElements > pat.tileH ||
            d.tailX > pat.tileW - d.widthElements || d.tailY > pat.tileH - d.heightElements) {
            return false;
        }
    } else {
        if (d.pitchElements < d.widthElements || (d.pitchElements & pat.xMask) != 0u) {
            return false;
        }
        if (d.paddedHeightElements != 0u &&
            (d.paddedHeightElements < d.heightElements || (d.paddedHeightElements & pat.yMask) != 0u)) {
            return false;
        }
        const size_t tilesX = static_cast<size_t>(d.pitchElements >> pat.xShift);
        const UINT totalTilesY = (d.heightElements >> pat.yShift) + ((d.heightElements & pat.yMask) ? 1u : 0u);
        if (tilesX == 0u || totalTilesY == 0u ||
            static_cast<size_t>(totalTilesY) > SIZE_MAX / tilesX) {
            return false;
        }
        const size_t totalTiles = static_cast<size_t>(totalTilesY) * tilesX;
        if (totalTiles > SIZE_MAX / pat.tileBytes) {
            return false;
        }
        const size_t neededSliceBytes = totalTiles * pat.tileBytes;
        if (d.tiledSliceLimitBytes != SIZE_MAX && neededSliceBytes > d.tiledSliceLimitBytes) {
            return false;
        }
        if (d.tiledCapacityBytes != SIZE_MAX) {
            if (d.depthSlices > 1u &&
                d.tiledSliceStrideBytes > SIZE_MAX / static_cast<size_t>(d.depthSlices - 1u)) {
                return false;
            }
            const size_t lastSliceOff = (d.depthSlices > 1u)
                ? static_cast<size_t>(d.depthSlices - 1u) * d.tiledSliceStrideBytes
                : 0u;
            if (neededSliceBytes > SIZE_MAX - lastSliceOff ||
                lastSliceOff + neededSliceBytes > d.tiledCapacityBytes) {
                return false;
            }
        }
    }

    if constexpr (ExpandB4G4R4A4) {
        return transfer_detail::copyTiled2DKernel<false, true, 1u>(
            tiledBase, linearBase, pat,
            d.widthElements, d.heightElements, d.depthSlices,
            d.pitchElements, d.tailX, d.tailY, d.inMipTail,
            d.tiledSliceStrideBytes, d.tiledSliceLimitBytes, d.tiledCapacityBytes,
            d.tailBaseBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
    } else {
        switch (pat.contigBytes) {
        case 1u:
            return transfer_detail::copyTiled2DKernel<Into, false, 1u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSliceStrideBytes, d.tiledSliceLimitBytes, d.tiledCapacityBytes,
                d.tailBaseBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
        case 2u:
            return transfer_detail::copyTiled2DKernel<Into, false, 2u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSliceStrideBytes, d.tiledSliceLimitBytes, d.tiledCapacityBytes,
                d.tailBaseBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
        case 4u:
            return transfer_detail::copyTiled2DKernel<Into, false, 4u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSliceStrideBytes, d.tiledSliceLimitBytes, d.tiledCapacityBytes,
                d.tailBaseBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
        case 8u:
            return transfer_detail::copyTiled2DKernel<Into, false, 8u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSliceStrideBytes, d.tiledSliceLimitBytes, d.tiledCapacityBytes,
                d.tailBaseBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
        case 16u:
            return transfer_detail::copyTiled2DKernel<Into, false, 16u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSliceStrideBytes, d.tiledSliceLimitBytes, d.tiledCapacityBytes,
                d.tailBaseBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
        case 32u:
            return transfer_detail::copyTiled2DKernel<Into, false, 32u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSliceStrideBytes, d.tiledSliceLimitBytes, d.tiledCapacityBytes,
                d.tailBaseBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
        default:
            return transfer_detail::copyTiled2DKernel<Into, false, 1u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSliceStrideBytes, d.tiledSliceLimitBytes, d.tiledCapacityBytes,
                d.tailBaseBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
        }
    }
}

struct Tiled3DTransferDesc {
    UINT widthElements = 0u;
    UINT heightElements = 0u;
    UINT depthSlices = 1u;
    UINT pitchElements = 0u;
    UINT paddedHeightElements = 0u;
    UINT paddedDepth = 0u;
    UINT linearElemBytes = 0u;
    size_t tiledSlabStrideBytes = 0u;
    size_t tiledSlabLimitBytes = SIZE_MAX;
    size_t tiledCapacityBytes = SIZE_MAX;
    size_t linearRowPitchBytes = 0u;
    size_t linearSlicePitchBytes = 0u;
    size_t linearCapacityBytes = SIZE_MAX;
    UINT tailX = 0u;
    UINT tailY = 0u;
    bool inMipTail = false;
};

template <bool Into, bool ExpandB4G4R4A4 = false>
inline bool transferTiled3DSubresource(
    const FastPattern3D& pat,
    const Tiled3DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4), "B4G4R4A4 expansion is only valid when detiling");
    if (!tiledBase || !linearBase ||
        pat.tileW == 0u || pat.tileH == 0u || pat.tileD == 0u || pat.tileBytes == 0u) {
        return false;
    }
    if constexpr (ExpandB4G4R4A4) {
        if (pat.bpe != 2u || d.linearElemBytes != 4u) return false;
    } else {
        if (d.linearElemBytes != pat.bpe) return false;
    }
    if (d.paddedDepth != 0u && d.paddedDepth < d.depthSlices) {
        return false;
    }
    if (!transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.linearElemBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }

    const size_t slabCount = computeTotalSlabs(d.depthSlices, pat.tileD);
    if (slabCount == 0u) return false;
    size_t neededSlabBytes = 0u;
    if (d.inMipTail) {
        if (d.widthElements > pat.tileW || d.heightElements > pat.tileH ||
            d.tailX > pat.tileW - d.widthElements || d.tailY > pat.tileH - d.heightElements) {
            return false;
        }
        neededSlabBytes = pat.tileBytes;
    } else {
        if (d.pitchElements < d.widthElements || (d.pitchElements & pat.xMask) != 0u) {
            return false;
        }
        if (d.paddedHeightElements != 0u &&
            (d.paddedHeightElements < d.heightElements || (d.paddedHeightElements & pat.yMask) != 0u)) {
            return false;
        }
        const size_t tilesX = static_cast<size_t>(d.pitchElements >> pat.xShift);
        const UINT totalTilesY = (d.heightElements >> pat.yShift) + ((d.heightElements & pat.yMask) ? 1u : 0u);
        if (tilesX == 0u || totalTilesY == 0u ||
            static_cast<size_t>(totalTilesY) > SIZE_MAX / tilesX) {
            return false;
        }
        const size_t totalTiles = static_cast<size_t>(totalTilesY) * tilesX;
        if (totalTiles > SIZE_MAX / pat.tileBytes) {
            return false;
        }
        neededSlabBytes = totalTiles * pat.tileBytes;
    }

    if (d.tiledSlabLimitBytes != SIZE_MAX && neededSlabBytes > d.tiledSlabLimitBytes) {
        return false;
    }
    if (d.tiledCapacityBytes != SIZE_MAX) {
        if (slabCount > 1u && d.tiledSlabStrideBytes > SIZE_MAX / (slabCount - 1u)) {
            return false;
        }
        const size_t lastSlabOff = (slabCount > 1u) ? (slabCount - 1u) * d.tiledSlabStrideBytes : 0u;
        if (neededSlabBytes > SIZE_MAX - lastSlabOff ||
            lastSlabOff + neededSlabBytes > d.tiledCapacityBytes) {
            return false;
        }
    }

    if constexpr (ExpandB4G4R4A4) {
        transfer_detail::copyTiled3DKernel<false, true, 1u>(
            tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
            d.pitchElements, d.tailX, d.tailY, d.inMipTail,
            d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
    } else {
        switch (pat.contigBytes) {
        case 1u:
            transfer_detail::copyTiled3DKernel<Into, false, 1u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
            break;
        case 2u:
            transfer_detail::copyTiled3DKernel<Into, false, 2u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
            break;
        case 4u:
            transfer_detail::copyTiled3DKernel<Into, false, 4u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
            break;
        case 8u:
            transfer_detail::copyTiled3DKernel<Into, false, 8u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
            break;
        case 16u:
            transfer_detail::copyTiled3DKernel<Into, false, 16u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
            break;
        case 32u:
            transfer_detail::copyTiled3DKernel<Into, false, 32u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
            break;
        default:
            transfer_detail::copyTiled3DKernel<Into, false, 1u>(
                tiledBase, linearBase, pat, d.widthElements, d.heightElements, d.depthSlices,
                d.pitchElements, d.tailX, d.tailY, d.inMipTail,
                d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearElemBytes);
            break;
        }
    }
    return true;
}

struct XorTransferDesc {
    UINT widthElements = 0u;
    UINT heightElements = 0u;
    UINT depthSlices = 1u;
    UINT pitchElements = 0u;
    UINT tileW = 0u;
    UINT tileH = 0u;
    UINT tileD = 1u;
    size_t tileBytes = 0u;
    UINT srcElemBytes = 0u;
    UINT linearElemBytes = 0u;
    size_t tiledSlabStrideBytes = 0u;
    size_t tiledCapacityBytes = SIZE_MAX;
    size_t linearRowPitchBytes = 0u;
    size_t linearSlicePitchBytes = 0u;
    size_t linearCapacityBytes = SIZE_MAX;
    UINT arraySlice = 0u;
    UINT tailX = 0u;
    UINT tailY = 0u;
    bool volume = false;
    bool inMipTail = false;
};

// Full-coordinate GF(2) XOR transfer shared by XG and D3D12. High coordinate
// bits and the array/depth index participate in bank/pipe XOR and are never
// masked to a microtile.
template <bool Into, bool ExpandB4G4R4A4 = false>
inline bool transferXorSubresource(
    const XorEquation& eq,
    const XorTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4), "B4G4R4A4 expansion is only valid when detiling");
    if (!tiledBase || !linearBase ||
        !std::has_single_bit(d.tileW) || !std::has_single_bit(d.tileH) || !std::has_single_bit(d.tileD) ||
        d.tileBytes == 0u || !isValidElementBytes(d.srcElemBytes)) {
        return false;
    }
    if constexpr (ExpandB4G4R4A4) {
        if (d.srcElemBytes != 2u || d.linearElemBytes != 4u) return false;
    } else {
        if (d.linearElemBytes != d.srcElemBytes) return false;
    }
    if (!transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.linearElemBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }
    if (!d.volume && d.depthSlices != 1u) {
        return false;
    }
    const UINT xShift = static_cast<UINT>(std::countr_zero(d.tileW));
    const UINT yShift = static_cast<UINT>(std::countr_zero(d.tileH));
    const UINT zShift = static_cast<UINT>(std::countr_zero(d.tileD));
    const size_t slabCount = d.volume ? computeTotalSlabs(d.depthSlices, d.tileD) : 1u;
    if (slabCount == 0u) return false;

    size_t tilesX = 1u;
    size_t neededSlabBytes = 0u;
    if (d.inMipTail) {
        if (d.widthElements > d.tileW || d.heightElements > d.tileH ||
            d.tailX > d.tileW - d.widthElements || d.tailY > d.tileH - d.heightElements) {
            return false;
        }
        neededSlabBytes = d.tileBytes;
    } else {
        if (d.pitchElements < d.widthElements || (d.pitchElements & (d.tileW - 1u)) != 0u) {
            return false;
        }
        tilesX = static_cast<size_t>(d.pitchElements >> xShift);
        const UINT totalTilesY = (d.heightElements >> yShift) + ((d.heightElements & (d.tileH - 1u)) ? 1u : 0u);
        if (tilesX == 0u || totalTilesY == 0u ||
            static_cast<size_t>(totalTilesY) > SIZE_MAX / tilesX) {
            return false;
        }
        const size_t totalTiles = static_cast<size_t>(totalTilesY) * tilesX;
        if (totalTiles > SIZE_MAX / d.tileBytes) {
            return false;
        }
        neededSlabBytes = totalTiles * d.tileBytes;
    }

    if (d.tiledCapacityBytes != SIZE_MAX) {
        if (slabCount > 1u && d.tiledSlabStrideBytes > SIZE_MAX / (slabCount - 1u)) {
            return false;
        }
        const size_t lastSlabOff = (slabCount > 1u) ? (slabCount - 1u) * d.tiledSlabStrideBytes : 0u;
        if (neededSlabBytes > SIZE_MAX - lastSlabOff ||
            lastSlabOff + neededSlabBytes > d.tiledCapacityBytes) {
            return false;
        }
    }

    for (UINT z = 0u; z < d.depthSlices; ++z) {
        const size_t slabIdx = d.volume ? static_cast<size_t>(z >> zShift) : 0u;
        const size_t slab = slabIdx * d.tiledSlabStrideBytes;
        const UINT addressZ = d.volume ? z : d.arraySlice;
        const size_t linSliceBase = static_cast<size_t>(z) * d.linearSlicePitchBytes;
        for (UINT y = 0u; y < d.heightElements; ++y) {
            const auto row = xorTileRow(
                eq, xShift, yShift, tilesX, d.tileBytes,
                d.inMipTail, d.tailX, d.tailY, y, addressZ);
            const size_t linRowBase = linSliceBase + static_cast<size_t>(y) * d.linearRowPitchBytes;
            for (UINT x = 0u; x < d.widthElements; ++x) {
                const size_t local = row.local(eq, x);
                if (local > d.tileBytes - d.srcElemBytes) {
                    return false;
                }
                const size_t tiledOff = slab + row.tileBase(x) + local;
                transfer_detail::copyElement<Into, ExpandB4G4R4A4>(
                    tiledBase, linearBase,
                    tiledOff, linRowBase + static_cast<size_t>(x) * d.linearElemBytes,
                    d.srcElemBytes);
            }
        }
    }
    return true;
}

} // namespace rdna2
