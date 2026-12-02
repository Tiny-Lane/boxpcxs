#pragma once
#include "xg_xs_abi.h"
#include <initializer_list>

namespace rdna2 {

inline constexpr UINT kMaxTextureDimension = 16384u;
inline constexpr UINT kMaxTextureArrayOrDepth = 2048u;
inline constexpr UINT kExplicitSwizzleFlag = 0x100u;

struct Format {
    UINT bytes;
    UINT texels;
};

constexpr Format describe(DXGI_FORMAT format) {
    const UINT raw = static_cast<UINT>(format);
    if (raw == 116u || raw == 117u) {
        // Xbox Scarlett 32-bit/texel float formats: R10G10B10_7E3_A2_FLOAT, R10G10B10_6E4_A2_FLOAT.
        return {4, 1};
    }
    if (raw >= 118u && raw <= 120u) {
        // Xbox Scarlett 16-bit depth + 8-bit stencil formats (D16_UNORM_S8_UINT, R16_UNORM_X8_TYPELESS, X16_TYPELESS_G8_UINT).
        return {2, 1};
    }
    switch (format) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
        return {8, 4};
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
        return {16, 4};
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
        return {16, 1};
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        return {8, 1};
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return {4, 1};
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM:
        return {2, 1};
    case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_SINT:
        return {1, 1};
    default:
        return {};
    }
}

constexpr UINT planeCount(DXGI_FORMAT format) noexcept {
    const UINT raw = static_cast<UINT>(format);
    if (raw >= 118u && raw <= 120u) {
        return 2u;
    }
    switch (format) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return 2u;
    default:
        return 1u;
    }
}

constexpr Format describePlane(DXGI_FORMAT format, UINT plane) noexcept {
    if (plane == 0u) {
        return describe(format);
    }
    if (plane == 1u && planeCount(format) == 2u) {
        return {1u, 1u};
    }
    return {};
}

constexpr bool isValidElementBytes(UINT bytes) noexcept {
    return bytes == 1u || bytes == 2u || bytes == 4u || bytes == 8u || bytes == 16u;
}

// Formats that carry depth and/or stencil planes on Xbox Scarlett.
constexpr bool isDepthFormat(DXGI_FORMAT format) noexcept {
    const UINT raw = static_cast<UINT>(format);
    if (raw >= 118u && raw <= 120u) {
        // Xbox Scarlett 16-bit depth + 8-bit stencil formats.
        return true;
    }
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return true;
    default:
        return false;
    }
}

constexpr bool isDepthOrMultiPlaneFormat(DXGI_FORMAT format) noexcept {
    return isDepthFormat(format) || planeCount(format) > 1u;
}

struct Pattern {
    UINT xBits[8]{}, yBits[8]{};
    UINT xCount{}, yCount{}, pitchWidth{}, pitchHeight{};

    constexpr Pattern(std::initializer_list<UINT> x, std::initializer_list<UINT> y,
                      UINT pitchWidthOverride = 0) {
        for (UINT bit : x) xBits[xCount++] = bit;
        for (UINT bit : y) yBits[yCount++] = bit;
        pitchWidth = pitchWidthOverride ? pitchWidthOverride : width();
        pitchHeight = height();
    }

    constexpr UINT width() const { return 1u << xCount; }
    constexpr UINT height() const { return 1u << yCount; }

    constexpr UINT encode(UINT x, UINT y) const {
        UINT index = 0;
        for (UINT i = 0; i < xCount; ++i) index |= ((x >> i) & 1u) << xBits[i];
        for (UINT i = 0; i < yCount; ++i) index |= ((y >> i) & 1u) << yBits[i];
        return index;
    }

    constexpr void decode(UINT index, UINT& x, UINT& y) const {
        x = y = 0;
        for (UINT i = 0; i < xCount; ++i) x |= ((index >> xBits[i]) & 1u) << i;
        for (UINT i = 0; i < yCount; ++i) y |= ((index >> yBits[i]) & 1u) << i;
    }
};

// Element-index bit positions for RDNA2 / GFX10 displayable (_D) and standard (_S) swizzle modes.
// Each entry defines a single bijective microtile/macrotile block for 1/2/4/8/16 B/element.
inline constexpr Pattern tile256B_D[] = {
    {{0,1,2,6}, {4,3,5,7}},
    {{0,1,2,6}, {3,4,5}},
    {{0,1,4}, {2,3,5}},
    {{0,2,3}, {1,4}},
    {{0,2}, {1,3}}
};
inline constexpr Pattern tile256B_S[] = {
    {{0,1,2,3}, {4,5,6,7}},
    {{0,1,2,6}, {3,4,5}},
    {{0,1,5}, {2,3,4}},
    {{0,3,4}, {1,2}},
    {{2,3}, {0,1}}
};
inline constexpr Pattern tile4KiB_S[] = {
    {{0,1,2,3,9,11}, {4,5,6,7,8,10}},
    {{0,1,2,6,8,10}, {3,4,5,7,9}},
    {{0,1,5,7,9}, {2,3,4,6,8}},
    {{0,3,4,6,8}, {1,2,5,7}},
    {{2,3,5,7}, {0,1,4,6}}
};
inline constexpr Pattern tile4KiB_D[] = {
    {{0,1,2,6,9,11}, {4,3,5,7,8,10}},
    {{0,1,2,6,8,10}, {3,4,5,7,9}},
    {{0,1,4,7,9}, {2,3,5,6,8}},
    {{0,2,3,6,8}, {1,4,5,7}},
    {{0,2,5,7}, {1,3,4,6}}
};
inline constexpr Pattern tile64KiB_S[] = {
    {{0,1,2,3,9,11,13,15}, {4,5,6,7,8,10,12,14}},
    {{0,1,2,6,8,10,12,14}, {3,4,5,7,9,11,13}},
    {{0,1,5,7,9,11,13}, {2,3,4,6,8,10,12}},
    {{0,3,4,6,8,10,12}, {1,2,5,7,9,11}},
    {{2,3,5,7,9,11}, {0,1,4,6,8,10}}
};
inline constexpr Pattern tile64KiB_D[] = {
    {{0,1,2,6,9,11,13,15}, {4,3,5,7,8,10,12,14}},
    {{0,1,2,6,8,10,12,14}, {3,4,5,7,9,11,13}},
    {{0,1,4,7,9,11,13}, {2,3,5,6,8,10,12}},
    {{0,2,3,6,8,10,12}, {1,4,5,7,9,11}},
    {{0,2,5,7,9,11}, {1,3,4,6,8,10}}
};
// Compatibility aliases (4 KiB default = _S, 64 KiB default = _D).
inline constexpr const Pattern (&tile4KiB)[5] = tile4KiB_S;
inline constexpr const Pattern (&tile64KiB)[5] = tile64KiB_D;

// Standard 3D RDNA2 microtile patterns (256B / 4KiB / 64KiB) indexed by log2(bytesPerElement) in 0..4.
struct Pattern3D {
    UINT xBits[8]{}, yBits[8]{}, zBits[8]{};
    UINT xCount{}, yCount{}, zCount{};

    constexpr Pattern3D(std::initializer_list<UINT> x, std::initializer_list<UINT> y, std::initializer_list<UINT> z) {
        for (UINT bit : x) xBits[xCount++] = bit;
        for (UINT bit : y) yBits[yCount++] = bit;
        for (UINT bit : z) zBits[zCount++] = bit;
    }

    constexpr UINT width() const { return 1u << xCount; }
    constexpr UINT height() const { return 1u << yCount; }
    constexpr UINT depth() const { return 1u << zCount; }
    constexpr UINT elements() const { return 1u << (xCount + yCount + zCount); }

    constexpr UINT encode(UINT x, UINT y, UINT z) const {
        UINT index = 0;
        for (UINT i = 0; i < xCount; ++i) index |= ((x >> i) & 1u) << xBits[i];
        for (UINT i = 0; i < yCount; ++i) index |= ((y >> i) & 1u) << yBits[i];
        for (UINT i = 0; i < zCount; ++i) index |= ((z >> i) & 1u) << zBits[i];
        return index;
    }

    constexpr void decode(UINT index, UINT& x, UINT& y, UINT& z) const {
        x = y = z = 0;
        for (UINT i = 0; i < xCount; ++i) x |= ((index >> xBits[i]) & 1u) << i;
        for (UINT i = 0; i < yCount; ++i) y |= ((index >> yBits[i]) & 1u) << i;
        for (UINT i = 0; i < zCount; ++i) z |= ((index >> zBits[i]) & 1u) << i;
    }
};

inline constexpr Pattern3D tile256B_3D[] = {
    {{0,1,6}, {3,5}, {2,4,7}},          // 1B: 8x4x8   = 256 elems = 256B
    {{0,5}, {2,4}, {1,3,6}},            // 2B: 4x4x8   = 128 elems = 256B
    {{0,4}, {1,3}, {2,5}},              // 4B: 4x4x4   =  64 elems = 256B
    {{0,3}, {2}, {1,4}},                // 8B: 4x2x4   =  32 elems = 256B
    {{2}, {1}, {0,3}}                   // 16B: 2x2x4  =  16 elems = 256B
};
inline constexpr Pattern3D tile4KiB_3D[] = {
    {{0,1,6,9}, {3,5,8,11}, {2,4,7,10}},       // 1B: 16x16x16 = 4096 elems = 4KiB (RDNA2 SW_4KB_S)
    {{0,5,8}, {2,4,7,10}, {1,3,6,9}},          // 2B:  8x16x16 = 2048 elems = 4KiB (RDNA2 RB+ GFX10_SW_4K_S3)
    {{0,4,7}, {1,3,6,9}, {2,5,8}},             // 4B:  8x16x8  = 1024 elems = 4KiB (RDNA2 SW_4KB_S)
    {{0,3,6}, {2,5,8}, {1,4,7}},               // 8B:  8x8x8   =  512 elems = 4KiB (RDNA2 SW_4KB_S)
    {{2,5}, {1,4,7}, {0,3,6}}                  // 16B: 4x8x8   =  256 elems = 4KiB (RDNA2 SW_4KB_S)
};
inline constexpr Pattern3D tile64KiB_3D[] = {
    {{0,1,6,9,12,15}, {3,5,8,11,14}, {2,4,7,10,13}}, // 1B: 64x32x32 = 65536 elems = 64KiB
    {{0,5,8,11,14}, {2,4,7,10,13}, {1,3,6,9,12}},    // 2B: 32x32x32 = 32768 elems = 64KiB
    {{0,4,7,10,13}, {1,3,6,9,12}, {2,5,8,11}},       // 4B: 32x32x16 = 16384 elems = 64KiB
    {{0,3,6,9,12}, {2,5,8,11}, {1,4,7,10}},          // 8B: 32x16x16 =  8192 elems = 64KiB
    {{2,5,8,11}, {1,4,7,10}, {0,3,6,9}}              // 16B: 16x16x16 = 4096 elems = 64KiB
};

constexpr bool verifyPattern2DBijection(const Pattern& pat, UINT expectedTileBytes, UINT bpe) {
    if (pat.pitchWidth * pat.pitchHeight * bpe != expectedTileBytes) return false;
    if (pat.pitchWidth < pat.width() || (pat.pitchWidth % pat.width()) != 0u) return false;
    const UINT totalBits = pat.xCount + pat.yCount;
    const UINT expectedMicroElems = (expectedTileBytes / bpe) / (pat.pitchWidth / pat.width());
    if ((1u << totalBits) != expectedMicroElems) return false;
    UINT mask = 0u;
    for (UINT i = 0u; i < pat.xCount; ++i) {
        if (pat.xBits[i] >= totalBits) return false;
        const UINT bit = 1u << pat.xBits[i];
        if ((mask & bit) != 0u) return false;
        mask |= bit;
    }
    for (UINT i = 0u; i < pat.yCount; ++i) {
        if (pat.yBits[i] >= totalBits) return false;
        const UINT bit = 1u << pat.yBits[i];
        if ((mask & bit) != 0u) return false;
        mask |= bit;
    }
    return mask == ((1u << totalBits) - 1u);
}

constexpr bool verifyPattern3DBijection(const Pattern3D& pat, UINT expectedTileBytes, UINT bpe) {
    if (pat.elements() * bpe != expectedTileBytes) return false;
    const UINT totalBits = pat.xCount + pat.yCount + pat.zCount;
    if ((1u << totalBits) != (expectedTileBytes / bpe)) return false;
    UINT mask = 0u;
    for (UINT i = 0u; i < pat.xCount; ++i) {
        if (pat.xBits[i] >= totalBits) return false;
        const UINT bit = 1u << pat.xBits[i];
        if ((mask & bit) != 0u) return false;
        mask |= bit;
    }
    for (UINT i = 0u; i < pat.yCount; ++i) {
        if (pat.yBits[i] >= totalBits) return false;
        const UINT bit = 1u << pat.yBits[i];
        if ((mask & bit) != 0u) return false;
        mask |= bit;
    }
    for (UINT i = 0u; i < pat.zCount; ++i) {
        if (pat.zBits[i] >= totalBits) return false;
        const UINT bit = 1u << pat.zBits[i];
        if ((mask & bit) != 0u) return false;
        mask |= bit;
    }
    return mask == ((1u << totalBits) - 1u);
}

constexpr bool verifyAllTablesBijective() {
    for (UINT idx = 0u; idx < 5u; ++idx) {
        const UINT bpe = 1u << idx;
        if (!verifyPattern2DBijection(tile256B_S[idx], 256u, bpe)) return false;
        if (!verifyPattern2DBijection(tile256B_D[idx], 256u, bpe)) return false;
        if (!verifyPattern2DBijection(tile4KiB_S[idx], 4096u, bpe)) return false;
        if (!verifyPattern2DBijection(tile4KiB_D[idx], 4096u, bpe)) return false;
        if (!verifyPattern2DBijection(tile64KiB_S[idx], 65536u, bpe)) return false;
        if (!verifyPattern2DBijection(tile64KiB_D[idx], 65536u, bpe)) return false;
        if (!verifyPattern3DBijection(tile256B_3D[idx], 256u, bpe)) return false;
        if (!verifyPattern3DBijection(tile4KiB_3D[idx], 4096u, bpe)) return false;
        if (!verifyPattern3DBijection(tile64KiB_3D[idx], 65536u, bpe)) return false;
    }
    return true;
}
static_assert(verifyAllTablesBijective(), "All RDNA2 2D/3D swizzle tables must be exact bit bijections");

constexpr size_t align(size_t value, size_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

// Canonical block geometry for XOR/T modes. The returned mode describes
// dimensions only; never use its additive equation for an XOR address.
inline constexpr XG_SWIZZLE_MODE geometryMode2D(XG_SWIZZLE_MODE mode) noexcept {
    switch (mode) {
    case XG_SWIZZLE_MODE_4KB_S_X: return XG_SWIZZLE_MODE_4KB_S;
    case XG_SWIZZLE_MODE_4KB_D_X: return XG_SWIZZLE_MODE_4KB_D;
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_S_X:
    case XG_SWIZZLE_MODE_64KB_Z_X: return XG_SWIZZLE_MODE_64KB_S;
    case XG_SWIZZLE_MODE_64KB_D_T:
    case XG_SWIZZLE_MODE_64KB_D_X:
    case XG_SWIZZLE_MODE_64KB_R_X: return XG_SWIZZLE_MODE_64KB_D;
    default: return mode;
    }
}
inline constexpr XG_SWIZZLE_MODE geometryMode3D(XG_SWIZZLE_MODE mode) noexcept {
    switch (mode) {
    case XG_SWIZZLE_MODE_4KB_S_X: return XG_SWIZZLE_MODE_4KB_S;
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_S_X:
    case XG_SWIZZLE_MODE_64KB_D_X: return XG_SWIZZLE_MODE_64KB_S;
    default: return mode;
    }
}
inline constexpr bool isThinVolumeMode(XG_SWIZZLE_MODE mode) noexcept {
    return mode == XG_SWIZZLE_MODE_64KB_Z_X || mode == XG_SWIZZLE_MODE_64KB_R_X;
}

inline constexpr bool isZOrderMode(XG_SWIZZLE_MODE mode) noexcept {
    return mode == XG_SWIZZLE_MODE_4KB_Z ||
           mode == XG_SWIZZLE_MODE_64KB_Z ||
           mode == XG_SWIZZLE_MODE_64KB_Z_X;
}

inline constexpr bool isBankRotatedMode(XG_SWIZZLE_MODE mode) noexcept {
    return mode >= XG_SWIZZLE_MODE_64KB_Z_X && mode <= XG_SWIZZLE_MODE_64KB_R_X;
}

// Only exact additive equations are eligible for the ordinary CPU/GPU kernels.
// XOR/T and layout-only geometry must be selected separately.
inline constexpr const Pattern* ordinaryPattern2D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    if (!isValidElementBytes(bytes)) return nullptr;
    UINT index = 0u;
    for (; bytes > 1u; bytes >>= 1u) ++index;
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S: return &tile256B_S[index];
    case XG_SWIZZLE_MODE_256B_D: return &tile256B_D[index];
    case XG_SWIZZLE_MODE_4KB_S: return &tile4KiB_S[index];
    case XG_SWIZZLE_MODE_4KB_D: return &tile4KiB_D[index];
    case XG_SWIZZLE_MODE_64KB_S: return &tile64KiB_S[index];
    case XG_SWIZZLE_MODE_64KB_D: return &tile64KiB_D[index];
    default: return nullptr;
    }
}
inline constexpr const Pattern3D* ordinaryPattern3D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    if (!isValidElementBytes(bytes)) return nullptr;
    UINT index = 0u;
    for (; bytes > 1u; bytes >>= 1u) ++index;
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S: return &tile256B_3D[index];
    case XG_SWIZZLE_MODE_4KB_S: return &tile4KiB_3D[index];
    case XG_SWIZZLE_MODE_64KB_S: return &tile64KiB_3D[index];
    default: return nullptr;
    }
}

// Shared packed-tail geometry. ABI metadata and physical transfer windows are
// deliberately left to their consumers; a nominal tail offset is not a safe
// start address for a GF(2) transfer.
struct MipTailPlan {
    UINT first, maxCount, width, height, microW, microH, microD;
};
inline constexpr UINT kMicroBlock256_2D[5][2] = {
    {16u, 16u}, {16u, 8u}, {8u, 8u}, {8u, 4u}, {4u, 4u}
};
inline constexpr UINT kMicroBlock256_3D[5][3] = {
    {8u, 4u, 8u}, {4u, 4u, 8u}, {4u, 4u, 4u}, {4u, 2u, 4u}, {2u, 2u, 4u}
};
constexpr MipTailPlan planMipTail(UINT levels, const UINT* paddedW, const UINT* paddedH,
    UINT blockLog2, UINT blockW, UINT blockH, UINT bpeShift, bool thick, bool volume,
    XG_SWIZZLE_MODE mode) noexcept {
    (void)volume;
    MipTailPlan plan{levels, 0u, blockW, blockH,
        thick ? kMicroBlock256_3D[bpeShift][0] : kMicroBlock256_2D[bpeShift][0],
        thick ? kMicroBlock256_3D[bpeShift][1] : kMicroBlock256_2D[bpeShift][1],
        thick ? kMicroBlock256_3D[bpeShift][2] : 1u};
    // All 4 KiB / 64 KiB tiled modes with >1 mip use packed mip tails,
    // including thick 3D 64KB_D_X (verified against GDKX 261000).
    if (levels <= 1u || blockLog2 < 12u) return plan;
    if (!thick || blockLog2 % 3u == 1u) plan.width >>= 1u;
    else if (blockLog2 % 3u == 0u) plan.height >>= 1u;
    UINT maxW = plan.width, maxH = plan.height;
    const bool zOrder = isZOrderMode(mode);
    if (!thick && zOrder && bpeShift <= 1u) {
        maxW /= plan.microW / kMicroBlock256_2D[2][0];
        maxH /= plan.microH / kMicroBlock256_2D[2][1];
    }
    const UINT effective = thick ? blockLog2 - (blockLog2 - 8u) / 3u : blockLog2;
    plan.maxCount = effective <= 11u ? 1u + (1u << (effective - 9u)) : effective - 4u;
    for (UINT level = 0u; level < levels; ++level) {
        if (paddedW[level] <= maxW && paddedH[level] <= maxH &&
            levels - level <= plan.maxCount) {
            plan.first = level;
            break;
        }
    }
    return plan;
}
struct MipTailLocation { UINT offsetBytes, x, y; };
constexpr MipTailLocation mipTailLocation(const MipTailPlan& plan, UINT level,
    UINT blockLog2, UINT bpeShift) noexcept {
    const UINT m = plan.maxCount - 1u - (level - plan.first);
    const UINT offset = m > 6u ? 16u << m : m << 8u;
    UINT x = 0u, y = 0u;
    for (UINT b = 0u; b < 6u; ++b) {
        x |= ((offset >> (9u + 2u * b)) & 1u) << b;
        y |= ((offset >> (8u + 2u * b)) & 1u) << b;
    }
    if (blockLog2 & 1u) {
        const UINT tmp = x; x = y; y = tmp;
        if (bpeShift & 1u) {
            y = (y << 1u) | (x & 1u);
            x >>= 1u;
        }
    }
    return {offset, x * plan.microW, y * plan.microH};
}

// Gen9 linear mip storage: smallest mip first, one chain per array/depth slice.
inline constexpr UINT kLinearAlignment = 256u;
struct LinearMipStorage {
    UINT pitchElements;
    UINT paddedHeight;
    size_t offsetBytes;
    size_t sliceBytes;
};
constexpr UINT paddedMipElements(UINT dimension, UINT level, UINT texels) noexcept {
    const UINT mip0 = ((dimension ? dimension : 1u) + texels - 1u) / texels;
    return (mip0 + ((1u << level) - 1u)) >> level;
}

}

