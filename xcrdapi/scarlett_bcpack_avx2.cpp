// =============================================================================
// Xbox Series X|S (Scarlett) Hardware BCPack AVX2 Hot Burst Decoder
//
// Compiled exclusively with /arch:AVX2 (VEX-128/256 + BMI1/BMI2 + FMA).
// Dispatched at runtime ONLY after CPUID + OSXSAVE verification in
// scarlett_bcpack_decoder.cpp (which compiles without /arch:AVX2).
// =============================================================================

#define SCARLETT_BCPACK_AVX2_TU 1
#include "scarlett_bcpack_decoder.cpp"

namespace pc_compat {
namespace {

using namespace bcpack_detail;

// AVX2 helper: computes floor((a * b) / 2^31) for 8x uint32 lanes (7-cycle pure integer path).
__forceinline __m256i MulHi31_8x32(__m256i a, __m256i b) noexcept {
    const __m256i prodEven = _mm256_mul_epu32(a, b);
    const __m256i jEven    = _mm256_srli_epi64(prodEven, 31);
    const __m256i aOdd     = _mm256_srli_epi64(a, 32);
    const __m256i bOdd     = _mm256_srli_epi64(b, 32);
    const __m256i prodOdd  = _mm256_mul_epu32(aOdd, bOdd);
    const __m256i jOddHi   = _mm256_slli_epi64(prodOdd, 1);
    return _mm256_blend_epi32(jEven, jOddHi, 0xAA);
}

__forceinline __m128i MulHi31_4x32(__m128i a, __m128i b) noexcept {
    const __m128i prodEven = _mm_mul_epu32(a, b);
    const __m128i jEven    = _mm_srli_epi64(prodEven, 31);
    const __m128i aOdd     = _mm_srli_epi64(a, 32);
    const __m128i bOdd     = _mm_srli_epi64(b, 32);
    const __m128i prodOdd  = _mm_mul_epu32(aOdd, bOdd);
    const __m128i jOddHi   = _mm_slli_epi64(prodOdd, 1);
    return _mm_blend_epi32(jEven, jOddHi, 0xA);
}

// Fast 5-cycle-latency low-32 multiply via vpmuludq (replaces 10-cycle vpmulld on critical path).
__forceinline __m256i MulLo32_8x32(__m256i a, __m256i b) noexcept {
    const __m256i prodEven = _mm256_mul_epu32(a, b);
    const __m256i prodOdd  = _mm256_mul_epu32(_mm256_srli_epi64(a, 32), _mm256_srli_epi64(b, 32));
    return _mm256_blend_epi32(prodEven, _mm256_slli_epi64(prodOdd, 32), 0xAA);
}

__forceinline __m128i MulLo32_4x32(__m128i a, __m128i b) noexcept {
    const __m128i prodEven = _mm_mul_epu32(a, b);
    const __m128i prodOdd  = _mm_mul_epu32(_mm_srli_epi64(a, 32), _mm_srli_epi64(b, 32));
    return _mm_blend_epi32(prodEven, _mm_slli_epi64(prodOdd, 32), 0xA);
}

// Precomputed VPSHUFB byte-scatter masks for P1/P2 FIFO refill (~4.5 KiB, L1D resident).
struct ScatterShufTable {
    alignas(32) uint8_t shuf[256][8];
    alignas(32) uint8_t popcnt[256];
    alignas(32) uint8_t truncHi[9][256];
};

constexpr ScatterShufTable MakeScatterShufTable() noexcept {
    ScatterShufTable t{};
    for (uint32_t m = 0u; m < 256u; ++m) {
        uint8_t rank = 0u;
        for (uint32_t c = 0u; c < 8u; ++c) {
            if ((m & (1u << c)) != 0u) {
                t.shuf[m][c] = rank++;
            } else {
                t.shuf[m][c] = 0x80u;
            }
        }
        t.popcnt[m] = rank;
    }
    for (uint32_t slots = 0u; slots <= 8u; ++slots) {
        for (uint32_t m = 0u; m < 256u; ++m) {
            uint32_t kept = 0u;
            uint32_t cnt = 0u;
            for (uint32_t c = 0u; c < 8u && cnt < slots; ++c) {
                if ((m & (1u << c)) != 0u) {
                    kept |= (1u << c);
                    ++cnt;
                }
            }
            t.truncHi[slots][m] = static_cast<uint8_t>(kept);
        }
    }
    return t;
}

inline constexpr ScatterShufTable kScatterTbl = MakeScatterShufTable();

__forceinline uint32_t ComputeMinRemSafe(const uint32_t rem[16], uint32_t nonZeroRemMask) noexcept {
    if (nonZeroRemMask == 0u) {
        return 0xFFFFFFFFu;
    }
    uint32_t m = nonZeroRemMask;
    uint32_t mn = 0xFFFFFFFFu;
    do {
        const uint32_t c = Ctz32(m);
        m &= (m - 1u);
        const uint32_t r = rem[c];
        if (r < mn) {
            mn = r;
        }
    } while (m != 0u);
    return (mn > 0u) ? (mn - 1u) : 0u;
}

// Register-direct AVX2/BMI2 emitters (eliminates 16-byte stack store -> 1-byte load stalls).
__forceinline bool EmitStepAvx2(Bc1EmitterState& em, uint32_t step, __m128i vSyms) noexcept {
    const uint64_t symLo64 = static_cast<uint64_t>(_mm_cvtsi128_si64(vSyms));
    const uint32_t symHi32 = static_cast<uint32_t>(_mm_extract_epi32(vSyms, 2));
    const uint8_t u0  = static_cast<uint8_t>(symLo64);
    const uint8_t u1  = static_cast<uint8_t>(symLo64 >> 8u);
    const uint8_t epd = static_cast<uint8_t>((static_cast<uint32_t>(u1) + kUnzigU32[u0]) & 0xFFu);
    const uint64_t ringVal = em.ring[(step - epd) & 0xFFu];
    const uint64_t pr = (epd == 0u) ? 0ULL : ringVal;

    const __m128i vShuf  = _mm_setr_epi8(4, 3, 2, 7, 6, 5, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i vD     = _mm_shuffle_epi8(vSyms, vShuf);
    const __m128i vHalf  = _mm_and_si128(_mm_srli_epi16(vD, 1), _mm_set1_epi8(0x7F));
    const __m128i vSign  = _mm_sub_epi8(_mm_setzero_si128(), _mm_and_si128(vD, _mm_set1_epi8(1)));
    const __m128i vDelta = _mm_xor_si128(vHalf, vSign);
    const __m128i vPr    = _mm_cvtsi64_si128(static_cast<long long>(pr));
    const __m128i vMask  = _mm_setr_epi8(31, 63, 31, 31, 63, 31, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    const uint64_t packed6 = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_and_si128(_mm_add_epi8(vPr, vDelta), vMask)));
    em.ring[step & 0xFFu] = packed6;

    const uint32_t colors32 = static_cast<uint32_t>(_pext_u64(packed6, 0x00001F3F1F1F3F1FULL));
    const uint32_t baseIdx  = (u1 == 0u) ? 0u : em.idxRing[(step - u1) & 0xFFu];
    const uint32_t deltaIdx =
        static_cast<uint32_t>(kBc1LinQlutLo16[symHi32 & 0xFFu] | kBc1LinQlutHi16[(symHi32 >> 8u) & 0xFFu]) |
        (static_cast<uint32_t>(kBc1LinQlutLo16[(symHi32 >> 16u) & 0xFFu] | kBc1LinQlutHi16[symHi32 >> 24u]) << 16u);
    const uint32_t curIdx  = SwarAddMod4(baseIdx, deltaIdx);
    em.idxRing[step & 0xFFu] = curIdx;
    const uint32_t wireIdx = SwarLinearToBc1Wire(curIdx);
    const uint64_t word = static_cast<uint64_t>(colors32) |
                          (static_cast<uint64_t>(wireIdx) << 32u);
    std::memcpy(em.outPtr + static_cast<size_t>(step) * 8u, &word, sizeof(word));
    return true;
}

__forceinline bool EmitStepAvx2(Bc4EmitterState& em, uint32_t step, __m128i vSyms) noexcept {
    const uint64_t sLo = static_cast<uint64_t>(_mm_cvtsi128_si64(vSyms));
    const uint32_t sHi = static_cast<uint32_t>(_mm_extract_epi32(vSyms, 2));
    const uint8_t u0  = static_cast<uint8_t>(sLo);
    const uint8_t u1  = static_cast<uint8_t>(sLo >> 8u);
    const uint8_t epd = static_cast<uint8_t>((static_cast<uint32_t>(u1) + kUnzigU32[u0]) & 0xFFu);
    const Bc4Preset ringVal = em.ring[(step - epd) & 0xFFu];
    const Bc4Preset pr = (epd == 0u) ? Bc4Preset{128u, 128u} : ringVal;
    const uint8_t a0 = static_cast<uint8_t>(pr.a0 + kUnzigU32[(sLo >> 16u) & 0xFFu]);
    const uint8_t a1 = static_cast<uint8_t>(pr.a1 + kUnzigU32[(sLo >> 24u) & 0xFFu]);
    em.ring[step & 0xFFu] = Bc4Preset{a0, a1};
    const uint64_t baseIdx  = (u1 == 0u) ? 0ULL : em.idxRing[(step - u1) & 0xFFu];
    const uint64_t deltaIdx = PackBc4LinPairs(
        kBc4LinQlut[(sLo >> 32u) & 63u], kBc4LinQlut[(sLo >> 40u) & 63u],
        kBc4LinQlut[(sLo >> 48u) & 63u], kBc4LinQlut[(sLo >> 56u) & 63u],
        kBc4LinQlut[sHi          & 63u], kBc4LinQlut[(sHi >> 8u)  & 63u],
        kBc4LinQlut[(sHi >> 16u) & 63u], kBc4LinQlut[(sHi >> 24u) & 63u]);
    const uint64_t curIdx = SwarAddMod8(baseIdx, deltaIdx);
    em.idxRing[step & 0xFFu] = curIdx;
    StoreBc4Block(
        em.outPtr + static_cast<size_t>(step) * 8u,
        a0, a1, SwarLinearToBc4Wire(curIdx));
    return true;
}

__forceinline bool EmitStepAvx2(Bc3EmitterState& em, uint32_t step, __m128i vSyms) noexcept {
    const uint64_t sLo = static_cast<uint64_t>(_mm_cvtsi128_si64(vSyms));
    const uint32_t sHi = static_cast<uint32_t>(_mm_extract_epi32(vSyms, 2));
    if ((step & 1u) == 0u) {
        std::memcpy(em.evenSym, &sLo, 8u);
        std::memcpy(em.evenSym + 8u, &sHi, 4u);
        return true;
    }
    const uint32_t b  = step >> 1u;
    const uint8_t u0  = Interleave4(em.evenSym[0], static_cast<uint8_t>(sLo));
    const uint8_t u1  = Interleave4(em.evenSym[1], static_cast<uint8_t>(sLo >> 8u));
    const uint8_t epd = static_cast<uint8_t>((static_cast<uint32_t>(u1) + kUnzigU32[u0]) & 0xFFu);
    const Bc3Preset ringVal = em.ring[(b - epd) & 0xFFu];
    const Bc3Preset pr = (epd == 0u) ? Bc3Preset{128u, 128u, 0u, 0u, 0u, 0u, 0u, 0u} : ringVal;
    const uint8_t a0 = static_cast<uint8_t>(pr.a0 + kUnzigU32[em.evenSym[2]]);
    const uint8_t a1 = static_cast<uint8_t>(pr.a1 + kUnzigU32[(sLo >> 16u) & 0xFFu]);
    const uint8_t r0 = static_cast<uint8_t>((pr.r0 + kUnzigU32[em.evenSym[7]]) & 31u);
    const uint8_t g0 = static_cast<uint8_t>((pr.g0 + kUnzigU32[em.evenSym[8]]) & 63u);
    const uint8_t b0 = static_cast<uint8_t>((pr.b0 + kUnzigU32[em.evenSym[9]]) & 31u);
    const uint8_t r1 = static_cast<uint8_t>((pr.r1 + kUnzigU32[(sLo >> 56u) & 0xFFu]) & 31u);
    const uint8_t g1 = static_cast<uint8_t>((pr.g1 + kUnzigU32[sHi & 0xFFu]) & 63u);
    const uint8_t b1 = static_cast<uint8_t>((pr.b1 + kUnzigU32[(sHi >> 8u) & 0xFFu]) & 31u);
    em.ring[b & 0xFFu] = Bc3Preset{a0, a1, r0, g0, b0, r1, g1, b1};

    const uint64_t baseAlphaIdx  = (u1 == 0u) ? 0ULL : em.idxAlphaRing[(b - u1) & 0xFFu];
    const uint64_t deltaAlphaIdx = PackBc4LinPairs(
        kBc3AlphaLinQlut[em.evenSym[3] & 63u], kBc3AlphaLinQlut[(sLo >> 24u) & 63u],
        kBc3AlphaLinQlut[em.evenSym[4] & 63u], kBc3AlphaLinQlut[(sLo >> 32u) & 63u],
        kBc3AlphaLinQlut[em.evenSym[5] & 63u], kBc3AlphaLinQlut[(sLo >> 40u) & 63u],
        kBc3AlphaLinQlut[em.evenSym[6] & 63u], kBc3AlphaLinQlut[(sLo >> 48u) & 63u]);
    const uint64_t curAlphaIdx = SwarAddMod8(baseAlphaIdx, deltaAlphaIdx);
    em.idxAlphaRing[b & 0xFFu] = curAlphaIdx;

    const uint32_t baseColorIdx  = (u1 == 0u) ? 0u : em.idxColorRing[(b - u1) & 0xFFu];
    const uint32_t deltaColorIdx =
        static_cast<uint32_t>(kBc3ColorLinQlutLo16[em.evenSym[10]] | kBc3ColorLinQlutHi16[(sHi >> 16u) & 0xFFu]) |
        (static_cast<uint32_t>(kBc3ColorLinQlutLo16[em.evenSym[11]] | kBc3ColorLinQlutHi16[sHi >> 24u]) << 16u);
    const uint32_t curColorIdx  = SwarAddMod4(baseColorIdx, deltaColorIdx);
    em.idxColorRing[b & 0xFFu]  = curColorIdx;
    const uint32_t wireColorIdx = SwarLinearToBc1Wire(curColorIdx);

    uint8_t* dst = em.outPtr + static_cast<size_t>(b) * 16u;
    StoreBc4Block(dst, a0, a1, SwarLinearToBc4Wire(curAlphaIdx));
    const uint32_t c0 = (static_cast<uint32_t>(r0) << 11u) | (static_cast<uint32_t>(g0) << 5u) | static_cast<uint32_t>(b0);
    const uint32_t c1 = (static_cast<uint32_t>(r1) << 11u) | (static_cast<uint32_t>(g1) << 5u) | static_cast<uint32_t>(b1);
    const uint64_t colorWord = static_cast<uint64_t>(c0) |
                               (static_cast<uint64_t>(c1) << 16u) |
                               (static_cast<uint64_t>(wireColorIdx) << 32u);
    std::memcpy(dst + 8u, &colorWord, sizeof(colorWord));
    return true;
}

__forceinline bool EmitStepAvx2(Bc5EmitterState& em, uint32_t step, __m128i vSyms) noexcept {
    const uint64_t sLo = static_cast<uint64_t>(_mm_cvtsi128_si64(vSyms));
    const uint32_t sHi = static_cast<uint32_t>(_mm_extract_epi32(vSyms, 2));
    if ((step & 1u) == 0u) {
        std::memcpy(em.evenSym, &sLo, 8u);
        std::memcpy(em.evenSym + 8u, &sHi, 4u);
        return true;
    }
    const uint32_t b  = step >> 1u;
    const uint8_t u0  = Interleave4(em.evenSym[0], static_cast<uint8_t>(sLo));
    const uint8_t u1  = Interleave4(em.evenSym[1], static_cast<uint8_t>(sLo >> 8u));
    const uint8_t epd = static_cast<uint8_t>((static_cast<uint32_t>(u1) + kUnzigU32[u0]) & 0xFFu);
    const Bc5Preset ringVal = em.ring[(b - epd) & 0xFFu];
    const Bc5Preset pr = (epd == 0u) ? Bc5Preset{128u, 128u, 128u, 128u} : ringVal;
    const uint8_t r0 = static_cast<uint8_t>(pr.r0 + kUnzigU32[em.evenSym[2]]);
    const uint8_t r1 = static_cast<uint8_t>(pr.r1 + kUnzigU32[(sLo >> 16u) & 0xFFu]);
    const uint8_t g0 = static_cast<uint8_t>(pr.g0 + kUnzigU32[em.evenSym[3]]);
    const uint8_t g1 = static_cast<uint8_t>(pr.g1 + kUnzigU32[(sLo >> 24u) & 0xFFu]);
    em.ring[b & 0xFFu] = Bc5Preset{r0, r1, g0, g1};

    const uint64_t baseIdx0  = (u1 == 0u) ? 0ULL : em.idx0Ring[(b - u1) & 0xFFu];
    const uint64_t deltaIdx0 = PackBc4LinPairs(
        kBc5LinQlut[em.evenSym[4] & 63u], kBc5LinQlut[(sLo >> 32u) & 63u],
        kBc5LinQlut[em.evenSym[5] & 63u], kBc5LinQlut[(sLo >> 40u) & 63u],
        kBc5LinQlut[em.evenSym[6] & 63u], kBc5LinQlut[(sLo >> 48u) & 63u],
        kBc5LinQlut[em.evenSym[7] & 63u], kBc5LinQlut[(sLo >> 56u) & 63u]);
    const uint64_t curIdx0 = SwarAddMod8(baseIdx0, deltaIdx0);
    em.idx0Ring[b & 0xFFu] = curIdx0;

    const uint64_t baseIdx1  = (u1 == 0u) ? 0ULL : em.idx1Ring[(b - u1) & 0xFFu];
    const uint64_t deltaIdx1 = PackBc4LinPairs(
        kBc5LinQlut[em.evenSym[8]  & 63u], kBc5LinQlut[sHi          & 63u],
        kBc5LinQlut[em.evenSym[9]  & 63u], kBc5LinQlut[(sHi >> 8u)  & 63u],
        kBc5LinQlut[em.evenSym[10] & 63u], kBc5LinQlut[(sHi >> 16u) & 63u],
        kBc5LinQlut[em.evenSym[11] & 63u], kBc5LinQlut[(sHi >> 24u) & 63u]);
    const uint64_t curIdx1 = SwarAddMod8(baseIdx1, deltaIdx1);
    em.idx1Ring[b & 0xFFu] = curIdx1;

    uint8_t* dst = em.outPtr + static_cast<size_t>(b) * 16u;
    StoreBc4Block(dst,      r0, r1, SwarLinearToBc4Wire(curIdx0));
    StoreBc4Block(dst + 8u, g0, g1, SwarLinearToBc4Wire(curIdx1));
    return true;
}

__forceinline bool EmitStepAvx2(Bc6HEmitterState& em, uint32_t step, __m128i vSyms) noexcept {
    alignas(16) uint8_t tmp[16];
    _mm_store_si128(reinterpret_cast<__m128i*>(tmp), vSyms);
    return EmitStep(em, step, tmp);
}

__forceinline bool EmitStepAvx2(Bc7EmitterState& em, uint32_t step, __m128i vSyms) noexcept {
    alignas(16) uint8_t tmp[16];
    _mm_store_si128(reinterpret_cast<__m128i*>(tmp), vSyms);
    return EmitStep(em, step, tmp);
}

template <uint32_t kNumChannels>
__forceinline void ScatterFifoRefill(
    uint32_t maskLo,
    uint32_t maskHi,
    bool checkRemZero,
    const uint8_t* raw,
    size_t& curPos,
    __m128i& vFbLoBytes,
    __m128i& vFbHiBytes,
    uint32_t& fifoNonEmptyMask,
    uint32_t& remZeroMask,
    uint32_t& nonZeroRemMask,
    uint32_t rem[16],
    __m256i vZero,
    __m256i vBitMask0_7) noexcept {
    if (maskLo != 0u) {
        const __m128i vNew  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(raw + curPos));
        const __m128i vShuf = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(kScatterTbl.shuf[maskLo]));
        vFbLoBytes = _mm_blendv_epi8(_mm_shuffle_epi8(vNew, vShuf), vFbLoBytes, vShuf);
        curPos += static_cast<size_t>(kScatterTbl.popcnt[maskLo]);
        fifoNonEmptyMask |= maskLo;
        const __m256i vDec = _mm256_cmpeq_epi32(
            _mm256_and_si256(_mm256_set1_epi32(static_cast<int>(maskLo)), vBitMask0_7),
            vBitMask0_7);
        const __m256i vNewRem = _mm256_add_epi32(
            _mm256_load_si256(reinterpret_cast<const __m256i*>(rem)), vDec);
        _mm256_store_si256(reinterpret_cast<__m256i*>(rem), vNewRem);
        if (checkRemZero) {
            const uint32_t zLo = static_cast<uint32_t>(
                _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(vNewRem, vZero)))) & maskLo;
            if (zLo != 0u) {
                remZeroMask |= zLo;
                nonZeroRemMask &= ~zLo;
            }
        }
    }
    if (maskHi != 0u) {
        const __m128i vNew  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(raw + curPos));
        const __m128i vShuf = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(kScatterTbl.shuf[maskHi]));
        vFbHiBytes = _mm_blendv_epi8(_mm_shuffle_epi8(vNew, vShuf), vFbHiBytes, vShuf);
        curPos += static_cast<size_t>(kScatterTbl.popcnt[maskHi]);
        fifoNonEmptyMask |= (maskHi << 8u);
        if constexpr (kNumChannels == 16u) {
            const __m256i vDec = _mm256_cmpeq_epi32(
                _mm256_and_si256(_mm256_set1_epi32(static_cast<int>(maskHi)), vBitMask0_7),
                vBitMask0_7);
            const __m256i vNewRem = _mm256_add_epi32(
                _mm256_load_si256(reinterpret_cast<const __m256i*>(rem + 8)), vDec);
            _mm256_store_si256(reinterpret_cast<__m256i*>(rem + 8), vNewRem);
            if (checkRemZero) {
                const uint32_t zHi = (static_cast<uint32_t>(
                    _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(vNewRem, vZero)))) & maskHi) << 8u;
                if (zHi != 0u) {
                    remZeroMask |= zHi;
                    nonZeroRemMask &= ~zHi;
                }
            }
        } else {
            const __m128i vBitMask0_3 = _mm256_castsi256_si128(vBitMask0_7);
            const __m128i vDec = _mm_cmpeq_epi32(
                _mm_and_si128(_mm_set1_epi32(static_cast<int>(maskHi)), vBitMask0_3),
                vBitMask0_3);
            const __m128i vNewRem = _mm_add_epi32(
                _mm_load_si128(reinterpret_cast<const __m128i*>(rem + 8)), vDec);
            _mm_store_si128(reinterpret_cast<__m128i*>(rem + 8), vNewRem);
            if (checkRemZero) {
                const uint32_t zHi = (static_cast<uint32_t>(
                    _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(vNewRem, _mm256_castsi256_si128(vZero))))) & maskHi) << 8u;
                if (zHi != 0u) {
                    remZeroMask |= zHi;
                    nonZeroRemMask &= ~zHi;
                }
            }
        }
    }
}

template <uint32_t kNumChannels, uint32_t kKnotIdx>
__forceinline void AccumKnotStep(
    const SimdChunkTables& stbl,
    __m256i vrBias,
    __m256i& negK,
    __m256i& vBase,
    __m256i& vFreq,
    __m256i& vRcpLo,
    __m256i& vRcpHi256,
    __m128i& vRcpHi128) noexcept {
    constexpr uint32_t kNextK = kKnotIdx + 1u;
    const __m256i cmp = _mm256_cmpgt_epi16(vrBias, _mm256_load_si256(reinterpret_cast<const __m256i*>(stbl.knotBiased[kKnotIdx])));
    negK  = _mm256_add_epi16(negK, cmp);
    vBase = _mm256_xor_si256(vBase, _mm256_and_si256(cmp, _mm256_load_si256(reinterpret_cast<const __m256i*>(stbl.baseXor[kNextK]))));
    vFreq = _mm256_xor_si256(vFreq, _mm256_and_si256(cmp, _mm256_load_si256(reinterpret_cast<const __m256i*>(stbl.freqXor[kNextK]))));
    const __m256i cmpLo32 = _mm256_unpacklo_epi16(cmp, cmp);
    vRcpLo = _mm256_xor_si256(vRcpLo, _mm256_and_si256(cmpLo32, _mm256_load_si256(reinterpret_cast<const __m256i*>(stbl.rcp31LoXor[kNextK]))));
    if constexpr (kNumChannels == 16u) {
        const __m256i cmpHi32 = _mm256_unpackhi_epi16(cmp, cmp);
        vRcpHi256 = _mm256_xor_si256(vRcpHi256, _mm256_and_si256(cmpHi32, _mm256_load_si256(reinterpret_cast<const __m256i*>(stbl.rcp31HiXor[kNextK]))));
    } else {
        const __m128i cmpLo128 = _mm256_castsi256_si128(cmp);
        const __m128i cmpHi32 = _mm_unpackhi_epi16(cmpLo128, cmpLo128);
        vRcpHi128 = _mm_xor_si128(vRcpHi128, _mm_and_si128(cmpHi32, _mm_load_si128(reinterpret_cast<const __m128i*>(stbl.rcp31HiXor[kNextK]))));
    }
}

// Steady-state AVX2 burst decoder compiled with /arch:AVX2.
// Zero [&]-captured lambdas on hot locals so MSVC keeps xLo/xHi/vFreq/vFb/curPos
// strictly in registers with zero stack spill/reload traffic per step.
template <uint32_t kNumChannels, typename Emitter>
BurstStatus RunFastBurstAvx2Impl(
    StreamHotState& hs,
    ChannelRhState rhs[kNumChannels],
    const uint8_t bw[kNumChannels],
    const uint8_t* raw,
    size_t& pos,
    uint32_t& blk,
    uint32_t burst,
    uint32_t remZeroMask,
    uint8_t outStepSyms[16],
    uint32_t& outEbMask,
    uint32_t& outRemZeroEvent,
    Emitter& emitter) noexcept {
    constexpr uint32_t kAllChMask = (1u << kNumChannels) - 1u;
    constexpr uint32_t kActiveByteMask = (kNumChannels == 12u) ? 0x00FFFFFFu : 0xFFFFFFFFu;
    uint32_t nonZeroRemMask = kAllChMask & ~remZeroMask;

    const __m256i vZero       = _mm256_setzero_si256();
    const __m256i vMask16     = _mm256_set1_epi32(0xFFFF);
    const __m256i vBias16     = _mm256_set1_epi16(static_cast<short>(0x8000));
    const __m256i vBitMask0_7 = _mm256_setr_epi32(1, 2, 4, 8, 16, 32, 64, 128);
    const __m128i vSymBase128 = _mm_setr_epi8(
        0, 1, 2, 4, 8, 16, 32, 64, static_cast<char>(128), 0, 0, 0, 0, 0, 0, 0);

    __m128i vFbLoBytes{};
    __m128i vFbHiBytes{};
    {
        uint64_t initLo = 0ULL;
        uint64_t initHi = 0ULL;
        for (uint32_t c = 0u; c < 8u; ++c) {
            initLo |= static_cast<uint64_t>(hs.fifoBytes[c] & 0xFFu) << (c * 8u);
        }
        for (uint32_t c = 8u; c < kNumChannels; ++c) {
            initHi |= static_cast<uint64_t>(hs.fifoBytes[c] & 0xFFu) << ((c - 8u) * 8u);
        }
        vFbLoBytes = _mm_cvtsi64_si128(static_cast<long long>(initLo));
        vFbHiBytes = _mm_cvtsi64_si128(static_cast<long long>(initHi));
    }

    __m256i xLo = _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.state));
    __m256i xHi256{};
    __m128i xHi128{};
    if constexpr (kNumChannels == 16u) {
        xHi256 = _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.state + 8));
    } else {
        xHi128 = _mm_load_si128(reinterpret_cast<const __m128i*>(hs.state + 8));
    }

    uint32_t curBlk = blk;
    size_t curPos = pos;
    uint32_t fifoNonEmptyMask = hs.fifoNonEmptyMask;
    uint32_t ltLMask = hs.ltLMask;
    bool prevP2Urg = hs.prevP2Urg;
    uint32_t prevP2UChMask = hs.prevP2UChMask;
    uint32_t maxEff = hs.stbl.maxEff;
    uint32_t minRemSafe = ComputeMinRemSafe(hs.rem, nonZeroRemMask);
    BurstStatus exitStatus = BurstStatus::Ok;

    for (uint32_t stepIdx = 0u; stepIdx < burst; ++stepIdx) {
        const uint32_t origEbMask = nonZeroRemMask & ~fifoNonEmptyMask;
        uint32_t needP1Mask = origEbMask;

        // 1. Extract low 16-bit r in vpackusdw order [0..3, 8..11 | 4..7, 12..15] (zero vpermq).
        const __m256i rLo32 = _mm256_and_si256(xLo, vMask16);
        __m256i rHi32{};
        if constexpr (kNumChannels == 16u) {
            rHi32 = _mm256_and_si256(xHi256, vMask16);
        } else {
            rHi32 = _mm256_castsi128_si256(_mm_and_si128(xHi128, _mm256_castsi256_si128(vMask16)));
        }

        const __m256i vr = _mm256_packus_epi32(rLo32, rHi32);
        const uint32_t zeroMask = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi16(vr, vZero)));
        if ((zeroMask & kActiveByteMask) != 0u) {
            exitStatus = BurstStatus::DecFailed;
            goto exit_flush;
        }

        // 2. Single-accumulator L1D-resident 16-lane XOR-telescoping bucket search.
        const __m256i vrBias = _mm256_xor_si256(vr, vBias16);
        const __m256i c0     = _mm256_cmpgt_epi16(vrBias, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.knotBiased[0])));
        __m256i negK         = c0;
        __m256i vBase        = _mm256_xor_si256(_mm256_set1_epi16(1), _mm256_and_si256(c0, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.baseXor[1]))));
        __m256i vFreq        = _mm256_xor_si256(_mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.freqXor[0])),
                                                _mm256_and_si256(c0, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.freqXor[1]))));
        __m256i vRcpLo       = vZero;
        __m256i vRcpHi256    = vZero;
        __m128i vRcpHi128    = _mm_setzero_si128();

        if (maxEff >= 8u) {
            // Balanced 3-level binary XOR/add tree reduces knot accumulation latency from 7 cycles to 3.
            const __m256i c1 = _mm256_cmpgt_epi16(vrBias, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.knotBiased[1])));
            const __m256i c2 = _mm256_cmpgt_epi16(vrBias, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.knotBiased[2])));
            const __m256i c3 = _mm256_cmpgt_epi16(vrBias, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.knotBiased[3])));
            const __m256i c4 = _mm256_cmpgt_epi16(vrBias, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.knotBiased[4])));
            const __m256i c5 = _mm256_cmpgt_epi16(vrBias, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.knotBiased[5])));
            const __m256i c6 = _mm256_cmpgt_epi16(vrBias, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.knotBiased[6])));
            const __m256i c7 = _mm256_cmpgt_epi16(vrBias, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.knotBiased[7])));

            negK = _mm256_add_epi16(
                _mm256_add_epi16(_mm256_add_epi16(negK, c1), _mm256_add_epi16(c2, c3)),
                _mm256_add_epi16(_mm256_add_epi16(c4, c5), _mm256_add_epi16(c6, c7)));

            const __m256i b01 = _mm256_xor_si256(vBase, _mm256_and_si256(c1, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.baseXor[2]))));
            const __m256i b23 = _mm256_xor_si256(
                _mm256_and_si256(c2, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.baseXor[3]))),
                _mm256_and_si256(c3, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.baseXor[4]))));
            const __m256i b45 = _mm256_xor_si256(
                _mm256_and_si256(c4, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.baseXor[5]))),
                _mm256_and_si256(c5, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.baseXor[6]))));
            const __m256i b67 = _mm256_xor_si256(
                _mm256_and_si256(c6, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.baseXor[7]))),
                _mm256_and_si256(c7, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.baseXor[8]))));
            vBase = _mm256_xor_si256(_mm256_xor_si256(b01, b23), _mm256_xor_si256(b45, b67));

            const __m256i f01 = _mm256_xor_si256(vFreq, _mm256_and_si256(c1, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.freqXor[2]))));
            const __m256i f23 = _mm256_xor_si256(
                _mm256_and_si256(c2, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.freqXor[3]))),
                _mm256_and_si256(c3, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.freqXor[4]))));
            const __m256i f45 = _mm256_xor_si256(
                _mm256_and_si256(c4, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.freqXor[5]))),
                _mm256_and_si256(c5, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.freqXor[6]))));
            const __m256i f67 = _mm256_xor_si256(
                _mm256_and_si256(c6, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.freqXor[7]))),
                _mm256_and_si256(c7, _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.freqXor[8]))));
            vFreq = _mm256_xor_si256(_mm256_xor_si256(f01, f23), _mm256_xor_si256(f45, f67));

            const __m256i r12 = _mm256_xor_si256(
                _mm256_and_si256(_mm256_unpacklo_epi16(c1, c1), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31LoXor[2]))),
                _mm256_and_si256(_mm256_unpacklo_epi16(c2, c2), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31LoXor[3]))));
            const __m256i r34 = _mm256_xor_si256(
                _mm256_and_si256(_mm256_unpacklo_epi16(c3, c3), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31LoXor[4]))),
                _mm256_and_si256(_mm256_unpacklo_epi16(c4, c4), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31LoXor[5]))));
            const __m256i r56 = _mm256_xor_si256(
                _mm256_and_si256(_mm256_unpacklo_epi16(c5, c5), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31LoXor[6]))),
                _mm256_and_si256(_mm256_unpacklo_epi16(c6, c6), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31LoXor[7]))));
            const __m256i r7 = _mm256_and_si256(_mm256_unpacklo_epi16(c7, c7), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31LoXor[8])));
            vRcpLo = _mm256_xor_si256(_mm256_xor_si256(r12, r34), _mm256_xor_si256(r56, r7));

            if constexpr (kNumChannels == 16u) {
                const __m256i h12 = _mm256_xor_si256(
                    _mm256_and_si256(_mm256_unpackhi_epi16(c1, c1), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31HiXor[2]))),
                    _mm256_and_si256(_mm256_unpackhi_epi16(c2, c2), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31HiXor[3]))));
                const __m256i h34 = _mm256_xor_si256(
                    _mm256_and_si256(_mm256_unpackhi_epi16(c3, c3), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31HiXor[4]))),
                    _mm256_and_si256(_mm256_unpackhi_epi16(c4, c4), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31HiXor[5]))));
                const __m256i h56 = _mm256_xor_si256(
                    _mm256_and_si256(_mm256_unpackhi_epi16(c5, c5), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31HiXor[6]))),
                    _mm256_and_si256(_mm256_unpackhi_epi16(c6, c6), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31HiXor[7]))));
                const __m256i h7 = _mm256_and_si256(_mm256_unpackhi_epi16(c7, c7), _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.stbl.rcp31HiXor[8])));
                vRcpHi256 = _mm256_xor_si256(_mm256_xor_si256(h12, h34), _mm256_xor_si256(h56, h7));
            } else {
                const __m128i l1 = _mm256_castsi256_si128(c1);
                const __m128i l2 = _mm256_castsi256_si128(c2);
                const __m128i l3 = _mm256_castsi256_si128(c3);
                const __m128i l4 = _mm256_castsi256_si128(c4);
                const __m128i l5 = _mm256_castsi256_si128(c5);
                const __m128i l6 = _mm256_castsi256_si128(c6);
                const __m128i l7 = _mm256_castsi256_si128(c7);
                const __m128i h12 = _mm_xor_si128(
                    _mm_and_si128(_mm_unpackhi_epi16(l1, l1), _mm_load_si128(reinterpret_cast<const __m128i*>(hs.stbl.rcp31HiXor[2]))),
                    _mm_and_si128(_mm_unpackhi_epi16(l2, l2), _mm_load_si128(reinterpret_cast<const __m128i*>(hs.stbl.rcp31HiXor[3]))));
                const __m128i h34 = _mm_xor_si128(
                    _mm_and_si128(_mm_unpackhi_epi16(l3, l3), _mm_load_si128(reinterpret_cast<const __m128i*>(hs.stbl.rcp31HiXor[4]))),
                    _mm_and_si128(_mm_unpackhi_epi16(l4, l4), _mm_load_si128(reinterpret_cast<const __m128i*>(hs.stbl.rcp31HiXor[5]))));
                const __m128i h56 = _mm_xor_si128(
                    _mm_and_si128(_mm_unpackhi_epi16(l5, l5), _mm_load_si128(reinterpret_cast<const __m128i*>(hs.stbl.rcp31HiXor[6]))),
                    _mm_and_si128(_mm_unpackhi_epi16(l6, l6), _mm_load_si128(reinterpret_cast<const __m128i*>(hs.stbl.rcp31HiXor[7]))));
                const __m128i h7 = _mm_and_si128(_mm_unpackhi_epi16(l7, l7), _mm_load_si128(reinterpret_cast<const __m128i*>(hs.stbl.rcp31HiXor[8])));
                vRcpHi128 = _mm_xor_si128(_mm_xor_si128(h12, h34), _mm_xor_si128(h56, h7));
            }
        } else if (maxEff > 1u) {
            AccumKnotStep<kNumChannels, 1u>(hs.stbl, vrBias, negK, vBase, vFreq, vRcpLo, vRcpHi256, vRcpHi128);
            if (maxEff > 2u) {
                AccumKnotStep<kNumChannels, 2u>(hs.stbl, vrBias, negK, vBase, vFreq, vRcpLo, vRcpHi256, vRcpHi128);
                if (maxEff > 3u) {
                    AccumKnotStep<kNumChannels, 3u>(hs.stbl, vrBias, negK, vBase, vFreq, vRcpLo, vRcpHi256, vRcpHi128);
                    if (maxEff > 4u) {
                        AccumKnotStep<kNumChannels, 4u>(hs.stbl, vrBias, negK, vBase, vFreq, vRcpLo, vRcpHi256, vRcpHi128);
                        if (maxEff > 5u) {
                            AccumKnotStep<kNumChannels, 5u>(hs.stbl, vrBias, negK, vBase, vFreq, vRcpLo, vRcpHi256, vRcpHi128);
                            if (maxEff > 6u) {
                                AccumKnotStep<kNumChannels, 6u>(hs.stbl, vrBias, negK, vBase, vFreq, vRcpLo, vRcpHi256, vRcpHi128);
                            }
                        }
                    }
                }
            }
        }

        const __m256i vk = _mm256_sub_epi16(vZero, negK);

        // 3. Compute symBase[k] for all 16 channels via VPSHUFB + 1-cycle unpermute to [0..15].
        const __m128i vk8 = _mm_packus_epi16(_mm256_castsi256_si128(vk), _mm256_extracti128_si256(vk, 1));
        const __m128i vSymBase8 = _mm_shuffle_epi32(_mm_shuffle_epi8(vSymBase128, vk8), 0xD8);

        // 4. Latency-overlapped rANS update + single-byte FIFO pop for channels 0..7.
        //    MulLo32(freq, x>>16) + off runs in parallel with MulHi31(off, rcp31);
        //    j*freq < 65536 so 1-uop vpmullw computes exact 32-bit j*freq in 5 cycles.
        const __m256i baseLo32 = _mm256_unpacklo_epi16(vBase, vZero);
        const __m256i freqLo32 = _mm256_unpacklo_epi16(vFreq, vZero);
        const __m256i offLo32  = _mm256_sub_epi32(_mm256_and_si256(xLo, vMask16), baseLo32);
        const __m256i jLo32    = MulHi31_8x32(offLo32, vRcpLo);
        const __m256i hiTermLo = _mm256_add_epi32(MulLo32_8x32(freqLo32, _mm256_srli_epi32(xLo, 16)), offLo32);
        xLo                    = _mm256_sub_epi32(hiTermLo, _mm256_mullo_epi16(freqLo32, jLo32));

        const bool allFifoFull  = (fifoNonEmptyMask == kAllChMask);
        const __m256i vFbLo     = _mm256_cvtepu8_epi32(vFbLoBytes);
        __m256i ltLo            = _mm256_cmpeq_epi32(_mm256_srli_epi32(xLo, 24), vZero);
        __m256i popLo           = ltLo;
        if (!allFifoFull) {
            const __m256i hasFifoLo = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_set1_epi32(static_cast<int>(fifoNonEmptyMask)), vBitMask0_7), vBitMask0_7);
            popLo = _mm256_and_si256(ltLo, hasFifoLo);
        }
        xLo                     = _mm256_blendv_epi8(xLo, _mm256_or_si256(_mm256_slli_epi32(xLo, 8), vFbLo), popLo);
        ltLo                    = _mm256_cmpeq_epi32(_mm256_srli_epi32(xLo, 24), vZero);
        const uint32_t popMaskLo = static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(popLo)));
        const uint32_t ltMaskLo  = static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(ltLo)));

        // 5. Single-multiply rANS update + single-byte FIFO pop for channels 8..15 or 8..11.
        uint32_t popMaskHi = 0u;
        uint32_t ltMaskHi = 0u;
        __m128i jHi16{};
        __m256i popHi256 = vZero;
        __m128i popHi128 = _mm_setzero_si128();
        if constexpr (kNumChannels == 16u) {
            const __m256i baseHi32 = _mm256_unpackhi_epi16(vBase, vZero);
            const __m256i freqHi32 = _mm256_unpackhi_epi16(vFreq, vZero);
            const __m256i offHi32  = _mm256_sub_epi32(_mm256_and_si256(xHi256, vMask16), baseHi32);
            const __m256i jHi32    = MulHi31_8x32(offHi32, vRcpHi256);
            const __m256i hiTermHi = _mm256_add_epi32(MulLo32_8x32(freqHi32, _mm256_srli_epi32(xHi256, 16)), offHi32);
            xHi256                 = _mm256_sub_epi32(hiTermHi, _mm256_mullo_epi16(freqHi32, jHi32));

            const __m256i vFbHi     = _mm256_cvtepu8_epi32(vFbHiBytes);
            __m256i ltHi            = _mm256_cmpeq_epi32(_mm256_srli_epi32(xHi256, 24), vZero);
            popHi256                = ltHi;
            if (!allFifoFull) {
                const __m256i hasFifoHi = _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_set1_epi32(static_cast<int>(fifoNonEmptyMask >> 8u)), vBitMask0_7), vBitMask0_7);
                popHi256 = _mm256_and_si256(ltHi, hasFifoHi);
            }
            xHi256                  = _mm256_blendv_epi8(xHi256, _mm256_or_si256(_mm256_slli_epi32(xHi256, 8), vFbHi), popHi256);
            ltHi                    = _mm256_cmpeq_epi32(_mm256_srli_epi32(xHi256, 24), vZero);
            popMaskHi = static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(popHi256)));
            ltMaskHi  = static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(ltHi)));
            jHi16 = _mm_packus_epi32(_mm256_castsi256_si128(jHi32), _mm256_extracti128_si256(jHi32, 1));
        } else {
            const __m128i vZero128    = _mm256_castsi256_si128(vZero);
            const __m128i vBitMask0_3 = _mm256_castsi256_si128(vBitMask0_7);
            const __m128i baseHi128   = _mm_unpackhi_epi16(_mm256_castsi256_si128(vBase), vZero128);
            const __m128i freqHi128   = _mm_unpackhi_epi16(_mm256_castsi256_si128(vFreq), vZero128);
            const __m128i offHi128    = _mm_sub_epi32(_mm_and_si128(xHi128, _mm256_castsi256_si128(vMask16)), baseHi128);
            const __m128i jHi128      = MulHi31_4x32(offHi128, vRcpHi128);
            const __m128i hiTermHi    = _mm_add_epi32(MulLo32_4x32(freqHi128, _mm_srli_epi32(xHi128, 16)), offHi128);
            xHi128                    = _mm_sub_epi32(hiTermHi, _mm_mullo_epi16(freqHi128, jHi128));

            const __m128i vFbHi     = _mm_cvtepu8_epi32(vFbHiBytes);
            __m128i ltHi            = _mm_cmpeq_epi32(_mm_srli_epi32(xHi128, 24), vZero128);
            popHi128                = ltHi;
            if (!allFifoFull) {
                const __m128i hasFifoHi = _mm_cmpeq_epi32(_mm_and_si128(_mm_set1_epi32(static_cast<int>(fifoNonEmptyMask >> 8u)), vBitMask0_3), vBitMask0_3);
                popHi128 = _mm_and_si128(ltHi, hasFifoHi);
            }
            xHi128                  = _mm_blendv_epi8(xHi128, _mm_or_si128(_mm_slli_epi32(xHi128, 8), vFbHi), popHi128);
            ltHi                    = _mm_cmpeq_epi32(_mm_srli_epi32(xHi128, 24), vZero128);
            popMaskHi = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(popHi128)));
            ltMaskHi  = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(ltHi)));
            jHi16 = _mm_packus_epi32(jHi128, vZero128);
        }

        const __m128i jLo16 = _mm_packus_epi32(_mm256_castsi256_si128(jLo32), _mm256_extracti128_si256(jLo32, 1));
        const __m128i vj8   = _mm_packus_epi16(jLo16, jHi16);
        const __m128i vSyms = _mm_add_epi8(vSymBase8, vj8);

        fifoNonEmptyMask &= ~((popMaskLo | (popMaskHi << 8u)) & kAllChMask);
        ltLMask = (ltMaskLo | (ltMaskHi << 8u)) & kAllChMask;

        // Rare event (<0.05%): a rem==0 channel finished its substream or needs zero-suppression.
        if (remZeroMask != 0u) {
            const __m256i vRansL = _mm256_set1_epi32(static_cast<int>(kRansL));
            const uint32_t eqLMaskLo = static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(xLo, vRansL))));
            uint32_t eqLMaskHi = 0u;
            if constexpr (kNumChannels == 16u) {
                eqLMaskHi = static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(xHi256, vRansL))));
            } else {
                eqLMaskHi = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(xHi128, _mm256_castsi256_si128(vRansL)))));
            }
            const uint32_t eqLMask = (eqLMaskLo | (eqLMaskHi << 8u)) & kAllChMask;
            const uint32_t remZeroEvent = (ltLMask | (eqLMask & ~fifoNonEmptyMask)) & remZeroMask;
            if (remZeroEvent != 0u) {
                _mm256_store_si256(reinterpret_cast<__m256i*>(hs.blkFs), _mm256_permute4x64_epi64(vFreq, 0xD8));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(outStepSyms), vSyms);
                outEbMask       = origEbMask;
                outRemZeroEvent = remZeroEvent;
                exitStatus = BurstStatus::StepChDoneNeedSlowTail;
                goto exit_flush;
            }
        }

        if (ltLMask == 0u) {
            const bool checkRemZero = (minRemSafe == 0u);
            if (!checkRemZero) {
                --minRemSafe;
            }

            // Refill FIFOs before EmitStepAvx2 so popLo/popHi die immediately without
            // spilling across EmitStepAvx2 (EmitterFailed aborts chunk decode immediately).
            const uint32_t kLoCnt = static_cast<uint32_t>(kScatterTbl.popcnt[popMaskLo]);
            const uint32_t kHiCnt = static_cast<uint32_t>(kScatterTbl.popcnt[popMaskHi]);
            if (allFifoFull && !checkRemZero && remZeroMask == 0u && (kLoCnt + kHiCnt) <= kFetchSlots) {
                if (popMaskLo != 0u) {
                    const __m128i vNew  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(raw + curPos));
                    const __m128i vShuf = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(kScatterTbl.shuf[popMaskLo]));
                    vFbLoBytes = _mm_blendv_epi8(_mm_shuffle_epi8(vNew, vShuf), vFbLoBytes, vShuf);
                    curPos += static_cast<size_t>(kLoCnt);
                    _mm256_store_si256(
                        reinterpret_cast<__m256i*>(hs.rem),
                        _mm256_add_epi32(_mm256_load_si256(reinterpret_cast<const __m256i*>(hs.rem)), popLo));
                }
                if (popMaskHi != 0u) {
                    const __m128i vNew  = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(raw + curPos));
                    const __m128i vShuf = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(kScatterTbl.shuf[popMaskHi]));
                    vFbHiBytes = _mm_blendv_epi8(_mm_shuffle_epi8(vNew, vShuf), vFbHiBytes, vShuf);
                    curPos += static_cast<size_t>(kHiCnt);
                    if constexpr (kNumChannels == 16u) {
                        _mm256_store_si256(
                            reinterpret_cast<__m256i*>(hs.rem + 8),
                            _mm256_add_epi32(_mm256_load_si256(reinterpret_cast<const __m256i*>(hs.rem + 8)), popHi256));
                    } else {
                        _mm_store_si128(
                            reinterpret_cast<__m128i*>(hs.rem + 8),
                            _mm_add_epi32(_mm_load_si128(reinterpret_cast<const __m128i*>(hs.rem + 8)), popHi128));
                    }
                }
                fifoNonEmptyMask = kAllChMask;
            } else {
                if (!allFifoFull && needP1Mask != 0u) {
                    ScatterFifoRefill<kNumChannels>(
                        needP1Mask & 0xFFu, needP1Mask >> 8u, checkRemZero,
                        raw, curPos, vFbLoBytes, vFbHiBytes,
                        fifoNonEmptyMask, remZeroMask, nonZeroRemMask, hs.rem, vZero, vBitMask0_7);
                }
                const uint32_t p2Mask = (~fifoNonEmptyMask) & nonZeroRemMask;
                if (p2Mask != 0u) {
                    const uint32_t p2Lo = p2Mask & 0xFFu;
                    const uint32_t p2HiRaw = p2Mask >> 8u;
                    const uint32_t remSlots = kFetchSlots - static_cast<uint32_t>(kScatterTbl.popcnt[p2Lo]);
                    const uint32_t p2Hi = (p2HiRaw != 0u) ? static_cast<uint32_t>(kScatterTbl.truncHi[remSlots][p2HiRaw]) : 0u;
                    ScatterFifoRefill<kNumChannels>(
                        p2Lo, p2Hi, checkRemZero,
                        raw, curPos, vFbLoBytes, vFbHiBytes,
                        fifoNonEmptyMask, remZeroMask, nonZeroRemMask, hs.rem, vZero, vBitMask0_7);
                }
            }

            if (!EmitStepAvx2(emitter, curBlk - 1u, vSyms)) {
                exitStatus = BurstStatus::EmitterFailed;
                goto exit_flush;
            }

            if (checkRemZero) {
                minRemSafe = ComputeMinRemSafe(hs.rem, nonZeroRemMask);
            }
            prevP2Urg     = false;
            prevP2UChMask = 0u;
            ++curBlk;
        } else {
            // Stalled-renorm path: only spill/reload the half (Lo 0..7 or Hi 8..15) that actually has ltLMask bits.
            uint64_t fbLo64 = static_cast<uint64_t>(_mm_cvtsi128_si64(vFbLoBytes));
            uint64_t fbHi64 = static_cast<uint64_t>(_mm_cvtsi128_si64(vFbHiBytes));
            const bool touchLo = (ltLMask & 0x00FFu) != 0u;
            const bool touchHi = (ltLMask & 0xFF00u) != 0u;
            if (touchLo) {
                _mm256_store_si256(reinterpret_cast<__m256i*>(hs.state), xLo);
            }
            if (touchHi) {
                if constexpr (kNumChannels == 16u) {
                    _mm256_store_si256(reinterpret_cast<__m256i*>(hs.state + 8), xHi256);
                } else {
                    _mm_store_si128(reinterpret_cast<__m128i*>(hs.state + 8), xHi128);
                }
            }

            bool pullFailed = false;
            if (needP1Mask != 0u || prevP2Urg) {
                for (;;) {
                    uint32_t p1Mask = hs.inRhMask | needP1Mask | (ltLMask & nonZeroRemMask);
                    if (p1Mask == 0u) {
                        break;
                    }
                    uint32_t served = 0u;
                    do {
                        const uint32_t c = Ctz32(p1Mask);
                        const uint32_t bit = 1u << c;
                        p1Mask &= (p1Mask - 1u);
                        const uint8_t v = raw[curPos++];
                        if ((hs.inRhMask & bit) != 0u) {
                            if (!PullReheadByte(hs, rhs[c], bw[c], c, v)) {
                                pullFailed = true;
                                break;
                            }
                            maxEff = hs.stbl.maxEff;
                        } else {
                            const uint32_t rRem = --hs.rem[c];
                            if ((ltLMask & bit) != 0u) {
                                uint32_t x = hs.state[c];
                                x = (x << 8u) | static_cast<uint32_t>(v);
                                if (rRem == 0u) {
                                    remZeroMask |= bit;
                                    nonZeroRemMask &= ~bit;
                                    if (x < kRansL) {
                                        _mm256_store_si256(reinterpret_cast<__m256i*>(hs.blkFs), vFreq);
                                        if (hs.blkFs[c] <= 256u && (x == (kRansL >> 8u) || x == (kRansL >> 16u))) {
                                            x = kRansL;
                                        } else {
                                            pullFailed = true;
                                            break;
                                        }
                                    }
                                }
                                hs.state[c] = x;
                                if (x >= kRansL) {
                                    ltLMask &= ~bit;
                                }
                                if (rRem == 0u && x == kRansL) {
                                    ResetReheadState(hs, rhs[c], c);
                                }
                            } else {
                                if (c < 8u) {
                                    const uint32_t sh = c * 8u;
                                    fbLo64 = (fbLo64 & ~(0xFFULL << sh)) | (static_cast<uint64_t>(v) << sh);
                                } else {
                                    const uint32_t sh = (c - 8u) * 8u;
                                    fbHi64 = (fbHi64 & ~(0xFFULL << sh)) | (static_cast<uint64_t>(v) << sh);
                                }
                                fifoNonEmptyMask |= bit;
                                if (rRem == 0u) {
                                    remZeroMask |= bit;
                                    nonZeroRemMask &= ~bit;
                                }
                            }
                        }
                        needP1Mask &= ~bit;
                    } while (p1Mask != 0u && ++served < kFetchSlots);
                    if (pullFailed || needP1Mask == 0u) {
                        break;
                    }
                }
            }

            if (!pullFailed && !EmitStepAvx2(emitter, curBlk - 1u, vSyms)) {
                if (touchLo) { xLo = _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.state)); }
                if (touchHi) {
                    if constexpr (kNumChannels == 16u) { xHi256 = _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.state + 8)); }
                    else { xHi128 = _mm_load_si128(reinterpret_cast<const __m128i*>(hs.state + 8)); }
                }
                vFbLoBytes = _mm_cvtsi64_si128(static_cast<long long>(fbLo64));
                vFbHiBytes = _mm_cvtsi64_si128(static_cast<long long>(fbHi64));
                exitStatus = BurstStatus::EmitterFailed;
                goto exit_flush;
            }

            if (!pullFailed) {
                uint32_t p2Mask = hs.inRhMask | ((ltLMask | ~fifoNonEmptyMask) & nonZeroRemMask);
                bool p2u = false;
                uint32_t curP2UChMask = 0u;
                if (p2Mask != 0u) {
                    uint32_t served = 0u;
                    do {
                        const uint32_t c = Ctz32(p2Mask);
                        const uint32_t bit = 1u << c;
                        p2Mask &= (p2Mask - 1u);
                        const uint8_t v = raw[curPos++];
                        if ((hs.inRhMask & bit) != 0u) {
                            p2u = true;
                            if (!PullReheadByte(hs, rhs[c], bw[c], c, v)) {
                                pullFailed = true;
                                break;
                            }
                            maxEff = hs.stbl.maxEff;
                        } else {
                            const uint32_t rRem = --hs.rem[c];
                            if ((ltLMask & bit) != 0u) {
                                uint32_t x = hs.state[c];
                                p2u = true;
                                curP2UChMask |= bit;
                                x = (x << 8u) | static_cast<uint32_t>(v);
                                if (rRem == 0u) {
                                    remZeroMask |= bit;
                                    nonZeroRemMask &= ~bit;
                                    if (x < kRansL) {
                                        _mm256_store_si256(reinterpret_cast<__m256i*>(hs.blkFs), vFreq);
                                        if (hs.blkFs[c] <= 256u && (x == (kRansL >> 8u) || x == (kRansL >> 16u))) {
                                            x = kRansL;
                                        } else {
                                            pullFailed = true;
                                            break;
                                        }
                                    }
                                }
                                hs.state[c] = x;
                                if (x >= kRansL) {
                                    ltLMask &= ~bit;
                                }
                                if (rRem == 0u && x == kRansL) {
                                    ResetReheadState(hs, rhs[c], c);
                                }
                            } else {
                                if (c < 8u) {
                                    const uint32_t sh = c * 8u;
                                    fbLo64 = (fbLo64 & ~(0xFFULL << sh)) | (static_cast<uint64_t>(v) << sh);
                                } else {
                                    const uint32_t sh = (c - 8u) * 8u;
                                    fbHi64 = (fbHi64 & ~(0xFFULL << sh)) | (static_cast<uint64_t>(v) << sh);
                                }
                                fifoNonEmptyMask |= bit;
                                if (rRem == 0u) {
                                    remZeroMask |= bit;
                                    nonZeroRemMask &= ~bit;
                                }
                            }
                        }
                    } while (p2Mask != 0u && ++served < kFetchSlots);
                }
                prevP2Urg     = p2u;
                prevP2UChMask = curP2UChMask;
            }

            if (touchLo) { xLo = _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.state)); }
            if (touchHi) {
                if constexpr (kNumChannels == 16u) { xHi256 = _mm256_load_si256(reinterpret_cast<const __m256i*>(hs.state + 8)); }
                else { xHi128 = _mm_load_si128(reinterpret_cast<const __m128i*>(hs.state + 8)); }
            }
            vFbLoBytes = _mm_cvtsi64_si128(static_cast<long long>(fbLo64));
            vFbHiBytes = _mm_cvtsi64_si128(static_cast<long long>(fbHi64));

            if (pullFailed) {
                exitStatus = BurstStatus::PullFailed;
                goto exit_flush;
            }

            minRemSafe = 0u;
            ++curBlk;
            if (ltLMask != 0u || hs.inRhMask != 0u) {
                break;
            }
        }
    }

exit_flush:
    _mm256_store_si256(reinterpret_cast<__m256i*>(hs.state), xLo);
    if constexpr (kNumChannels == 16u) {
        _mm256_store_si256(reinterpret_cast<__m256i*>(hs.state + 8), xHi256);
    } else {
        _mm_store_si128(reinterpret_cast<__m128i*>(hs.state + 8), xHi128);
    }
    const uint64_t outFbLo64 = static_cast<uint64_t>(_mm_cvtsi128_si64(vFbLoBytes));
    const uint64_t outFbHi64 = static_cast<uint64_t>(_mm_cvtsi128_si64(vFbHiBytes));
    for (uint32_t c = 0u; c < kNumChannels; ++c) {
        if ((fifoNonEmptyMask & (1u << c)) != 0u) {
            const uint8_t b = (c < 8u)
                ? static_cast<uint8_t>((outFbLo64 >> (c * 8u)) & 0xFFu)
                : static_cast<uint8_t>((outFbHi64 >> ((c - 8u) * 8u)) & 0xFFu);
            hs.fifoBytes[c] = static_cast<uint32_t>(b);
            hs.fifoCount[c] = 1u;
        } else {
            hs.fifoBytes[c] = 0u;
            hs.fifoCount[c] = 0u;
        }
    }
    hs.fifoNonEmptyMask = fifoNonEmptyMask;
    hs.ltLMask          = ltLMask;
    hs.prevP2Urg        = prevP2Urg;
    hs.prevP2UChMask    = prevP2UChMask;
    pos = curPos;
    blk = curBlk;
    _mm256_zeroupper();
    return exitStatus;
}

} // namespace

namespace bcpack_detail {

BurstStatus RunFastBurstAvx2_Bc1(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc1EmitterState& emitter) noexcept {
    return RunFastBurstAvx2Impl<12u>(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}

BurstStatus RunFastBurstAvx2_Bc3(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc3EmitterState& emitter) noexcept {
    return RunFastBurstAvx2Impl<12u>(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}

BurstStatus RunFastBurstAvx2_Bc4(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc4EmitterState& emitter) noexcept {
    return RunFastBurstAvx2Impl<12u>(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}

BurstStatus RunFastBurstAvx2_Bc5(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc5EmitterState& emitter) noexcept {
    return RunFastBurstAvx2Impl<12u>(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}

BurstStatus RunFastBurstAvx2_Bc6H(
    StreamHotState& hs, ChannelRhState rhs[16], const uint8_t bw[16],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc6HEmitterState& emitter) noexcept {
    return RunFastBurstAvx2Impl<16u>(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}

BurstStatus RunFastBurstAvx2_Bc7(
    StreamHotState& hs, ChannelRhState rhs[16], const uint8_t bw[16],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc7EmitterState& emitter) noexcept {
    return RunFastBurstAvx2Impl<16u>(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}

} // namespace bcpack_detail
} // namespace pc_compat
