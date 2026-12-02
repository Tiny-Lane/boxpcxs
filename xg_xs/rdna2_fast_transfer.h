#pragma once
// Optimized CPU RDNA2 macro-tile / mip-tail transfer loops for xg_xs.
// Uses compile-time LUTs and SSE2/AVX2 256-byte micro-tile kernels from
// rdna2_microtile_simd.h, with write-sequential linear row streaming on
// detile for >=16B-contiguous modes and single-memcpy linear pass-through.

#include "rdna2_microtile_simd.h"

namespace rdna2::fast_transfer {
namespace detail {

// Fast LUT row-strip helper for partial NPOT / mip-tail edges inside one macro-tile.
// Handles [xStart..xEnd) x [yStart..yEnd) in tile-local coordinates (including tailX/tailY).
template <bool Into>
inline void copyTileRectLut2D(
    TiledBytePtr<Into> tilePtr,
    LinearBytePtr<Into> linRectBase,
    size_t rowPitch,
    UINT bpe,
    UINT contigElems,
    UINT contigBytes,
    const uint16_t* xLocal,
    const uint16_t* yLocal,
    UINT macroXor,
    UINT xStart, UINT xEnd,
    UINT yStart, UINT yEnd) noexcept
{
    const UINT contigMask = contigElems - 1u;
    for (UINT my = yStart; my < yEnd; ++my) {
        const UINT yXor = macroXor ^ yLocal[my];
        auto linRow = linRectBase + static_cast<size_t>(my - yStart) * rowPitch;
        UINT mx = xStart;
        size_t linX = 0u;
        if (contigElems > 1u) {
            while (mx < xEnd && (mx & contigMask) != 0u) {
                copySpan<Into>(tilePtr + (yXor ^ xLocal[mx]), linRow + linX, bpe);
                ++mx;
                linX += bpe;
            }
            while (mx + contigElems <= xEnd) {
                copySpan<Into>(tilePtr + (yXor ^ xLocal[mx]), linRow + linX, contigBytes);
                mx += contigElems;
                linX += contigBytes;
            }
        }
        for (; mx < xEnd; ++mx, linX += bpe) {
            copySpan<Into>(tilePtr + (yXor ^ xLocal[mx]), linRow + linX, bpe);
        }
    }
}

// Transfer one 2D macro-tile (full or partial edge or mip-tail) using the
// write-sequential strategy:
// - Tile (Into=true): writes 256-byte sequential micro-tiles into the tiled
//   macro-tile (1 tiled write stream) using SSE2/AVX2 micro-tile kernels.
// - Detile (Into=false): for >=16B-contiguous X runs, streams one linear row
//   at a time (1 linear write stream, avoiding strided LFB/4K-aliasing stalls);
//   for Morton/sub-16B modes, uses the SSE2 register-unpack micro-tile kernels.
template <bool Into, Micro2DKind Kind, bool UseAvx2 = false>
inline void transferMacroTile2D(
    TiledBytePtr<Into> tilePtr,
    LinearBytePtr<Into> linTileBase,
    size_t rowPitch,
    UINT activeW, UINT activeH,
    UINT originX, UINT originY,
    UINT bpe, UINT microXShift, UINT microYShift,
    UINT contigElems, UINT contigBytes,
    const uint16_t* microX, const uint16_t* microY,
    const uint16_t* xLocal, const uint16_t* yLocal,
    UINT macroXor) noexcept
{
    if constexpr (!Into && (
        Kind == Micro2DKind::Linear16x16_1B ||
        Kind == Micro2DKind::Split128_32Bx8 ||
        Kind == Micro2DKind::Quad64_32Bx8 ||
        Kind == Micro2DKind::Col64_64Bx4 ||
        Kind == Micro2DKind::Disp64Bx4_8B ||
        Kind == Micro2DKind::Z64Bx4_8B ||
        Kind == Micro2DKind::Disp64Bx4_16B)) {
        const UINT xEnd = originX + activeW;
        const UINT yEnd = originY + activeH;
        const bool alignedOrigin = (originX & (contigElems - 1u)) == 0u;
        if (alignedOrigin) {
            const UINT fullEnd = originX + (activeW & ~(contigElems - 1u));
            for (UINT my = originY; my < yEnd; ++my) {
                const UINT yXor = macroXor ^ yLocal[my];
                auto linRow = linTileBase + static_cast<size_t>(my - originY) * rowPitch;
                size_t linX = 0u;
                if constexpr (Kind == Micro2DKind::Disp64Bx4_16B) {
                    for (UINT mx = originX; mx < fullEnd; mx += 2u, linX += 32u) {
                        if constexpr (UseAvx2) {
                            xfer32Avx2<false>(tilePtr + (yXor ^ xLocal[mx]), linRow + linX);
                        } else {
                            xfer32<false>(tilePtr + (yXor ^ xLocal[mx]), linRow + linX);
                        }
                    }
                } else {
                    for (UINT mx = originX; mx < fullEnd; mx += contigElems, linX += 16u) {
                        xfer16<false>(tilePtr + (yXor ^ xLocal[mx]), linRow + linX);
                    }
                }
                for (UINT mx = fullEnd; mx < xEnd; ++mx, linX += bpe) {
                    copySpan<false>(tilePtr + (yXor ^ xLocal[mx]), linRow + linX, bpe);
                }
            }
            return;
        }
    }

    const UINT microW = 1u << microXShift;
    const UINT microH = 1u << microYShift;
    const size_t microWBytes = static_cast<size_t>(microW) * bpe;
    const bool alignedOrigin = ((originX & (microW - 1u)) == 0u) && ((originY & (microH - 1u)) == 0u);
    if (!alignedOrigin || Kind == Micro2DKind::Generic) {
        copyTileRectLut2D<Into>(tilePtr, linTileBase, rowPitch, bpe, contigElems, contigBytes,
                                xLocal, yLocal, macroXor,
                                originX, originX + activeW, originY, originY + activeH);
        return;
    }

    const UINT fullMicroX = activeW >> microXShift;
    const UINT fullMicroY = activeH >> microYShift;
    const UINT baseBx = originX >> microXShift;
    const UINT baseBy = originY >> microYShift;
    const UINT coveredW = fullMicroX << microXShift;
    const UINT coveredH = fullMicroY << microYShift;

    for (UINT by = 0u; by < fullMicroY; ++by) {
        const UINT rowXor = macroXor ^ microY[baseBy + by];
        auto linStrip = linTileBase + static_cast<size_t>(by << microYShift) * rowPitch;
        for (UINT bx = 0u; bx < fullMicroX; ++bx) {
            if constexpr (UseAvx2 && Kind == Micro2DKind::Disp64Bx4_16B) {
                transferMicroDisp16BAvx2<Into>(
                    tilePtr + (rowXor ^ microX[baseBx + bx]),
                    linStrip + static_cast<size_t>(bx) * microWBytes,
                    rowPitch);
            } else {
                transferMicroTile2D<Into, Kind>(
                    tilePtr + (rowXor ^ microX[baseBx + bx]),
                    linStrip + static_cast<size_t>(bx) * microWBytes,
                    rowPitch);
            }
        }
    }

    if (coveredW < activeW && coveredH > 0u) {
        copyTileRectLut2D<Into>(
            tilePtr,
            linTileBase + static_cast<size_t>(coveredW) * bpe,
            rowPitch, bpe, contigElems, contigBytes, xLocal, yLocal, macroXor,
            originX + coveredW, originX + activeW, originY, originY + coveredH);
    }
    if (coveredH < activeH) {
        copyTileRectLut2D<Into>(
            tilePtr,
            linTileBase + static_cast<size_t>(coveredH) * rowPitch,
            rowPitch, bpe, contigElems, contigBytes, xLocal, yLocal, macroXor,
            originX, originX + activeW, originY + coveredH, originY + activeH);
    }
}

template <bool Into, Micro2DKind Kind, bool UseAvx2 = false>
__declspec(noinline)
inline void run2DLoop(
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase,
    const XorEquation* xorEq,
    UINT width, UINT height, UINT depthSlices,
    UINT pitchElements, UINT tailX, UINT tailY, bool inMipTail,
    UINT arraySlice, bool volume,
    size_t tiledSliceStrideBytes, size_t linearRowPitchBytes, size_t linearSlicePitchBytes,
    UINT bpe, UINT xShift, UINT yShift, UINT tileBytesShift,
    UINT microXShift, UINT microYShift, UINT contigElems, UINT contigBytes,
    const uint16_t* microX, const uint16_t* microY,
    const uint16_t* xLocal, const uint16_t* yLocal) noexcept
{
    const UINT tileW = 1u << xShift;
    const UINT tileH = 1u << yShift;
    const UINT tileWMask = tileW - 1u;
    const UINT tileHMask = tileH - 1u;

    if (inMipTail) {
        for (UINT z = 0u; z < depthSlices; ++z) {
            const UINT addressZ = volume ? z : arraySlice;
            const UINT zXor = xorEq ? XorEquation::contribution(addressZ, xorEq->z, 8u) : 0u;
            auto tilePtr = tiledBase + static_cast<size_t>(z) * tiledSliceStrideBytes;
            auto linSlice = linearBase + static_cast<size_t>(z) * linearSlicePitchBytes;
            transferMacroTile2D<Into, Kind, UseAvx2>(
                tilePtr, linSlice, linearRowPitchBytes,
                width, height, tailX, tailY,
                bpe, microXShift, microYShift, contigElems, contigBytes,
                microX, microY, xLocal, yLocal, zXor);
        }
        if constexpr (UseAvx2) _mm256_zeroupper();
        return;
    }

    const UINT fullTilesX = width >> xShift;
    const UINT remX = width & tileWMask;
    const UINT fullTilesY = height >> yShift;
    const UINT remY = height & tileHMask;
    const UINT totalTilesY = fullTilesY + (remY ? 1u : 0u);
    const size_t tilesPerRow = static_cast<size_t>(pitchElements >> xShift);
    const size_t tileRowStrideBytes = tilesPerRow << tileBytesShift;
    const size_t tileLinearWBytes = static_cast<size_t>(tileW) * bpe;

    for (UINT z = 0u; z < depthSlices; ++z) {
        const UINT addressZ = volume ? z : arraySlice;
        const UINT zXor = xorEq ? XorEquation::contribution(addressZ, xorEq->z, 8u) : 0u;
        auto sliceTiled = tiledBase + static_cast<size_t>(z) * tiledSliceStrideBytes;
        auto sliceLin = linearBase + static_cast<size_t>(z) * linearSlicePitchBytes;

        for (UINT ty = 0u; ty < totalTilesY; ++ty) {
            const UINT activeH = (ty < fullTilesY) ? tileH : remY;
            const UINT yHighXor = zXor ^ (xorEq ? XorEquation::contribution(ty << yShift, xorEq->y, 11u) : 0u);
            auto tileRowPtr = sliceTiled + static_cast<size_t>(ty) * tileRowStrideBytes;
            auto linRowPtr = sliceLin + static_cast<size_t>(ty) * tileH * linearRowPitchBytes;

            for (UINT tx = 0u; tx < fullTilesX; ++tx) {
                const UINT macroXor = yHighXor ^ (xorEq ? XorEquation::contribution(tx << xShift, xorEq->x, 11u) : 0u);
                transferMacroTile2D<Into, Kind, UseAvx2>(
                    tileRowPtr + (static_cast<size_t>(tx) << tileBytesShift),
                    linRowPtr + static_cast<size_t>(tx) * tileLinearWBytes,
                    linearRowPitchBytes,
                    tileW, activeH, 0u, 0u,
                    bpe, microXShift, microYShift, contigElems, contigBytes,
                    microX, microY, xLocal, yLocal, macroXor);
            }
            if (remX != 0u) {
                const UINT macroXor = yHighXor ^ (xorEq ? XorEquation::contribution(fullTilesX << xShift, xorEq->x, 11u) : 0u);
                transferMacroTile2D<Into, Kind, UseAvx2>(
                    tileRowPtr + (static_cast<size_t>(fullTilesX) << tileBytesShift),
                    linRowPtr + static_cast<size_t>(fullTilesX) * tileLinearWBytes,
                    linearRowPitchBytes,
                    remX, activeH, 0u, 0u,
                    bpe, microXShift, microYShift, contigElems, contigBytes,
                    microX, microY, xLocal, yLocal, macroXor);
            }
        }
    }
    if constexpr (UseAvx2) _mm256_zeroupper();
}

template <bool Into>
inline void dispatch2D(
    Micro2DKind kind,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase,
    const XorEquation* xorEq,
    UINT width, UINT height, UINT depthSlices,
    UINT pitchElements, UINT tailX, UINT tailY, bool inMipTail,
    UINT arraySlice, bool volume,
    size_t tiledSliceStrideBytes, size_t linearRowPitchBytes, size_t linearSlicePitchBytes,
    UINT bpe, UINT xShift, UINT yShift, UINT tileBytesShift,
    UINT microXShift, UINT microYShift, UINT contigElems, UINT contigBytes,
    const uint16_t* microX, const uint16_t* microY,
    const uint16_t* xLocal, const uint16_t* yLocal) noexcept
{
#define XG_DISPATCH_2D(K)     case K:         run2DLoop<Into, K>(             tiledBase, linearBase, xorEq, width, height, depthSlices,             pitchElements, tailX, tailY, inMipTail, arraySlice, volume,             tiledSliceStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,             bpe, xShift, yShift, tileBytesShift, microXShift, microYShift,             contigElems, contigBytes, microX, microY, xLocal, yLocal);         break

    switch (kind) {
    XG_DISPATCH_2D(Micro2DKind::Linear16x16_1B);
    XG_DISPATCH_2D(Micro2DKind::Disp16x16_1B);
    XG_DISPATCH_2D(Micro2DKind::Morton16x16_1B);
    XG_DISPATCH_2D(Micro2DKind::Split128_32Bx8);
    XG_DISPATCH_2D(Micro2DKind::Morton16x8_2B);
    XG_DISPATCH_2D(Micro2DKind::Quad64_32Bx8);
    XG_DISPATCH_2D(Micro2DKind::Morton8x8_4B);
    XG_DISPATCH_2D(Micro2DKind::Col64_64Bx4);
    XG_DISPATCH_2D(Micro2DKind::Disp64Bx4_8B);
    XG_DISPATCH_2D(Micro2DKind::Z64Bx4_8B);
    case Micro2DKind::Disp64Bx4_16B:
        if (hasRuntimeAvx2()) {
            run2DLoop<Into, Micro2DKind::Disp64Bx4_16B, true>(
                tiledBase, linearBase, xorEq, width, height, depthSlices,
                pitchElements, tailX, tailY, inMipTail, arraySlice, volume,
                tiledSliceStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,
                bpe, xShift, yShift, tileBytesShift, microXShift, microYShift,
                contigElems, contigBytes, microX, microY, xLocal, yLocal);
        } else {
            run2DLoop<Into, Micro2DKind::Disp64Bx4_16B, false>(
                tiledBase, linearBase, xorEq, width, height, depthSlices,
                pitchElements, tailX, tailY, inMipTail, arraySlice, volume,
                tiledSliceStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,
                bpe, xShift, yShift, tileBytesShift, microXShift, microYShift,
                contigElems, contigBytes, microX, microY, xLocal, yLocal);
        }
        break;
    default:
        run2DLoop<Into, Micro2DKind::Generic>(
            tiledBase, linearBase, xorEq, width, height, depthSlices,
            pitchElements, tailX, tailY, inMipTail, arraySlice, volume,
            tiledSliceStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,
            bpe, xShift, yShift, tileBytesShift, microXShift, microYShift,
            contigElems, contigBytes, microX, microY, xLocal, yLocal);
        break;
    }
#undef XG_DISPATCH_2D
}

// Fast 3D macro-tile helper (LUT + contiguous chunks, plus SSE2 4x4x4 for 4B).
template <bool Into, size_t ChunkBytes>
inline void copyTileBoxLut3D(
    TiledBytePtr<Into> tilePtr,
    LinearBytePtr<Into> linBoxBase,
    size_t rowPitch, size_t slicePitch,
    UINT bpe, UINT contigElems,
    const uint16_t* xLocal, const uint16_t* yLocal, const uint16_t* zLocal,
    UINT macroXor,
    UINT xStart, UINT xEnd,
    UINT yStart, UINT yEnd,
    UINT zStart, UINT zEnd) noexcept
{
    const UINT contigMask = contigElems - 1u;
    for (UINT mz = zStart; mz < zEnd; ++mz) {
        const UINT zXor = macroXor ^ zLocal[mz];
        auto linSlice = linBoxBase + static_cast<size_t>(mz - zStart) * slicePitch;
        for (UINT my = yStart; my < yEnd; ++my) {
            const UINT yzXor = zXor ^ yLocal[my];
            auto linRow = linSlice + static_cast<size_t>(my - yStart) * rowPitch;
            UINT mx = xStart;
            size_t linX = 0u;
            if constexpr (ChunkBytes > 1u) {
                while (mx < xEnd && (mx & contigMask) != 0u) {
                    copySpan<Into>(tilePtr + (yzXor ^ xLocal[mx]), linRow + linX, bpe);
                    ++mx;
                    linX += bpe;
                }
                while (mx + contigElems <= xEnd) {
                    if constexpr (ChunkBytes == 16u) {
                        xfer16<Into>(tilePtr + (yzXor ^ xLocal[mx]), linRow + linX);
                    } else {
                        transfer_detail::copyFixed<Into, ChunkBytes>(
                            tilePtr + (yzXor ^ xLocal[mx]), linRow + linX, 0u, 0u);
                    }
                    mx += contigElems;
                    linX += ChunkBytes;
                }
            }
            for (; mx < xEnd; ++mx, linX += bpe) {
                copySpan<Into>(tilePtr + (yzXor ^ xLocal[mx]), linRow + linX, bpe);
            }
        }
    }
}

template <bool Into, Micro3DKind Kind, size_t ChunkBytes>
inline void transferMacroTile3D(
    TiledBytePtr<Into> tilePtr,
    LinearBytePtr<Into> linTileBase,
    size_t rowPitch, size_t slicePitch,
    UINT activeW, UINT activeH, UINT activeD,
    UINT originX, UINT originY,
    UINT bpe, UINT microXShift, UINT microYShift, UINT microZShift,
    UINT contigElems,
    const uint16_t* microX, const uint16_t* microY, const uint16_t* microZ,
    const uint16_t* xLocal, const uint16_t* yLocal, const uint16_t* zLocal,
    UINT macroXor) noexcept
{
    if constexpr (Kind != Micro3DKind::Generic) {
        const UINT microW = 1u << microXShift;
        const UINT microH = 1u << microYShift;
        const UINT microD = 1u << microZShift;
        const bool alignedOrigin = ((originX & (microW - 1u)) == 0u) && ((originY & (microH - 1u)) == 0u);
        if (alignedOrigin && activeW >= microW && activeH >= microH && activeD >= microD) {
            const UINT fullMicroX = activeW >> microXShift;
            const UINT fullMicroY = activeH >> microYShift;
            const UINT fullMicroZ = activeD >> microZShift;
            const UINT baseBx = originX >> microXShift;
            const UINT baseBy = originY >> microYShift;
            const UINT coveredW = fullMicroX << microXShift;
            const UINT coveredH = fullMicroY << microYShift;
            const UINT coveredD = fullMicroZ << microZShift;
            const size_t microWBytes = static_cast<size_t>(microW) * bpe;

            for (UINT bz = 0u; bz < fullMicroZ; ++bz) {
                const UINT zXor = macroXor ^ microZ[bz];
                auto linZ = linTileBase + static_cast<size_t>(bz << microZShift) * slicePitch;
                for (UINT by = 0u; by < fullMicroY; ++by) {
                    const UINT yzXor = zXor ^ microY[baseBy + by];
                    auto linZY = linZ + static_cast<size_t>(by << microYShift) * rowPitch;
                    for (UINT bx = 0u; bx < fullMicroX; ++bx) {
                        transferMicroTile3D<Into, Kind>(
                            tilePtr + (yzXor ^ microX[baseBx + bx]),
                            linZY + static_cast<size_t>(bx) * microWBytes,
                            rowPitch, slicePitch);
                    }
                }
            }
            if (coveredW < activeW && coveredH > 0u && coveredD > 0u) {
                copyTileBoxLut3D<Into, ChunkBytes>(
                    tilePtr, linTileBase + static_cast<size_t>(coveredW) * bpe,
                    rowPitch, slicePitch, bpe, contigElems, xLocal, yLocal, zLocal, macroXor,
                    originX + coveredW, originX + activeW, originY, originY + coveredH, 0u, coveredD);
            }
            if (coveredH < activeH && coveredD > 0u) {
                copyTileBoxLut3D<Into, ChunkBytes>(
                    tilePtr, linTileBase + static_cast<size_t>(coveredH) * rowPitch,
                    rowPitch, slicePitch, bpe, contigElems, xLocal, yLocal, zLocal, macroXor,
                    originX, originX + activeW, originY + coveredH, originY + activeH, 0u, coveredD);
            }
            if (coveredD < activeD) {
                copyTileBoxLut3D<Into, ChunkBytes>(
                    tilePtr, linTileBase + static_cast<size_t>(coveredD) * slicePitch,
                    rowPitch, slicePitch, bpe, contigElems, xLocal, yLocal, zLocal, macroXor,
                    originX, originX + activeW, originY, originY + activeH, coveredD, activeD);
            }
            return;
        }
    }
    copyTileBoxLut3D<Into, ChunkBytes>(
        tilePtr, linTileBase, rowPitch, slicePitch, bpe, contigElems,
        xLocal, yLocal, zLocal, macroXor,
        originX, originX + activeW, originY, originY + activeH, 0u, activeD);
}

template <bool Into, Micro3DKind Kind, size_t ChunkBytes>
inline void run3DLoop(
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase,
    const XorEquation* xorEq,
    UINT width, UINT height, UINT depthSlices,
    UINT pitchElements, UINT tailX, UINT tailY, bool inMipTail,
    size_t tiledSlabStrideBytes, size_t linearRowPitchBytes, size_t linearSlicePitchBytes,
    UINT bpe, UINT xShift, UINT yShift, UINT zShift, UINT tileBytesShift,
    UINT microXShift, UINT microYShift, UINT microZShift, UINT contigElems,
    const uint16_t* microX, const uint16_t* microY, const uint16_t* microZ,
    const uint16_t* xLocal, const uint16_t* yLocal, const uint16_t* zLocal) noexcept
{
    const UINT tileW = 1u << xShift;
    const UINT tileH = 1u << yShift;
    const UINT tileD = 1u << zShift;
    const UINT fullTilesZ = depthSlices >> zShift;
    const UINT remZ = depthSlices & (tileD - 1u);
    const UINT totalTilesZ = fullTilesZ + (remZ ? 1u : 0u);

    if (inMipTail) {
        for (UINT tz = 0u; tz < totalTilesZ; ++tz) {
            const UINT activeD = (tz < fullTilesZ) ? tileD : remZ;
            const UINT zHighXor = xorEq ? XorEquation::contribution(tz << zShift, xorEq->z, 8u) : 0u;
            transferMacroTile3D<Into, Kind, ChunkBytes>(
                tiledBase + static_cast<size_t>(tz) * tiledSlabStrideBytes,
                linearBase + static_cast<size_t>(tz) * tileD * linearSlicePitchBytes,
                linearRowPitchBytes, linearSlicePitchBytes,
                width, height, activeD, tailX, tailY,
                bpe, microXShift, microYShift, microZShift, contigElems,
                microX, microY, microZ, xLocal, yLocal, zLocal, zHighXor);
        }
        return;
    }

    const UINT fullTilesX = width >> xShift;
    const UINT remX = width & (tileW - 1u);
    const UINT fullTilesY = height >> yShift;
    const UINT remY = height & (tileH - 1u);
    const UINT totalTilesY = fullTilesY + (remY ? 1u : 0u);
    const size_t tilesX = static_cast<size_t>(pitchElements >> xShift);
    const size_t tileRowStrideBytes = tilesX << tileBytesShift;
    const size_t tileLinearWBytes = static_cast<size_t>(tileW) * bpe;

    for (UINT tz = 0u; tz < totalTilesZ; ++tz) {
        const UINT activeD = (tz < fullTilesZ) ? tileD : remZ;
        const UINT zHighXor = xorEq ? XorEquation::contribution(tz << zShift, xorEq->z, 8u) : 0u;
        auto tileZPtr = tiledBase + static_cast<size_t>(tz) * tiledSlabStrideBytes;
        auto linZPtr = linearBase + static_cast<size_t>(tz) * tileD * linearSlicePitchBytes;

        for (UINT ty = 0u; ty < totalTilesY; ++ty) {
            const UINT activeH = (ty < fullTilesY) ? tileH : remY;
            const UINT yzHighXor = zHighXor ^ (xorEq ? XorEquation::contribution(ty << yShift, xorEq->y, 11u) : 0u);
            auto tileZYPtr = tileZPtr + static_cast<size_t>(ty) * tileRowStrideBytes;
            auto linZYPtr = linZPtr + static_cast<size_t>(ty) * tileH * linearRowPitchBytes;

            for (UINT tx = 0u; tx < fullTilesX; ++tx) {
                const UINT macroXor = yzHighXor ^ (xorEq ? XorEquation::contribution(tx << xShift, xorEq->x, 11u) : 0u);
                transferMacroTile3D<Into, Kind, ChunkBytes>(
                    tileZYPtr + (static_cast<size_t>(tx) << tileBytesShift),
                    linZYPtr + static_cast<size_t>(tx) * tileLinearWBytes,
                    linearRowPitchBytes, linearSlicePitchBytes,
                    tileW, activeH, activeD, 0u, 0u,
                    bpe, microXShift, microYShift, microZShift, contigElems,
                    microX, microY, microZ, xLocal, yLocal, zLocal, macroXor);
            }
            if (remX != 0u) {
                const UINT macroXor = yzHighXor ^ (xorEq ? XorEquation::contribution(fullTilesX << xShift, xorEq->x, 11u) : 0u);
                transferMacroTile3D<Into, Kind, ChunkBytes>(
                    tileZYPtr + (static_cast<size_t>(fullTilesX) << tileBytesShift),
                    linZYPtr + static_cast<size_t>(fullTilesX) * tileLinearWBytes,
                    linearRowPitchBytes, linearSlicePitchBytes,
                    remX, activeH, activeD, 0u, 0u,
                    bpe, microXShift, microYShift, microZShift, contigElems,
                    microX, microY, microZ, xLocal, yLocal, zLocal, macroXor);
            }
        }
    }
}

template <bool Into>
inline void dispatch3D(
    Micro3DKind kind, UINT contigBytes,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase,
    const XorEquation* xorEq,
    UINT width, UINT height, UINT depthSlices,
    UINT pitchElements, UINT tailX, UINT tailY, bool inMipTail,
    size_t tiledSlabStrideBytes, size_t linearRowPitchBytes, size_t linearSlicePitchBytes,
    UINT bpe, UINT xShift, UINT yShift, UINT zShift, UINT tileBytesShift,
    UINT microXShift, UINT microYShift, UINT microZShift, UINT contigElems,
    const uint16_t* microX, const uint16_t* microY, const uint16_t* microZ,
    const uint16_t* xLocal, const uint16_t* yLocal, const uint16_t* zLocal) noexcept
{
    if (kind == Micro3DKind::Tile4x4x4_4B_S) {
        run3DLoop<Into, Micro3DKind::Tile4x4x4_4B_S, 8u>(
            tiledBase, linearBase, xorEq, width, height, depthSlices,
            pitchElements, tailX, tailY, inMipTail,
            tiledSlabStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,
            bpe, xShift, yShift, zShift, tileBytesShift,
            microXShift, microYShift, microZShift, contigElems,
            microX, microY, microZ, xLocal, yLocal, zLocal);
        return;
    }
    if (kind == Micro3DKind::Tile4x4x4_4B_D) {
        run3DLoop<Into, Micro3DKind::Tile4x4x4_4B_D, 8u>(
            tiledBase, linearBase, xorEq, width, height, depthSlices,
            pitchElements, tailX, tailY, inMipTail,
            tiledSlabStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,
            bpe, xShift, yShift, zShift, tileBytesShift,
            microXShift, microYShift, microZShift, contigElems,
            microX, microY, microZ, xLocal, yLocal, zLocal);
        return;
    }
    switch (contigBytes) {
    case 4u:
        run3DLoop<Into, Micro3DKind::Generic, 4u>(
            tiledBase, linearBase, xorEq, width, height, depthSlices,
            pitchElements, tailX, tailY, inMipTail,
            tiledSlabStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,
            bpe, xShift, yShift, zShift, tileBytesShift,
            microXShift, microYShift, microZShift, contigElems,
            microX, microY, microZ, xLocal, yLocal, zLocal);
        break;
    case 8u:
        run3DLoop<Into, Micro3DKind::Generic, 8u>(
            tiledBase, linearBase, xorEq, width, height, depthSlices,
            pitchElements, tailX, tailY, inMipTail,
            tiledSlabStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,
            bpe, xShift, yShift, zShift, tileBytesShift,
            microXShift, microYShift, microZShift, contigElems,
            microX, microY, microZ, xLocal, yLocal, zLocal);
        break;
    case 16u:
        run3DLoop<Into, Micro3DKind::Generic, 16u>(
            tiledBase, linearBase, xorEq, width, height, depthSlices,
            pitchElements, tailX, tailY, inMipTail,
            tiledSlabStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,
            bpe, xShift, yShift, zShift, tileBytesShift,
            microXShift, microYShift, microZShift, contigElems,
            microX, microY, microZ, xLocal, yLocal, zLocal);
        break;
    default:
        run3DLoop<Into, Micro3DKind::Generic, 1u>(
            tiledBase, linearBase, xorEq, width, height, depthSlices,
            pitchElements, tailX, tailY, inMipTail,
            tiledSlabStrideBytes, linearRowPitchBytes, linearSlicePitchBytes,
            bpe, xShift, yShift, zShift, tileBytesShift,
            microXShift, microYShift, microZShift, contigElems,
            microX, microY, microZ, xLocal, yLocal, zLocal);
        break;
    }
}

} // namespace detail

// Fast additive 2D transfer (replaces per-row scalar chunking with 256B SSE2 micro-tiles).
template <bool Into>
inline bool transferTiled2DFast(
    const FastPattern2D& pat,
    const Tiled2DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    if (!tiledBase || !linearBase || d.linearElemBytes != pat.bpe) return false;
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
    }

    const UINT microXShift = static_cast<UINT>(std::countr_zero(kMicroBlock256_2D[pat.bpeShift][0]));
    const UINT microYShift = static_cast<UINT>(std::countr_zero(kMicroBlock256_2D[pat.bpeShift][1]));
    uint16_t microX[16]{}, microY[16]{};
    const UINT numMicroX = pat.tileW >> microXShift;
    const UINT numMicroY = pat.tileH >> microYShift;
    for (UINT bx = 0u; bx < numMicroX; ++bx) microX[bx] = pat.xByte[bx << microXShift];
    for (UINT by = 0u; by < numMicroY; ++by) microY[by] = pat.yByte[by << microYShift];

    const Micro2DKind kind = classifyPattern2D(*pat.base, pat.bpeShift);
    detail::dispatch2D<Into>(
        kind, tiledBase, linearBase, nullptr,
        d.widthElements, d.heightElements, d.depthSlices,
        d.pitchElements, d.tailX, d.tailY, d.inMipTail,
        0u, false, d.tiledSliceStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes,
        pat.bpe, pat.xShift, pat.yShift, pat.tileBytesShift,
        microXShift, microYShift, pat.contigElems, pat.contigBytes,
        microX, microY, pat.xByte, pat.yByte);
    return true;
}

// Fast additive 3D transfer (uses SSE2 4x4x4 for 4B and tile-outer LUT chunking otherwise).
template <bool Into>
inline bool transferTiled3DFast(
    const FastPattern3D& pat,
    const Tiled3DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    if (!tiledBase || !linearBase || d.linearElemBytes != pat.bpe) return false;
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
    }

    const UINT microXShift = static_cast<UINT>(std::countr_zero(kMicroBlock256_3D[pat.bpeShift][0]));
    const UINT microYShift = static_cast<UINT>(std::countr_zero(kMicroBlock256_3D[pat.bpeShift][1]));
    const UINT microZShift = static_cast<UINT>(std::countr_zero(kMicroBlock256_3D[pat.bpeShift][2]));
    uint16_t microX[16]{}, microY[16]{}, microZ[8]{};
    const UINT numMicroX = pat.tileW >> microXShift;
    const UINT numMicroY = pat.tileH >> microYShift;
    const UINT numMicroZ = pat.tileD >> microZShift;
    for (UINT bx = 0u; bx < numMicroX; ++bx) microX[bx] = pat.xByte[bx << microXShift];
    for (UINT by = 0u; by < numMicroY; ++by) microY[by] = pat.yByte[by << microYShift];
    for (UINT bz = 0u; bz < numMicroZ; ++bz) microZ[bz] = pat.zByte[bz << microZShift];

    const Micro3DKind kind = classifyPattern3D(*pat.base, pat.bpeShift);
    detail::dispatch3D<Into>(
        kind, pat.contigBytes, tiledBase, linearBase, nullptr,
        d.widthElements, d.heightElements, d.depthSlices,
        d.pitchElements, d.tailX, d.tailY, d.inMipTail,
        d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes,
        pat.bpe, pat.xShift, pat.yShift, pat.zShift, pat.tileBytesShift,
        microXShift, microYShift, microZShift, pat.contigElems,
        microX, microY, microZ, pat.xByte, pat.yByte, pat.zByte);
    return true;
}

// Fast GF(2) XOR transfer for 2D, 2D Array, Thin 3D (64KB_Z_X / 64KB_R_X), and Thick 3D.
template <bool Into>
inline bool transferXorFast(
    const XorEquation& eq,
    const XorTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    const FastXorEntry* fe = fastXorFor(&eq);
    if (!fe || !tiledBase || !linearBase ||
        d.srcElemBytes != fe->bpe || d.linearElemBytes != fe->bpe ||
        d.tileW != fe->tileW || d.tileH != fe->tileH || d.tileD != fe->tileD ||
        d.tileBytes != fe->tileBytes) {
        return transferXorSubresource<Into>(eq, d, tiledBase, linearBase);
    }
    if (!transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.linearElemBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }
    if (!d.volume && d.depthSlices != 1u) return false;
    if (d.inMipTail) {
        if (d.widthElements > fe->tileW || d.heightElements > fe->tileH ||
            d.tailX > fe->tileW - d.widthElements || d.tailY > fe->tileH - d.heightElements) {
            return false;
        }
    } else {
        if (d.pitchElements < d.widthElements || (d.pitchElements & (fe->tileW - 1u)) != 0u) {
            return false;
        }
    }

    if (eq.dimension == XG_RESOURCE_DIMENSION_TEXTURE2D) {
        detail::dispatch2D<Into>(
            fe->micro2d, tiledBase, linearBase, &eq,
            d.widthElements, d.heightElements, d.depthSlices,
            d.pitchElements, d.tailX, d.tailY, d.inMipTail,
            d.arraySlice, d.volume,
            d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes,
            fe->bpe, fe->xShift, fe->yShift, fe->tileBytesShift,
            fe->microXShift, fe->microYShift, fe->contigElems, fe->contigBytes,
            fe->microX, fe->microY, fe->xLocal, fe->yLocal);
    } else {
        detail::dispatch3D<Into>(
            fe->micro3d, fe->contigBytes, tiledBase, linearBase, &eq,
            d.widthElements, d.heightElements, d.depthSlices,
            d.pitchElements, d.tailX, d.tailY, d.inMipTail,
            d.tiledSlabStrideBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes,
            fe->bpe, fe->xShift, fe->yShift, fe->zShift, fe->tileBytesShift,
            fe->microXShift, fe->microYShift, fe->microZShift, fe->contigElems,
            fe->microX, fe->microY, fe->microZ, fe->xLocal, fe->yLocal, fe->zLocal);
    }
    return true;
}

} // namespace rdna2::fast_transfer

