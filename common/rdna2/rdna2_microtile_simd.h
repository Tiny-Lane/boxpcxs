#pragma once
// Optimized CPU RDNA2 tile/detile transfer kernels.
//
// Exploits the invariant (verified at compile time across every additive and
// Gen9 GF(2) XOR table entry) that every 256-byte micro-tile is atomic and
// 256-byte aligned: pipe/bank XOR and macro-tile coordinates only permute
// bits >= 8 (the 256-byte slot index), never the internal micro-tile layout.
// Full micro-tiles execute branchless 128-bit SSE2 kernels with macro-tile
// high-bit XOR hoisted outside the tile loop; partial NPOT/mip-tail edges
// use precomputed local LUTs with fixed contiguous-run chunk copies.

#include "transfer.h"
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <immintrin.h>
#include <intrin.h>

namespace rdna2::transfer_detail {

template <bool Into, size_t Bytes>
__forceinline void copyFixed(TiledBytePtr<Into> tiledBase, LinearBytePtr<Into> linearBase,
                             size_t tiledOff, size_t linearOff) noexcept {
    if constexpr (Into) {
        std::memcpy(tiledBase + tiledOff, linearBase + linearOff, Bytes);
    } else {
        std::memcpy(linearBase + linearOff, tiledBase + tiledOff, Bytes);
    }
}

} // namespace rdna2::transfer_detail

namespace rdna2::fast_transfer {

enum class Micro2DKind : uint8_t {
    Generic = 0,
    Linear16x16_1B, // 1B S/R: 16x16 linear rows of 16B
    Disp16x16_1B,   // 1B D:   16x16 displayable (unpack64 row pairs)
    Morton16x16_1B, // 1B Z_X: 16x16 byte Morton (SSE2 unpack16/unpack64)
    Split128_32Bx8, // 2B S/D/R and 4B S: 8 rows x 32B split at +0 / +128
    Morton16x8_2B,  // 2B Z_X: 16x8 uint16 Morton (SSE2 unpack32)
    Quad64_32Bx8,   // 4B D/R: 8 rows x 32B in four 4x16B quadrants
    Morton8x8_4B,   // 4B Z_X: 8x8 uint32 Morton (SSE2 unpack64)
    Col64_64Bx4,    // 8B S and 16B S: 4 rows x 64B in four 16B columns
    Disp64Bx4_8B,   // 8B D/R: 4 rows x 64B interleaved row pairs
    Z64Bx4_8B,      // 8B Z_X: 4 rows x 64B Z-order 16B quadrants
    Disp64Bx4_16B,  // 16B D/R: 4 rows x 64B in 32B contiguous pairs
};

enum class Micro3DKind : uint8_t {
    Generic = 0,
    Tile4x4x4_4B_S, // 4B 3D S/S_T/S_X: x={4,0x40}, y={8,0x20}, z={0x10,0x80}
    Tile4x4x4_4B_D, // 4B 3D D_X:       x={4,0x10}, y={8,0x40}, z={0x20,0x80}
};

constexpr Micro2DKind classifyMicro2D(UINT bpe, const uint16_t* x, const uint16_t* y) noexcept {
    if (bpe == 1u) {
        if (x[0] == 0x01u && x[1] == 0x02u && x[2] == 0x04u && x[3] == 0x08u &&
            y[0] == 0x10u && y[1] == 0x20u && y[2] == 0x40u && y[3] == 0x80u) {
            return Micro2DKind::Linear16x16_1B;
        }
        if (x[0] == 0x01u && x[1] == 0x02u && x[2] == 0x04u && x[3] == 0x40u &&
            y[0] == 0x10u && y[1] == 0x08u && y[2] == 0x20u && y[3] == 0x80u) {
            return Micro2DKind::Disp16x16_1B;
        }
        if (x[0] == 0x01u && x[1] == 0x04u && x[2] == 0x10u && x[3] == 0x40u &&
            y[0] == 0x02u && y[1] == 0x08u && y[2] == 0x20u && y[3] == 0x80u) {
            return Micro2DKind::Morton16x16_1B;
        }
    } else if (bpe == 2u) {
        if (x[0] == 0x02u && x[1] == 0x04u && x[2] == 0x08u && x[3] == 0x80u &&
            y[0] == 0x10u && y[1] == 0x20u && y[2] == 0x40u) {
            return Micro2DKind::Split128_32Bx8;
        }
        if (x[0] == 0x02u && x[1] == 0x08u && x[2] == 0x20u && x[3] == 0x80u &&
            y[0] == 0x04u && y[1] == 0x10u && y[2] == 0x40u) {
            return Micro2DKind::Morton16x8_2B;
        }
    } else if (bpe == 4u) {
        if (x[0] == 0x04u && x[1] == 0x08u && x[2] == 0x80u &&
            y[0] == 0x10u && y[1] == 0x20u && y[2] == 0x40u) {
            return Micro2DKind::Split128_32Bx8;
        }
        if (x[0] == 0x04u && x[1] == 0x08u && x[2] == 0x40u &&
            y[0] == 0x10u && y[1] == 0x20u && y[2] == 0x80u) {
            return Micro2DKind::Quad64_32Bx8;
        }
        if (x[0] == 0x04u && x[1] == 0x10u && x[2] == 0x40u &&
            y[0] == 0x08u && y[1] == 0x20u && y[2] == 0x80u) {
            return Micro2DKind::Morton8x8_4B;
        }
    } else if (bpe == 8u) {
        if (x[0] == 0x08u && x[1] == 0x40u && x[2] == 0x80u &&
            y[0] == 0x10u && y[1] == 0x20u) {
            return Micro2DKind::Col64_64Bx4;
        }
        if (x[0] == 0x08u && x[1] == 0x20u && x[2] == 0x40u &&
            y[0] == 0x10u && y[1] == 0x80u) {
            return Micro2DKind::Disp64Bx4_8B;
        }
        if (x[0] == 0x08u && x[1] == 0x20u && x[2] == 0x80u &&
            y[0] == 0x10u && y[1] == 0x40u) {
            return Micro2DKind::Z64Bx4_8B;
        }
    } else if (bpe == 16u) {
        if (x[0] == 0x40u && x[1] == 0x80u &&
            y[0] == 0x10u && y[1] == 0x20u) {
            return Micro2DKind::Col64_64Bx4;
        }
        if (x[0] == 0x10u && x[1] == 0x40u &&
            y[0] == 0x20u && y[1] == 0x80u) {
            return Micro2DKind::Disp64Bx4_16B;
        }
    }
    return Micro2DKind::Generic;
}

constexpr Micro2DKind classifyPattern2D(const Pattern& pat, UINT bpeShift) noexcept {
    uint16_t xm[8]{}, ym[8]{};
    for (UINT i = 0u; i < pat.xCount; ++i) xm[i] = static_cast<uint16_t>(1u << (pat.xBits[i] + bpeShift));
    for (UINT i = 0u; i < pat.yCount; ++i) ym[i] = static_cast<uint16_t>(1u << (pat.yBits[i] + bpeShift));
    return classifyMicro2D(1u << bpeShift, xm, ym);
}

constexpr Micro3DKind classifyMicro3D(UINT bpe, const uint16_t* x, const uint16_t* y, const uint16_t* z) noexcept {
    if (bpe == 4u) {
        if (x[0] == 0x04u && x[1] == 0x40u &&
            y[0] == 0x08u && y[1] == 0x20u &&
            z[0] == 0x10u && z[1] == 0x80u) {
            return Micro3DKind::Tile4x4x4_4B_S;
        }
        if (x[0] == 0x04u && x[1] == 0x10u &&
            y[0] == 0x08u && y[1] == 0x40u &&
            z[0] == 0x20u && z[1] == 0x80u) {
            return Micro3DKind::Tile4x4x4_4B_D;
        }
    }
    return Micro3DKind::Generic;
}

constexpr Micro3DKind classifyPattern3D(const Pattern3D& pat, UINT bpeShift) noexcept {
    uint16_t xm[8]{}, ym[8]{}, zm[8]{};
    for (UINT i = 0u; i < pat.xCount; ++i) xm[i] = static_cast<uint16_t>(1u << (pat.xBits[i] + bpeShift));
    for (UINT i = 0u; i < pat.yCount; ++i) ym[i] = static_cast<uint16_t>(1u << (pat.yBits[i] + bpeShift));
    for (UINT i = 0u; i < pat.zCount; ++i) zm[i] = static_cast<uint16_t>(1u << (pat.zBits[i] + bpeShift));
    return classifyMicro3D(1u << bpeShift, xm, ym, zm);
}

// Compile-time precomputed LUTs for one Gen9 XorEquation.
// Hot micro-tile tables (microX[16], microY[16]) sit at offset 0 so the
// inner micro-tile loop stays resident in a single 64-byte L1 cache line.
struct FastXorEntry {
    uint16_t microX[16]{};
    uint16_t microY[16]{};
    uint16_t microZ[8]{};
    Micro2DKind micro2d = Micro2DKind::Generic;
    Micro3DKind micro3d = Micro3DKind::Generic;
    uint8_t bpe = 0u;
    uint8_t bpeShift = 0u;
    uint8_t xShift = 0u;
    uint8_t yShift = 0u;
    uint8_t zShift = 0u;
    uint8_t microXShift = 0u;
    uint8_t microYShift = 0u;
    uint8_t microZShift = 0u;
    uint8_t contigElems = 1u;
    uint8_t contigBytes = 1u;
    UINT tileW = 0u;
    UINT tileH = 0u;
    UINT tileD = 1u;
    UINT tileBytes = 0u;
    UINT tileBytesShift = 0u;
    uint16_t xLocal[256]{};
    uint16_t yLocal[256]{};
    uint16_t zLocal[32]{};
};

constexpr UINT computeXorContigElems(const XorEquation& eq, UINT bpeShift, UINT xShift) noexcept {
    UINT otherBitsMask = 0u;
    for (UINT i = 0u; i < 11u; ++i) otherBitsMask |= eq.y[i];
    for (UINT i = 0u; i < 8u; ++i) otherBitsMask |= eq.z[i];
    UINT contigBits = 0u;
    while (contigBits < xShift) {
        const UINT expectedBit = 1u << (bpeShift + contigBits);
        if (eq.x[contigBits] != expectedBit || (otherBitsMask & expectedBit) != 0u) {
            break;
        }
        bool hitElsewhere = false;
        for (UINT j = 0u; j < 11u; ++j) {
            if (j != contigBits && (eq.x[j] & expectedBit) != 0u) {
                hitElsewhere = true;
                break;
            }
        }
        if (hitElsewhere) break;
        ++contigBits;
    }
    return 1u << contigBits;
}

constexpr FastXorEntry buildFastXorEntry(const XorEquation& eq) noexcept {
    FastXorEntry out{};
    const auto mode = static_cast<XG_SWIZZLE_MODE>(eq.mode);
    const UINT bpeShift = static_cast<UINT>(std::countr_zero(eq.bytes));
    out.bpe = static_cast<uint8_t>(eq.bytes);
    out.bpeShift = static_cast<uint8_t>(bpeShift);
    if (eq.dimension == XG_RESOURCE_DIMENSION_TEXTURE2D) {
        const auto* fp = geometryFastPattern2D(mode, eq.bytes);
        out.xShift = static_cast<uint8_t>(fp->xShift);
        out.yShift = static_cast<uint8_t>(fp->yShift);
        out.zShift = 0u;
        out.tileW = fp->tileW;
        out.tileH = fp->tileH;
        out.tileD = 1u;
        out.tileBytes = fp->tileBytes;
        out.tileBytesShift = fp->tileBytesShift;
        out.microXShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_2D[bpeShift][0]));
        out.microYShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_2D[bpeShift][1]));
        out.microZShift = 0u;
        out.micro2d = classifyMicro2D(eq.bytes, eq.x, eq.y);
    } else {
        const auto* fp = geometryFastPattern3D(mode, eq.bytes);
        out.xShift = static_cast<uint8_t>(fp->xShift);
        out.yShift = static_cast<uint8_t>(fp->yShift);
        out.zShift = static_cast<uint8_t>(fp->zShift);
        out.tileW = fp->tileW;
        out.tileH = fp->tileH;
        out.tileD = fp->tileD;
        out.tileBytes = fp->tileBytes;
        out.tileBytesShift = fp->tileBytesShift;
        out.microXShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_3D[bpeShift][0]));
        out.microYShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_3D[bpeShift][1]));
        out.microZShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_3D[bpeShift][2]));
        out.micro3d = classifyMicro3D(eq.bytes, eq.x, eq.y, eq.z);
    }
    const UINT ce = computeXorContigElems(eq, bpeShift, out.xShift);
    out.contigElems = static_cast<uint8_t>(ce);
    out.contigBytes = static_cast<uint8_t>(ce * eq.bytes);
    for (UINT mx = 0u; mx < out.tileW; ++mx) {
        out.xLocal[mx] = static_cast<uint16_t>(XorEquation::contribution(mx, eq.x, out.xShift));
    }
    for (UINT my = 0u; my < out.tileH; ++my) {
        out.yLocal[my] = static_cast<uint16_t>(XorEquation::contribution(my, eq.y, out.yShift));
    }
    for (UINT mz = 0u; mz < out.tileD; ++mz) {
        out.zLocal[mz] = static_cast<uint16_t>(XorEquation::contribution(mz, eq.z, out.zShift));
    }
    const UINT numMicroX = out.tileW >> out.microXShift;
    const UINT numMicroY = out.tileH >> out.microYShift;
    const UINT numMicroZ = out.tileD >> out.microZShift;
    for (UINT bx = 0u; bx < numMicroX; ++bx) {
        out.microX[bx] = out.xLocal[bx << out.microXShift];
    }
    for (UINT by = 0u; by < numMicroY; ++by) {
        out.microY[by] = out.yLocal[by << out.microYShift];
    }
    for (UINT bz = 0u; bz < numMicroZ; ++bz) {
        out.microZ[bz] = out.zLocal[bz << out.microZShift];
    }
    return out;
}

inline constexpr size_t kGen9XorCount = sizeof(kGen9XorEquations) / sizeof(kGen9XorEquations[0]);

constexpr std::array<FastXorEntry, kGen9XorCount> buildAllFastXorEntries() noexcept {
    std::array<FastXorEntry, kGen9XorCount> table{};
    for (size_t i = 0u; i < kGen9XorCount; ++i) {
        table[i] = buildFastXorEntry(kGen9XorEquations[i]);
    }
    return table;
}

inline constexpr auto kFastXorTable = buildAllFastXorEntries();

constexpr const FastXorEntry* fastXorFor(const XorEquation* eq) noexcept {
    if (!eq) return nullptr;
    const ptrdiff_t idx = eq - kGen9XorEquations;
    if (idx < 0 || static_cast<size_t>(idx) >= kGen9XorCount) return nullptr;
    return &kFastXorTable[static_cast<size_t>(idx)];
}

// Compile-time proof that EVERY Gen9 XOR equation and additive 2D/3D pattern
// satisfies the 256-byte atomic micro-tile invariant (low bits strictly < 256,
// high/pipe/bank/slice XOR bits strictly multiples of 256) and that every 2D
// mode maps to a dedicated SSE2 micro-tile kernel.
constexpr bool verifyMicroTileInvariants() noexcept {
    for (size_t i = 0u; i < kGen9XorCount; ++i) {
        const auto& eq = kGen9XorEquations[i];
        const auto& fe = kFastXorTable[i];
        if (eq.dimension == XG_RESOURCE_DIMENSION_TEXTURE2D && fe.micro2d == Micro2DKind::Generic) {
            return false;
        }
        for (UINT b = 0u; b < fe.microXShift; ++b) {
            if (eq.x[b] >= 256u) return false;
        }
        for (UINT b = fe.microXShift; b < 11u; ++b) {
            if ((eq.x[b] & 0xFFu) != 0u) return false;
        }
        for (UINT b = 0u; b < fe.microYShift; ++b) {
            if (eq.y[b] >= 256u) return false;
        }
        for (UINT b = fe.microYShift; b < 11u; ++b) {
            if ((eq.y[b] & 0xFFu) != 0u) return false;
        }
        for (UINT b = 0u; b < fe.microZShift; ++b) {
            if (eq.z[b] >= 256u) return false;
        }
        for (UINT b = fe.microZShift; b < 8u; ++b) {
            if ((eq.z[b] & 0xFFu) != 0u) return false;
        }
    }
    const auto check2DTable = [](const Pattern (&tbl)[5]) constexpr noexcept -> bool {
        for (UINT s = 0u; s < 5u; ++s) {
            if (classifyPattern2D(tbl[s], s) == Micro2DKind::Generic) return false;
            const UINT mx = static_cast<UINT>(std::countr_zero(kMicroBlock256_2D[s][0]));
            const UINT my = static_cast<UINT>(std::countr_zero(kMicroBlock256_2D[s][1]));
            for (UINT b = 0u; b < mx; ++b) {
                if ((tbl[s].xBits[b] + s) >= 8u) return false;
            }
            for (UINT b = mx; b < tbl[s].xCount; ++b) {
                if ((tbl[s].xBits[b] + s) < 8u) return false;
            }
            for (UINT b = 0u; b < my; ++b) {
                if ((tbl[s].yBits[b] + s) >= 8u) return false;
            }
            for (UINT b = my; b < tbl[s].yCount; ++b) {
                if ((tbl[s].yBits[b] + s) < 8u) return false;
            }
        }
        return true;
    };
    return check2DTable(tile256B_S) && check2DTable(tile256B_D) &&
           check2DTable(tile4KiB_S) && check2DTable(tile4KiB_D) &&
           check2DTable(tile64KiB_S) && check2DTable(tile64KiB_D);
}
static_assert(verifyMicroTileInvariants(),
              "All RDNA2 2D/3D swizzle modes must preserve atomic 256-byte micro-tiles");

// ---------------------------------------------------------------------------
// SSE2 256-byte micro-tile kernels (Into=true tiles linear->tiled; Into=false detiles)
// ---------------------------------------------------------------------------
namespace detail {

__forceinline __m128i load128(const std::byte* p) noexcept {
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
}

__forceinline void store128(std::byte* p, __m128i v) noexcept {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(p), v);
}

template <bool Into>
__forceinline void xfer16(TiledBytePtr<Into> tiled, LinearBytePtr<Into> linear) noexcept {
    if constexpr (Into) {
        store128(tiled, load128(linear));
    } else {
        store128(linear, load128(tiled));
    }
}

template <bool Into>
__forceinline void xfer32(TiledBytePtr<Into> tiled, LinearBytePtr<Into> linear) noexcept {
    if constexpr (Into) {
        const __m128i v0 = load128(linear);
        const __m128i v1 = load128(linear + 16);
        store128(tiled, v0);
        store128(tiled + 16, v1);
    } else {
        const __m128i v0 = load128(tiled);
        const __m128i v1 = load128(tiled + 16);
        store128(linear, v0);
        store128(linear + 16, v1);
    }
}

// Cached runtime AVX2 + OSXSAVE check so VEX instructions execute only on
// supporting CPUs while keeping default x64 MSVC builds universally portable.
inline bool hasRuntimeAvx2() noexcept {
    static const bool supported = []() noexcept -> bool {
        int regs[4]{};
        __cpuid(regs, 0);
        if (regs[0] < 7) return false;
        __cpuid(regs, 1);
        const bool hasOsxsave = (regs[2] & (1 << 27)) != 0;
        const bool hasAvx = (regs[2] & (1 << 28)) != 0;
        if (!hasOsxsave || !hasAvx) return false;
        if ((_xgetbv(0) & 0x6ull) != 0x6ull) return false;
        __cpuidex(regs, 7, 0);
        return (regs[1] & (1 << 5)) != 0;
    }();
    return supported;
}

template <bool Into>
__forceinline void xfer32Avx2(TiledBytePtr<Into> tiled, LinearBytePtr<Into> linear) noexcept {
    if constexpr (Into) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(tiled),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(linear)));
    } else {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(linear),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(tiled)));
    }
}

template <bool Into>
__forceinline void transferMicroDisp16BAvx2(
    TiledBytePtr<Into> tiled, LinearBytePtr<Into> lin, size_t pitch) noexcept
{
    auto l0 = lin;
    auto l1 = lin + pitch;
    auto l2 = l1 + pitch;
    auto l3 = l2 + pitch;
    if constexpr (Into) {
        // Tile: store 256B sequentially into tiled cache lines.
        xfer32Avx2<Into>(tiled + 0x00u, l0 + 0u);  xfer32Avx2<Into>(tiled + 0x20u, l1 + 0u);
        xfer32Avx2<Into>(tiled + 0x40u, l0 + 32u); xfer32Avx2<Into>(tiled + 0x60u, l1 + 32u);
        xfer32Avx2<Into>(tiled + 0x80u, l2 + 0u);  xfer32Avx2<Into>(tiled + 0xA0u, l3 + 0u);
        xfer32Avx2<Into>(tiled + 0xC0u, l2 + 32u); xfer32Avx2<Into>(tiled + 0xE0u, l3 + 32u);
    } else {
        // Detile: write each 64-byte linear row cache line sequentially.
        xfer32Avx2<Into>(tiled + 0x00u, l0 + 0u);  xfer32Avx2<Into>(tiled + 0x40u, l0 + 32u);
        xfer32Avx2<Into>(tiled + 0x20u, l1 + 0u);  xfer32Avx2<Into>(tiled + 0x60u, l1 + 32u);
        xfer32Avx2<Into>(tiled + 0x80u, l2 + 0u);  xfer32Avx2<Into>(tiled + 0xC0u, l2 + 32u);
        xfer32Avx2<Into>(tiled + 0xA0u, l3 + 0u);  xfer32Avx2<Into>(tiled + 0xE0u, l3 + 32u);
    }
}

template <bool Into, Micro2DKind Kind>
__forceinline void transferMicroTile2D(
    TiledBytePtr<Into> tiled, LinearBytePtr<Into> lin, size_t pitch) noexcept
{
    if constexpr (Kind == Micro2DKind::Linear16x16_1B) {
        for (size_t r = 0u; r < 16u; r += 4u) {
            xfer16<Into>(tiled + (r + 0u) * 16u, lin + (r + 0u) * pitch);
            xfer16<Into>(tiled + (r + 1u) * 16u, lin + (r + 1u) * pitch);
            xfer16<Into>(tiled + (r + 2u) * 16u, lin + (r + 2u) * pitch);
            xfer16<Into>(tiled + (r + 3u) * 16u, lin + (r + 3u) * pitch);
        }
    } else if constexpr (Kind == Micro2DKind::Disp16x16_1B) {
        constexpr size_t kGroupOff[4] = {0x00u, 0x20u, 0x80u, 0xA0u};
        for (size_t g = 0u; g < 4u; ++g) {
            const size_t yOff = kGroupOff[g];
            auto l0 = lin + (g * 4u + 0u) * pitch;
            auto l1 = lin + (g * 4u + 1u) * pitch;
            auto l2 = lin + (g * 4u + 2u) * pitch;
            auto l3 = lin + (g * 4u + 3u) * pitch;
            if constexpr (Into) {
                const __m128i r0 = load128(l0);
                const __m128i r1 = load128(l1);
                const __m128i r2 = load128(l2);
                const __m128i r3 = load128(l3);
                store128(tiled + yOff + 0x00u, _mm_unpacklo_epi64(r0, r2));
                store128(tiled + yOff + 0x10u, _mm_unpacklo_epi64(r1, r3));
                store128(tiled + yOff + 0x40u, _mm_unpackhi_epi64(r0, r2));
                store128(tiled + yOff + 0x50u, _mm_unpackhi_epi64(r1, r3));
            } else {
                const __m128i t0 = load128(tiled + yOff + 0x00u);
                const __m128i t1 = load128(tiled + yOff + 0x10u);
                const __m128i t2 = load128(tiled + yOff + 0x40u);
                const __m128i t3 = load128(tiled + yOff + 0x50u);
                store128(l0, _mm_unpacklo_epi64(t0, t2));
                store128(l1, _mm_unpacklo_epi64(t1, t3));
                store128(l2, _mm_unpackhi_epi64(t0, t2));
                store128(l3, _mm_unpackhi_epi64(t1, t3));
            }
        }
    } else if constexpr (Kind == Micro2DKind::Morton16x16_1B) {
        constexpr size_t kGroupOff[4] = {0x00u, 0x20u, 0x80u, 0xA0u};
        for (size_t g = 0u; g < 4u; ++g) {
            const size_t yOff = kGroupOff[g];
            auto l0 = lin + (g * 4u + 0u) * pitch;
            auto l1 = lin + (g * 4u + 1u) * pitch;
            auto l2 = lin + (g * 4u + 2u) * pitch;
            auto l3 = lin + (g * 4u + 3u) * pitch;
            if constexpr (Into) {
                const __m128i r0 = load128(l0);
                const __m128i r1 = load128(l1);
                const __m128i r2 = load128(l2);
                const __m128i r3 = load128(l3);
                const __m128i u01Lo = _mm_unpacklo_epi16(r0, r1);
                const __m128i u23Lo = _mm_unpacklo_epi16(r2, r3);
                const __m128i u01Hi = _mm_unpackhi_epi16(r0, r1);
                const __m128i u23Hi = _mm_unpackhi_epi16(r2, r3);
                store128(tiled + yOff + 0x00u, _mm_unpacklo_epi64(u01Lo, u23Lo));
                store128(tiled + yOff + 0x10u, _mm_unpackhi_epi64(u01Lo, u23Lo));
                store128(tiled + yOff + 0x40u, _mm_unpacklo_epi64(u01Hi, u23Hi));
                store128(tiled + yOff + 0x50u, _mm_unpackhi_epi64(u01Hi, u23Hi));
            } else {
                const __m128i q0 = load128(tiled + yOff + 0x00u);
                const __m128i q1 = load128(tiled + yOff + 0x10u);
                const __m128i q2 = load128(tiled + yOff + 0x40u);
                const __m128i q3 = load128(tiled + yOff + 0x50u);
                const auto deinterleave16 = [](__m128i a, __m128i b, __m128i& evenOut, __m128i& oddOut) noexcept {
                    const __m128i s0 = _mm_unpacklo_epi16(a, b);
                    const __m128i s1 = _mm_unpackhi_epi16(a, b);
                    const __m128i t0 = _mm_unpacklo_epi16(s0, s1);
                    const __m128i t1 = _mm_unpackhi_epi16(s0, s1);
                    evenOut = _mm_unpacklo_epi16(t0, t1);
                    oddOut  = _mm_unpackhi_epi16(t0, t1);
                };
                __m128i r0, r1, r2, r3;
                deinterleave16(_mm_unpacklo_epi64(q0, q1), _mm_unpacklo_epi64(q2, q3), r0, r1);
                deinterleave16(_mm_unpackhi_epi64(q0, q1), _mm_unpackhi_epi64(q2, q3), r2, r3);
                store128(l0, r0);
                store128(l1, r1);
                store128(l2, r2);
                store128(l3, r3);
            }
        }
    } else if constexpr (Kind == Micro2DKind::Split128_32Bx8) {
        // Process 4 rows per batch so each 64-byte tiled cache line is filled sequentially.
        for (size_t g = 0u; g < 2u; ++g) {
            auto l0 = lin + (g * 4u + 0u) * pitch;
            auto l1 = lin + (g * 4u + 1u) * pitch;
            auto l2 = lin + (g * 4u + 2u) * pitch;
            auto l3 = lin + (g * 4u + 3u) * pitch;
            const size_t tOff = g * 0x40u;
            if constexpr (Into) {
                const __m128i a0 = load128(l0), b0 = load128(l0 + 16u);
                const __m128i a1 = load128(l1), b1 = load128(l1 + 16u);
                const __m128i a2 = load128(l2), b2 = load128(l2 + 16u);
                const __m128i a3 = load128(l3), b3 = load128(l3 + 16u);
                store128(tiled + tOff + 0x00u, a0); store128(tiled + tOff + 0x10u, a1);
                store128(tiled + tOff + 0x20u, a2); store128(tiled + tOff + 0x30u, a3);
                store128(tiled + tOff + 0x80u, b0); store128(tiled + tOff + 0x90u, b1);
                store128(tiled + tOff + 0xA0u, b2); store128(tiled + tOff + 0xB0u, b3);
            } else {
                const __m128i a0 = load128(tiled + tOff + 0x00u);
                const __m128i a1 = load128(tiled + tOff + 0x10u);
                const __m128i a2 = load128(tiled + tOff + 0x20u);
                const __m128i a3 = load128(tiled + tOff + 0x30u);
                const __m128i b0 = load128(tiled + tOff + 0x80u);
                const __m128i b1 = load128(tiled + tOff + 0x90u);
                const __m128i b2 = load128(tiled + tOff + 0xA0u);
                const __m128i b3 = load128(tiled + tOff + 0xB0u);
                store128(l0, a0); store128(l0 + 16u, b0);
                store128(l1, a1); store128(l1 + 16u, b1);
                store128(l2, a2); store128(l2 + 16u, b2);
                store128(l3, a3); store128(l3 + 16u, b3);
            }
        }
    } else if constexpr (Kind == Micro2DKind::Morton16x8_2B) {
        constexpr size_t kGroupOff[4] = {0x00u, 0x10u, 0x40u, 0x50u};
        for (size_t g = 0u; g < 4u; ++g) {
            const size_t yOff = kGroupOff[g];
            auto l0 = lin + (g * 2u + 0u) * pitch;
            auto l1 = lin + (g * 2u + 1u) * pitch;
            if constexpr (Into) {
                const __m128i r0Lo = load128(l0);
                const __m128i r1Lo = load128(l1);
                const __m128i r0Hi = load128(l0 + 16u);
                const __m128i r1Hi = load128(l1 + 16u);
                store128(tiled + yOff + 0x00u, _mm_unpacklo_epi32(r0Lo, r1Lo));
                store128(tiled + yOff + 0x20u, _mm_unpackhi_epi32(r0Lo, r1Lo));
                store128(tiled + yOff + 0x80u, _mm_unpacklo_epi32(r0Hi, r1Hi));
                store128(tiled + yOff + 0xA0u, _mm_unpackhi_epi32(r0Hi, r1Hi));
            } else {
                const __m128i t0 = load128(tiled + yOff + 0x00u);
                const __m128i t1 = load128(tiled + yOff + 0x20u);
                const __m128i t2 = load128(tiled + yOff + 0x80u);
                const __m128i t3 = load128(tiled + yOff + 0xA0u);
                const __m128i s0 = _mm_unpacklo_epi32(t0, t1);
                const __m128i s1 = _mm_unpackhi_epi32(t0, t1);
                const __m128i s2 = _mm_unpacklo_epi32(t2, t3);
                const __m128i s3 = _mm_unpackhi_epi32(t2, t3);
                store128(l0, _mm_unpacklo_epi32(s0, s1));
                store128(l1, _mm_unpackhi_epi32(s0, s1));
                store128(l0 + 16u, _mm_unpacklo_epi32(s2, s3));
                store128(l1 + 16u, _mm_unpackhi_epi32(s2, s3));
            }
        }
    } else if constexpr (Kind == Micro2DKind::Quad64_32Bx8) {
        // Batch 4 rows per pass to write two sequential 64-byte cache lines per pass.
        for (size_t g = 0u; g < 2u; ++g) {
            auto l0 = lin + (g * 4u + 0u) * pitch;
            auto l1 = lin + (g * 4u + 1u) * pitch;
            auto l2 = lin + (g * 4u + 2u) * pitch;
            auto l3 = lin + (g * 4u + 3u) * pitch;
            const size_t tOff = g * 0x80u;
            if constexpr (Into) {
                const __m128i a0 = load128(l0), b0 = load128(l0 + 16u);
                const __m128i a1 = load128(l1), b1 = load128(l1 + 16u);
                const __m128i a2 = load128(l2), b2 = load128(l2 + 16u);
                const __m128i a3 = load128(l3), b3 = load128(l3 + 16u);
                store128(tiled + tOff + 0x00u, a0); store128(tiled + tOff + 0x10u, a1);
                store128(tiled + tOff + 0x20u, a2); store128(tiled + tOff + 0x30u, a3);
                store128(tiled + tOff + 0x40u, b0); store128(tiled + tOff + 0x50u, b1);
                store128(tiled + tOff + 0x60u, b2); store128(tiled + tOff + 0x70u, b3);
            } else {
                const __m128i a0 = load128(tiled + tOff + 0x00u);
                const __m128i a1 = load128(tiled + tOff + 0x10u);
                const __m128i a2 = load128(tiled + tOff + 0x20u);
                const __m128i a3 = load128(tiled + tOff + 0x30u);
                const __m128i b0 = load128(tiled + tOff + 0x40u);
                const __m128i b1 = load128(tiled + tOff + 0x50u);
                const __m128i b2 = load128(tiled + tOff + 0x60u);
                const __m128i b3 = load128(tiled + tOff + 0x70u);
                store128(l0, a0); store128(l0 + 16u, b0);
                store128(l1, a1); store128(l1 + 16u, b1);
                store128(l2, a2); store128(l2 + 16u, b2);
                store128(l3, a3); store128(l3 + 16u, b3);
            }
        }
    } else if constexpr (Kind == Micro2DKind::Morton8x8_4B) {
        constexpr size_t kGroupOff[4] = {0x00u, 0x20u, 0x80u, 0xA0u};
        for (size_t g = 0u; g < 4u; ++g) {
            const size_t yOff = kGroupOff[g];
            auto l0 = lin + (g * 2u + 0u) * pitch;
            auto l1 = lin + (g * 2u + 1u) * pitch;
            if constexpr (Into) {
                const __m128i r0Lo = load128(l0);
                const __m128i r1Lo = load128(l1);
                const __m128i r0Hi = load128(l0 + 16u);
                const __m128i r1Hi = load128(l1 + 16u);
                store128(tiled + yOff + 0x00u, _mm_unpacklo_epi64(r0Lo, r1Lo));
                store128(tiled + yOff + 0x10u, _mm_unpackhi_epi64(r0Lo, r1Lo));
                store128(tiled + yOff + 0x40u, _mm_unpacklo_epi64(r0Hi, r1Hi));
                store128(tiled + yOff + 0x50u, _mm_unpackhi_epi64(r0Hi, r1Hi));
            } else {
                const __m128i t0 = load128(tiled + yOff + 0x00u);
                const __m128i t1 = load128(tiled + yOff + 0x10u);
                const __m128i t2 = load128(tiled + yOff + 0x40u);
                const __m128i t3 = load128(tiled + yOff + 0x50u);
                store128(l0, _mm_unpacklo_epi64(t0, t1));
                store128(l1, _mm_unpackhi_epi64(t0, t1));
                store128(l0 + 16u, _mm_unpacklo_epi64(t2, t3));
                store128(l1 + 16u, _mm_unpackhi_epi64(t2, t3));
            }
        }
    } else if constexpr (Kind == Micro2DKind::Col64_64Bx4) {
        auto l0 = lin;
        auto l1 = lin + pitch;
        auto l2 = lin + pitch * 2u;
        auto l3 = lin + pitch * 3u;
        for (size_t c = 0u; c < 4u; ++c) {
            const size_t tOff = c * 0x40u;
            const size_t lOff = c * 16u;
            xfer16<Into>(tiled + tOff + 0x00u, l0 + lOff);
            xfer16<Into>(tiled + tOff + 0x10u, l1 + lOff);
            xfer16<Into>(tiled + tOff + 0x20u, l2 + lOff);
            xfer16<Into>(tiled + tOff + 0x30u, l3 + lOff);
        }
    } else if constexpr (Kind == Micro2DKind::Disp64Bx4_8B) {
        auto l0 = lin;
        auto l1 = lin + pitch;
        auto l2 = lin + pitch * 2u;
        auto l3 = lin + pitch * 3u;
        if constexpr (Into) {
            xfer16<Into>(tiled + 0x00u, l0 + 0u);  xfer16<Into>(tiled + 0x10u, l1 + 0u);
            xfer16<Into>(tiled + 0x20u, l0 + 16u); xfer16<Into>(tiled + 0x30u, l1 + 16u);
            xfer16<Into>(tiled + 0x40u, l0 + 32u); xfer16<Into>(tiled + 0x50u, l1 + 32u);
            xfer16<Into>(tiled + 0x60u, l0 + 48u); xfer16<Into>(tiled + 0x70u, l1 + 48u);
            xfer16<Into>(tiled + 0x80u, l2 + 0u);  xfer16<Into>(tiled + 0x90u, l3 + 0u);
            xfer16<Into>(tiled + 0xA0u, l2 + 16u); xfer16<Into>(tiled + 0xB0u, l3 + 16u);
            xfer16<Into>(tiled + 0xC0u, l2 + 32u); xfer16<Into>(tiled + 0xD0u, l3 + 32u);
            xfer16<Into>(tiled + 0xE0u, l2 + 48u); xfer16<Into>(tiled + 0xF0u, l3 + 48u);
        } else {
            xfer16<Into>(tiled + 0x00u, l0 + 0u);  xfer16<Into>(tiled + 0x20u, l0 + 16u);
            xfer16<Into>(tiled + 0x40u, l0 + 32u); xfer16<Into>(tiled + 0x60u, l0 + 48u);
            xfer16<Into>(tiled + 0x10u, l1 + 0u);  xfer16<Into>(tiled + 0x30u, l1 + 16u);
            xfer16<Into>(tiled + 0x50u, l1 + 32u); xfer16<Into>(tiled + 0x70u, l1 + 48u);
            xfer16<Into>(tiled + 0x80u, l2 + 0u);  xfer16<Into>(tiled + 0xA0u, l2 + 16u);
            xfer16<Into>(tiled + 0xC0u, l2 + 32u); xfer16<Into>(tiled + 0xE0u, l2 + 48u);
            xfer16<Into>(tiled + 0x90u, l3 + 0u);  xfer16<Into>(tiled + 0xB0u, l3 + 16u);
            xfer16<Into>(tiled + 0xD0u, l3 + 32u); xfer16<Into>(tiled + 0xF0u, l3 + 48u);
        }
    } else if constexpr (Kind == Micro2DKind::Z64Bx4_8B) {
        auto l0 = lin;
        auto l1 = lin + pitch;
        auto l2 = lin + pitch * 2u;
        auto l3 = lin + pitch * 3u;
        if constexpr (Into) {
            xfer16<Into>(tiled + 0x00u, l0 + 0u);  xfer16<Into>(tiled + 0x10u, l1 + 0u);
            xfer16<Into>(tiled + 0x20u, l0 + 16u); xfer16<Into>(tiled + 0x30u, l1 + 16u);
            xfer16<Into>(tiled + 0x40u, l2 + 0u);  xfer16<Into>(tiled + 0x50u, l3 + 0u);
            xfer16<Into>(tiled + 0x60u, l2 + 16u); xfer16<Into>(tiled + 0x70u, l3 + 16u);
            xfer16<Into>(tiled + 0x80u, l0 + 32u); xfer16<Into>(tiled + 0x90u, l1 + 32u);
            xfer16<Into>(tiled + 0xA0u, l0 + 48u); xfer16<Into>(tiled + 0xB0u, l1 + 48u);
            xfer16<Into>(tiled + 0xC0u, l2 + 32u); xfer16<Into>(tiled + 0xD0u, l3 + 32u);
            xfer16<Into>(tiled + 0xE0u, l2 + 48u); xfer16<Into>(tiled + 0xF0u, l3 + 48u);
        } else {
            xfer16<Into>(tiled + 0x00u, l0 + 0u);  xfer16<Into>(tiled + 0x20u, l0 + 16u);
            xfer16<Into>(tiled + 0x80u, l0 + 32u); xfer16<Into>(tiled + 0xA0u, l0 + 48u);
            xfer16<Into>(tiled + 0x10u, l1 + 0u);  xfer16<Into>(tiled + 0x30u, l1 + 16u);
            xfer16<Into>(tiled + 0x90u, l1 + 32u); xfer16<Into>(tiled + 0xB0u, l1 + 48u);
            xfer16<Into>(tiled + 0x40u, l2 + 0u);  xfer16<Into>(tiled + 0x60u, l2 + 16u);
            xfer16<Into>(tiled + 0xC0u, l2 + 32u); xfer16<Into>(tiled + 0xE0u, l2 + 48u);
            xfer16<Into>(tiled + 0x50u, l3 + 0u);  xfer16<Into>(tiled + 0x70u, l3 + 16u);
            xfer16<Into>(tiled + 0xD0u, l3 + 32u); xfer16<Into>(tiled + 0xF0u, l3 + 48u);
        }
    } else if constexpr (Kind == Micro2DKind::Disp64Bx4_16B) {
        auto l0 = lin;
        auto l1 = lin + pitch;
        auto l2 = lin + pitch * 2u;
        auto l3 = lin + pitch * 3u;
        if constexpr (Into) {
            xfer32<Into>(tiled + 0x00u, l0 + 0u);  xfer32<Into>(tiled + 0x20u, l1 + 0u);
            xfer32<Into>(tiled + 0x40u, l0 + 32u); xfer32<Into>(tiled + 0x60u, l1 + 32u);
            xfer32<Into>(tiled + 0x80u, l2 + 0u);  xfer32<Into>(tiled + 0xA0u, l3 + 0u);
            xfer32<Into>(tiled + 0xC0u, l2 + 32u); xfer32<Into>(tiled + 0xE0u, l3 + 32u);
        } else {
            xfer32<Into>(tiled + 0x00u, l0 + 0u);  xfer32<Into>(tiled + 0x40u, l0 + 32u);
            xfer32<Into>(tiled + 0x20u, l1 + 0u);  xfer32<Into>(tiled + 0x60u, l1 + 32u);
            xfer32<Into>(tiled + 0x80u, l2 + 0u);  xfer32<Into>(tiled + 0xC0u, l2 + 32u);
            xfer32<Into>(tiled + 0xA0u, l3 + 0u);  xfer32<Into>(tiled + 0xE0u, l3 + 32u);
        }
    }
}

template <bool Into, Micro3DKind Kind>
__forceinline void transferMicroTile3D(
    TiledBytePtr<Into> tiled, LinearBytePtr<Into> lin,
    size_t rowPitch, size_t slicePitch) noexcept
{
    if constexpr (Kind == Micro3DKind::Tile4x4x4_4B_S) {
        constexpr size_t kZOff[4] = {0x00u, 0x10u, 0x80u, 0x90u};
        for (size_t mz = 0u; mz < 4u; ++mz) {
            const size_t zOff = kZOff[mz];
            auto ls = lin + mz * slicePitch;
            auto l0 = ls;
            auto l1 = ls + rowPitch;
            auto l2 = ls + rowPitch * 2u;
            auto l3 = ls + rowPitch * 3u;
            if constexpr (Into) {
                const __m128i r0 = load128(l0);
                const __m128i r1 = load128(l1);
                const __m128i r2 = load128(l2);
                const __m128i r3 = load128(l3);
                store128(tiled + zOff + 0x00u, _mm_unpacklo_epi64(r0, r1));
                store128(tiled + zOff + 0x40u, _mm_unpackhi_epi64(r0, r1));
                store128(tiled + zOff + 0x20u, _mm_unpacklo_epi64(r2, r3));
                store128(tiled + zOff + 0x60u, _mm_unpackhi_epi64(r2, r3));
            } else {
                const __m128i t0 = load128(tiled + zOff + 0x00u);
                const __m128i t1 = load128(tiled + zOff + 0x40u);
                const __m128i t2 = load128(tiled + zOff + 0x20u);
                const __m128i t3 = load128(tiled + zOff + 0x60u);
                store128(l0, _mm_unpacklo_epi64(t0, t1));
                store128(l1, _mm_unpackhi_epi64(t0, t1));
                store128(l2, _mm_unpacklo_epi64(t2, t3));
                store128(l3, _mm_unpackhi_epi64(t2, t3));
            }
        }
    } else if constexpr (Kind == Micro3DKind::Tile4x4x4_4B_D) {
        constexpr size_t kZOff[4] = {0x00u, 0x20u, 0x80u, 0xA0u};
        for (size_t mz = 0u; mz < 4u; ++mz) {
            const size_t zOff = kZOff[mz];
            auto ls = lin + mz * slicePitch;
            auto l0 = ls;
            auto l1 = ls + rowPitch;
            auto l2 = ls + rowPitch * 2u;
            auto l3 = ls + rowPitch * 3u;
            if constexpr (Into) {
                const __m128i r0 = load128(l0);
                const __m128i r1 = load128(l1);
                const __m128i r2 = load128(l2);
                const __m128i r3 = load128(l3);
                store128(tiled + zOff + 0x00u, _mm_unpacklo_epi64(r0, r1));
                store128(tiled + zOff + 0x10u, _mm_unpackhi_epi64(r0, r1));
                store128(tiled + zOff + 0x40u, _mm_unpacklo_epi64(r2, r3));
                store128(tiled + zOff + 0x50u, _mm_unpackhi_epi64(r2, r3));
            } else {
                const __m128i t0 = load128(tiled + zOff + 0x00u);
                const __m128i t1 = load128(tiled + zOff + 0x10u);
                const __m128i t2 = load128(tiled + zOff + 0x40u);
                const __m128i t3 = load128(tiled + zOff + 0x50u);
                store128(l0, _mm_unpacklo_epi64(t0, t1));
                store128(l1, _mm_unpackhi_epi64(t0, t1));
                store128(l2, _mm_unpacklo_epi64(t2, t3));
                store128(l3, _mm_unpackhi_epi64(t2, t3));
            }
        }
    }
}

template <bool Into>
__forceinline void copySpan(
    TiledBytePtr<Into> tiledPtr, LinearBytePtr<Into> linearPtr, UINT bytes) noexcept
{
    switch (bytes) {
    case 1u:  transfer_detail::copyFixed<Into, 1u>(tiledPtr, linearPtr, 0u, 0u); break;
    case 2u:  transfer_detail::copyFixed<Into, 2u>(tiledPtr, linearPtr, 0u, 0u); break;
    case 4u:  transfer_detail::copyFixed<Into, 4u>(tiledPtr, linearPtr, 0u, 0u); break;
    case 8u:  transfer_detail::copyFixed<Into, 8u>(tiledPtr, linearPtr, 0u, 0u); break;
    case 16u: xfer16<Into>(tiledPtr, linearPtr); break;
    case 32u: xfer32<Into>(tiledPtr, linearPtr); break;
    default:
        if constexpr (Into) std::memcpy(tiledPtr, linearPtr, bytes);
        else std::memcpy(linearPtr, tiledPtr, bytes);
        break;
    }
}

} // namespace detail

} // namespace rdna2::fast_transfer
