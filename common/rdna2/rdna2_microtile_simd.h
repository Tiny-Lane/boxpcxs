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
__forceinline void transferMicroCol64Avx2(
    TiledBytePtr<Into> tiled, LinearBytePtr<Into> linear, size_t pitch) noexcept {
    // A 256B microtile holds four 64B columns of four 16B blocks.
    // Transpose two rows at a time using the 128-bit halves of AVX2 registers.
    for (size_t row = 0u; row < 4u; row += 2u) {
        auto l0 = linear + row * pitch;
        auto l1 = l0 + pitch;
        auto column = tiled + row * 16u;
        if constexpr (Into) {
            const __m256i r0lo = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(l0));
            const __m256i r0hi = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(l0 + 32u));
            const __m256i r1lo = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(l1));
            const __m256i r1hi = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(l1 + 32u));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(column), _mm256_permute2x128_si256(r0lo, r1lo, 0x20));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(column + 64u), _mm256_permute2x128_si256(r0lo, r1lo, 0x31));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(column + 128u), _mm256_permute2x128_si256(r0hi, r1hi, 0x20));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(column + 192u), _mm256_permute2x128_si256(r0hi, r1hi, 0x31));
        } else {
            const __m256i c0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(column));
            const __m256i c1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(column + 64u));
            const __m256i c2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(column + 128u));
            const __m256i c3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(column + 192u));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(l0), _mm256_permute2x128_si256(c0, c1, 0x20));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(l0 + 32u), _mm256_permute2x128_si256(c2, c3, 0x20));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(l1), _mm256_permute2x128_si256(c0, c1, 0x31));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(l1 + 32u), _mm256_permute2x128_si256(c2, c3, 0x31));
        }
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
