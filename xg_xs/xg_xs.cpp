#include "rdna2_tiling.h"
#include "../debug_trace.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <new>

namespace {
constexpr UINT MaxDimension = 16384;
constexpr UINT MaxArray = 2048;
constexpr UINT LinearAlignment = 256;
constexpr UINT DepthStencilBind = 0x40;
constexpr UINT ExplicitSwizzle = 0x100;

// GDKX Gen9 row-major NV12/P010 use separate luma and 2x2-subsampled UV planes.
// Keep the planar formats out of rdna2::describe's single-plane GPU layout API.
constexpr bool isLinearVideoFormat(DXGI_FORMAT format) noexcept {
    return format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010;
}

constexpr rdna2::Format describeXgPlane(DXGI_FORMAT format, UINT plane) noexcept {
    if (isLinearVideoFormat(format)) {
        const UINT componentBytes = format == DXGI_FORMAT_NV12 ? 1u : 2u;
        return plane < 2u ? rdna2::Format{componentBytes * (plane + 1u), 1u} : rdna2::Format{};
    }
    return rdna2::describePlane(format, plane);
}

constexpr UINT kMicroBlock256_2D[5][2] = {
    {16u, 16u}, {16u, 8u}, {8u, 8u}, {8u, 4u}, {4u, 4u}
};
constexpr UINT kMicroBlock256_3D[5][3] = {
    {8u, 4u, 8u}, {4u, 4u, 8u}, {4u, 4u, 4u}, {4u, 2u, 4u}, {2u, 2u, 4u}
};

constexpr bool isZOrderSwizzle(XG_SWIZZLE_MODE mode) noexcept {
    return mode == XG_SWIZZLE_MODE_4KB_Z || mode == XG_SWIZZLE_MODE_4KB_Z_X ||
           mode == XG_SWIZZLE_MODE_64KB_Z || mode == XG_SWIZZLE_MODE_64KB_Z_T ||
           mode == XG_SWIZZLE_MODE_64KB_Z_X;
}

struct FastPattern2D {
    const rdna2::Pattern* base{};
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
    const rdna2::Pattern3D* base{};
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

constexpr FastPattern2D buildFastPattern2D(const rdna2::Pattern& pat, UINT bpeShift) noexcept {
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

    for (UINT x = 0u; x < out.tileW; ++x) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.xCount; ++i) {
            idx |= ((x >> i) & 1u) << pat.xBits[i];
        }
        out.xByte[x] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT y = 0u; y < out.tileH; ++y) {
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

constexpr FastPattern3D buildFastPattern3D(const rdna2::Pattern3D& pat, UINT bpeShift) noexcept {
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

    for (UINT x = 0u; x < out.tileW; ++x) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.xCount; ++i) {
            idx |= ((x >> i) & 1u) << pat.xBits[i];
        }
        out.xByte[x] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT y = 0u; y < out.tileH; ++y) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.yCount; ++i) {
            idx |= ((y >> i) & 1u) << pat.yBits[i];
        }
        out.yByte[y] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT z = 0u; z < out.tileD; ++z) {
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

template <const rdna2::Pattern (&Table)[5]>
constexpr std::array<FastPattern2D, 5> buildFastTable2D() noexcept {
    return {
        buildFastPattern2D(Table[0], 0u),
        buildFastPattern2D(Table[1], 1u),
        buildFastPattern2D(Table[2], 2u),
        buildFastPattern2D(Table[3], 3u),
        buildFastPattern2D(Table[4], 4u),
    };
}

template <const rdna2::Pattern3D (&Table)[5]>
constexpr std::array<FastPattern3D, 5> buildFastTable3D() noexcept {
    return {
        buildFastPattern3D(Table[0], 0u),
        buildFastPattern3D(Table[1], 1u),
        buildFastPattern3D(Table[2], 2u),
        buildFastPattern3D(Table[3], 3u),
        buildFastPattern3D(Table[4], 4u),
    };
}

inline constexpr auto kFast256B_S = buildFastTable2D<rdna2::tile256B_S>();
inline constexpr auto kFast256B_D = buildFastTable2D<rdna2::tile256B_D>();
inline constexpr auto kFast4KiB_S = buildFastTable2D<rdna2::tile4KiB_S>();
inline constexpr auto kFast4KiB_D = buildFastTable2D<rdna2::tile4KiB_D>();
inline constexpr auto kFast64KiB_S = buildFastTable2D<rdna2::tile64KiB_S>();
inline constexpr auto kFast64KiB_D = buildFastTable2D<rdna2::tile64KiB_D>();

inline constexpr auto kFast256B_3D = buildFastTable3D<rdna2::tile256B_3D>();
inline constexpr auto kFast4KiB_3D = buildFastTable3D<rdna2::tile4KiB_3D>();
inline constexpr auto kFast64KiB_3D = buildFastTable3D<rdna2::tile64KiB_3D>();

constexpr bool validateFastChunkSizes() noexcept {
    const auto validChunk = [](UINT c) constexpr noexcept {
        return c == 1u || c == 2u || c == 4u || c == 8u || c == 16u || c == 32u;
    };
    for (size_t i = 0u; i < 5u; ++i) {
        if (!validChunk(kFast256B_S[i].contigBytes) || !validChunk(kFast256B_D[i].contigBytes) ||
            !validChunk(kFast4KiB_S[i].contigBytes) || !validChunk(kFast4KiB_D[i].contigBytes) ||
            !validChunk(kFast64KiB_S[i].contigBytes) || !validChunk(kFast64KiB_D[i].contigBytes) ||
            !validChunk(kFast256B_3D[i].contigBytes) || !validChunk(kFast4KiB_3D[i].contigBytes) ||
            !validChunk(kFast64KiB_3D[i].contigBytes)) {
            return false;
        }
    }
    return true;
}
static_assert(validateFastChunkSizes(), "All RDNA2 fast patterns must have chunk size in {1,2,4,8,16,32}");

template <bool Into, size_t Bytes>
__forceinline void copyFixed(std::byte* dstBase, const std::byte* srcBase,
                             size_t tiledOff, size_t linearOff) noexcept {
    if constexpr (Into) {
        std::memcpy(dstBase + tiledOff, srcBase + linearOff, Bytes);
    } else {
        std::memcpy(dstBase + linearOff, srcBase + tiledOff, Bytes);
    }
}

template <bool Into>
__forceinline void copyElemByBpe(std::byte* dstBase, const std::byte* srcBase,
                                 size_t tiledOff, size_t linearOff, UINT bpe) noexcept {
    switch (bpe) {
    case 1u:  copyFixed<Into, 1u>(dstBase, srcBase, tiledOff, linearOff); break;
    case 2u:  copyFixed<Into, 2u>(dstBase, srcBase, tiledOff, linearOff); break;
    case 4u:  copyFixed<Into, 4u>(dstBase, srcBase, tiledOff, linearOff); break;
    case 8u:  copyFixed<Into, 8u>(dstBase, srcBase, tiledOff, linearOff); break;
    case 16u: copyFixed<Into, 16u>(dstBase, srcBase, tiledOff, linearOff); break;
    default:
        if constexpr (Into) {
            std::memcpy(dstBase + tiledOff, srcBase + linearOff, bpe);
        } else {
            std::memcpy(dstBase + linearOff, srcBase + tiledOff, bpe);
        }
        break;
    }
}

template <bool Into, size_t ChunkBytes>
void copyTiled2DKernel(std::byte* dst, const std::byte* src,
                       const FastPattern2D& pat, const XG_MIPLEVEL_LAYOUT& mip,
                       UINT tailX, UINT tailY, size_t base, UINT pitch) noexcept {
    const UINT width = mip.WidthElements;
    const UINT height = mip.HeightElements;
    const UINT bpe = pat.bpe;
    const UINT contigElems = pat.contigElems;
    const uint16_t* const xByte = pat.xByte;
    const uint16_t* const yByte = pat.yByte;

    if (mip.IsMipTail != 0u) {
        const UINT fullChunksX = width & ~(contigElems - 1u);
        for (UINT y = 0u; y < height; ++y) {
            const size_t tiledY = base + yByte[tailY + y];
            const size_t linY = size_t(y) * pitch;
            size_t linOff = linY;
            for (UINT x = 0u; x < fullChunksX; x += contigElems, linOff += ChunkBytes) {
                copyFixed<Into, ChunkBytes>(dst, src, tiledY + xByte[tailX + x], linOff);
            }
            for (UINT x = fullChunksX; x < width; ++x, linOff += bpe) {
                copyElemByBpe<Into>(dst, src, tiledY + xByte[tailX + x], linOff, bpe);
            }
        }
        return;
    }

    const UINT tileW = pat.tileW;
    const UINT tileH = pat.tileH;
    const UINT fullTilesX = width >> pat.xShift;
    const UINT remX = width & pat.xMask;
    const UINT fullTilesY = height >> pat.yShift;
    const UINT remY = height & pat.yMask;
    const UINT totalTilesY = fullTilesY + (remY ? 1u : 0u);
    const UINT tilesPerRow = mip.PaddedWidthElements >> pat.xShift;
    const size_t tileRowStrideBytes = size_t(tilesPerRow) << pat.tileBytesShift;
    const size_t tileLinearWBytes = size_t(tileW) << pat.bpeShift;
    const UINT remFullChunksX = remX & ~(contigElems - 1u);

    for (UINT ty = 0u; ty < totalTilesY; ++ty) {
        const UINT rows = (ty < fullTilesY) ? tileH : remY;
        const size_t tileRowBase = base + size_t(ty) * tileRowStrideBytes;
        const size_t linTileRowBase = size_t(ty) * tileH * pitch;

        for (UINT tx = 0u; tx < fullTilesX; ++tx) {
            const size_t tileBase = tileRowBase + (size_t(tx) << pat.tileBytesShift);
            const size_t linTileBase = linTileRowBase + size_t(tx) * tileLinearWBytes;
            for (UINT my = 0u; my < rows; ++my) {
                const size_t tiledY = tileBase + yByte[my];
                size_t linOff = linTileBase + size_t(my) * pitch;
                for (UINT mx = 0u; mx < tileW; mx += contigElems, linOff += ChunkBytes) {
                    copyFixed<Into, ChunkBytes>(dst, src, tiledY + xByte[mx], linOff);
                }
            }
        }

        if (remX != 0u) {
            const size_t tileBase = tileRowBase + (size_t(fullTilesX) << pat.tileBytesShift);
            const size_t linTileBase = linTileRowBase + size_t(fullTilesX) * tileLinearWBytes;
            for (UINT my = 0u; my < rows; ++my) {
                const size_t tiledY = tileBase + yByte[my];
                size_t linOff = linTileBase + size_t(my) * pitch;
                for (UINT mx = 0u; mx < remFullChunksX; mx += contigElems, linOff += ChunkBytes) {
                    copyFixed<Into, ChunkBytes>(dst, src, tiledY + xByte[mx], linOff);
                }
                for (UINT mx = remFullChunksX; mx < remX; ++mx, linOff += bpe) {
                    copyElemByBpe<Into>(dst, src, tiledY + xByte[mx], linOff, bpe);
                }
            }
        }
    }
}

template <bool Into>
void copyTiled2DDispatch(std::byte* dst, const std::byte* src,
                         const FastPattern2D& pat, const XG_MIPLEVEL_LAYOUT& mip,
                         UINT tailX, UINT tailY, size_t base, UINT pitch) noexcept {
    switch (pat.contigBytes) {
    case 1u:  copyTiled2DKernel<Into, 1u>(dst, src, pat, mip, tailX, tailY, base, pitch); break;
    case 2u:  copyTiled2DKernel<Into, 2u>(dst, src, pat, mip, tailX, tailY, base, pitch); break;
    case 4u:  copyTiled2DKernel<Into, 4u>(dst, src, pat, mip, tailX, tailY, base, pitch); break;
    case 8u:  copyTiled2DKernel<Into, 8u>(dst, src, pat, mip, tailX, tailY, base, pitch); break;
    case 16u: copyTiled2DKernel<Into, 16u>(dst, src, pat, mip, tailX, tailY, base, pitch); break;
    case 32u: copyTiled2DKernel<Into, 32u>(dst, src, pat, mip, tailX, tailY, base, pitch); break;
    default:  copyTiled2DKernel<Into, 1u>(dst, src, pat, mip, tailX, tailY, base, pitch); break;
    }
}

template <bool Into, size_t ChunkBytes>
void copyTiled3DKernel(std::byte* dst, const std::byte* src,
                       const FastPattern3D& pat, const XG_MIPLEVEL_LAYOUT& mip,
                       UINT tailX, UINT tailY, UINT depth, size_t planeBase, size_t slabStride,
                       UINT pitch, UINT slicePitch) noexcept {
    const UINT width = mip.WidthElements;
    const UINT height = mip.HeightElements;
    const UINT bpe = pat.bpe;
    const UINT contigElems = pat.contigElems;
    const uint16_t* const xByte = pat.xByte;
    const uint16_t* const yByte = pat.yByte;
    const uint16_t* const zByte = pat.zByte;

    const UINT tileW = pat.tileW;
    const UINT tileH = pat.tileH;
    const UINT tileD = pat.tileD;
    const UINT fullChunksX = width & ~(contigElems - 1u);
    if (mip.IsMipTail != 0u) {
        for (UINT z = 0u; z < depth; ++z) {
            const size_t slab = z / tileD;
            const UINT mz = z % tileD;
            const size_t tiledZ = planeBase + slab * slabStride + zByte[mz];
            const size_t linZ = size_t(z) * slicePitch;
            for (UINT y = 0u; y < height; ++y) {
                const size_t tiledZY = tiledZ + yByte[tailY + y];
                size_t linOff = linZ + size_t(y) * pitch;
                for (UINT x = 0u; x < fullChunksX; x += contigElems, linOff += ChunkBytes) {
                    copyFixed<Into, ChunkBytes>(dst, src, tiledZY + xByte[tailX + x], linOff);
                }
                for (UINT x = fullChunksX; x < width; ++x, linOff += bpe) {
                    copyElemByBpe<Into>(dst, src, tiledZY + xByte[tailX + x], linOff, bpe);
                }
            }
        }
        return;
    }

    const UINT fullTilesX = width >> pat.xShift;
    const UINT remX = width & pat.xMask;
    const UINT fullTilesY = height >> pat.yShift;
    const UINT remY = height & pat.yMask;
    const UINT fullTilesZ = depth >> pat.zShift;
    const UINT remZ = depth & pat.zMask;
    const UINT totalTilesY = fullTilesY + (remY ? 1u : 0u);
    const UINT totalTilesZ = fullTilesZ + (remZ ? 1u : 0u);
    const size_t tilesX = mip.PaddedWidthElements >> pat.xShift;
    const size_t tileLinearWBytes = size_t(tileW) << pat.bpeShift;
    const UINT remFullChunksX = remX & ~(contigElems - 1u);

    for (UINT tz = 0u; tz < totalTilesZ; ++tz) {
        const UINT slices = (tz < fullTilesZ) ? tileD : remZ;
        const size_t tileZBase = planeBase + size_t(tz) * slabStride + mip.OffsetBytes;
        const size_t linZBase = size_t(tz) * tileD * slicePitch;

        for (UINT ty = 0u; ty < totalTilesY; ++ty) {
            const UINT rows = (ty < fullTilesY) ? tileH : remY;
            const size_t tileZYBase = tileZBase + (size_t(ty) * tilesX << pat.tileBytesShift);
            const size_t linZYBase = linZBase + size_t(ty) * tileH * pitch;

            for (UINT tx = 0u; tx < fullTilesX; ++tx) {
                const size_t tileBase = tileZYBase + (size_t(tx) << pat.tileBytesShift);
                const size_t linTileBase = linZYBase + size_t(tx) * tileLinearWBytes;
                for (UINT mz = 0u; mz < slices; ++mz) {
                    const size_t tiledZ = tileBase + zByte[mz];
                    const size_t linSlice = linTileBase + size_t(mz) * slicePitch;
                    for (UINT my = 0u; my < rows; ++my) {
                        const size_t tiledZY = tiledZ + yByte[my];
                        size_t linOff = linSlice + size_t(my) * pitch;
                        for (UINT mx = 0u; mx < tileW; mx += contigElems, linOff += ChunkBytes) {
                            copyFixed<Into, ChunkBytes>(dst, src, tiledZY + xByte[mx], linOff);
                        }
                    }
                }
            }

            if (remX != 0u) {
                const size_t tileBase = tileZYBase + (size_t(fullTilesX) << pat.tileBytesShift);
                const size_t linTileBase = linZYBase + size_t(fullTilesX) * tileLinearWBytes;
                for (UINT mz = 0u; mz < slices; ++mz) {
                    const size_t tiledZ = tileBase + zByte[mz];
                    const size_t linSlice = linTileBase + size_t(mz) * slicePitch;
                    for (UINT my = 0u; my < rows; ++my) {
                        const size_t tiledZY = tiledZ + yByte[my];
                        size_t linOff = linSlice + size_t(my) * pitch;
                        for (UINT mx = 0u; mx < remFullChunksX; mx += contigElems, linOff += ChunkBytes) {
                            copyFixed<Into, ChunkBytes>(dst, src, tiledZY + xByte[mx], linOff);
                        }
                        for (UINT mx = remFullChunksX; mx < remX; ++mx, linOff += bpe) {
                            copyElemByBpe<Into>(dst, src, tiledZY + xByte[mx], linOff, bpe);
                        }
                    }
                }
            }
        }
    }
}

template <bool Into>
void copyTiled3DDispatch(std::byte* dst, const std::byte* src,
                         const FastPattern3D& pat, const XG_MIPLEVEL_LAYOUT& mip,
                         UINT tailX, UINT tailY, UINT depth, size_t planeBase, size_t slabStride,
                         UINT pitch, UINT slicePitch) noexcept {
    switch (pat.contigBytes) {
    case 1u:  copyTiled3DKernel<Into, 1u>(dst, src, pat, mip, tailX, tailY, depth, planeBase, slabStride, pitch, slicePitch); break;
    case 2u:  copyTiled3DKernel<Into, 2u>(dst, src, pat, mip, tailX, tailY, depth, planeBase, slabStride, pitch, slicePitch); break;
    case 4u:  copyTiled3DKernel<Into, 4u>(dst, src, pat, mip, tailX, tailY, depth, planeBase, slabStride, pitch, slicePitch); break;
    case 8u:  copyTiled3DKernel<Into, 8u>(dst, src, pat, mip, tailX, tailY, depth, planeBase, slabStride, pitch, slicePitch); break;
    case 16u: copyTiled3DKernel<Into, 16u>(dst, src, pat, mip, tailX, tailY, depth, planeBase, slabStride, pitch, slicePitch); break;
    case 32u: copyTiled3DKernel<Into, 32u>(dst, src, pat, mip, tailX, tailY, depth, planeBase, slabStride, pitch, slicePitch); break;
    default:  copyTiled3DKernel<Into, 1u>(dst, src, pat, mip, tailX, tailY, depth, planeBase, slabStride, pitch, slicePitch); break;
    }
}

constexpr size_t kTexturePoolSlots = 16u;
struct TexturePoolSlot {
    std::atomic<void*> ptr{nullptr};
    uint8_t pad[64u - sizeof(std::atomic<void*>)]{};
};
static_assert(sizeof(TexturePoolSlot) == 64u);
TexturePoolSlot g_texturePool[kTexturePoolSlots]{};

struct TexturePoolCleanup {
    ~TexturePoolCleanup() noexcept {
        for (auto& slot : g_texturePool) {
            if (void* p = slot.ptr.exchange(nullptr, std::memory_order_acq_rel)) {
                ::operator delete(p);
            }
        }
    }
} g_texturePoolCleanup;

inline size_t texturePoolSlotIndex() noexcept {
    const DWORD tid = ::GetCurrentThreadId();
    return static_cast<size_t>((tid * 0x9E3779B1u) >> 28u) & (kTexturePoolSlots - 1u);
}

__declspec(noinline) bool copyBytesSafeSeh(void* dst, const void* src, SIZE_T bytes) noexcept {
    if (bytes == 0u) return true;
    if (!dst || !src) return false;
    const auto addr = reinterpret_cast<UINT_PTR>(src);
    constexpr UINT_PTR kMinValidPtr = static_cast<UINT_PTR>(0x10000u);
    constexpr UINT_PTR kMaxPtr = ~static_cast<UINT_PTR>(0);
    if (addr < kMinValidPtr || bytes > kMaxPtr - addr) return false;
    __try {
        std::memcpy(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool shouldEmitFirst8OrPowerOf2(uint64_t count) noexcept {
    return (count <= 8u) || ((count & (count - 1u)) == 0u);
}

HRESULT traceFactory(const XG_RESOURCE_DESC* desc, IXGTextureAddressComputer** out,
                     IXGTextureAddressComputer* computer, HRESULT hr, const char* reason) {
    using pc_compat::Trace;
    if (!pc_compat::TraceEnabled()) return hr;
    if (SUCCEEDED(hr)) {
        static std::atomic<uint64_t> successTraceCount{0};
        const uint64_t sampleIndex = successTraceCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (!shouldEmitFirst8OrPowerOf2(sampleIndex)) {
            return hr;
        }
    }
    DWORD words[sizeof(XG_RESOURCE_DESC) / sizeof(DWORD)]{};
    if (desc && copyBytesSafeSeh(words, desc, sizeof(words))) {
        Trace("[pc_compat] XGCreateTextureComputer hr=%08lX reason=%s desc=%p out=%p computer=%p "
              "words=%08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX",
              static_cast<DWORD>(hr), reason, desc, out, computer, words[0], words[1], words[2], words[3],
              words[4], words[5], words[6], words[7], words[8], words[9], words[10], words[11], words[12], words[13]);
    } else {
        Trace("[pc_compat] XGCreateTextureComputer hr=%08lX reason=%s desc=%p out=%p computer=%p descriptor=%s",
              static_cast<DWORD>(hr), reason, desc, out, computer, desc ? "unreadable" : "null");
    }
    return hr;
}

constexpr bool isDepthFormat(DXGI_FORMAT format) noexcept {
    const UINT raw = static_cast<UINT>(format);
    if (raw >= 118u && raw <= 120u) return true;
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

constexpr XG_PLANE_USAGE planeUsageFor(DXGI_FORMAT format, UINT planeIndex) noexcept {
    const UINT raw = static_cast<UINT>(format);
    if (raw >= 118u && raw <= 120u) {
        return (planeIndex == 0u) ? XG_PLANE_USAGE_DEPTH : XG_PLANE_USAGE_STENCIL;
    }
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
        return (planeIndex == 0u) ? XG_PLANE_USAGE_DEPTH : XG_PLANE_USAGE_UNUSED;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return (planeIndex == 0u) ? XG_PLANE_USAGE_DEPTH : XG_PLANE_USAGE_STENCIL;
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
    case DXGI_FORMAT_NV11:
        return (planeIndex == 0u) ? XG_PLANE_USAGE_LUMA : XG_PLANE_USAGE_CHROMA;
    default:
        return (planeIndex == 0u) ? XG_PLANE_USAGE_DEFAULT : XG_PLANE_USAGE_UNUSED;
    }
}

XG_SWIZZLE_MODE suggest(const XG_RESOURCE_DESC& desc, rdna2::Format format,
                        UINT flags = XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE) {
    if (!format.bytes || !desc.Width || !desc.Height ||
        desc.Width > MaxDimension || desc.Height > MaxDimension ||
        !desc.ArraySize || desc.ArraySize > MaxArray ||
        desc.SampleCount != 1u || (desc.BindFlags & DepthStencilBind)) {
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
        const auto bytes = elementsWide * elementsHigh * desc.ArraySize * format.bytes;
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
        ((desc.BindFlags & XG12_RESOURCE_MISC_ALLOW_DEPTH_STENCIL) != 0u) || isDepthFormat(desc.Format);
    if (isTiledLayout) {
        if (depthStencil) return XG_SWIZZLE_MODE_64KB_Z;
        return (desc.EncodedSwizzle == XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)
            ? XG_SWIZZLE_MODE_64KB_S
            : XG_SWIZZLE_MODE_64KB_D;
    }

    const auto elementsWide = (desc.Width + format.texels - 1u) / format.texels;
    const auto elementsHigh = (desc.Height + format.texels - 1u) / format.texels;
    const auto bytes = elementsWide * elementsHigh * format.bytes;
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

const FastPattern2D* fastPatternFor(XG_SWIZZLE_MODE mode, UINT bytes) {
    const auto index = std::countr_zero(bytes);
    if (rdna2::isXorSwizzleMode(mode)) {
        rdna2::logUnsupportedXorSwizzleMode(mode, false, bytes);
    }
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S:
        return &kFast256B_S[index];
    case XG_SWIZZLE_MODE_256B_D:
    case XG_SWIZZLE_MODE_256B_R:
        return &kFast256B_D[index];
    case XG_SWIZZLE_MODE_4KB_Z:
    case XG_SWIZZLE_MODE_4KB_S:
    case XG_SWIZZLE_MODE_4KB_Z_X:
    case XG_SWIZZLE_MODE_4KB_S_X:
        return &kFast4KiB_S[index];
    case XG_SWIZZLE_MODE_4KB_D:
    case XG_SWIZZLE_MODE_4KB_R:
    case XG_SWIZZLE_MODE_4KB_D_X:
    case XG_SWIZZLE_MODE_4KB_R_X:
        return &kFast4KiB_D[index];
    case XG_SWIZZLE_MODE_64KB_Z:
    case XG_SWIZZLE_MODE_64KB_S:
    case XG_SWIZZLE_MODE_64KB_Z_T:
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_Z_X:
    case XG_SWIZZLE_MODE_64KB_S_X:
        return &kFast64KiB_S[index];
    case XG_SWIZZLE_MODE_64KB_D:
    case XG_SWIZZLE_MODE_64KB_R:
    case XG_SWIZZLE_MODE_64KB_D_T:
    case XG_SWIZZLE_MODE_64KB_R_T:
    case XG_SWIZZLE_MODE_64KB_D_X:
    case XG_SWIZZLE_MODE_64KB_R_X:
        return &kFast64KiB_D[index];
    default:
        return nullptr;
    }
}

const FastPattern3D* fastPattern3DFor(XG_SWIZZLE_MODE mode, UINT bytes) {
    const auto index = std::countr_zero(bytes);
    if (rdna2::isXorSwizzleMode(mode)) {
        rdna2::logUnsupportedXorSwizzleMode(mode, true, bytes);
    }
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S:
    case XG_SWIZZLE_MODE_256B_D:
    case XG_SWIZZLE_MODE_256B_R:
        return &kFast256B_3D[index];
    case XG_SWIZZLE_MODE_4KB_Z:
    case XG_SWIZZLE_MODE_4KB_S:
    case XG_SWIZZLE_MODE_4KB_D:
    case XG_SWIZZLE_MODE_4KB_R:
    case XG_SWIZZLE_MODE_4KB_Z_X:
    case XG_SWIZZLE_MODE_4KB_S_X:
    case XG_SWIZZLE_MODE_4KB_D_X:
    case XG_SWIZZLE_MODE_4KB_R_X:
        return &kFast4KiB_3D[index];
    case XG_SWIZZLE_MODE_64KB_Z:
    case XG_SWIZZLE_MODE_64KB_S:
    case XG_SWIZZLE_MODE_64KB_D:
    case XG_SWIZZLE_MODE_64KB_R:
    case XG_SWIZZLE_MODE_64KB_Z_T:
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_D_T:
    case XG_SWIZZLE_MODE_64KB_R_T:
    case XG_SWIZZLE_MODE_64KB_Z_X:
    case XG_SWIZZLE_MODE_64KB_S_X:
    case XG_SWIZZLE_MODE_64KB_D_X:
    case XG_SWIZZLE_MODE_64KB_R_X:
        return &kFast64KiB_3D[index];
    default:
        return nullptr;
    }
}

class Texture final : public IXGTextureAddressComputer {
public:
    struct PlaneState {
        rdna2::Format format{};
        UINT bpeShift{};
        UINT bpeMask{};
        const FastPattern2D* fast2d{};
        const FastPattern3D* fast3d{};
        const rdna2::Pattern* pattern{};
        const rdna2::Pattern3D* pattern3d{};
        UINT baseAlignmentBytes{};
        UINT tail{};
        UINT mipTailX[XG_MAX_MIPS]{};
        UINT mipTailY[XG_MAX_MIPS]{};
        UINT mipTilesX[XG_MAX_MIPS]{};
        UINT mipTilesY[XG_MAX_MIPS]{};
        XG_PLANE_LAYOUT layout{};
    };

    static void* operator new(size_t size, const std::nothrow_t&) noexcept {
        if (size == sizeof(Texture)) {
            const size_t idx = texturePoolSlotIndex();
            if (void* reused = g_texturePool[idx].ptr.exchange(nullptr, std::memory_order_acquire)) {
                return reused;
            }
        }
        return ::operator new(size, std::nothrow);
    }

    static void operator delete(void* ptr) noexcept {
        if (!ptr) return;
        const size_t idx = texturePoolSlotIndex();
        void* expected = nullptr;
        if (g_texturePool[idx].ptr.compare_exchange_strong(
                expected, ptr, std::memory_order_release, std::memory_order_relaxed)) {
            return;
        }
        ::operator delete(ptr);
    }

    static void operator delete(void* ptr, const std::nothrow_t&) noexcept {
        Texture::operator delete(ptr);
    }

    Texture(const XG_TEXTURE2D_DESC& desc, rdna2::Format format0, bool volume,
            XG_RESOURCE_DIMENSION dimension, bool tiledResource,
            const FastPattern2D* fast2d0, const FastPattern3D* fast3d0) noexcept
        : slices_(volume ? 1u : desc.ArraySize),
          volume_(volume),
          dimension_(dimension),
          swizzleMode_(desc.SwizzleMode),
          tiledResource_(tiledResource),
          mipLevels_(desc.MipLevels),
          planesCount_(volume ? 1u : (isLinearVideoFormat(desc.Format) ? 2u : rdna2::planeCount(desc.Format))) {
        for (UINT level = 0; level < desc.MipLevels; ++level) {
            mipDepth_[level] = volume_ ? (std::max)(1u, desc.ArraySize >> level) : slices_;
        }
        initPlane(planes_[0], 0u, desc, format0, fast2d0, fast3d0, 0u);
        baseAlignmentBytes_ = planes_[0].baseAlignmentBytes;
        sizeBytes_ = planes_[0].layout.SizeBytes;
        if (planesCount_ == 2u) {
            const rdna2::Format format1 = describeXgPlane(desc.Format, 1u);
            const FastPattern2D* fast2d1 =
                (desc.SwizzleMode != XG_SWIZZLE_MODE_LINEAR) ? fastPatternFor(desc.SwizzleMode, format1.bytes) : nullptr;
            const size_t plane1BaseAlign = fast2d1
                ? size_t(fast2d1->base->pitchWidth) * fast2d1->base->pitchHeight * format1.bytes
                : LinearAlignment;
            const size_t plane1Offset = rdna2::align(planes_[0].layout.SizeBytes, plane1BaseAlign);
            auto plane1Desc = desc;
            if (isLinearVideoFormat(desc.Format)) {
                plane1Desc.Width /= 2u;
                plane1Desc.Height /= 2u;
            }
            initPlane(planes_[1], 1u, plane1Desc, format1, fast2d1, nullptr, plane1Offset);
            sizeBytes_ = plane1Offset + planes_[1].layout.SizeBytes;
        }
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = references_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetResourceLayout(XG_RESOURCE_LAYOUT* out) override {
        if (!out) return E_POINTER;
        out->SizeBytes = sizeBytes_;
        out->BaseAlignmentBytes = baseAlignmentBytes_;
        out->MipLevels = mipLevels_;
        out->Planes = planesCount_;
        for (UINT p = 0u; p < planesCount_; ++p) {
            out->Plane[p] = planes_[p].layout;
        }
        if (planesCount_ < 4u) {
            std::memset(&out->Plane[planesCount_], 0, (4u - planesCount_) * sizeof(XG_PLANE_LAYOUT));
        }
        out->Dimension = dimension_;
        return S_OK;
    }
    UINT64 STDMETHODCALLTYPE GetResourceSizeBytes() override { return sizeBytes_; }
    UINT64 STDMETHODCALLTYPE GetResourceBaseAlignmentBytes() override { return baseAlignmentBytes_; }

    UINT64 STDMETHODCALLTYPE GetMipLevelOffsetBytes(UINT32 plane, UINT32 mip) override {
        if (plane >= planesCount_ || mip >= mipLevels_) return XG_INVALID_OFFSET;
        const auto& ps = planes_[plane];
        const auto& info = ps.layout.MipLayout[mip];
        if (ps.fast3d && info.IsMipTail != 0u) {
            return ps.layout.BaseOffsetBytes + ps.fast3d->encodeByte(ps.mipTailX[mip], ps.mipTailY[mip], 0u);
        }
        return ps.layout.BaseOffsetBytes + info.OffsetBytes;
    }

    UINT64 STDMETHODCALLTYPE GetTexelElementOffsetBytes(
        UINT32 plane, UINT32 mip, UINT64 x, UINT32 y, UINT32 slice, UINT32 sample, UINT32* bitPosition) override {
        if (plane >= planesCount_ || sample || mip >= mipLevels_) return XG_INVALID_OFFSET;
        const auto& ps = planes_[plane];
        const auto& info = ps.layout.MipLayout[mip];
        if (slice >= mipDepth_[mip] || x >= info.WidthElements || y >= info.HeightElements) return XG_INVALID_OFFSET;
        if (bitPosition) *bitPosition = 0;
        const UINT x32 = static_cast<UINT>(x);
        if (ps.fast3d) {
            const UINT slab = slice / ps.fast3d->tileD;
            const UINT lz = slice % ps.fast3d->tileD;
            const size_t base = ps.layout.BaseOffsetBytes + size_t(slab) * ps.layout.SliceSizeBytes;
            if (info.IsMipTail != 0u) {
                return base + ps.fast3d->encodeByte(x32 + ps.mipTailX[mip], y + ps.mipTailY[mip], lz);
            }
            return base + info.OffsetBytes + offsetWithinMip3D(ps, mip, x32, y, lz);
        }
        const auto stride = volume_ ? info.Slice2DSizeBytes : ps.layout.SliceSizeBytes;
        const auto base = ps.layout.BaseOffsetBytes + size_t(slice) * stride;
        if (ps.fast2d && info.IsMipTail != 0u) {
            return base + ps.fast2d->encodeByte(x32 + ps.mipTailX[mip], y + ps.mipTailY[mip]);
        }
        return base + info.OffsetBytes + offsetWithinMip(ps, mip, info, x32, y);
    }

    HRESULT STDMETHODCALLTYPE GetTexelCoordinate(
        UINT64 offset, UINT32* planeOut, UINT32* mipOut, UINT64* xOut,
        UINT32* yOut, UINT32* sliceOut, UINT32* sampleOut) override {
        const auto writeResult = [&](UINT32 planeVal, UINT32 mipVal, UINT64 xVal,
                                     UINT32 yVal, UINT32 sliceVal) noexcept {
            if (planeOut) *planeOut = planeVal;
            if (mipOut) *mipOut = mipVal;
            if (xOut) *xOut = xVal;
            if (yOut) *yOut = yVal;
            if (sliceOut) *sliceOut = sliceVal;
            if (sampleOut) *sampleOut = 0u;
        };
        UINT32 planeIdx = 0u;
        const PlaneState* targetPlane = &planes_[0];
        size_t relOffset = offset;
        if (planesCount_ == 2u && offset >= planes_[1].layout.BaseOffsetBytes) {
            planeIdx = 1u;
            targetPlane = &planes_[1];
            relOffset = offset - planes_[1].layout.BaseOffsetBytes;
        }
        const auto& ps = *targetPlane;
        if (offset >= sizeBytes_ || relOffset >= ps.layout.SizeBytes || (relOffset & ps.bpeMask) != 0u) {
            return E_INVALIDARG;
        }
        const auto stride = ps.layout.SliceSizeBytes;
        const size_t arraySlice = (stride == 0u || (!volume_ && slices_ == 1u)) ? 0u : (relOffset / stride);
        const size_t withinSlice = (stride == 0u || (!volume_ && slices_ == 1u)) ? relOffset : (relOffset - arraySlice * stride);

        if (ps.fast3d) {
            const auto& p3 = *ps.fast3d;
            const UINT baseZ = static_cast<UINT>(arraySlice) * p3.tileD;
            if (ps.tail < mipLevels_ && withinSlice < ps.baseAlignmentBytes) {
                const UINT elemInTile = static_cast<UINT>((withinSlice & p3.tileBytesMask) >> ps.bpeShift);
                UINT tx = 0u, ty = 0u, lz = 0u;
                p3.decodeFast(elemInTile, tx, ty, lz);
                const UINT elementZ = baseZ + lz;
                for (UINT level = ps.tail; level < mipLevels_; ++level) {
                    const auto& info = ps.layout.MipLayout[level];
                    if (tx >= ps.mipTailX[level] && ty >= ps.mipTailY[level]) {
                        const UINT elementX = tx - ps.mipTailX[level];
                        const UINT elementY = ty - ps.mipTailY[level];
                        if (elementX < info.WidthElements && elementY < info.HeightElements &&
                            elementZ < mipDepth_[level]) {
                            writeResult(planeIdx, level, elementX, elementY, elementZ);
                            return S_OK;
                        }
                    }
                }
                return E_INVALIDARG;
            }
            for (UINT level = 0u; level < ps.tail; ++level) {
                const auto& info = ps.layout.MipLayout[level];
                const size_t mipSlabBytes = info.Slice2DSizeBytes * p3.tileD;
                if (withinSlice < info.OffsetBytes || withinSlice >= info.OffsetBytes + mipSlabBytes) continue;
                const size_t withinMip = withinSlice - info.OffsetBytes;
                const UINT elemInTile = static_cast<UINT>((withinMip & p3.tileBytesMask) >> ps.bpeShift);
                UINT elementX = 0u, elementY = 0u, lz = 0u;
                p3.decodeFast(elemInTile, elementX, elementY, lz);
                const size_t tilesX = ps.mipTilesX[level];
                const size_t tile = withinMip >> p3.tileBytesShift;
                const size_t ty = tile / tilesX;
                const size_t tx = tile - ty * tilesX;
                elementX += static_cast<UINT>(tx) << p3.xShift;
                elementY += static_cast<UINT>(ty) << p3.yShift;
                const UINT elementZ = baseZ + lz;
                if (elementX >= info.WidthElements || elementY >= info.HeightElements ||
                    elementZ >= mipDepth_[level]) {
                    return E_INVALIDARG;
                }
                writeResult(planeIdx, level, elementX, elementY, elementZ);
                return S_OK;
            }
            return E_INVALIDARG;
        }

        for (UINT level = 0; level < mipLevels_; ++level) {
            const auto& info = ps.layout.MipLayout[level];
            const auto mipBytes = volume_ ? info.SizeBytes : info.Slice2DSizeBytes;
            if (withinSlice < info.OffsetBytes || withinSlice >= info.OffsetBytes + mipBytes) continue;
            if (ps.fast2d && info.IsMipTail != 0u) {
                const auto& p2 = *ps.fast2d;
                const UINT elemInTile = static_cast<UINT>((withinSlice & p2.tileBytesMask) >> ps.bpeShift);
                UINT tileX = 0u, tileY = 0u;
                p2.decodeFast(elemInTile, tileX, tileY);
                if (tileX < ps.mipTailX[level] || tileY < ps.mipTailY[level]) {
                    return E_INVALIDARG;
                }
                const UINT elementX = tileX - ps.mipTailX[level];
                const UINT elementY = tileY - ps.mipTailY[level];
                if (elementX >= info.WidthElements || elementY >= info.HeightElements) {
                    continue;
                }
                writeResult(planeIdx, level, elementX, elementY, static_cast<UINT>(arraySlice));
                return S_OK;
            }
            const auto withinMip = withinSlice - info.OffsetBytes;
            const size_t slice2dBytes = info.Slice2DSizeBytes;
            const size_t volSlice = volume_ ? (withinMip / slice2dBytes) : 0u;
            const size_t within2d = volume_ ? (withinMip - volSlice * slice2dBytes) : withinMip;
            UINT elementX = 0u, elementY = 0u;
            if (ps.fast2d) {
                const auto& p2 = *ps.fast2d;
                const UINT elemInTile = static_cast<UINT>((within2d & p2.tileBytesMask) >> ps.bpeShift);
                p2.decodeFast(elemInTile, elementX, elementY);
                const size_t tilesPerRow = ps.mipTilesX[level];
                const size_t tile = within2d >> p2.tileBytesShift;
                const size_t ty = tile / tilesPerRow;
                const size_t tx = tile - ty * tilesPerRow;
                elementX += static_cast<UINT>(tx) << p2.xShift;
                elementY += static_cast<UINT>(ty) << p2.yShift;
            } else {
                const size_t index = within2d >> ps.bpeShift;
                elementX = static_cast<UINT>(index % info.PaddedWidthElements);
                elementY = static_cast<UINT>(index / info.PaddedWidthElements);
            }
            if (elementX >= info.WidthElements || elementY >= info.HeightElements) return E_INVALIDARG;
            writeResult(planeIdx, level, elementX, elementY, static_cast<UINT>(volume_ ? volSlice : arraySlice));
            return S_OK;
        }
        return E_INVALIDARG;
    }

    HRESULT STDMETHODCALLTYPE CopyIntoSubresource(
        void* tiled, UINT32 plane, UINT32 subresource, const void* linear, UINT32 rowPitch, UINT32 slicePitch) override {
        return copy<true>(tiled, linear, plane, subresource, rowPitch, slicePitch);
    }

    HRESULT STDMETHODCALLTYPE CopyFromSubresource(
        void* linear, UINT32 plane, UINT32 subresource, UINT32 sample, const void* tiled, UINT32 rowPitch, UINT32 slicePitch) override {
        return copy<false>(linear, tiled, plane, subresource, rowPitch, slicePitch, sample);
    }

    HRESULT STDMETHODCALLTYPE GetResourceTiling(
        UINT32* tileCount, XG_PACKED_MIP_DESC* packedOut, XG_TILE_SHAPE* shapeOut,
        UINT32* rangeCount, UINT32 firstRange, XG_SUBRESOURCE_TILING* rangesOut) override {
        constexpr size_t kTileBytes = 65536u;
        const auto& ps = planes_[0];

        if (tileCount) *tileCount = 0u;
        if (packedOut) *packedOut = {};
        if (shapeOut) *shapeOut = {};

        const bool is64k2D = (!volume_ && ps.pattern && ps.baseAlignmentBytes == kTileBytes);
        const bool is64k3D = (volume_ && ps.pattern3d && ps.baseAlignmentBytes == kTileBytes);
        if (!is64k2D && !is64k3D) {
            if (rangeCount) *rangeCount = 0u;
            return E_INVALIDARG;
        }

        const UINT totalSubresources = mipLevels_ * slices_;
        const UINT tilesPerSlice = static_cast<UINT>(ps.layout.SliceSizeBytes / kTileBytes);
        const UINT totalTiles = is64k3D
            ? static_cast<UINT>(ps.layout.SizeBytes / kTileBytes)
            : (tilesPerSlice * slices_);
        if (tileCount) *tileCount = totalTiles;

        const UINT numStandardMips = ps.tail;
        const UINT numPackedMips = mipLevels_ - numStandardMips;
        if (packedOut) {
            packedOut->NumStandardMips = static_cast<uint8_t>(numStandardMips);
            packedOut->NumPackedMips = static_cast<uint8_t>(numPackedMips);
            packedOut->Reserved = 0u;
            packedOut->NumTilesForPackedMips = (numPackedMips > 0u)
                ? (is64k3D ? static_cast<UINT>(ps.layout.SizeBytes / ps.layout.SliceSizeBytes) : 1u)
                : 0u;
            packedOut->StartTileIndexInOverallResource = 0u;
        }
        if (shapeOut) {
            if (is64k3D) {
                shapeOut->WidthInTexels = ps.pattern3d->width() * ps.format.texels;
                shapeOut->HeightInTexels = ps.pattern3d->height() * ps.format.texels;
                shapeOut->DepthInTexels = ps.pattern3d->depth();
            } else {
                shapeOut->WidthInTexels = ps.pattern->pitchWidth * ps.format.texels;
                shapeOut->HeightInTexels = ps.pattern->pitchHeight * ps.format.texels;
                shapeOut->DepthInTexels = 1u;
            }
        }

        if (rangeCount) {
            const UINT avail = (firstRange < totalSubresources) ? (totalSubresources - firstRange) : 0u;
            // Gen9 XG uses the requested subresource window, leaves packed
            // mip positions untouched and counts only the standard mip writes.
            const UINT requested = rangesOut ? (std::min)(*rangeCount, avail) : 0u;
            *rangeCount = 0u;
            if (rangesOut) {
                for (UINT i = 0u; i < requested; ++i) {
                    const UINT sub = firstRange + i;
                    const UINT slice = sub / mipLevels_;
                    const UINT mipIdx = sub % mipLevels_;
                    if (mipIdx >= numStandardMips) continue;
                    auto& out = rangesOut[i];
                    ++*rangeCount;
                    const auto& mip = ps.layout.MipLayout[mipIdx];
                    if (is64k3D) {
                        out.WidthInTiles = mip.PaddedWidthElements / ps.pattern3d->width();
                        out.HeightInTiles = static_cast<uint16_t>(mip.PaddedHeightElements / ps.pattern3d->height());
                        out.DepthInTiles = static_cast<uint16_t>(mip.PaddedDepthOrArraySize / ps.pattern3d->depth());
                        out.StartTileIndexInOverallResource = static_cast<UINT>(mip.OffsetBytes / kTileBytes);
                    } else {
                        out.WidthInTiles = mip.PaddedWidthElements / ps.pattern->pitchWidth;
                        out.HeightInTiles = static_cast<uint16_t>(mip.PaddedHeightElements / ps.pattern->pitchHeight);
                        out.DepthInTiles = 1u;
                        out.StartTileIndexInOverallResource =
                            static_cast<UINT>(slice * tilesPerSlice + mip.OffsetBytes / kTileBytes);
                    }
                }
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetTextureViewDescriptor(
        UINT32 planeIndex, XG_DESCRIPTOR_TEXTURE_VIEW* descriptor) override {
        if (!descriptor) return E_POINTER;
        *descriptor = {};
        if (planeIndex >= planesCount_) return E_INVALIDARG;
        return E_NOTIMPL;
    }

    bool STDMETHODCALLTYPE IsTiledResource() const override {
        return tiledResource_;
    }

    HRESULT STDMETHODCALLTYPE GetSwizzlePatternInfo(
        UINT32 planeIndex, XG_SWIZZLE_PATTERN_INFO* info) const override {
        if (!info) return E_POINTER;
        *info = {};
        if (planeIndex >= planesCount_) return E_INVALIDARG;
        const auto& ps = planes_[planeIndex];
        info->EquationIndex = static_cast<UINT32>(swizzleMode_);
        if (ps.fast3d) {
            info->BlockWidth = ps.fast3d->tileW;
            info->BlockHeight = ps.fast3d->tileH;
            info->BlockSlices = ps.fast3d->tileD;
        } else if (ps.pattern) {
            info->BlockWidth = ps.pattern->pitchWidth;
            info->BlockHeight = ps.pattern->pitchHeight;
            info->BlockSlices = 1u;
        } else {
            info->BlockWidth = 1u;
            info->BlockHeight = 1u;
            info->BlockSlices = 1u;
        }
        return S_OK;
    }

private:
    static UINT elements(UINT dimension, UINT level, UINT texels) noexcept {
        return ((std::max)(1u, dimension >> level) + texels - 1u) / texels;
    }

    static UINT paddedElements(UINT dimension, UINT level, UINT texels) noexcept {
        const UINT mip0 = ((std::max)(1u, dimension) + texels - 1u) / texels;
        return (mip0 + ((1u << level) - 1u)) >> level;
    }

    void initPlane(PlaneState& ps, UINT planeIndex, const XG_TEXTURE2D_DESC& desc, rdna2::Format fmt,
                   const FastPattern2D* fast2d, const FastPattern3D* fast3d, size_t planeOffsetBytes) noexcept {
        ps.format = fmt;
        ps.bpeShift = static_cast<UINT>(std::countr_zero(fmt.bytes));
        ps.bpeMask = fmt.bytes - 1u;
        ps.fast2d = fast2d;
        ps.fast3d = fast3d;
        ps.pattern = fast2d ? fast2d->base : nullptr;
        ps.pattern3d = fast3d ? fast3d->base : nullptr;
        ps.baseAlignmentBytes = ps.fast3d
            ? ps.fast3d->tileBytes
            : (ps.pattern ? ps.pattern->pitchWidth * ps.pattern->pitchHeight * fmt.bytes : LinearAlignment);
        ps.tail = mipLevels_;
        ps.layout = {};
        ps.layout.Usage = planeUsageFor(desc.Format, planeIndex);
        ps.layout.BaseOffsetBytes = planeOffsetBytes;
        ps.layout.BaseAlignmentBytes = ps.baseAlignmentBytes;
        ps.layout.BytesPerElement = fmt.bytes;

        UINT paddedW[XG_MAX_MIPS]{};
        UINT paddedH[XG_MAX_MIPS]{};
        for (UINT level = 0; level < mipLevels_; ++level) {
            auto& mip = ps.layout.MipLayout[level];
            mip.WidthElements = elements(desc.Width, level, fmt.texels);
            mip.HeightElements = elements(desc.Height, level, fmt.texels);
            mip.WidthPixels = (std::max)(1u, desc.Width >> level);
            mip.HeightPixels = (std::max)(1u, desc.Height >> level);
            mip.DepthOrArraySize = mipDepth_[level];
            mip.SampleCount = desc.SampleDesc.Count;
            mip.SwizzleMode = desc.SwizzleMode;
            mip.BankRotationAddressBitMask = 0u;
            mip.BankRotationBytesPerSlice = 0u;
            mip.SliceDepthElements = ps.fast3d ? ps.fast3d->tileD : 1u;
            paddedW[level] = paddedElements(desc.Width, level, fmt.texels);
            paddedH[level] = paddedElements(desc.Height, level, fmt.texels);
            const UINT realDepth = mipDepth_[level];
            mip.PaddedDepthOrArraySize = ps.fast3d
                ? static_cast<UINT>(rdna2::align(realDepth, ps.fast3d->tileD))
                : realDepth;
        }

        size_t cursor = 0u;
        const bool isTiled = (ps.fast2d != nullptr || ps.fast3d != nullptr);
        if (isTiled) {
            const size_t tileSize = ps.baseAlignmentBytes;
            const UINT blockLog2 = static_cast<UINT>(std::countr_zero(tileSize));
            const UINT blockW = ps.fast3d ? ps.fast3d->tileW : ps.pattern->pitchWidth;
            const UINT blockH = ps.fast3d ? ps.fast3d->tileH : ps.pattern->pitchHeight;
            const UINT blockD = ps.fast3d ? ps.fast3d->tileD : 1u;

            if (mipLevels_ > 1u && blockLog2 >= 12u) {
                UINT tailMaxW = blockW;
                UINT tailMaxH = blockH;
                if (ps.fast3d) {
                    if (blockLog2 % 3u == 0u) tailMaxH >>= 1u;
                    else if (blockLog2 % 3u == 1u) tailMaxW >>= 1u;
                } else {
                    tailMaxW >>= 1u;
                }
                UINT fixedMaxW = tailMaxW;
                UINT fixedMaxH = tailMaxH;
                if (!volume_ && isZOrderSwizzle(desc.SwizzleMode) && ps.bpeShift <= 1u) {
                    const UINT microW = kMicroBlock256_2D[ps.bpeShift][0];
                    const UINT microH = kMicroBlock256_2D[ps.bpeShift][1];
                    fixedMaxW /= (microW / kMicroBlock256_2D[2][0]);
                    fixedMaxH /= (microH / kMicroBlock256_2D[2][1]);
                }
                const UINT effective = ps.fast3d ? (blockLog2 - (blockLog2 - 8u) / 3u) : blockLog2;
                const UINT maxInTail = (effective <= 11u) ? (1u + (1u << (effective - 9u))) : (effective - 4u);

                for (UINT level = 0; level < mipLevels_; ++level) {
                    if (paddedW[level] <= fixedMaxW && paddedH[level] <= fixedMaxH &&
                        (mipLevels_ - level) <= maxInTail) {
                        ps.tail = level;
                        break;
                    }
                }

                if (ps.tail < mipLevels_) {
                    cursor = tileSize;
                    const UINT microW = ps.fast3d ? kMicroBlock256_3D[ps.bpeShift][0] : kMicroBlock256_2D[ps.bpeShift][0];
                    const UINT microH = ps.fast3d ? kMicroBlock256_3D[ps.bpeShift][1] : kMicroBlock256_2D[ps.bpeShift][1];
                    const UINT microD = ps.fast3d ? kMicroBlock256_3D[ps.bpeShift][2] : 1u;
                    UINT pw = tailMaxW;
                    UINT ph = tailMaxH;
                    for (UINT level = ps.tail; level < mipLevels_; ++level) {
                        auto& mip = ps.layout.MipLayout[level];
                        const UINT m = maxInTail - 1u - (level - ps.tail);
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
                            if ((ps.bpeShift & 1u) != 0u) {
                                ty = (ty << 1u) | (tx & 1u);
                                tx >>= 1u;
                            }
                        }
                        ps.mipTailX[level] = tx * microW;
                        ps.mipTailY[level] = ty * microH;
                        mip.IsMipTail = 1u;
                        mip.MipTailOffsetElementsX = ps.mipTailX[level] & 0x7FFu;
                        mip.MipTailOffsetElementsY = ps.mipTailY[level] & 0x7FFu;
                        mip.MipTailOffsetElementsZ = 0u;
                        mip.AlignmentBytes = static_cast<UINT>(tileSize);
                        mip.PaddedWidthElements = pw;
                        mip.PaddedHeightElements = ph;
                        mip.OffsetBytes = tailOff;
                        mip.Slice2DSizeBytes = (size_t(pw) * ph) << ps.bpeShift;
                        mip.PitchPixels = pw * fmt.texels;
                        mip.PitchBytes = pw << ps.bpeShift;
                        mip.PaddedDepthOrArraySize = ps.fast3d
                            ? static_cast<UINT>(rdna2::align(mipDepth_[level], microD))
                            : mipDepth_[level];
                        mip.SizeBytes = mip.Slice2DSizeBytes * mip.PaddedDepthOrArraySize;
                        ps.mipTilesX[level] = 1u;
                        ps.mipTilesY[level] = 1u;
                        pw = (std::max)(pw >> 1u, microW);
                        ph = (std::max)(ph >> 1u, microH);
                    }
                }
            }

            for (UINT i = ps.tail; i > 0u; --i) {
                const UINT level = i - 1u;
                auto& mip = ps.layout.MipLayout[level];
                mip.IsMipTail = 0u;
                mip.MipTailOffsetElementsX = 0u;
                mip.MipTailOffsetElementsY = 0u;
                mip.MipTailOffsetElementsZ = 0u;
                mip.AlignmentBytes = ps.baseAlignmentBytes;
                const UINT wBasis = (mipLevels_ == 1u) ? mip.WidthElements : paddedW[level];
                const UINT hBasis = (mipLevels_ == 1u) ? mip.HeightElements : paddedH[level];
                mip.PaddedWidthElements = static_cast<UINT>(rdna2::align(wBasis, blockW));
                mip.PaddedHeightElements = static_cast<UINT>(rdna2::align(hBasis, blockH));
                mip.OffsetBytes = cursor;
                mip.Slice2DSizeBytes = (size_t(mip.PaddedWidthElements) * mip.PaddedHeightElements) << ps.bpeShift;
                mip.PitchPixels = mip.PaddedWidthElements * fmt.texels;
                mip.PitchBytes = mip.PaddedWidthElements << ps.bpeShift;
                mip.SizeBytes = mip.Slice2DSizeBytes * mip.PaddedDepthOrArraySize;
                if (ps.fast3d) {
                    ps.mipTilesX[level] = mip.PaddedWidthElements >> ps.fast3d->xShift;
                    ps.mipTilesY[level] = mip.PaddedHeightElements >> ps.fast3d->yShift;
                } else {
                    ps.mipTilesX[level] = mip.PaddedWidthElements >> ps.fast2d->xShift;
                }
                cursor += mip.Slice2DSizeBytes * blockD;
            }
        } else {
            for (UINT level = 0; level < mipLevels_; ++level) {
                auto& mip = ps.layout.MipLayout[level];
                mip.IsMipTail = 0u;
                mip.MipTailOffsetElementsX = 0u;
                mip.MipTailOffsetElementsY = 0u;
                mip.MipTailOffsetElementsZ = 0u;
                mip.AlignmentBytes = ps.baseAlignmentBytes;
                mip.PaddedWidthElements = static_cast<UINT>(
                    rdna2::align(size_t(mip.WidthElements) << ps.bpeShift, LinearAlignment) >> ps.bpeShift);
                if (level == 0 && desc.Pitch) mip.PaddedWidthElements = desc.Pitch >> ps.bpeShift;
                mip.PaddedHeightElements = mip.HeightElements;
                mip.OffsetBytes = cursor;
                mip.Slice2DSizeBytes = (size_t(mip.PaddedWidthElements) * mip.PaddedHeightElements) << ps.bpeShift;
                cursor += mip.Slice2DSizeBytes * (volume_ ? mip.PaddedDepthOrArraySize : 1u);
                mip.PitchPixels = mip.PaddedWidthElements * fmt.texels;
                mip.PitchBytes = mip.PaddedWidthElements << ps.bpeShift;
                mip.SizeBytes = mip.Slice2DSizeBytes * mip.PaddedDepthOrArraySize;
            }
        }
        ps.layout.StandardMipCount = ps.tail;
        ps.layout.MipTailMipCount = mipLevels_ - ps.tail;
        ps.layout.SliceSizeBytes = cursor;
        const UINT totalSlabs = ps.fast3d
            ? static_cast<UINT>(rdna2::align(desc.ArraySize, ps.fast3d->tileD) / ps.fast3d->tileD)
            : slices_;
        ps.layout.SizeBytes = cursor * totalSlabs;
    }

    static size_t offsetWithinMip(const PlaneState& ps, UINT level, const XG_MIPLEVEL_LAYOUT& mip,
                                  UINT x, UINT y) noexcept {
        if (!ps.fast2d) return size_t(y) * mip.PitchBytes + (size_t(x) << ps.bpeShift);
        const auto& p2 = *ps.fast2d;
        const size_t tile = size_t(y >> p2.yShift) * ps.mipTilesX[level] + size_t(x >> p2.xShift);
        return (tile << p2.tileBytesShift) + p2.encodeByte(x & p2.xMask, y & p2.yMask);
    }

    static size_t offsetWithinMip3D(const PlaneState& ps, UINT level, UINT x, UINT y, UINT lz) noexcept {
        const auto& p3 = *ps.fast3d;
        const size_t tile = size_t(y >> p3.yShift) * ps.mipTilesX[level] + size_t(x >> p3.xShift);
        return (tile << p3.tileBytesShift) + p3.encodeByte(x & p3.xMask, y & p3.yMask, lz);
    }

    template<bool Into>
    HRESULT copy(void* destination, const void* source, UINT plane, UINT subresource, UINT pitch, UINT slicePitch,
                 UINT unused = 0) const {
        const auto reject = [&](HRESULT hr, const char* reason, UINT rowBytes = 0, UINT rows = 0) {
            pc_compat::Trace("[pc_compat] XG Copy%sSubresource hr=%08lX reason=%s computer=%p dst=%p src=%p "
                             "plane=%u subresource=%u rowPitch=%u slicePitch=%u rowBytes=%u rows=%u "
                             "mips=%u slices=%u unused=%u",
                             Into ? "Into" : "From", static_cast<DWORD>(hr), reason, this, destination, source,
                             plane, subresource, pitch, slicePitch, rowBytes, rows, mipLevels_, slices_, unused);
            return hr;
        };
        if (unused) return reject(E_INVALIDARG, "reserved-argument");
        if (!destination || !source) return reject(E_POINTER, "null-buffer");
        const UINT level = subresource % mipLevels_;
        const UINT slice = subresource / mipLevels_;
        if (plane >= planesCount_ || slice >= slices_) return reject(E_INVALIDARG, "plane-or-subresource");
        const auto& ps = planes_[plane];
        const auto& mip = ps.layout.MipLayout[level];
        const UINT rowBytes = mip.WidthElements << ps.bpeShift;
        const UINT depth = volume_ ? mipDepth_[level] : 1;
        const auto minSlicePitch = size_t(pitch) * (mip.HeightElements - 1) + rowBytes;
        if (pitch < rowBytes || ((slicePitch || depth > 1) && slicePitch < minSlicePitch))
            return reject(E_INVALIDARG, "pitch-too-small", rowBytes, mip.HeightElements);
        const size_t planeBase = ps.layout.BaseOffsetBytes + size_t(slice) * ps.layout.SliceSizeBytes;
        auto* dst = static_cast<std::byte*>(destination);
        const auto* src = static_cast<const std::byte*>(source);
        if (ps.fast3d) {
            copyTiled3DDispatch<Into>(
                dst, src, *ps.fast3d, mip, ps.mipTailX[level], ps.mipTailY[level],
                depth, ps.layout.BaseOffsetBytes, ps.layout.SliceSizeBytes, pitch, slicePitch);
            return S_OK;
        }
        if (!ps.fast2d) {
            const auto base = planeBase + mip.OffsetBytes;
            const bool tightRows = (pitch == rowBytes && mip.PitchBytes == rowBytes);
            if (tightRows && (depth == 1u || slicePitch == mip.Slice2DSizeBytes)) {
                const size_t totalBytes = size_t(depth) * mip.Slice2DSizeBytes;
                std::memcpy(dst + (Into ? base : 0u), src + (Into ? 0u : base), totalBytes);
                return S_OK;
            }
            for (UINT z = 0; z < depth; ++z) {
                const auto linearSlice = size_t(z) * slicePitch;
                const auto tiledSlice = base + z * mip.Slice2DSizeBytes;
                if (tightRows) {
                    std::memcpy(dst + (Into ? tiledSlice : linearSlice),
                                src + (Into ? linearSlice : tiledSlice), mip.Slice2DSizeBytes);
                } else {
                    for (UINT y = 0; y < mip.HeightElements; ++y) {
                        const auto linear = linearSlice + size_t(y) * pitch;
                        const auto tiled = tiledSlice + size_t(y) * mip.PitchBytes;
                        std::memcpy(dst + (Into ? tiled : linear), src + (Into ? linear : tiled), rowBytes);
                    }
                }
            }
            return S_OK;
        }
        const size_t base = (mip.IsMipTail != 0u) ? planeBase : (planeBase + mip.OffsetBytes);
        copyTiled2DDispatch<Into>(dst, src, *ps.fast2d, mip, ps.mipTailX[level], ps.mipTailY[level], base, pitch);
        return S_OK;
    }

    std::atomic<ULONG> references_{1};
    UINT slices_;
    bool volume_;
    XG_RESOURCE_DIMENSION dimension_;
    XG_SWIZZLE_MODE swizzleMode_;
    bool tiledResource_;
    UINT mipLevels_{};
    UINT planesCount_{1u};
    UINT mipDepth_[XG_MAX_MIPS]{};
    size_t sizeBytes_{};
    UINT baseAlignmentBytes_{};
    PlaneState planes_[2]{};
};
}

HRESULT WINAPI XGCreateTextureComputer(const XG_RESOURCE_DESC* desc, IXGTextureAddressComputer** out) {
    const auto reject = [&](HRESULT hr, const char* reason) { return traceFactory(desc, out, nullptr, hr, reason); };
    if (!out) return reject(E_POINTER, "null-out");
    *out = nullptr;
    if (!desc) return reject(E_POINTER, "null-descriptor");
    const bool oneDimensional = desc->Dimension == XG_RESOURCE_DIMENSION_TEXTURE1D;
    const bool volume = desc->Dimension == XG_RESOURCE_DIMENSION_TEXTURE3D;
    if (!oneDimensional && !volume && desc->Dimension != XG_RESOURCE_DIMENSION_TEXTURE2D)
        return reject(E_NOTIMPL, "unsupported-dimension");
    if (!desc->Width || desc->Width > MaxDimension) return reject(E_INVALIDARG, "width");
    const bool linearVideo = isLinearVideoFormat(desc->Format);
    const auto format = describeXgPlane(desc->Format, 0u);
    XG_SWIZZLE_MODE mode = XG_SWIZZLE_MODE_LINEAR;
    bool tiledResource = false;
    const UINT rawLayout = desc->EncodedSwizzle;
    if (rawLayout == XG_TEXTURE_LAYOUT_UNKNOWN) {
        mode = linearVideo ? XG_SWIZZLE_MODE_LINEAR : suggest(*desc, format, XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE);
    } else if (rawLayout == XG_TEXTURE_LAYOUT_ROW_MAJOR) {
        mode = XG_SWIZZLE_MODE_LINEAR;
    } else if (rawLayout == XG_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE) {
        tiledResource = true;
        mode = suggest(*desc, format, XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE);
    } else if (rawLayout == XG_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
        tiledResource = true;
        mode = XG_SWIZZLE_MODE_64KB_S;
    } else if ((rawLayout & ExplicitSwizzle) != 0u && (rawLayout & ~XG_TEXTURE_LAYOUT_SWIZZLE_MODE_MASK) == 0u) {
        mode = static_cast<XG_SWIZZLE_MODE>(rawLayout & 0x1Fu);
    } else {
        return reject(E_INVALIDARG, "invalid-layout");
    }
    XG_TEXTURE2D_DESC d{static_cast<UINT>(desc->Width), desc->Height, desc->MipLevels, desc->ArraySize,
                        desc->Format, {desc->SampleCount, desc->SampleQuality}, 0, desc->BindFlags,
                        0, 0, mode, 0};
    if (!format.bytes) return reject(E_INVALIDARG, "unsupported-format");
    if (!d.Height || d.Height > MaxDimension || (oneDimensional && d.Height != 1))
        return reject(E_INVALIDARG, "height");
    if (!d.ArraySize || d.ArraySize > MaxArray) return reject(E_INVALIDARG, volume ? "depth" : "array-size");
    if (d.SampleDesc.Count != 1 || d.SampleDesc.Quality) return reject(E_INVALIDARG, "sample-description");
    const auto maxExtent = (std::max)({d.Width, d.Height, volume ? d.ArraySize : 1u});
    const auto maxMips = static_cast<UINT>(std::bit_width(maxExtent));
    if (d.MipLevels > maxMips) return reject(E_INVALIDARG, "mip-count");
    if (!d.MipLevels) d.MipLevels = maxMips;
    // Only explicitly validated video layouts are accepted. Tiled, odd-sized,
    // mipmapped or non-2D video textures need separate SDK reference coverage.
    if (linearVideo && (desc->Dimension != XG_RESOURCE_DIMENSION_TEXTURE2D ||
                        mode != XG_SWIZZLE_MODE_LINEAR || tiledResource ||
                        (d.Width & 1u) || (d.Height & 1u) || d.MipLevels != 1u)) {
        return reject(E_NOTIMPL, "unsupported-video-layout");
    }
    const FastPattern2D* fast2d = (!volume && mode != XG_SWIZZLE_MODE_LINEAR) ? fastPatternFor(mode, format.bytes) : nullptr;
    const FastPattern3D* fast3d = (volume && mode != XG_SWIZZLE_MODE_LINEAR) ? fastPattern3DFor(mode, format.bytes) : nullptr;
    if (mode != XG_SWIZZLE_MODE_LINEAR && (volume ? !fast3d : !fast2d))
        return reject(E_NOTIMPL, "unsupported-swizzle");
    *out = new (std::nothrow) Texture(d, format, volume, desc->Dimension, tiledResource, fast2d, fast3d);
    return *out ? traceFactory(desc, out, *out, S_OK, "created") : reject(E_OUTOFMEMORY, "allocation");
}

HRESULT WINAPI XGSuggestSwizzleMode(const XG_RESOURCE_DESC* desc, UINT flags, UINT* mode) {
    if (!desc || !mode) return E_POINTER;
    if (flags != XG_SUGGEST_SWIZZLE_MODE_FLAG_NONE &&
        flags != XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_PERFORMANCE &&
        flags != XG_SUGGEST_SWIZZLE_MODE_FLAG_OPTIMIZE_FOR_MEMORY_FOOTPRINT) {
        return E_INVALIDARG;
    }
    *mode = ExplicitSwizzle | suggest(*desc, rdna2::describe(desc->Format), flags);
    return S_OK;
}
