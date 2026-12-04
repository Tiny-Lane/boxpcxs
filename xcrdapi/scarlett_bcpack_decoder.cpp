#include "scarlett_bcpack_decoder.h"
#include "scarlett_bcpack_tables.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cstdlib>
#include <immintrin.h>
#include <intrin.h>
#include <utility>

namespace pc_compat {
namespace bcpack_detail {

using namespace bcpack_tables;

constexpr uint32_t kRansL      = 0x01000000u;
constexpr uint32_t kFetchSlots = 8u;

// Compile-time read-only O(1) rANS bucket table derived from kRansTables.
// Uses exact biased 16-bit knot thresholds + branchless ceil(2^31 / fs) reciprocals
// (verified 0 mismatches across all 7,995,270 valid (table, r) pairs including fs==1).
struct alignas(32) FastRansTable {
    int16_t  knotEndBiased[8]{};
    uint32_t rcp31[9]{};
    uint32_t rcp31Xor[9]{};
    uint16_t knotEnd[9]{};
    uint16_t base[9]{};
    uint16_t freqs[9]{};
    uint16_t baseXor[9]{};
    uint16_t freqXor[9]{};
    uint8_t  symBase[9]{0u, 1u, 2u, 4u, 8u, 16u, 32u, 64u, 128u};
    uint8_t  eff = 0u;
    uint8_t  valid = 0u;
    uint8_t  pad[3]{};
};

struct ChannelRhState {
    uint8_t                rhBuf[16]{};
    uint8_t                rhBufLen = 0u;
    uint8_t                rhHl     = 0u;
    bool                   rhHasTot = false;
    uint32_t               rhTot    = 0u;
    bool                   rhHasTgt = false;
    uint32_t               rhTgt    = 0u;
    const FastRansTable*   rhTbl    = nullptr;
};

// Transposed per-chunk SIMD lookup tables updated only on INIT and re-header.
// Fits in ~1.4 KiB (L1D resident, single 4 KiB TLB page) with zero heap allocations.
// Stores XOR-deltas across monotonic knots so AVX2 resolves base/freq/rcp31 via
// low-latency vpand+vpxor with zero vpgatherdd and zero YMM stack spills.
struct alignas(32) SimdChunkTables {
    alignas(32) int16_t  knotBiased[8][16]{};
    alignas(32) uint16_t baseXor[9][16]{};
    alignas(32) uint16_t freqXor[9][16]{};
    alignas(32) uint32_t rcp31LoXor[9][8]{};
    alignas(32) uint32_t rcp31HiXor[9][8]{};
    uint8_t              chEff[16]{};
    uint8_t              maxEff   = 0u;
    uint8_t              maxEffLo = 0u;
    uint8_t              maxEffHi = 0u;
    uint8_t              pad[13]{};
};

// SoA hot channel state (32-byte aligned for AVX2 loads/stores, zero heap allocs).
// Note: fifoCount[c] is mathematically bounded <= 4 (<= 4 in INIT, <= 1 in steady state).
struct alignas(32) StreamHotState {
    alignas(32) uint32_t state[16]{};
    alignas(32) uint32_t rem[16]{};
    alignas(32) uint32_t fifoBytes[16]{};
    alignas(32) uint32_t fifoCount[16]{};
    alignas(32) uint16_t blkFs[16]{};
    const FastRansTable* tbl[16]{};
    SimdChunkTables stbl{};
    uint32_t inRhMask         = 0u;
    uint32_t ltLMask          = 0u;
    uint32_t fifoNonEmptyMask = 0u;
    uint32_t prevP2UChMask    = 0u;
    bool     prevP2Urg        = false;
    uint8_t  pad[15]{};
};

enum class BurstStatus : uint8_t {
    Ok = 0u,
    DecFailed = 1u,
    EmitterFailed = 2u,
    StepChDoneNeedSlowTail = 3u,
    PullFailed = 4u,
};

// Pure-data online block emitter states (no external-linkage methods -> ODR-safe across /arch:AVX2).
// Bc1EmitterState packs {b0, g0, r0, b1, g1, r1, 0, 0} into aligned uint64_t entries so
// AVX2/BMI2 emitters can update all 6 endpoints in SIMD and pack RGB565 via single PEXT.
struct Bc1EmitterState {
    alignas(32) uint64_t ring[256];
    uint32_t             idxRing[256];
    uint8_t*             outPtr = nullptr;
};

struct Bc2EmitterState {
    uint64_t alphaRing[256];
    uint64_t colorRing[256];
    uint32_t idxRing[256];
    uint8_t  evenSym[15]{};
    uint8_t* outPtr = nullptr;
};

struct Bc4EmitterState {
    Bc4Preset ring[256];
    uint64_t  idxRing[256];
    uint8_t*  outPtr = nullptr;
};

struct Bc3EmitterState {
    Bc3Preset ring[256];
    uint64_t  idxAlphaRing[256];
    uint32_t  idxColorRing[256];
    uint8_t   evenSym[12]{};
    uint8_t*  outPtr = nullptr;
};

struct Bc5EmitterState {
    Bc5Preset ring[256];
    uint64_t  idx0Ring[256];
    uint64_t  idx1Ring[256];
    uint8_t   evenSym[12]{};
    uint8_t*  outPtr = nullptr;
};

struct Bc7EmitterState {
    uint8_t  epRing[256][22];
    uint8_t  idxRing[256][16];
    uint8_t  idx2Ring[256][16]{};
    uint8_t  evenSym[16]{};
    uint8_t* outPtr = nullptr;
};

struct Bc6HEmitterState {
    uint16_t wRing[256][3];
    uint16_t xRing[256][3];
    uint8_t  yRing[256][3];
    uint8_t  zRing[256][3];
    uint8_t  idxRing[256][16];
    uint8_t  evenSym[16]{};
    uint8_t* outPtr = nullptr;
};

// Shared read-only rANS table lookup defined in baseline scarlett_bcpack_decoder.cpp.
const FastRansTable* LookupRansTable(int eff, uint8_t curve) noexcept;

// AVX2-compiled (/arch:AVX2) steady-state burst decoders defined in scarlett_bcpack_avx2.cpp.
BurstStatus RunFastBurstAvx2_Bc1(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc1EmitterState& emitter) noexcept;
BurstStatus RunFastBurstAvx2_Bc3(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc3EmitterState& emitter) noexcept;
BurstStatus RunFastBurstAvx2_Bc4(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc4EmitterState& emitter) noexcept;
BurstStatus RunFastBurstAvx2_Bc5(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc5EmitterState& emitter) noexcept;
BurstStatus RunFastBurstAvx2_Bc6H(
    StreamHotState& hs, ChannelRhState rhs[16], const uint8_t bw[16],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc6HEmitterState& emitter) noexcept;
BurstStatus RunFastBurstAvx2_Bc7(
    StreamHotState& hs, ChannelRhState rhs[16], const uint8_t bw[16],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc7EmitterState& emitter) noexcept;

} // namespace bcpack_detail

namespace {

using namespace bcpack_tables;
using namespace bcpack_detail;

#ifndef SCARLETT_BCPACK_AVX2_TU
// Per-channel base bit widths (verified against decoder_v6.py ALL_BW).
constexpr uint8_t kBwBc1[12]  = {8u, 8u, 5u, 6u, 5u, 5u, 6u, 5u, 8u, 8u, 8u, 8u};
constexpr uint8_t kBwBc2[15]  = {4u, 4u, 4u, 4u, 4u, 4u, 4u, 4u, 4u, 4u, 5u, 6u, 5u, 8u, 8u};
constexpr uint8_t kBwBc3[12]  = {4u, 4u, 8u, 6u, 6u, 6u, 6u, 5u, 6u, 5u, 8u, 8u};
constexpr uint8_t kBwBc4[12]  = {8u, 8u, 8u, 8u, 6u, 6u, 6u, 6u, 6u, 6u, 6u, 6u};
constexpr uint8_t kBwBc5[12]  = {4u, 4u, 8u, 8u, 6u, 6u, 6u, 6u, 6u, 6u, 6u, 6u};
constexpr uint8_t kBwBc6H[16] = {4u, 4u, 8u, 8u, 8u, 5u, 5u, 5u, 6u, 6u, 6u, 8u, 8u, 8u, 8u, 5u};
constexpr uint8_t kBwBc7[16]  = {4u, 4u, 8u, 8u, 8u, 8u, 8u, 7u, 7u, 5u, 6u, 8u, 8u, 8u, 8u, 5u};
#endif

// 4-bit Morton bit-spread lookup for dual-step S0/S1/BC6H interleaving.
constexpr uint8_t kSpread4[16] = {
    0x00u, 0x01u, 0x04u, 0x05u, 0x10u, 0x11u, 0x14u, 0x15u,
    0x40u, 0x41u, 0x44u, 0x45u, 0x50u, 0x51u, 0x54u, 0x55u
};

inline uint8_t Interleave4(uint8_t even4, uint8_t odd4) noexcept {
    return static_cast<uint8_t>(kSpread4[even4 & 0x0Fu] | static_cast<uint8_t>(kSpread4[odd4 & 0x0Fu] << 1u));
}

inline uint16_t Interleave8(uint8_t e, uint8_t o) noexcept {
    const uint16_t lo = static_cast<uint16_t>(kSpread4[e & 0x0Fu]) |
                        static_cast<uint16_t>(static_cast<uint16_t>(kSpread4[o & 0x0Fu]) << 1u);
    const uint16_t hi = static_cast<uint16_t>(kSpread4[e >> 4u]) |
                        static_cast<uint16_t>(static_cast<uint16_t>(kSpread4[o >> 4u]) << 1u);
    return static_cast<uint16_t>(lo | static_cast<uint16_t>(hi << 8u));
}

inline uint16_t IleaveEo(uint8_t e, uint8_t o, uint8_t w) noexcept {
    const uint32_t mask = (w == 16u) ? 0xFFFFu : ((1u << w) - 1u);
    return static_cast<uint16_t>(Interleave8(e, o) & mask);
}

inline int32_t Unzig(uint8_t u) noexcept {
    const uint32_t v = static_cast<uint32_t>(u);
    return static_cast<int32_t>((v >> 1u) ^ (0u - (v & 1u)));
}

inline int32_t Unzig32(uint32_t u) noexcept {
    return static_cast<int32_t>((u >> 1u) ^ (0u - (u & 1u)));
}

inline uint8_t AddMod(uint8_t base, uint8_t zigDelta, uint32_t mask) noexcept {
    return static_cast<uint8_t>((static_cast<uint32_t>(base) + static_cast<uint32_t>(Unzig(zigDelta))) & mask);
}

struct DeintPair {
    int8_t ue;
    int8_t uo;
};

constexpr std::array<DeintPair, 256> MakeDeintTable() noexcept {
    std::array<DeintPair, 256> tbl{};
    for (uint32_t val = 0u; val < 256u; ++val) {
        uint32_t e = 0u;
        uint32_t o = 0u;
        for (uint32_t k = 0u; k < 4u; ++k) {
            e |= ((val >> (2u * k)) & 1u) << k;
            o |= ((val >> (2u * k + 1u)) & 1u) << k;
        }
        const int32_t ue = ((e & 1u) == 0u) ? static_cast<int32_t>(e >> 1u) : -static_cast<int32_t>((e + 1u) >> 1u);
        const int32_t uo = ((o & 1u) == 0u) ? static_cast<int32_t>(o >> 1u) : -static_cast<int32_t>((o + 1u) >> 1u);
        tbl[val] = DeintPair{static_cast<int8_t>(ue), static_cast<int8_t>(uo)};
    }
    return tbl;
}

constexpr std::array<DeintPair, 256> kDeintTable = MakeDeintTable();

constexpr std::array<uint32_t, 256> MakeUnzigU32Table() noexcept {
    std::array<uint32_t, 256> t{};
    for (uint32_t u = 0u; u < 256u; ++u) {
        t[u] = (u >> 1u) ^ (0u - (u & 1u));
    }
    return t;
}
constexpr std::array<uint32_t, 256> kUnzigU32 = MakeUnzigU32Table();

constexpr uint32_t Bc1WireToLinear2(uint32_t w) noexcept {
    constexpr uint32_t kInv[4] = {0u, 3u, 1u, 2u};
    return kInv[w & 3u];
}

constexpr uint32_t Bc4WireToLinear3(uint32_t w) noexcept {
    constexpr uint32_t kInv[8] = {0u, 7u, 1u, 2u, 3u, 4u, 5u, 6u};
    return kInv[w & 7u];
}

constexpr std::array<uint16_t, 256> MakeBc1LinQlutLo16(const uint8_t qlut[256]) noexcept {
    std::array<uint16_t, 256> out{};
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint32_t q = qlut[i];
        const uint32_t p0 = Bc1WireToLinear2(q);
        const uint32_t p1 = Bc1WireToLinear2(q >> 2u);
        const uint32_t p2 = Bc1WireToLinear2(q >> 4u);
        const uint32_t p3 = Bc1WireToLinear2(q >> 6u);
        out[i] = static_cast<uint16_t>(p0 | (p1 << 2u) | (p2 << 8u) | (p3 << 10u));
    }
    return out;
}

constexpr std::array<uint16_t, 256> MakeBc1LinQlutHi16(const uint8_t qlut[256]) noexcept {
    std::array<uint16_t, 256> out = MakeBc1LinQlutLo16(qlut);
    for (uint32_t i = 0u; i < 256u; ++i) {
        out[i] = static_cast<uint16_t>(out[i] << 4u);
    }
    return out;
}

constexpr std::array<uint8_t, 64> MakeBc4LinQlut(const uint8_t qlut[64]) noexcept {
    std::array<uint8_t, 64> out{};
    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint32_t q = qlut[i];
        out[i] = static_cast<uint8_t>(Bc4WireToLinear3(q) | (Bc4WireToLinear3(q >> 3u) << 3u));
    }
    return out;
}

constexpr std::array<uint16_t, 256> kBc1LinQlutLo16      = MakeBc1LinQlutLo16(kBc1Qlut);
constexpr std::array<uint16_t, 256> kBc1LinQlutHi16      = MakeBc1LinQlutHi16(kBc1Qlut);
constexpr std::array<uint16_t, 256> kBc3ColorLinQlutLo16 = MakeBc1LinQlutLo16(kBc3ColorQlut);
constexpr std::array<uint16_t, 256> kBc3ColorLinQlutHi16 = MakeBc1LinQlutHi16(kBc3ColorQlut);
constexpr std::array<uint8_t, 64>   kBc3AlphaLinQlut     = MakeBc4LinQlut(kBc3AlphaQlut);
constexpr std::array<uint8_t, 64>   kBc4LinQlut          = MakeBc4LinQlut(kBc4Qlut);
constexpr std::array<uint8_t, 64>   kBc5LinQlut          = MakeBc4LinQlut(kBc5Qlut);
#ifndef SCARLETT_BCPACK_AVX2_TU
constexpr std::array<uint16_t, 256> kBc2ColorLinQlutLo16 = MakeBc1LinQlutLo16(kBc2ColorQlut);
constexpr std::array<uint16_t, 256> kBc2ColorLinQlutHi16 = MakeBc1LinQlutHi16(kBc2ColorQlut);
#endif

inline uint32_t SwarAddMod4(uint32_t a, uint32_t b) noexcept {
    return ((a & 0x55555555u) + (b & 0x55555555u)) ^ ((a ^ b) & 0xAAAAAAAAu);
}

inline uint32_t SwarLinearToBc1Wire(uint32_t r) noexcept {
    return ((r >> 1u) & 0x55555555u) | ((r ^ (r << 1u)) & 0xAAAAAAAAu);
}

inline uint64_t SwarAddMod8(uint64_t a, uint64_t b) noexcept {
    return ((a & 0x6DB6DB6DB6DBULL) + (b & 0x6DB6DB6DB6DBULL)) ^ ((a ^ b) & 0x924924924924ULL);
}

inline uint64_t SwarLinearToBc4Wire(uint64_t r) noexcept {
    const uint64_t nz = (r | (r >> 1u) | (r >> 2u)) & 0x249249249249ULL;
    const uint64_t s7 = (r & (r >> 1u) & (r >> 2u)) & 0x249249249249ULL;
    return SwarAddMod8(r, nz + s7);
}

inline void DecodeIdxDeltas(
    const uint8_t evenSym[16],
    const uint8_t oddSym[16],
    uint8_t nb,
    uint8_t c0,
    uint8_t c1,
    uint8_t c2,
    uint8_t c3,
    int8_t outDelta[16]) noexcept {
    const uint32_t mask = (1u << (2u * static_cast<uint32_t>(nb))) - 1u;
    const uint8_t rowChs[3] = {c0, c1, c2};
    for (uint32_t r = 0u; r < 3u; ++r) {
        const uint8_t ch = rowChs[r];
        const DeintPair p0 = kDeintTable[evenSym[ch] & mask];
        const DeintPair p1 = kDeintTable[oddSym[ch] & mask];
        const uint32_t base = r * 4u;
        outDelta[base + 0u] = p0.uo;
        outDelta[base + 1u] = p0.ue;
        outDelta[base + 2u] = p1.uo;
        outDelta[base + 3u] = p1.ue;
    }
    const DeintPair q0 = kDeintTable[evenSym[c3] & mask];
    const DeintPair q1 = kDeintTable[oddSym[c3] & mask];
    outDelta[12] = q0.ue;
    outDelta[13] = q0.uo;
    outDelta[14] = q1.ue;
    outDelta[15] = q1.uo;
}

struct Bits128 {
    uint64_t lo = 0ULL;
    uint64_t hi = 0ULL;
    uint32_t pos = 0u;

    inline void PutAt(uint32_t bitPos, uint32_t val, uint32_t n) noexcept {
        const uint64_t masked = static_cast<uint64_t>(val) & ((1ULL << n) - 1ULL);
        if (bitPos < 64u) {
            lo |= (masked << bitPos);
            if (bitPos + n > 64u) {
                hi |= (masked >> (64u - bitPos));
            }
        } else {
            hi |= (masked << (bitPos - 64u));
        }
    }

    inline void Push(uint32_t val, uint32_t n) noexcept {
        PutAt(pos, val, n);
        pos += n;
    }

    inline void Store(uint8_t* dst) const noexcept {
        std::memcpy(dst, &lo, sizeof(lo));
        std::memcpy(dst + 8u, &hi, sizeof(hi));
    }
};

inline uint32_t ReadBE32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u)  |
           static_cast<uint32_t>(p[3]);
}

inline uint32_t Ctz32(uint32_t mask) noexcept {
    unsigned long idx = 0u;
    _BitScanForward(&idx, mask);
    return static_cast<uint32_t>(idx);
}

#ifndef SCARLETT_BCPACK_AVX2_TU
// Runtime CPUID + OSXSAVE check for AVX2 + FMA + BMI1 + BMI2 (required for /arch:AVX2 TU; cached once).
inline bool DetectAvx2Support() noexcept {
    int regs[4]{};
    __cpuid(regs, 0);
    if (regs[0] < 7) {
        return false;
    }
    __cpuid(regs, 1);
    const bool hasOsXsave = (regs[2] & (1 << 27)) != 0;
    const bool hasAvx     = (regs[2] & (1 << 28)) != 0;
    const bool hasFma     = (regs[2] & (1 << 12)) != 0;
    if (!hasOsXsave || !hasAvx || !hasFma) {
        return false;
    }
    const unsigned long long xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6ULL) != 0x6ULL) {
        return false;
    }
    __cpuidex(regs, 7, 0);
    const bool hasBmi1 = (regs[1] & (1 << 3)) != 0;
    const bool hasAvx2 = (regs[1] & (1 << 5)) != 0;
    const bool hasBmi2 = (regs[1] & (1 << 8)) != 0;
    return hasAvx2 && hasBmi1 && hasBmi2;
}

inline bool HasAvx2() noexcept {
    static const bool s_hasAvx2 = []() noexcept {
        char scalar[8]{};
        size_t length = 0u;
        const bool forceScalar =
            getenv_s(&length, scalar, sizeof(scalar), "PC_COMPAT_XCRDAPI_BCPACK_SCALAR") == 0 &&
            length == 2u && scalar[0] == '1';
        return !forceScalar && DetectAvx2Support();
    }();
    return s_hasAvx2;
}

constexpr auto kFastRansTables = []() noexcept {
    std::array<FastRansTable, 128> out{};
    for (size_t idx = 0u; idx < 128u; ++idx) {
        const RansBucketTable& src = kRansTables[idx];
        FastRansTable& dst = out[idx];
        dst.valid = src.valid;
        dst.eff   = src.eff;
        if (!src.valid) {
            continue;
        }
        for (uint32_t k = 0u; k < 8u; ++k) {
            dst.knotEndBiased[k] = static_cast<int16_t>(src.knotEnd[k] ^ 0x8000u);
        }
        for (uint32_t k = 0u; k < 9u; ++k) {
            dst.knotEnd[k] = src.knotEnd[k];
            dst.freqs[k]   = src.freqs[k];
            dst.base[k]    = (k == 0u) ? 1u : static_cast<uint16_t>(src.knotEnd[k - 1u] + 1u);
            dst.symBase[k] = (k == 0u) ? 0u : static_cast<uint8_t>(1u << (k - 1u));
            if (k >= 2u && src.freqs[k] > 0u) {
                dst.rcp31[k] = static_cast<uint32_t>(
                    ((1ULL << 31u) + static_cast<uint64_t>(src.freqs[k]) - 1ULL) /
                    static_cast<uint64_t>(src.freqs[k]));
            } else {
                dst.rcp31[k] = 0u;
            }
        }
        dst.baseXor[0]  = dst.base[0];
        dst.freqXor[0]  = dst.freqs[0];
        dst.rcp31Xor[0] = dst.rcp31[0];
        for (uint32_t k = 1u; k < 9u; ++k) {
            dst.baseXor[k]  = static_cast<uint16_t>(dst.base[k] ^ dst.base[k - 1u]);
            dst.freqXor[k]  = static_cast<uint16_t>(dst.freqs[k] ^ dst.freqs[k - 1u]);
            dst.rcp31Xor[k] = dst.rcp31[k] ^ dst.rcp31[k - 1u];
        }
    }
    return out;
}();

struct RansStep {
    uint8_t  sym;
    uint16_t freq;
    uint32_t nextX;
};

// Branchless O(1) SSE2 single-channel rANS symbol decode (baseline x86-64, zero loops).
inline RansStep DecodeRansSymbol(uint32_t x, const FastRansTable& tbl) noexcept {
    const uint32_t r = x & 0xFFFFu;
    const __m128i vr = _mm_set1_epi16(static_cast<short>(r ^ 0x8000u));
    const __m128i vk = _mm_load_si128(reinterpret_cast<const __m128i*>(tbl.knotEndBiased));
    const uint32_t mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpgt_epi16(vr, vk)));
    unsigned long tz = 0u;
    _BitScanForward(&tz, (~mask) | 0x10000u);
    const uint32_t k = static_cast<uint32_t>(tz) >> 1u;
    const uint32_t off = r - static_cast<uint32_t>(tbl.base[k]);
    const uint32_t fs  = static_cast<uint32_t>(tbl.freqs[k]);
    const uint32_t j   = static_cast<uint32_t>(
        (static_cast<uint64_t>(off) * static_cast<uint64_t>(tbl.rcp31[k])) >> 31u);
    const uint32_t rem = off - j * fs;
    const uint32_t sy  = static_cast<uint32_t>(tbl.symBase[k]) + j;
    const uint32_t nextX = fs * (x >> 16u) + rem;
    return RansStep{static_cast<uint8_t>(sy), static_cast<uint16_t>(fs), nextX};
}

inline uint32_t CalcBlk0Renorms(uint32_t x0, const FastRansTable& tbl) noexcept {
    if ((x0 & 0xFFFFu) == 0u) {
        return 0u;
    }
    uint32_t x1 = DecodeRansSymbol(x0, tbl).nextX;
    uint32_t nren = 0u;
    while (x1 < kRansL && nren < 4u) {
        x1 <<= 8u;
        ++nren;
    }
    return nren;
}
#endif // !SCARLETT_BCPACK_AVX2_TU

inline uint64_t PackBc4LinPairs(
    uint8_t p0,
    uint8_t p1,
    uint8_t p2,
    uint8_t p3,
    uint8_t p4,
    uint8_t p5,
    uint8_t p6,
    uint8_t p7) noexcept {
    return static_cast<uint64_t>(p0) |
           (static_cast<uint64_t>(p1) << 6u)  |
           (static_cast<uint64_t>(p2) << 12u) |
           (static_cast<uint64_t>(p3) << 18u) |
           (static_cast<uint64_t>(p4) << 24u) |
           (static_cast<uint64_t>(p5) << 30u) |
           (static_cast<uint64_t>(p6) << 36u) |
           (static_cast<uint64_t>(p7) << 42u);
}

inline void StoreBc4Block(
    uint8_t* dst,
    uint8_t a0,
    uint8_t a1,
    uint64_t wireBits48) noexcept {
    const uint64_t word =
        static_cast<uint64_t>(a0) |
        (static_cast<uint64_t>(a1) << 8u) |
        (wireBits48 << 16u);
    std::memcpy(dst, &word, sizeof(word));
}

// =============================================================================
// Online Block Emitters (stack-allocated ring buffers, zero heap overhead)
// =============================================================================

#ifndef SCARLETT_BCPACK_AVX2_TU
constexpr std::array<uint64_t, 256> kBc1PresetPacked = []() noexcept {
    std::array<uint64_t, 256> out{};
    for (uint32_t i = 0u; i < 256u; ++i) {
        const Bc1Preset& p = kBc1Presets[i];
        out[i] = static_cast<uint64_t>(p.b0) |
                 (static_cast<uint64_t>(p.g0) << 8u)  |
                 (static_cast<uint64_t>(p.r0) << 16u) |
                 (static_cast<uint64_t>(p.b1) << 24u) |
                 (static_cast<uint64_t>(p.g1) << 32u) |
                 (static_cast<uint64_t>(p.r1) << 40u);
    }
    return out;
}();

inline void InitEmitter(Bc1EmitterState& em, uint8_t* out) noexcept {
    em.outPtr = out;
    std::memcpy(em.ring, kBc1PresetPacked.data(), sizeof(em.ring));
    std::memcpy(em.idxRing, kBc1PresetIdx, sizeof(em.idxRing));
}
inline void InitEmitter(Bc2EmitterState& em, uint8_t* out) noexcept {
    em.outPtr = out;
    std::memset(em.evenSym, 0, sizeof(em.evenSym));
    for (uint32_t i = 0u; i < 256u; ++i) {
        const Bc2Preset& p = kBc2Presets[i];
        em.alphaRing[i] = p.alpha;
        em.colorRing[i] = static_cast<uint64_t>(p.b0) |
                          (static_cast<uint64_t>(p.g0) << 8u)  |
                          (static_cast<uint64_t>(p.r0) << 16u) |
                          (static_cast<uint64_t>(p.b1) << 24u) |
                          (static_cast<uint64_t>(p.g1) << 32u) |
                          (static_cast<uint64_t>(p.r1) << 40u);
        em.idxRing[i] = p.idxLin;
    }
}
inline void InitEmitter(Bc4EmitterState& em, uint8_t* out) noexcept {
    em.outPtr = out;
    std::memcpy(em.ring, kBc4Presets, sizeof(em.ring));
    std::memcpy(em.idxRing, kBc4PresetIdx, sizeof(em.idxRing));
}
inline void InitEmitter(Bc3EmitterState& em, uint8_t* out) noexcept {
    em.outPtr = out;
    std::memset(em.evenSym, 0, sizeof(em.evenSym));
    std::memcpy(em.ring, kBc3Presets, sizeof(em.ring));
    std::memcpy(em.idxAlphaRing, kBc3PresetIdxAlpha, sizeof(em.idxAlphaRing));
    std::memcpy(em.idxColorRing, kBc3PresetIdxColor, sizeof(em.idxColorRing));
}
inline void InitEmitter(Bc5EmitterState& em, uint8_t* out) noexcept {
    em.outPtr = out;
    std::memset(em.evenSym, 0, sizeof(em.evenSym));
    std::memcpy(em.ring, kBc5Presets, sizeof(em.ring));
    std::memcpy(em.idx0Ring, kBc5PresetIdx0, sizeof(em.idx0Ring));
    std::memcpy(em.idx1Ring, kBc5PresetIdx1, sizeof(em.idx1Ring));
}
#endif

inline bool EmitStep(Bc1EmitterState& em, uint32_t step, const uint8_t sym[12]) noexcept {
    const uint8_t u1  = sym[1];
    const uint8_t epd = static_cast<uint8_t>((static_cast<uint32_t>(u1) + kUnzigU32[sym[0]]) & 0xFFu);
    const uint64_t pr = (epd == 0u) ? 0ULL : em.ring[(step - epd) & 0xFFu];
    const uint8_t b0 = AddMod(static_cast<uint8_t>(pr),         sym[4], 31u);
    const uint8_t g0 = AddMod(static_cast<uint8_t>(pr >> 8u),   sym[3], 63u);
    const uint8_t r0 = AddMod(static_cast<uint8_t>(pr >> 16u),  sym[2], 31u);
    const uint8_t b1 = AddMod(static_cast<uint8_t>(pr >> 24u),  sym[7], 31u);
    const uint8_t g1 = AddMod(static_cast<uint8_t>(pr >> 32u),  sym[6], 63u);
    const uint8_t r1 = AddMod(static_cast<uint8_t>(pr >> 40u),  sym[5], 31u);
    em.ring[step & 0xFFu] = static_cast<uint64_t>(b0) |
                            (static_cast<uint64_t>(g0) << 8u)  |
                            (static_cast<uint64_t>(r0) << 16u) |
                            (static_cast<uint64_t>(b1) << 24u) |
                            (static_cast<uint64_t>(g1) << 32u) |
                            (static_cast<uint64_t>(r1) << 40u);
    const uint32_t c0 = (static_cast<uint32_t>(r0) << 11u) | (static_cast<uint32_t>(g0) << 5u) | static_cast<uint32_t>(b0);
    const uint32_t c1 = (static_cast<uint32_t>(r1) << 11u) | (static_cast<uint32_t>(g1) << 5u) | static_cast<uint32_t>(b1);
    const uint32_t baseIdx  = (u1 == 0u) ? 0u : em.idxRing[(step - u1) & 0xFFu];
    const uint32_t deltaIdx =
        static_cast<uint32_t>(kBc1LinQlutLo16[sym[8]] | kBc1LinQlutHi16[sym[9]]) |
        (static_cast<uint32_t>(kBc1LinQlutLo16[sym[10]] | kBc1LinQlutHi16[sym[11]]) << 16u);
    const uint32_t curIdx  = SwarAddMod4(baseIdx, deltaIdx);
    em.idxRing[step & 0xFFu] = curIdx;
    const uint32_t wireIdx = SwarLinearToBc1Wire(curIdx);
    const uint64_t word = static_cast<uint64_t>(c0) |
                          (static_cast<uint64_t>(c1) << 16u) |
                          (static_cast<uint64_t>(wireIdx) << 32u);
    std::memcpy(em.outPtr + static_cast<size_t>(step) * 8u, &word, sizeof(word));
    return true;
}

#ifndef SCARLETT_BCPACK_AVX2_TU
inline bool EmitStep(Bc2EmitterState& em, uint32_t step, const uint8_t sym[15]) noexcept {
    if ((step & 1u) == 0u) {
        std::memcpy(em.evenSym, sym, 15u);
        return true;
    }
    const uint32_t b   = step >> 1u;
    const uint8_t  u0  = Interleave4(em.evenSym[0], sym[0]);
    const uint8_t  u1  = Interleave4(em.evenSym[1], sym[1]);
    const uint8_t  epd = static_cast<uint8_t>((static_cast<uint32_t>(u1) + kUnzigU32[u0]) & 0xFFu);
    const uint64_t baseAlpha = (epd == 0u) ? 0x8888888888888888ULL : em.alphaRing[(b - epd) & 0xFFu];
    const uint64_t baseColor = (epd == 0u) ? 0ULL : em.colorRing[(b - epd) & 0xFFu];

    uint64_t alphaWord = 0ULL;
    for (uint32_t k = 0u; k < 8u; ++k) {
        const uint32_t loN = (static_cast<uint32_t>((baseAlpha >> (k * 8u)) & 0xFu) + kUnzigU32[em.evenSym[2u + k]]) & 0xFu;
        const uint32_t hiN = (static_cast<uint32_t>((baseAlpha >> (k * 8u + 4u)) & 0xFu) + kUnzigU32[sym[2u + k]]) & 0xFu;
        alphaWord |= static_cast<uint64_t>(loN | (hiN << 4u)) << (k * 8u);
    }
    em.alphaRing[b & 0xFFu] = alphaWord;

    const uint8_t b0 = AddMod(static_cast<uint8_t>(baseColor),         em.evenSym[12], 31u);
    const uint8_t g0 = AddMod(static_cast<uint8_t>(baseColor >> 8u),   em.evenSym[11], 63u);
    const uint8_t r0 = AddMod(static_cast<uint8_t>(baseColor >> 16u),  em.evenSym[10], 31u);
    const uint8_t b1 = AddMod(static_cast<uint8_t>(baseColor >> 24u),  sym[12],        31u);
    const uint8_t g1 = AddMod(static_cast<uint8_t>(baseColor >> 32u),  sym[11],        63u);
    const uint8_t r1 = AddMod(static_cast<uint8_t>(baseColor >> 40u),  sym[10],        31u);
    em.colorRing[b & 0xFFu] = static_cast<uint64_t>(b0) |
                              (static_cast<uint64_t>(g0) << 8u)  |
                              (static_cast<uint64_t>(r0) << 16u) |
                              (static_cast<uint64_t>(b1) << 24u) |
                              (static_cast<uint64_t>(g1) << 32u) |
                              (static_cast<uint64_t>(r1) << 40u);

    const uint32_t baseIdx  = (u1 == 0u) ? 0u : em.idxRing[(b - u1) & 0xFFu];
    const uint32_t deltaIdx =
        static_cast<uint32_t>(kBc2ColorLinQlutLo16[em.evenSym[13]] | kBc2ColorLinQlutHi16[sym[13]]) |
        (static_cast<uint32_t>(kBc2ColorLinQlutLo16[em.evenSym[14]] | kBc2ColorLinQlutHi16[sym[14]]) << 16u);
    const uint32_t curIdx  = SwarAddMod4(baseIdx, deltaIdx);
    em.idxRing[b & 0xFFu]  = curIdx;
    const uint32_t wireIdx = SwarLinearToBc1Wire(curIdx);

    const uint32_t c0 = (static_cast<uint32_t>(r0) << 11u) | (static_cast<uint32_t>(g0) << 5u) | static_cast<uint32_t>(b0);
    const uint32_t c1 = (static_cast<uint32_t>(r1) << 11u) | (static_cast<uint32_t>(g1) << 5u) | static_cast<uint32_t>(b1);
    const uint64_t colorWord = static_cast<uint64_t>(c0) |
                               (static_cast<uint64_t>(c1) << 16u) |
                               (static_cast<uint64_t>(wireIdx) << 32u);
    uint8_t* dst = em.outPtr + static_cast<size_t>(b) * 16u;
    std::memcpy(dst, &alphaWord, sizeof(alphaWord));
    std::memcpy(dst + 8u, &colorWord, sizeof(colorWord));
    return true;
}
#endif

inline bool EmitStep(Bc4EmitterState& em, uint32_t step, const uint8_t sym[12]) noexcept {
    const uint8_t u1  = sym[1];
    const uint8_t epd = static_cast<uint8_t>((static_cast<uint32_t>(u1) + kUnzigU32[sym[0]]) & 0xFFu);
    const Bc4Preset pr = (epd == 0u)
        ? Bc4Preset{128u, 128u}
        : em.ring[(step - epd) & 0xFFu];
    const uint8_t a0 = AddMod(pr.a0, sym[2], 255u);
    const uint8_t a1 = AddMod(pr.a1, sym[3], 255u);
    em.ring[step & 0xFFu] = Bc4Preset{a0, a1};
    const uint64_t baseIdx  = (u1 == 0u) ? 0ULL : em.idxRing[(step - u1) & 0xFFu];
    const uint64_t deltaIdx = PackBc4LinPairs(
        kBc4LinQlut[sym[4]  & 63u], kBc4LinQlut[sym[5]  & 63u],
        kBc4LinQlut[sym[6]  & 63u], kBc4LinQlut[sym[7]  & 63u],
        kBc4LinQlut[sym[8]  & 63u], kBc4LinQlut[sym[9]  & 63u],
        kBc4LinQlut[sym[10] & 63u], kBc4LinQlut[sym[11] & 63u]);
    const uint64_t curIdx = SwarAddMod8(baseIdx, deltaIdx);
    em.idxRing[step & 0xFFu] = curIdx;
    StoreBc4Block(
        em.outPtr + static_cast<size_t>(step) * 8u,
        a0, a1, SwarLinearToBc4Wire(curIdx));
    return true;
}

inline bool EmitStep(Bc3EmitterState& em, uint32_t step, const uint8_t sym[12]) noexcept {
    if ((step & 1u) == 0u) {
        std::memcpy(em.evenSym, sym, 12u);
        return true;
    }
    const uint32_t b   = step >> 1u;
    const uint8_t  u0  = Interleave4(em.evenSym[0], sym[0]);
    const uint8_t  u1  = Interleave4(em.evenSym[1], sym[1]);
    const uint8_t  epd = static_cast<uint8_t>((static_cast<uint32_t>(u1) + kUnzigU32[u0]) & 0xFFu);
    const Bc3Preset pr = (epd == 0u)
        ? Bc3Preset{128u, 128u, 0u, 0u, 0u, 0u, 0u, 0u}
        : em.ring[(b - epd) & 0xFFu];
    const uint8_t a0 = AddMod(pr.a0, em.evenSym[2], 255u);
    const uint8_t a1 = AddMod(pr.a1, sym[2],        255u);
    const uint8_t r0 = AddMod(pr.r0, em.evenSym[7], 31u);
    const uint8_t g0 = AddMod(pr.g0, em.evenSym[8], 63u);
    const uint8_t b0 = AddMod(pr.b0, em.evenSym[9], 31u);
    const uint8_t r1 = AddMod(pr.r1, sym[7],        31u);
    const uint8_t g1 = AddMod(pr.g1, sym[8],        63u);
    const uint8_t b1 = AddMod(pr.b1, sym[9],        31u);
    em.ring[b & 0xFFu] = Bc3Preset{a0, a1, r0, g0, b0, r1, g1, b1};

    const uint64_t baseAlphaIdx  = (u1 == 0u) ? 0ULL : em.idxAlphaRing[(b - u1) & 0xFFu];
    const uint64_t deltaAlphaIdx = PackBc4LinPairs(
        kBc3AlphaLinQlut[em.evenSym[3] & 63u], kBc3AlphaLinQlut[sym[3] & 63u],
        kBc3AlphaLinQlut[em.evenSym[4] & 63u], kBc3AlphaLinQlut[sym[4] & 63u],
        kBc3AlphaLinQlut[em.evenSym[5] & 63u], kBc3AlphaLinQlut[sym[5] & 63u],
        kBc3AlphaLinQlut[em.evenSym[6] & 63u], kBc3AlphaLinQlut[sym[6] & 63u]);
    const uint64_t curAlphaIdx = SwarAddMod8(baseAlphaIdx, deltaAlphaIdx);
    em.idxAlphaRing[b & 0xFFu] = curAlphaIdx;

    const uint32_t baseColorIdx  = (u1 == 0u) ? 0u : em.idxColorRing[(b - u1) & 0xFFu];
    const uint32_t deltaColorIdx =
        static_cast<uint32_t>(kBc3ColorLinQlutLo16[em.evenSym[10]] | kBc3ColorLinQlutHi16[sym[10]]) |
        (static_cast<uint32_t>(kBc3ColorLinQlutLo16[em.evenSym[11]] | kBc3ColorLinQlutHi16[sym[11]]) << 16u);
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

inline bool EmitStep(Bc5EmitterState& em, uint32_t step, const uint8_t sym[12]) noexcept {
    if ((step & 1u) == 0u) {
        std::memcpy(em.evenSym, sym, 12u);
        return true;
    }
    const uint32_t b   = step >> 1u;
    const uint8_t  u0  = Interleave4(em.evenSym[0], sym[0]);
    const uint8_t  u1  = Interleave4(em.evenSym[1], sym[1]);
    const uint8_t  epd = static_cast<uint8_t>((static_cast<uint32_t>(u1) + kUnzigU32[u0]) & 0xFFu);
    const Bc5Preset pr = (epd == 0u)
        ? Bc5Preset{128u, 128u, 128u, 128u}
        : em.ring[(b - epd) & 0xFFu];
    const uint8_t r0 = AddMod(pr.r0, em.evenSym[2], 255u);
    const uint8_t r1 = AddMod(pr.r1, sym[2],        255u);
    const uint8_t g0 = AddMod(pr.g0, em.evenSym[3], 255u);
    const uint8_t g1 = AddMod(pr.g1, sym[3],        255u);
    em.ring[b & 0xFFu] = Bc5Preset{r0, r1, g0, g1};

    const uint64_t baseIdx0  = (u1 == 0u) ? 0ULL : em.idx0Ring[(b - u1) & 0xFFu];
    const uint64_t deltaIdx0 = PackBc4LinPairs(
        kBc5LinQlut[em.evenSym[4] & 63u], kBc5LinQlut[sym[4] & 63u],
        kBc5LinQlut[em.evenSym[5] & 63u], kBc5LinQlut[sym[5] & 63u],
        kBc5LinQlut[em.evenSym[6] & 63u], kBc5LinQlut[sym[6] & 63u],
        kBc5LinQlut[em.evenSym[7] & 63u], kBc5LinQlut[sym[7] & 63u]);
    const uint64_t curIdx0 = SwarAddMod8(baseIdx0, deltaIdx0);
    em.idx0Ring[b & 0xFFu] = curIdx0;

    const uint64_t baseIdx1  = (u1 == 0u) ? 0ULL : em.idx1Ring[(b - u1) & 0xFFu];
    const uint64_t deltaIdx1 = PackBc4LinPairs(
        kBc5LinQlut[em.evenSym[8]  & 63u], kBc5LinQlut[sym[8]  & 63u],
        kBc5LinQlut[em.evenSym[9]  & 63u], kBc5LinQlut[sym[9]  & 63u],
        kBc5LinQlut[em.evenSym[10] & 63u], kBc5LinQlut[sym[10] & 63u],
        kBc5LinQlut[em.evenSym[11] & 63u], kBc5LinQlut[sym[11] & 63u]);
    const uint64_t curIdx1 = SwarAddMod8(baseIdx1, deltaIdx1);
    em.idx1Ring[b & 0xFFu] = curIdx1;

    uint8_t* dst = em.outPtr + static_cast<size_t>(b) * 16u;
    StoreBc4Block(dst,      r0, r1, SwarLinearToBc4Wire(curIdx0));
    StoreBc4Block(dst + 8u, g0, g1, SwarLinearToBc4Wire(curIdx1));
    return true;
}

// -----------------------------------------------------------------------------
// BC7 (0x1C) Full 8-Mode Online Emitter (matches bc7_decoder.py write_mode='raw')
// -----------------------------------------------------------------------------

constexpr uint8_t kBc7PriNb[8] = {3u, 3u, 2u, 2u, 3u, 2u, 4u, 2u};

#ifndef SCARLETT_BCPACK_AVX2_TU
inline void InitEmitter(Bc7EmitterState& em, uint8_t* out) noexcept {
    em.outPtr = out;
    std::memset(em.evenSym, 0, sizeof(em.evenSym));
    for (uint32_t i = 0u; i < 256u; ++i) {
        std::memcpy(&em.epRing[i][0],  kBc7PresetEp8[i], 8u);
        std::memcpy(&em.epRing[i][8],  kBc7PresetEp8[i], 8u);
        std::memcpy(&em.epRing[i][16], kBc7PresetEp8[i], 6u);
    }
    std::memcpy(em.idxRing, kBc7PresetIdx, sizeof(em.idxRing));
    std::memset(em.idx2Ring, 0, sizeof(em.idx2Ring));
}
#endif

inline bool EmitStep(Bc7EmitterState& em, uint32_t step, const uint8_t sym[16]) noexcept {
    if ((step & 1u) == 0u) {
        std::memcpy(em.evenSym, sym, 16u);
        return true;
    }
    const uint32_t b = step >> 1u;
    const uint8_t s15e = em.evenSym[15];
    const uint8_t s15o = sym[15];
    if (s15e >= 32u || s15o >= 16u) {
        return false;
    }
    const uint16_t mp = kBc7S15Lut[s15e][s15o];
    if (mp == 0xFFFFu) {
        return false;
    }
    const uint8_t mode  = static_cast<uint8_t>(mp >> 8u);
    const uint8_t param = static_cast<uint8_t>(mp & 0xFFu);

    const uint8_t u1  = Interleave4(em.evenSym[1], sym[1]);
    const uint8_t u0  = Interleave4(em.evenSym[0], sym[0]);
    const uint8_t epd = static_cast<uint8_t>((static_cast<int32_t>(u1) + Unzig(u0)) & 0xFF);

    static constexpr uint8_t kZero22[22]{};
    static constexpr uint8_t kZero16[16]{};
    const uint8_t* baseEp   = (epd == 0u) ? kZero22 : em.epRing[(b - epd) & 0xFFu];
    const uint8_t* baseIdx  = (u1  == 0u) ? kZero16 : em.idxRing[(b - u1) & 0xFFu];
    const uint8_t* baseIdx2 = (u1  == 0u) ? kZero16 : em.idx2Ring[(b - u1) & 0xFFu];

    auto addCh = [&](uint32_t epOff, uint8_t ch, uint8_t bits, uint8_t& v0, uint8_t& v1) noexcept {
        const uint32_t mask = (1u << bits) - 1u;
        const uint8_t sh = static_cast<uint8_t>(8u - bits);
        v0 = static_cast<uint8_t>((static_cast<uint32_t>(baseEp[epOff] >> sh) +
                                   static_cast<uint32_t>(Unzig(em.evenSym[ch]))) & mask);
        v1 = static_cast<uint8_t>((static_cast<uint32_t>(baseEp[epOff + 1u] >> sh) +
                                   static_cast<uint32_t>(Unzig(sym[ch]))) & mask);
    };

        uint8_t curEp[22]{};
        uint8_t eps[3][2][4]{};
        uint8_t pbits[3][2]{};

        switch (mode) {
        case 6u: {
            uint8_t r0, r1, g0, g1, b0, b1, a0, a1;
            addCh(0u, 2u, 8u, r0, r1);
            addCh(2u, 3u, 7u, g0, g1);
            addCh(4u, 4u, 7u, b0, b1);
            addCh(6u, 5u, 7u, a0, a1);
            pbits[0][0] = r0 & 1u; pbits[0][1] = r1 & 1u;
            eps[0][0][0] = r0 >> 1u; eps[0][0][1] = g0; eps[0][0][2] = b0; eps[0][0][3] = a0;
            eps[0][1][0] = r1 >> 1u; eps[0][1][1] = g1; eps[0][1][2] = b1; eps[0][1][3] = a1;
            const uint8_t sub0[8] = {
                r0, r1,
                static_cast<uint8_t>(g0 << 1u), static_cast<uint8_t>(g1 << 1u),
                static_cast<uint8_t>(b0 << 1u), static_cast<uint8_t>(b1 << 1u),
                static_cast<uint8_t>(a0 << 1u), static_cast<uint8_t>(a1 << 1u)
            };
            std::memcpy(&curEp[0], sub0, 8u);
            std::memcpy(&curEp[8], sub0, 8u);
            std::memcpy(&curEp[16], sub0, 6u);
            break;
        }
        case 5u: {
            const uint8_t rot = param;
            uint8_t bw[4] = {7u, 7u, 7u, 7u};
            bw[(rot == 0u) ? 3u : (rot - 1u)] = 8u;
            uint8_t e0[4], e1[4];
            addCh(0u, 2u, bw[0], e0[0], e1[0]);
            addCh(2u, 3u, bw[1], e0[1], e1[1]);
            addCh(4u, 4u, bw[2], e0[2], e1[2]);
            addCh(6u, 5u, bw[3], e0[3], e1[3]);
            for (uint32_t c = 0u; c < 4u; ++c) {
                eps[0][0][c] = e0[c];
                eps[0][1][c] = e1[c];
                const uint8_t sh = static_cast<uint8_t>(8u - bw[c]);
                curEp[c * 2u + 0u] = static_cast<uint8_t>(e0[c] << sh);
                curEp[c * 2u + 1u] = static_cast<uint8_t>(e1[c] << sh);
            }
            std::memcpy(&curEp[8], &curEp[0], 8u);
            std::memcpy(&curEp[16], &curEp[0], 6u);
            break;
        }
        case 4u: {
            const uint8_t rot = param >> 1u;
            uint8_t bw[4] = {5u, 5u, 5u, 5u};
            bw[(rot == 0u) ? 3u : (rot - 1u)] = 6u;
            uint8_t e0[4], e1[4];
            addCh(0u, 2u, bw[0], e0[0], e1[0]);
            addCh(2u, 3u, bw[1], e0[1], e1[1]);
            addCh(4u, 4u, bw[2], e0[2], e1[2]);
            addCh(6u, 5u, bw[3], e0[3], e1[3]);
            for (uint32_t c = 0u; c < 4u; ++c) {
                eps[0][0][c] = e0[c];
                eps[0][1][c] = e1[c];
                const uint8_t sh = static_cast<uint8_t>(8u - bw[c]);
                curEp[c * 2u + 0u] = static_cast<uint8_t>(e0[c] << sh);
                curEp[c * 2u + 1u] = static_cast<uint8_t>(e1[c] << sh);
            }
            std::memcpy(&curEp[8], &curEp[0], 8u);
            std::memcpy(&curEp[16], &curEp[0], 6u);
            break;
        }
        case 7u: {
            for (uint32_t s = 0u; s < 2u; ++s) {
                const uint8_t ch0 = (s == 0u) ? 2u : 6u;
                const uint32_t eo = s * 8u;
                uint8_t r0, r1, g0, g1, b0, b1, a0, a1;
                addCh(eo + 0u, ch0 + 0u, 6u, r0, r1);
                addCh(eo + 2u, ch0 + 1u, 5u, g0, g1);
                addCh(eo + 4u, ch0 + 2u, 5u, b0, b1);
                addCh(eo + 6u, ch0 + 3u, 5u, a0, a1);
                pbits[s][0] = r0 & 1u; pbits[s][1] = r1 & 1u;
                eps[s][0][0] = r0 >> 1u; eps[s][0][1] = g0; eps[s][0][2] = b0; eps[s][0][3] = a0;
                eps[s][1][0] = r1 >> 1u; eps[s][1][1] = g1; eps[s][1][2] = b1; eps[s][1][3] = a1;
                curEp[eo + 0u] = static_cast<uint8_t>(r0 << 2u);
                curEp[eo + 1u] = static_cast<uint8_t>(r1 << 2u);
                curEp[eo + 2u] = static_cast<uint8_t>(g0 << 3u);
                curEp[eo + 3u] = static_cast<uint8_t>(g1 << 3u);
                curEp[eo + 4u] = static_cast<uint8_t>(b0 << 3u);
                curEp[eo + 5u] = static_cast<uint8_t>(b1 << 3u);
                curEp[eo + 6u] = static_cast<uint8_t>(a0 << 3u);
                curEp[eo + 7u] = static_cast<uint8_t>(a1 << 3u);
            }
            std::memcpy(&curEp[16], &curEp[0], 6u);
            break;
        }
        case 3u: {
            for (uint32_t s = 0u; s < 2u; ++s) {
                const uint8_t ch0 = (s == 0u) ? 2u : 6u;
                const uint32_t eo = s * 8u;
                uint8_t r0, r1, g0, g1, b0, b1;
                addCh(eo + 0u, ch0 + 0u, 8u, r0, r1);
                addCh(eo + 2u, ch0 + 1u, 7u, g0, g1);
                addCh(eo + 4u, ch0 + 2u, 7u, b0, b1);
                pbits[s][0] = r0 & 1u; pbits[s][1] = r1 & 1u;
                eps[s][0][0] = r0 >> 1u; eps[s][0][1] = g0; eps[s][0][2] = b0;
                eps[s][1][0] = r1 >> 1u; eps[s][1][1] = g1; eps[s][1][2] = b1;
                curEp[eo + 0u] = r0;
                curEp[eo + 1u] = r1;
                curEp[eo + 2u] = static_cast<uint8_t>(g0 << 1u);
                curEp[eo + 3u] = static_cast<uint8_t>(g1 << 1u);
                curEp[eo + 4u] = static_cast<uint8_t>(b0 << 1u);
                curEp[eo + 5u] = static_cast<uint8_t>(b1 << 1u);
                curEp[eo + 6u] = 0u;
                curEp[eo + 7u] = 0u;
            }
            std::memcpy(&curEp[16], &curEp[0], 6u);
            break;
        }
        case 1u: {
            for (uint32_t s = 0u; s < 2u; ++s) {
                const uint8_t ch0 = (s == 0u) ? 2u : 6u;
                const uint32_t eo = s * 8u;
                uint8_t r0, r1, g0, g1, b0, b1;
                addCh(eo + 0u, ch0 + 0u, 7u, r0, r1);
                addCh(eo + 2u, ch0 + 1u, 6u, g0, g1);
                addCh(eo + 4u, ch0 + 2u, 6u, b0, b1);
                pbits[s][0] = r0 & 1u;
                eps[s][0][0] = r0 >> 1u; eps[s][0][1] = g0; eps[s][0][2] = b0;
                eps[s][1][0] = r1 >> 1u; eps[s][1][1] = g1; eps[s][1][2] = b1;
                curEp[eo + 0u] = static_cast<uint8_t>(r0 << 1u);
                curEp[eo + 1u] = static_cast<uint8_t>(r1 << 1u);
                curEp[eo + 2u] = static_cast<uint8_t>(g0 << 2u);
                curEp[eo + 3u] = static_cast<uint8_t>(g1 << 2u);
                curEp[eo + 4u] = static_cast<uint8_t>(b0 << 2u);
                curEp[eo + 5u] = static_cast<uint8_t>(b1 << 2u);
                curEp[eo + 6u] = 0u;
                curEp[eo + 7u] = 0u;
            }
            std::memcpy(&curEp[16], &curEp[0], 6u);
            break;
        }
        case 0u: {
            static constexpr uint8_t kChMap[3][3] = {{2u, 3u, 4u}, {6u, 7u, 8u}, {10u, 5u, 9u}};
            for (uint32_t s = 0u; s < 3u; ++s) {
                const uint32_t eo = s * 8u;
                uint8_t r0, r1, g0, g1, b0, b1;
                addCh(eo + 0u, kChMap[s][0], 5u, r0, r1);
                addCh(eo + 2u, kChMap[s][1], 4u, g0, g1);
                addCh(eo + 4u, kChMap[s][2], 4u, b0, b1);
                pbits[s][0] = r0 & 1u; pbits[s][1] = r1 & 1u;
                eps[s][0][0] = r0 >> 1u; eps[s][0][1] = g0; eps[s][0][2] = b0;
                eps[s][1][0] = r1 >> 1u; eps[s][1][1] = g1; eps[s][1][2] = b1;
                curEp[eo + 0u] = static_cast<uint8_t>(r0 << 3u);
                curEp[eo + 1u] = static_cast<uint8_t>(r1 << 3u);
                curEp[eo + 2u] = static_cast<uint8_t>(g0 << 4u);
                curEp[eo + 3u] = static_cast<uint8_t>(g1 << 4u);
                curEp[eo + 4u] = static_cast<uint8_t>(b0 << 4u);
                curEp[eo + 5u] = static_cast<uint8_t>(b1 << 4u);
            }
            curEp[6] = 0u; curEp[7] = 0u; curEp[14] = 0u; curEp[15] = 0u;
            break;
        }
        case 2u: {
            static constexpr uint8_t kChMap[3][3] = {{2u, 3u, 4u}, {6u, 7u, 8u}, {10u, 5u, 9u}};
            for (uint32_t s = 0u; s < 3u; ++s) {
                const uint32_t eo = s * 8u;
                uint8_t r0, r1, g0, g1, b0, b1;
                addCh(eo + 0u, kChMap[s][0], 5u, r0, r1);
                addCh(eo + 2u, kChMap[s][1], 5u, g0, g1);
                addCh(eo + 4u, kChMap[s][2], 5u, b0, b1);
                eps[s][0][0] = r0; eps[s][0][1] = g0; eps[s][0][2] = b0;
                eps[s][1][0] = r1; eps[s][1][1] = g1; eps[s][1][2] = b1;
                curEp[eo + 0u] = static_cast<uint8_t>(r0 << 3u);
                curEp[eo + 1u] = static_cast<uint8_t>(r1 << 3u);
                curEp[eo + 2u] = static_cast<uint8_t>(g0 << 3u);
                curEp[eo + 3u] = static_cast<uint8_t>(g1 << 3u);
                curEp[eo + 4u] = static_cast<uint8_t>(b0 << 3u);
                curEp[eo + 5u] = static_cast<uint8_t>(b1 << 3u);
            }
            curEp[6] = 0u; curEp[7] = 0u; curEp[14] = 0u; curEp[15] = 0u;
            break;
        }
        default:
            return false;
        }

        // Primary indices
        const uint8_t nb = kBc7PriNb[mode];
        const uint8_t imask = static_cast<uint8_t>((1u << nb) - 1u);
        const uint8_t amask = static_cast<uint8_t>((1u << (nb - 1u)) - 1u);
        const uint8_t ish = static_cast<uint8_t>(4u - nb);
        int8_t dPri[16];
        DecodeIdxDeltas(em.evenSym, sym, nb, 11u, 12u, 13u, 14u, dPri);
        uint8_t curPri[16];
        for (uint32_t p = 0u; p < 16u; ++p) {
            curPri[p] = static_cast<uint8_t>((static_cast<uint32_t>(baseIdx[p] >> ish) +
                                              static_cast<uint32_t>(static_cast<int32_t>(dPri[p]))) & imask);
        }
        curPri[0] &= amask;
        if (mode == 0u || mode == 2u) {
            curPri[kBc7Anch3_1[param]] &= amask;
            curPri[kBc7Anch3_2[param]] &= amask;
        } else if (mode == 1u || mode == 3u || mode == 7u) {
            curPri[kBc7Anch2[param]] &= amask;
        }

        // Secondary indices
        uint8_t curSec[16]{};
        if (mode == 4u || mode == 5u) {
            int8_t dSec[16];
            DecodeIdxDeltas(em.evenSym, sym, 2u, 6u, 7u, 8u, 10u, dSec);
            for (uint32_t p = 0u; p < 16u; ++p) {
                curSec[p] = static_cast<uint8_t>((static_cast<uint32_t>(baseIdx2[p]) +
                                                  static_cast<uint32_t>(static_cast<int32_t>(dSec[p]))) & 3u);
            }
            curSec[0] &= 1u;
        }

        // Write rings
        const uint32_t slot = b & 0xFFu;
        std::memcpy(em.epRing[slot], curEp, 22u);
        for (uint32_t p = 0u; p < 16u; ++p) {
            em.idxRing[slot][p] = static_cast<uint8_t>(curPri[p] << ish);
        }
        std::memcpy(em.idx2Ring[slot], curSec, 16u);

        // Pack 128-bit DirectX BC7 block
        Bits128 bits{};
        bits.Push(1u << mode, static_cast<uint32_t>(mode) + 1u);
        switch (mode) {
        case 0u: {
            bits.Push(param, 4u);
            for (uint32_t c = 0u; c < 3u; ++c) {
                for (uint32_t s = 0u; s < 3u; ++s) {
                    bits.Push(eps[s][0][c], 4u);
                    bits.Push(eps[s][1][c], 4u);
                }
            }
            for (uint32_t s = 0u; s < 3u; ++s) {
                bits.Push(pbits[s][0], 1u);
                bits.Push(pbits[s][1], 1u);
            }
            const uint8_t a1 = kBc7Anch3_1[param];
            const uint8_t a2 = kBc7Anch3_2[param];
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curPri[p], (p == 0u || p == a1 || p == a2) ? 2u : 3u);
            }
            break;
        }
        case 1u: {
            bits.Push(param, 6u);
            for (uint32_t c = 0u; c < 3u; ++c) {
                for (uint32_t s = 0u; s < 2u; ++s) {
                    bits.Push(eps[s][0][c], 6u);
                    bits.Push(eps[s][1][c], 6u);
                }
            }
            bits.Push(pbits[0][0], 1u);
            bits.Push(pbits[1][0], 1u);
            const uint8_t a1 = kBc7Anch2[param];
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curPri[p], (p == 0u || p == a1) ? 2u : 3u);
            }
            break;
        }
        case 2u: {
            bits.Push(param, 6u);
            for (uint32_t c = 0u; c < 3u; ++c) {
                for (uint32_t s = 0u; s < 3u; ++s) {
                    bits.Push(eps[s][0][c], 5u);
                    bits.Push(eps[s][1][c], 5u);
                }
            }
            const uint8_t a1 = kBc7Anch3_1[param];
            const uint8_t a2 = kBc7Anch3_2[param];
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curPri[p], (p == 0u || p == a1 || p == a2) ? 1u : 2u);
            }
            break;
        }
        case 3u: {
            bits.Push(param, 6u);
            for (uint32_t c = 0u; c < 3u; ++c) {
                for (uint32_t s = 0u; s < 2u; ++s) {
                    bits.Push(eps[s][0][c], 7u);
                    bits.Push(eps[s][1][c], 7u);
                }
            }
            for (uint32_t s = 0u; s < 2u; ++s) {
                bits.Push(pbits[s][0], 1u);
                bits.Push(pbits[s][1], 1u);
            }
            const uint8_t a1 = kBc7Anch2[param];
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curPri[p], (p == 0u || p == a1) ? 1u : 2u);
            }
            break;
        }
        case 4u: {
            const uint8_t rot  = param >> 1u;
            const uint8_t idxm = param & 1u;
            bits.Push(rot, 2u);
            bits.Push(idxm, 1u);
            if (rot >= 1u && rot <= 3u) {
                std::swap(eps[0][0][rot - 1u], eps[0][0][3]);
                std::swap(eps[0][1][rot - 1u], eps[0][1][3]);
            }
            for (uint32_t c = 0u; c < 3u; ++c) {
                bits.Push(eps[0][0][c], 5u);
                bits.Push(eps[0][1][c], 5u);
            }
            bits.Push(eps[0][0][3], 6u);
            bits.Push(eps[0][1][3], 6u);
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curSec[p], (p == 0u) ? 1u : 2u);
            }
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curPri[p], (p == 0u) ? 2u : 3u);
            }
            break;
        }
        case 5u: {
            const uint8_t rot = param;
            bits.Push(rot, 2u);
            if (rot >= 1u && rot <= 3u) {
                std::swap(eps[0][0][rot - 1u], eps[0][0][3]);
                std::swap(eps[0][1][rot - 1u], eps[0][1][3]);
            }
            for (uint32_t c = 0u; c < 3u; ++c) {
                bits.Push(eps[0][0][c], 7u);
                bits.Push(eps[0][1][c], 7u);
            }
            bits.Push(eps[0][0][3], 8u);
            bits.Push(eps[0][1][3], 8u);
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curPri[p], (p == 0u) ? 1u : 2u);
            }
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curSec[p], (p == 0u) ? 1u : 2u);
            }
            break;
        }
        case 6u: {
            for (uint32_t c = 0u; c < 4u; ++c) {
                bits.Push(eps[0][0][c], 7u);
                bits.Push(eps[0][1][c], 7u);
            }
            bits.Push(pbits[0][0], 1u);
            bits.Push(pbits[0][1], 1u);
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curPri[p], (p == 0u) ? 3u : 4u);
            }
            break;
        }
        case 7u: {
            bits.Push(param, 6u);
            for (uint32_t c = 0u; c < 4u; ++c) {
                for (uint32_t s = 0u; s < 2u; ++s) {
                    bits.Push(eps[s][0][c], 5u);
                    bits.Push(eps[s][1][c], 5u);
                }
            }
            for (uint32_t s = 0u; s < 2u; ++s) {
                bits.Push(pbits[s][0], 1u);
                bits.Push(pbits[s][1], 1u);
            }
            const uint8_t a1 = kBc7Anch2[param];
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curPri[p], (p == 0u || p == a1) ? 1u : 2u);
            }
            break;
        }
        default:
            return false;
        }

        bits.Store(em.outPtr + static_cast<size_t>(b) * 16u);
        return true;
}

// -----------------------------------------------------------------------------
// BC6H (0x18) Full 14-Mode Online Emitter (matches bc6h_decoder.py m11_yz='keep')
// -----------------------------------------------------------------------------

struct Bc6hModeSpec {
    uint8_t modeBits;
    uint8_t is2Sub;
    uint8_t xform;
    uint8_t epB;
    uint8_t db0, db1, db2;
};

constexpr Bc6hModeSpec kBc6hModes[14] = {
    {0x00u, 1u, 1u, 10u,  5u,  5u,  5u}, // m=0  (Mode 1)
    {0x01u, 1u, 1u,  7u,  6u,  6u,  6u}, // m=1  (Mode 2)
    {0x02u, 1u, 1u, 11u,  5u,  4u,  4u}, // m=2  (Mode 3)
    {0x06u, 1u, 1u, 11u,  4u,  5u,  4u}, // m=3  (Mode 4)
    {0x0Au, 1u, 1u, 11u,  4u,  4u,  5u}, // m=4  (Mode 5)
    {0x0Eu, 1u, 1u,  9u,  5u,  5u,  5u}, // m=5  (Mode 6)
    {0x12u, 1u, 1u,  8u,  6u,  5u,  5u}, // m=6  (Mode 7)
    {0x16u, 1u, 1u,  8u,  5u,  6u,  5u}, // m=7  (Mode 8)
    {0x1Au, 1u, 1u,  8u,  5u,  5u,  6u}, // m=8  (Mode 9)
    {0x1Eu, 1u, 0u,  6u,  6u,  6u,  6u}, // m=9  (Mode 10)
    {0x03u, 0u, 0u, 10u, 10u, 10u, 10u}, // m=10 (Mode 11)
    {0x07u, 0u, 1u, 11u,  9u,  9u,  9u}, // m=11 (Mode 12)
    {0x0Bu, 0u, 1u, 12u,  8u,  8u,  8u}, // m=12 (Mode 13)
    {0x0Fu, 0u, 1u, 16u,  4u,  4u,  4u}, // m=13 (Mode 14)
};

#ifndef SCARLETT_BCPACK_AVX2_TU
inline void InitEmitter(Bc6HEmitterState& em, uint8_t* out) noexcept {
    em.outPtr = out;
    for (uint32_t i = 0u; i < 256u; ++i) {
        std::memcpy(em.wRing[i],   kBc6hPresets[i].w,   sizeof(em.wRing[i]));
        std::memcpy(em.xRing[i],   kBc6hPresets[i].x,   sizeof(em.xRing[i]));
        std::memcpy(em.yRing[i],   kBc6hPresets[i].y,   sizeof(em.yRing[i]));
        std::memcpy(em.zRing[i],   kBc6hPresets[i].z,   sizeof(em.zRing[i]));
        std::memcpy(em.idxRing[i], kBc6hPresets[i].idx, sizeof(em.idxRing[i]));
    }
}
#endif

inline bool EmitStep(Bc6HEmitterState& em, uint32_t step, const uint8_t sym[16]) noexcept {
    if ((step & 1u) == 0u) {
        std::memcpy(em.evenSym, sym, 16u);
        return true;
    }
    const uint32_t b = step >> 1u;
    uint8_t m = em.evenSym[15];
    if (m >= 14u) return false;
    const Bc6hModeSpec& sp = kBc6hModes[m];
    const uint8_t part = sp.is2Sub ? (sym[15] & 31u) : 0u;

    const uint8_t u1  = Interleave4(em.evenSym[1], sym[1]);
    const uint8_t u0  = Interleave4(em.evenSym[0], sym[0]);
    const uint8_t epd = static_cast<uint8_t>((static_cast<int32_t>(u1) + Unzig(u0)) & 0xFF);

    uint16_t bW0, bW1, bW2, bX0, bX1, bX2;
    uint8_t  bY0, bY1, bY2, bZ0, bZ1, bZ2;
    if (epd == 0u) {
        bW0 = bW1 = bW2 = 0x8000u;
        // All endpoint prediction lanes use biased zero, including transformed
        // delta endpoints. The raw representation flips the high bit.
        bX0 = bX1 = bX2 = 512u;
        bY0 = bY1 = bY2 = 32u;
        bZ0 = bZ1 = bZ2 = 32u;
    } else {
        const uint32_t src = (b - epd) & 0xFFu;
        bW0 = em.wRing[src][0]; bW1 = em.wRing[src][1]; bW2 = em.wRing[src][2];
        bX0 = em.xRing[src][0]; bX1 = em.xRing[src][1]; bX2 = em.xRing[src][2];
        bY0 = em.yRing[src][0]; bY1 = em.yRing[src][1]; bY2 = em.yRing[src][2];
        bZ0 = em.zRing[src][0]; bZ1 = em.zRing[src][1]; bZ2 = em.zRing[src][2];
    }

    const uint8_t sh = static_cast<uint8_t>(16u - sp.epB);
    const uint32_t epMask = (sp.epB == 16u) ? 0xFFFFu : ((1u << sp.epB) - 1u);
    const uint32_t rw = (static_cast<uint32_t>(bW0 >> sh) + static_cast<uint32_t>(Unzig32(IleaveEo(em.evenSym[2], sym[2], sp.epB)))) & epMask;
    const uint32_t gw = (static_cast<uint32_t>(bW1 >> sh) + static_cast<uint32_t>(Unzig32(IleaveEo(em.evenSym[3], sym[3], sp.epB)))) & epMask;
    const uint32_t bw = (static_cast<uint32_t>(bW2 >> sh) + static_cast<uint32_t>(Unzig32(IleaveEo(em.evenSym[4], sym[4], sp.epB)))) & epMask;

    const uint32_t rx = (static_cast<uint32_t>(bX0 >> (10u - sp.db0)) + static_cast<uint32_t>(Unzig32(IleaveEo(em.evenSym[5], sym[5], sp.db0)))) & ((1u << sp.db0) - 1u);
    const uint32_t gx = (static_cast<uint32_t>(bX1 >> (10u - sp.db1)) + static_cast<uint32_t>(Unzig32(IleaveEo(em.evenSym[6], sym[6], sp.db1)))) & ((1u << sp.db1) - 1u);
    const uint32_t bx = (static_cast<uint32_t>(bX2 >> (10u - sp.db2)) + static_cast<uint32_t>(Unzig32(IleaveEo(em.evenSym[7], sym[7], sp.db2)))) & ((1u << sp.db2) - 1u);

    uint32_t ry = 0u, gy = 0u, by = 0u, rz = 0u, gz = 0u, bz = 0u;
    uint8_t nb, imask, ish;
    if (sp.is2Sub) {
        ry = (static_cast<uint32_t>(bY0 >> (6u - sp.db0)) + static_cast<uint32_t>(Unzig(em.evenSym[8])))  & ((1u << sp.db0) - 1u);
        gy = (static_cast<uint32_t>(bY1 >> (6u - sp.db1)) + static_cast<uint32_t>(Unzig(em.evenSym[9])))  & ((1u << sp.db1) - 1u);
        by = (static_cast<uint32_t>(bY2 >> (6u - sp.db2)) + static_cast<uint32_t>(Unzig(em.evenSym[10]))) & ((1u << sp.db2) - 1u);
        rz = (static_cast<uint32_t>(bZ0 >> (6u - sp.db0)) + static_cast<uint32_t>(Unzig(sym[8])))         & ((1u << sp.db0) - 1u);
        gz = (static_cast<uint32_t>(bZ1 >> (6u - sp.db1)) + static_cast<uint32_t>(Unzig(sym[9])))         & ((1u << sp.db1) - 1u);
        bz = (static_cast<uint32_t>(bZ2 >> (6u - sp.db2)) + static_cast<uint32_t>(Unzig(sym[10])))        & ((1u << sp.db2) - 1u);
        nb = 3u; imask = 7u; ish = 1u;
    } else {
        nb = 4u; imask = 15u; ish = 0u;
    }

    int8_t dPri[16];
    DecodeIdxDeltas(em.evenSym, sym, nb, 11u, 12u, 13u, 14u, dPri);
    uint8_t curIdx[16];
    if (u1 == 0u) {
        const uint32_t baseI = 8u >> ish;
        for (uint32_t p = 0u; p < 16u; ++p) {
            curIdx[p] = static_cast<uint8_t>((baseI + static_cast<uint32_t>(static_cast<int32_t>(dPri[p]))) & imask);
        }
    } else {
        const uint8_t* bI = em.idxRing[(b - u1) & 0xFFu];
        for (uint32_t p = 0u; p < 16u; ++p) {
            curIdx[p] = static_cast<uint8_t>((static_cast<uint32_t>(bI[p] >> ish) +
                                              static_cast<uint32_t>(static_cast<int32_t>(dPri[p]))) & imask);
        }
    }
    // Preserve full predictor indices; only the packed anchor fields omit
    // their high bit. Truncating history corrupts later referenced blocks.
    // Update rings (W stored in raw unreversed bit order, MSB-aligned)
    const uint32_t slot = b & 0xFFu;
    em.wRing[slot][0] = static_cast<uint16_t>(rw << sh);
    em.wRing[slot][1] = static_cast<uint16_t>(gw << sh);
    em.wRing[slot][2] = static_cast<uint16_t>(bw << sh);
    em.xRing[slot][0] = static_cast<uint16_t>(rx << (10u - sp.db0));
    em.xRing[slot][1] = static_cast<uint16_t>(gx << (10u - sp.db1));
    em.xRing[slot][2] = static_cast<uint16_t>(bx << (10u - sp.db2));
    if (sp.is2Sub) {
        em.yRing[slot][0] = static_cast<uint8_t>(ry << (6u - sp.db0));
        em.yRing[slot][1] = static_cast<uint8_t>(gy << (6u - sp.db1));
        em.yRing[slot][2] = static_cast<uint8_t>(by << (6u - sp.db2));
        em.zRing[slot][0] = static_cast<uint8_t>(rz << (6u - sp.db0));
        em.zRing[slot][1] = static_cast<uint8_t>(gz << (6u - sp.db1));
        em.zRing[slot][2] = static_cast<uint8_t>(bz << (6u - sp.db2));
    } else {
        // Single-subset history still defines both absent endpoint rows.
        // Re-express the biased base at delta precision, then retain the
        // upper six bits used by subsequent two-subset predictors.
        const uint32_t w[3] = {rw, gw, bw};
        const uint32_t x[3] = {rx, gx, bx};
        const uint8_t db[3] = {sp.db0, sp.db1, sp.db2};
        for (uint32_t c = 0; c < 3u; ++c) {
            const uint16_t biasedW = static_cast<uint16_t>((w[c] ^ (1u << (sp.epB - 1u))) << (16u - db[c]));
            em.yRing[slot][c] = static_cast<uint8_t>((biasedW ^ 0x8000u) >> 10u);
            em.zRing[slot][c] = static_cast<uint8_t>((x[c] << (16u - db[c])) >> 10u);
        }
    }
    for (uint32_t p = 0u; p < 16u; ++p) {
        em.idxRing[slot][p] = static_cast<uint8_t>(curIdx[p] << ish);
    }

        // Pack 128-bit DirectX BC6H block.
        // Note: For m=12 (rw[11:10]@43..44) and m=13 (rw[15:10]@39..44), hardware raw bit order
        // already matches the DirectX reversed-MSB bitstream segment order directly (double reversal cancels).
        Bits128 bits{};
        bits.lo = static_cast<uint64_t>(sp.modeBits);
        switch (m) {
        case 0u:
            bits.PutAt(5u,  rw, 10u); bits.PutAt(15u, gw, 10u); bits.PutAt(25u, bw, 10u);
            bits.PutAt(35u, rx,  5u); bits.PutAt(45u, gx,  5u); bits.PutAt(55u, bx,  5u);
            bits.PutAt(65u, ry,  5u); bits.PutAt(41u, gy,  4u); bits.PutAt(2u,  gy >> 4u, 1u);
            bits.PutAt(61u, by,  4u); bits.PutAt(3u,  by >> 4u, 1u);
            bits.PutAt(71u, rz,  5u); bits.PutAt(51u, gz,  4u); bits.PutAt(40u, gz >> 4u, 1u);
            bits.PutAt(50u, bz, 1u); bits.PutAt(60u, bz >> 1u, 1u); bits.PutAt(70u, bz >> 2u, 1u);
            bits.PutAt(76u, bz >> 3u, 1u); bits.PutAt(4u, bz >> 4u, 1u);
            break;
        case 1u:
            bits.PutAt(5u,  rw,  7u); bits.PutAt(15u, gw,  7u); bits.PutAt(25u, bw,  7u);
            bits.PutAt(35u, rx,  6u); bits.PutAt(45u, gx,  6u); bits.PutAt(55u, bx,  6u);
            bits.PutAt(65u, ry,  6u);
            bits.PutAt(41u, gy,  4u); bits.PutAt(24u, gy >> 4u, 1u); bits.PutAt(2u, gy >> 5u, 1u);
            // Mode 2 (prefix 01): G3 high bits precede R0; B2 high bits
            // occupy the gaps after R0 and G0 respectively.
            bits.PutAt(61u, by,  4u); bits.PutAt(14u, by >> 4u, 1u); bits.PutAt(22u, by >> 5u, 1u);
            bits.PutAt(71u, rz,  6u);
            bits.PutAt(51u, gz,  4u); bits.PutAt(3u, gz >> 4u, 1u); bits.PutAt(4u, gz >> 5u, 1u);
            bits.PutAt(12u, bz,  2u); bits.PutAt(23u, bz >> 2u, 1u); bits.PutAt(32u, bz >> 3u, 1u);
            bits.PutAt(34u, bz >> 4u, 1u); bits.PutAt(33u, bz >> 5u, 1u);
            break;
        case 2u:
            bits.PutAt(5u,  rw, 10u); bits.PutAt(40u, rw >> 10u, 1u);
            bits.PutAt(15u, gw, 10u); bits.PutAt(49u, gw >> 10u, 1u);
            bits.PutAt(25u, bw, 10u); bits.PutAt(59u, bw >> 10u, 1u);
            bits.PutAt(35u, rx,  5u); bits.PutAt(45u, gx,  4u); bits.PutAt(55u, bx,  4u);
            bits.PutAt(65u, ry,  5u); bits.PutAt(41u, gy,  4u); bits.PutAt(61u, by,  4u);
            bits.PutAt(71u, rz,  5u); bits.PutAt(51u, gz,  4u);
            bits.PutAt(50u, bz, 1u); bits.PutAt(60u, bz >> 1u, 1u);
            bits.PutAt(70u, bz >> 2u, 1u); bits.PutAt(76u, bz >> 3u, 1u);
            break;
        case 3u:
            bits.PutAt(5u,  rw, 10u); bits.PutAt(39u, rw >> 10u, 1u);
            bits.PutAt(15u, gw, 10u); bits.PutAt(50u, gw >> 10u, 1u);
            bits.PutAt(25u, bw, 10u); bits.PutAt(59u, bw >> 10u, 1u);
            bits.PutAt(35u, rx,  4u); bits.PutAt(45u, gx,  5u); bits.PutAt(55u, bx,  4u);
            bits.PutAt(65u, ry,  4u); bits.PutAt(41u, gy,  4u); bits.PutAt(75u, gy >> 4u, 1u);
            bits.PutAt(61u, by,  4u);
            bits.PutAt(71u, rz,  4u); bits.PutAt(51u, gz,  4u); bits.PutAt(40u, gz >> 4u, 1u);
            bits.PutAt(69u, bz, 1u); bits.PutAt(60u, bz >> 1u, 1u);
            bits.PutAt(70u, bz >> 2u, 1u); bits.PutAt(76u, bz >> 3u, 1u);
            break;
        case 4u:
            bits.PutAt(5u,  rw, 10u); bits.PutAt(39u, rw >> 10u, 1u);
            bits.PutAt(15u, gw, 10u); bits.PutAt(49u, gw >> 10u, 1u);
            bits.PutAt(25u, bw, 10u); bits.PutAt(60u, bw >> 10u, 1u);
            bits.PutAt(35u, rx,  4u); bits.PutAt(45u, gx,  4u); bits.PutAt(55u, bx,  5u);
            bits.PutAt(65u, ry,  4u); bits.PutAt(41u, gy,  4u);
            bits.PutAt(61u, by,  4u); bits.PutAt(40u, by >> 4u, 1u);
            bits.PutAt(71u, rz,  4u); bits.PutAt(51u, gz,  4u);
            bits.PutAt(50u, bz, 1u); bits.PutAt(69u, bz >> 1u, 1u);
            bits.PutAt(70u, bz >> 2u, 1u); bits.PutAt(76u, bz >> 3u, 1u); bits.PutAt(75u, bz >> 4u, 1u);
            break;
        case 5u:
            bits.PutAt(5u,  rw,  9u); bits.PutAt(15u, gw,  9u); bits.PutAt(25u, bw,  9u);
            bits.PutAt(35u, rx,  5u); bits.PutAt(45u, gx,  5u); bits.PutAt(55u, bx,  5u);
            bits.PutAt(65u, ry,  5u);
            bits.PutAt(41u, gy,  4u); bits.PutAt(24u, gy >> 4u, 1u);
            bits.PutAt(61u, by,  4u); bits.PutAt(14u, by >> 4u, 1u);
            bits.PutAt(71u, rz,  5u);
            bits.PutAt(51u, gz,  4u); bits.PutAt(40u, gz >> 4u, 1u);
            bits.PutAt(50u, bz, 1u); bits.PutAt(60u, bz >> 1u, 1u);
            bits.PutAt(70u, bz >> 2u, 1u); bits.PutAt(76u, bz >> 3u, 1u); bits.PutAt(34u, bz >> 4u, 1u);
            break;
        case 6u:
            bits.PutAt(5u,  rw,  8u); bits.PutAt(15u, gw,  8u); bits.PutAt(25u, bw,  8u);
            bits.PutAt(35u, rx,  6u); bits.PutAt(45u, gx,  5u); bits.PutAt(55u, bx,  5u);
            bits.PutAt(65u, ry,  6u);
            bits.PutAt(41u, gy,  4u); bits.PutAt(24u, gy >> 4u, 1u);
            bits.PutAt(61u, by,  4u); bits.PutAt(14u, by >> 4u, 1u);
            bits.PutAt(71u, rz,  6u);
            bits.PutAt(51u, gz,  4u); bits.PutAt(13u, gz >> 4u, 1u);
            bits.PutAt(50u, bz, 1u); bits.PutAt(60u, bz >> 1u, 1u);
            bits.PutAt(23u, bz >> 2u, 1u); bits.PutAt(33u, bz >> 3u, 1u); bits.PutAt(34u, bz >> 4u, 1u);
            break;
        case 7u:
            bits.PutAt(5u,  rw,  8u); bits.PutAt(15u, gw,  8u); bits.PutAt(25u, bw,  8u);
            bits.PutAt(35u, rx,  5u); bits.PutAt(45u, gx,  6u); bits.PutAt(55u, bx,  5u);
            bits.PutAt(65u, ry,  5u);
            bits.PutAt(41u, gy,  4u); bits.PutAt(24u, gy >> 4u, 1u); bits.PutAt(23u, gy >> 5u, 1u);
            bits.PutAt(61u, by,  4u); bits.PutAt(14u, by >> 4u, 1u);
            bits.PutAt(71u, rz,  5u);
            bits.PutAt(51u, gz,  4u); bits.PutAt(40u, gz >> 4u, 1u); bits.PutAt(33u, gz >> 5u, 1u);
            bits.PutAt(13u, bz, 1u); bits.PutAt(60u, bz >> 1u, 1u);
            bits.PutAt(70u, bz >> 2u, 1u); bits.PutAt(76u, bz >> 3u, 1u); bits.PutAt(34u, bz >> 4u, 1u);
            break;
        case 8u:
            bits.PutAt(5u,  rw,  8u); bits.PutAt(15u, gw,  8u); bits.PutAt(25u, bw,  8u);
            bits.PutAt(35u, rx,  5u); bits.PutAt(45u, gx,  5u); bits.PutAt(55u, bx,  6u);
            bits.PutAt(65u, ry,  5u);
            bits.PutAt(41u, gy,  4u); bits.PutAt(24u, gy >> 4u, 1u);
            bits.PutAt(61u, by,  4u); bits.PutAt(14u, by >> 4u, 1u); bits.PutAt(23u, by >> 5u, 1u);
            bits.PutAt(71u, rz,  5u);
            bits.PutAt(51u, gz,  4u); bits.PutAt(40u, gz >> 4u, 1u);
            bits.PutAt(50u, bz, 1u); bits.PutAt(13u, bz >> 1u, 1u); bits.PutAt(70u, bz >> 2u, 1u);
            bits.PutAt(76u, bz >> 3u, 1u); bits.PutAt(34u, bz >> 4u, 1u); bits.PutAt(33u, bz >> 5u, 1u);
            break;
        case 9u:
            bits.PutAt(5u,  rw,  6u); bits.PutAt(15u, gw,  6u); bits.PutAt(25u, bw,  6u);
            bits.PutAt(35u, rx,  6u); bits.PutAt(45u, gx,  6u); bits.PutAt(55u, bx,  6u);
            bits.PutAt(65u, ry,  6u);
            bits.PutAt(41u, gy,  4u); bits.PutAt(24u, gy >> 4u, 1u); bits.PutAt(21u, gy >> 5u, 1u);
            bits.PutAt(61u, by,  4u); bits.PutAt(14u, by >> 4u, 1u); bits.PutAt(22u, by >> 5u, 1u);
            bits.PutAt(71u, rz,  6u);
            bits.PutAt(51u, gz,  4u); bits.PutAt(11u, gz >> 4u, 1u); bits.PutAt(31u, gz >> 5u, 1u);
            bits.PutAt(12u, bz,  2u); bits.PutAt(23u, bz >> 2u, 1u); bits.PutAt(32u, bz >> 3u, 1u);
            bits.PutAt(34u, bz >> 4u, 1u); bits.PutAt(33u, bz >> 5u, 1u);
            break;
        case 10u:
            bits.PutAt(5u,  rw, 10u); bits.PutAt(15u, gw, 10u); bits.PutAt(25u, bw, 10u);
            bits.PutAt(35u, rx, 10u); bits.PutAt(45u, gx, 10u); bits.PutAt(55u, bx, 10u);
            break;
        case 11u:
            bits.PutAt(5u,  rw, 10u); bits.PutAt(44u, rw >> 10u, 1u);
            bits.PutAt(15u, gw, 10u); bits.PutAt(54u, gw >> 10u, 1u);
            bits.PutAt(25u, bw, 10u); bits.PutAt(64u, bw >> 10u, 1u);
            bits.PutAt(35u, rx,  9u); bits.PutAt(45u, gx,  9u); bits.PutAt(55u, bx,  9u);
            break;
        case 12u:
            bits.PutAt(5u,  rw, 10u); bits.PutAt(43u, rw >> 10u, 2u);
            bits.PutAt(15u, gw, 10u); bits.PutAt(53u, gw >> 10u, 2u);
            bits.PutAt(25u, bw, 10u); bits.PutAt(63u, bw >> 10u, 2u);
            bits.PutAt(35u, rx,  8u); bits.PutAt(45u, gx,  8u); bits.PutAt(55u, bx,  8u);
            break;
        case 13u:
            bits.PutAt(5u,  rw, 10u); bits.PutAt(39u, rw >> 10u, 6u);
            bits.PutAt(15u, gw, 10u); bits.PutAt(49u, gw >> 10u, 6u);
            bits.PutAt(25u, bw, 10u); bits.PutAt(59u, bw >> 10u, 6u);
            bits.PutAt(35u, rx,  4u); bits.PutAt(45u, gx,  4u); bits.PutAt(55u, bx,  4u);
            break;
        default:
            return false;
        }

        if (sp.is2Sub) {
            bits.PutAt(77u, part, 5u);
            bits.pos = 82u;
            const uint8_t a1 = kBc7Anch2[part];
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curIdx[p], (p == 0u || p == a1) ? 2u : 3u);
            }
        } else {
            bits.pos = 65u;
            for (uint32_t p = 0u; p < 16u; ++p) {
                bits.Push(curIdx[p], (p == 0u) ? 3u : 4u);
            }
        }

        bits.Store(em.outPtr + static_cast<size_t>(b) * 16u);
        return true;
}

// =============================================================================
// Unified 12/16-Channel Scarlett rANS Deinterleaver (exact decoder_v6.py parity)
// Zero heap allocations; all state lives on the caller's stack.
// =============================================================================

inline void SimdTablesSetChannel(SimdChunkTables& stbl, uint32_t c, const FastRansTable& t) noexcept {
    // Permute 16-bit table lanes into vpackusdw order [0..3, 8..11 | 4..7, 12..15]
    // so AVX2 skips vpermq on vr and uses 1-cycle vpunpcklwd/hwd instead of vextracti128+vpmovzxwd.
    const uint32_t p = (c & 3u) | ((c & 8u) >> 1u) | ((c & 4u) << 1u);
    for (uint32_t i = 0u; i < 8u; ++i) {
        stbl.knotBiased[i][p] = t.knotEndBiased[i];
    }
    stbl.baseXor[0][p] = t.baseXor[0];
    stbl.freqXor[0][p] = t.freqXor[0];
    for (uint32_t k = 1u; k < 9u; ++k) {
        stbl.baseXor[k][p] = t.baseXor[k];
        stbl.freqXor[k][p] = t.freqXor[k];
        const uint32_t rXor = t.rcp31Xor[k];
        if (c < 8u) {
            stbl.rcp31LoXor[k][c] = rXor;
        } else {
            stbl.rcp31HiXor[k][c - 8u] = rXor;
        }
    }
    const uint8_t oldEff = stbl.chEff[c];
    stbl.chEff[c] = t.eff;
    if (c < 8u) {
        if (t.eff >= stbl.maxEffLo) {
            stbl.maxEffLo = t.eff;
        } else if (oldEff == stbl.maxEffLo) {
            uint8_t mLo = 0u;
            for (uint32_t i = 0u; i < 8u; ++i) {
                if (stbl.chEff[i] > mLo) {
                    mLo = stbl.chEff[i];
                }
            }
            stbl.maxEffLo = mLo;
        }
    } else {
        if (t.eff >= stbl.maxEffHi) {
            stbl.maxEffHi = t.eff;
        } else if (oldEff == stbl.maxEffHi) {
            uint8_t mHi = 0u;
            for (uint32_t i = 8u; i < 16u; ++i) {
                if (stbl.chEff[i] > mHi) {
                    mHi = stbl.chEff[i];
                }
            }
            stbl.maxEffHi = mHi;
        }
    }
    stbl.maxEff = (stbl.maxEffLo > stbl.maxEffHi) ? stbl.maxEffLo : stbl.maxEffHi;
}

inline bool HotIsInRh(const StreamHotState& hs, uint32_t c) noexcept {
    return (hs.inRhMask & (1u << c)) != 0u;
}

inline bool HotFifoEmpty(const StreamHotState& hs, uint32_t c) noexcept {
    return hs.fifoCount[c] == 0u;
}

inline bool HotIsDone(const StreamHotState& hs, uint32_t c) noexcept {
    return !HotIsInRh(hs, c) && hs.state[c] == kRansL && hs.fifoCount[c] == 0u && hs.rem[c] == 0u;
}

inline void HotSetState(StreamHotState& hs, uint32_t c, uint32_t x) noexcept {
    hs.state[c] = x;
    const uint32_t bit = 1u << c;
    if (x < kRansL) {
        hs.ltLMask |= bit;
    } else {
        hs.ltLMask &= ~bit;
    }
}

inline bool HotPushFifo(StreamHotState& hs, uint32_t c, uint8_t v) noexcept {
    const uint32_t fc = hs.fifoCount[c];
    if (fc >= 4u) {
        return false;
    }
    hs.fifoBytes[c] |= (static_cast<uint32_t>(v) << (fc * 8u));
    hs.fifoCount[c] = fc + 1u;
    hs.fifoNonEmptyMask |= (1u << c);
    return true;
}

inline uint8_t HotPopFifo(StreamHotState& hs, uint32_t c) noexcept {
    const uint8_t v = static_cast<uint8_t>(hs.fifoBytes[c] & 0xFFu);
    hs.fifoBytes[c] >>= 8u;
    const uint32_t fc = hs.fifoCount[c] - 1u;
    hs.fifoCount[c] = fc;
    if (fc == 0u) {
        hs.fifoNonEmptyMask &= ~(1u << c);
    }
    return v;
}

inline void HotClearFifo(StreamHotState& hs, uint32_t c) noexcept {
    hs.fifoBytes[c] = 0u;
    hs.fifoCount[c] = 0u;
    hs.fifoNonEmptyMask &= ~(1u << c);
}

inline void HotSetTable(StreamHotState& hs, uint32_t c, const FastRansTable* t) noexcept {
    hs.tbl[c] = t;
    if (t) {
        SimdTablesSetChannel(hs.stbl, c, *t);
    }
}

inline void ResetReheadState(StreamHotState& hs, ChannelRhState& rh, uint32_t ch) noexcept {
    hs.inRhMask |= (1u << ch);
    rh.rhBufLen = 0u;
    rh.rhHl     = 0u;
    rh.rhHasTot = false;
    rh.rhTot    = 0u;
    rh.rhHasTgt = false;
    rh.rhTgt    = 0u;
    rh.rhTbl    = nullptr;
}

__declspec(noinline) bool PullReheadByte(
    StreamHotState& hs,
    ChannelRhState& rh,
    uint8_t baseBw,
    uint32_t ch,
    uint8_t v) noexcept {
    if (rh.rhBufLen >= sizeof(rh.rhBuf)) {
        return false;
    }
    rh.rhBuf[rh.rhBufLen++] = v;
    if (!rh.rhHasTot) {
        if (rh.rhBufLen == 1u && (rh.rhBuf[0] & 0x10u) == 0u) {
            return false;
        }
        const bool l16 = ((rh.rhBuf[0] >> 5u) & 1u) != 0u;
        rh.rhHl = l16 ? 3u : 2u;
        if (!l16 && rh.rhBufLen == 2u) {
            const uint32_t pay = static_cast<uint32_t>(rh.rhBuf[1]) + 1u;
            if (pay < 4u) {
                return false;
            }
            rh.rhTot = 2u + pay;
            rh.rhHasTot = true;
        } else if (l16 && rh.rhBufLen == 3u) {
            const uint32_t pay =
                (static_cast<uint32_t>(rh.rhBuf[1]) | (static_cast<uint32_t>(rh.rhBuf[2]) << 8u)) + 257u;
            rh.rhTot = 3u + pay;
            rh.rhHasTot = true;
        }
    }
    if (rh.rhHasTot && !rh.rhHasTgt && rh.rhHl != 0u &&
        static_cast<uint32_t>(rh.rhBufLen) >= static_cast<uint32_t>(rh.rhHl) + 4u) {
        const uint8_t b0 = rh.rhBuf[0];
        const int eff = static_cast<int>(baseBw) - static_cast<int>((b0 >> 6u) & 3u);
        const uint8_t cv = static_cast<uint8_t>(b0 & 0x0Fu);
        rh.rhTbl = LookupRansTable(eff, cv);
        if (!rh.rhTbl) {
            return false;
        }
        rh.rhTgt = (std::min)(rh.rhTot, static_cast<uint32_t>(rh.rhHl) + 4u);
        rh.rhHasTgt = true;
    }
    if (rh.rhHasTgt && static_cast<uint32_t>(rh.rhBufLen) >= rh.rhTgt) {
        HotSetTable(hs, ch, rh.rhTbl);
        HotSetState(hs, ch, ReadBE32(&rh.rhBuf[rh.rhHl]));
        HotClearFifo(hs, ch);
        for (uint32_t i = static_cast<uint32_t>(rh.rhHl) + 4u; i < static_cast<uint32_t>(rh.rhBufLen); ++i) {
            if (!HotPushFifo(hs, ch, rh.rhBuf[i])) {
                return false;
            }
        }
        hs.rem[ch] = rh.rhTot - static_cast<uint32_t>(rh.rhBufLen);
        hs.inRhMask &= ~(1u << ch);
        rh.rhBufLen = 0u;
    }
    return true;
}

#ifndef SCARLETT_BCPACK_AVX2_TU

struct ChannelInitState {
    uint8_t                buf[16]{};
    uint8_t                bufLen   = 0u;
    uint8_t                hl       = 0u;
    bool                   hasTot   = false;
    uint32_t               tot      = 0u;
    bool                   hasTgt   = false;
    uint32_t               tgt      = 0u;
    const FastRansTable*   tbl      = nullptr;
    bool                   doneBlk0 = false;
    uint8_t                blk0Sym  = 0u;
    uint8_t                rhWait   = 0u;
    bool                   isRh     = false;
    bool                   initDone = false;
};

constexpr SimdChunkTables kDefaultSimdChunkTables = []() noexcept {
    SimdChunkTables stbl{};
    for (uint32_t i = 0u; i < 8u; ++i) {
        for (uint32_t c = 0u; c < 16u; ++c) {
            stbl.knotBiased[i][c] = static_cast<int16_t>(0x7FFF);
        }
    }
    for (uint32_t c = 0u; c < 16u; ++c) {
        stbl.baseXor[0][c] = 1u;
        stbl.freqXor[0][c] = 32767u;
    }
    return stbl;
}();

inline void InitStreamHotState(StreamHotState& hs) noexcept {
    for (uint32_t c = 0u; c < 16u; ++c) {
        hs.state[c] = kRansL | 1u;
    }
    std::memset(hs.rem, 0, sizeof(hs.rem));
    std::memset(hs.fifoBytes, 0, sizeof(hs.fifoBytes));
    std::memset(hs.fifoCount, 0, sizeof(hs.fifoCount));
    std::memset(hs.blkFs, 0, sizeof(hs.blkFs));
    std::memset(hs.tbl, 0, sizeof(hs.tbl));
    std::memcpy(&hs.stbl, &kDefaultSimdChunkTables, sizeof(SimdChunkTables));
    hs.inRhMask         = 0u;
    hs.ltLMask          = 0u;
    hs.fifoNonEmptyMask = 0u;
    hs.prevP2UChMask    = 0u;
    hs.prevP2Urg        = false;
}

inline BurstStatus DispatchFastBurstAvx2(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc1EmitterState& emitter) noexcept {
    return RunFastBurstAvx2_Bc1(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}
inline BurstStatus DispatchFastBurstAvx2(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc3EmitterState& emitter) noexcept {
    return RunFastBurstAvx2_Bc3(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}
inline BurstStatus DispatchFastBurstAvx2(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc4EmitterState& emitter) noexcept {
    return RunFastBurstAvx2_Bc4(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}
inline BurstStatus DispatchFastBurstAvx2(
    StreamHotState& hs, ChannelRhState rhs[12], const uint8_t bw[12],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc5EmitterState& emitter) noexcept {
    return RunFastBurstAvx2_Bc5(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}
inline BurstStatus DispatchFastBurstAvx2(
    StreamHotState& hs, ChannelRhState rhs[16], const uint8_t bw[16],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc6HEmitterState& emitter) noexcept {
    return RunFastBurstAvx2_Bc6H(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}
inline BurstStatus DispatchFastBurstAvx2(
    StreamHotState& hs, ChannelRhState rhs[16], const uint8_t bw[16],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc7EmitterState& emitter) noexcept {
    return RunFastBurstAvx2_Bc7(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}

// Scalar/SSE2 steady-state burst decoder fallback (used when CPU lacks AVX2).
template <uint32_t kNumChannels, typename Emitter>
__declspec(noinline) BurstStatus RunFastBurstScalar(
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
    uint32_t nonZeroRemMask = kAllChMask & ~remZeroMask;
    alignas(16) uint8_t stepSyms[16]{};
    uint32_t curBlk = blk;
    size_t curPos = pos;
    uint32_t fifoNonEmptyMask = hs.fifoNonEmptyMask;
    uint32_t ltLMask = hs.ltLMask;
    bool prevP2Urg = hs.prevP2Urg;
    uint32_t prevP2UChMask = hs.prevP2UChMask;

    for (uint32_t stepIdx = 0u; stepIdx < burst; ++stepIdx) {
        if (ltLMask != 0u || hs.inRhMask != 0u) {
            break;
        }
        const uint32_t origEbMask = nonZeroRemMask & ~fifoNonEmptyMask;
        uint32_t needP1Mask = origEbMask;
        uint32_t eqLMask = 0u;

        for (uint32_t c = 0u; c < kNumChannels; ++c) {
            uint32_t x = hs.state[c];
            if ((x & 0xFFFFu) == 0u) {
                hs.fifoNonEmptyMask = fifoNonEmptyMask;
                hs.ltLMask          = ltLMask;
                hs.prevP2Urg        = prevP2Urg;
                hs.prevP2UChMask    = prevP2UChMask;
                pos = curPos;
                blk = curBlk;
                return BurstStatus::DecFailed;
            }
            const RansStep rs = DecodeRansSymbol(x, *hs.tbl[c]);
            stepSyms[c] = rs.sym;
            hs.blkFs[c] = rs.freq;
            x = rs.nextX;
            uint32_t fc = hs.fifoCount[c];
            uint32_t fb = hs.fifoBytes[c];
            while (x < kRansL && fc > 0u) {
                x = (x << 8u) | (fb & 0xFFu);
                fb >>= 8u;
                --fc;
            }
            hs.state[c]     = x;
            hs.fifoBytes[c] = fb;
            hs.fifoCount[c] = fc;
            const uint32_t bit = 1u << c;
            if (fc == 0u) {
                fifoNonEmptyMask &= ~bit;
            }
            if (x < kRansL) {
                ltLMask |= bit;
            } else if (x == kRansL) {
                eqLMask |= bit;
            }
        }

        const uint32_t remZeroEvent = (ltLMask | (eqLMask & ~fifoNonEmptyMask)) & remZeroMask;
        if (remZeroEvent != 0u) {
            std::memcpy(outStepSyms, stepSyms, 16u);
            outEbMask           = origEbMask;
            outRemZeroEvent     = remZeroEvent;
            hs.fifoNonEmptyMask = fifoNonEmptyMask;
            hs.ltLMask          = ltLMask;
            hs.prevP2Urg        = prevP2Urg;
            hs.prevP2UChMask    = prevP2UChMask;
            pos = curPos;
            blk = curBlk;
            return BurstStatus::StepChDoneNeedSlowTail;
        }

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
                            hs.fifoNonEmptyMask = fifoNonEmptyMask;
                            hs.ltLMask          = ltLMask;
                            hs.prevP2Urg        = prevP2Urg;
                            hs.prevP2UChMask    = prevP2UChMask;
                            pos = curPos;
                            blk = curBlk;
                            return BurstStatus::PullFailed;
                        }
                    } else {
                        const uint32_t rRem = --hs.rem[c];
                        uint32_t x = hs.state[c];
                        if (x < kRansL) {
                            x = (x << 8u) | static_cast<uint32_t>(v);
                            if (rRem == 0u) {
                                remZeroMask |= bit;
                                nonZeroRemMask &= ~bit;
                                if (x < kRansL) {
                                    if (hs.blkFs[c] <= 256u && (x == (kRansL >> 8u) || x == (kRansL >> 16u))) {
                                        x = kRansL;
                                    } else {
                                        hs.fifoNonEmptyMask = fifoNonEmptyMask;
                                        hs.ltLMask          = ltLMask;
                                        hs.prevP2Urg        = prevP2Urg;
                                        hs.prevP2UChMask    = prevP2UChMask;
                                        pos = curPos;
                                        blk = curBlk;
                                        return BurstStatus::PullFailed;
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
                            hs.fifoBytes[c] = static_cast<uint32_t>(v);
                            hs.fifoCount[c] = 1u;
                            fifoNonEmptyMask |= bit;
                            if (rRem == 0u) {
                                remZeroMask |= bit;
                                nonZeroRemMask &= ~bit;
                            }
                        }
                    }
                    needP1Mask &= ~bit;
                } while (p1Mask != 0u && ++served < kFetchSlots);
                if (needP1Mask == 0u) {
                    break;
                }
            }
        }

        if (!EmitStep(emitter, curBlk - 1u, stepSyms)) {
            hs.fifoNonEmptyMask = fifoNonEmptyMask;
            hs.ltLMask          = ltLMask;
            hs.prevP2Urg        = prevP2Urg;
            hs.prevP2UChMask    = prevP2UChMask;
            pos = curPos;
            blk = curBlk;
            return BurstStatus::EmitterFailed;
        }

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
                        hs.fifoNonEmptyMask = fifoNonEmptyMask;
                        hs.ltLMask          = ltLMask;
                        hs.prevP2Urg        = prevP2Urg;
                        hs.prevP2UChMask    = prevP2UChMask;
                        pos = curPos;
                        blk = curBlk;
                        return BurstStatus::PullFailed;
                    }
                } else {
                    const uint32_t rRem = --hs.rem[c];
                    uint32_t x = hs.state[c];
                    if (x < kRansL) {
                        p2u = true;
                        curP2UChMask |= bit;
                        x = (x << 8u) | static_cast<uint32_t>(v);
                        if (rRem == 0u) {
                            remZeroMask |= bit;
                            nonZeroRemMask &= ~bit;
                            if (x < kRansL) {
                                if (hs.blkFs[c] <= 256u && (x == (kRansL >> 8u) || x == (kRansL >> 16u))) {
                                    x = kRansL;
                                } else {
                                    hs.fifoNonEmptyMask = fifoNonEmptyMask;
                                    hs.ltLMask          = ltLMask;
                                    hs.prevP2Urg        = prevP2Urg;
                                    hs.prevP2UChMask    = prevP2UChMask;
                                    pos = curPos;
                                    blk = curBlk;
                                    return BurstStatus::PullFailed;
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
                        hs.fifoBytes[c] = static_cast<uint32_t>(v);
                        hs.fifoCount[c] = 1u;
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
        ++curBlk;
    }

    hs.fifoNonEmptyMask = fifoNonEmptyMask;
    hs.ltLMask          = ltLMask;
    hs.prevP2Urg        = prevP2Urg;
    hs.prevP2UChMask    = prevP2UChMask;
    pos = curPos;
    blk = curBlk;
    return BurstStatus::Ok;
}

inline BurstStatus DispatchFastBurstAvx2(
    StreamHotState& hs, ChannelRhState rhs[15], const uint8_t bw[15],
    const uint8_t* raw, size_t& pos, uint32_t& blk, uint32_t burst, uint32_t remZeroMask,
    uint8_t outStepSyms[16], uint32_t& outEbMask, uint32_t& outRemZeroEvent,
    Bc2EmitterState& emitter) noexcept {
    return RunFastBurstScalar<15u>(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, outStepSyms, outEbMask, outRemZeroEvent, emitter);
}

template <uint32_t kNumChannels, typename Emitter>
bool DecodeChannelStream(
    const uint8_t* raw,
    size_t rawLen,
    const uint8_t bw[kNumChannels],
    uint32_t tb,
    Emitter& emitter,
    const char** outDiag,
    bool* outTouchedDst) noexcept {
    static_assert(kNumChannels >= 8u && kNumChannels <= 16u, "kNumChannels must be in [8..16]");
    auto fail = [&](const char* reason) noexcept -> bool {
        if (outDiag) {
            *outDiag = reason;
        }
        return false;
    };

    if (!raw || rawLen < 48u || tb == 0u) {
        return fail("invalid_input");
    }

    // -------------------------------------------------------------------------
    // Phase 1: 8-Slot Round-Robin INIT + Early Re-Header Handoff
    // -------------------------------------------------------------------------
    ChannelInitState init[kNumChannels]{};
    uint32_t pendingMask = 0x00FFu;
    uint32_t rhWaitMask = 0u;
    uint8_t nextCh = 8u;
    size_t pos = 0u;

    for (uint32_t initIter = 0u; initIter < 2048u; ++initIter) {
        if (pendingMask == 0u && rhWaitMask == 0u) {
            break;
        }

        uint32_t naMask = 0u;
        uint32_t naCount = 0u;
        uint32_t newlyRhMask = 0u;

        uint32_t serveMask = pendingMask;
        uint32_t served = 0u;
        while (serveMask != 0u && served < kFetchSlots) {
            const uint32_t ch = Ctz32(serveMask);
            const uint32_t bit = 1u << ch;
            serveMask &= ~bit;
            ++served;
            ChannelInitState& st = init[ch];
            if (pos >= rawLen) {
                return fail("init_eof");
            }
            if (st.bufLen >= sizeof(st.buf)) {
                return fail("init_buf_overflow");
            }
            st.buf[st.bufLen++] = raw[pos++];

            if (!st.hasTot) {
                if (st.bufLen == 1u && (st.buf[0] & 0x10u) == 0u) {
                    return fail("init_bad_b4");
                }
                const bool l16 = ((st.buf[0] >> 5u) & 1u) != 0u;
                st.hl = l16 ? 3u : 2u;
                if (!l16 && st.bufLen == 2u) {
                    const uint32_t pay = static_cast<uint32_t>(st.buf[1]) + 1u;
                    if (pay < 4u) {
                        return fail("init_short_pay");
                    }
                    st.tot = 2u + pay;
                    st.hasTot = true;
                } else if (l16 && st.bufLen == 3u) {
                    const uint32_t pay =
                        (static_cast<uint32_t>(st.buf[1]) | (static_cast<uint32_t>(st.buf[2]) << 8u)) + 257u;
                    st.tot = 3u + pay;
                    st.hasTot = true;
                }
            }

            if (st.hasTot && !st.hasTgt && st.hl != 0u && st.bufLen >= static_cast<uint32_t>(st.hl) + 4u) {
                const uint8_t b0 = st.buf[0];
                const int eff = static_cast<int>(bw[ch]) - static_cast<int>((b0 >> 6u) & 3u);
                const uint8_t cv = static_cast<uint8_t>(b0 & 0x0Fu);
                st.tbl = LookupRansTable(eff, cv);
                if (!st.tbl) {
                    return fail("init_unknown_curve");
                }
                const uint32_t x0 = ReadBE32(&st.buf[st.hl]);
                const uint32_t extra = st.isRh ? 0u : (std::max)(1u, CalcBlk0Renorms(x0, *st.tbl));
                st.tgt = (std::min)(st.tot, static_cast<uint32_t>(st.hl) + 4u + extra);
                st.hasTgt = true;
            }

            if (!st.isRh && st.hasTot && st.hl != 0u &&
                static_cast<uint32_t>(st.bufLen) >= (std::min)(st.tot, static_cast<uint32_t>(st.hl) + 5u)) {
                st.initDone = true;
            }

            const uint32_t curTgt = st.hasTgt ? st.tgt : 99u;
            if (static_cast<uint32_t>(st.bufLen) < curTgt) {
                naMask |= bit;
                ++naCount;
            } else {
                if (!st.isRh && tb > 1u &&
                    static_cast<uint32_t>(st.bufLen) == st.tot &&
                    static_cast<uint32_t>(st.bufLen) == static_cast<uint32_t>(st.hl) + 4u) {
                    const uint32_t x0 = ReadBE32(&st.buf[st.hl]);
                    const uint32_t rv = x0 & 0xFFFFu;
                    if (rv > 0u && x0 >= kRansL) {
                        const RansStep rs = DecodeRansSymbol(x0, *st.tbl);
                        const uint32_t x1 = rs.nextX;
                        if (x1 == kRansL ||
                            (x1 < kRansL && rs.freq <= 256u &&
                             (x1 == (kRansL >> 8u) || x1 == (kRansL >> 16u)))) {
                            newlyRhMask |= bit;
                            st.doneBlk0 = true;
                            st.blk0Sym = rs.sym;
                        }
                    }
                }
            }
        }
        if (serveMask != 0u) {
            naMask |= serveMask;
            while (serveMask != 0u) {
                serveMask &= (serveMask - 1u);
                ++naCount;
            }
        }

        uint32_t readyRhMask = 0u;
        uint32_t waitScan = rhWaitMask;
        while (waitScan != 0u) {
            const uint32_t c = Ctz32(waitScan);
            const uint32_t bit = 1u << c;
            waitScan &= ~bit;
            if (--init[c].rhWait == 0u) {
                rhWaitMask &= ~bit;
                readyRhMask |= bit;
            }
        }
        uint32_t newScan = newlyRhMask;
        while (newScan != 0u) {
            const uint32_t c = Ctz32(newScan);
            const uint32_t bit = 1u << c;
            newScan &= ~bit;
            init[c].rhWait = 1u;
            rhWaitMask |= bit;
        }
        uint32_t rScan = readyRhMask;
        while (rScan != 0u) {
            const uint32_t c = Ctz32(rScan);
            const uint32_t bit = 1u << c;
            rScan &= ~bit;
            ChannelInitState& st = init[c];
            st.bufLen = 0u;
            st.hl = 0u;
            st.hasTot = false;
            st.tot = 0u;
            st.hasTgt = false;
            st.tgt = 0u;
            st.tbl = nullptr;
            st.isRh = true;
            if ((naMask & bit) == 0u) {
                naMask |= bit;
                ++naCount;
            }
        }

        while (naCount < kFetchSlots && nextCh < kNumChannels) {
            naMask |= (1u << nextCh++);
            ++naCount;
        }

        bool allInitDone = (nextCh == kNumChannels);
        if (allInitDone) {
            for (uint32_t c = 0u; c < kNumChannels; ++c) {
                if (!init[c].initDone) {
                    allInitDone = false;
                    break;
                }
            }
        }
        if (allInitDone) {
            break;
        }

        pendingMask = naMask;
    }

    // -------------------------------------------------------------------------
    // Phase 2: Handoff from INIT into Steady-State Channel State
    // -------------------------------------------------------------------------
    StreamHotState hs;
    InitStreamHotState(hs);
    ChannelRhState rhs[kNumChannels];
    for (uint32_t c = 0u; c < kNumChannels; ++c) {
        const ChannelInitState& st = init[c];
        ChannelRhState& rh = rhs[c];
        if (!st.initDone) {
            return fail("init_incomplete");
        }
        if (st.rhWait > 0u) {
            hs.inRhMask |= (1u << c);
            rh.rhBufLen = 0u;
        } else if (st.isRh && (!st.hasTgt || static_cast<uint32_t>(st.bufLen) < st.tgt)) {
            hs.inRhMask |= (1u << c);
            rh.rhBufLen = st.bufLen;
            std::memcpy(rh.rhBuf, st.buf, st.bufLen);
            rh.rhHl = st.hl;
            rh.rhHasTot = st.hasTot;
            rh.rhTot = st.tot;
            rh.rhHasTgt = st.hasTgt;
            rh.rhTgt = st.tgt;
            rh.rhTbl = st.tbl;
        } else {
            if (st.hl == 0u || !st.tbl ||
                static_cast<uint32_t>(st.bufLen) < static_cast<uint32_t>(st.hl) + 4u ||
                st.tot < static_cast<uint32_t>(st.bufLen)) {
                return fail("init_handoff_invalid");
            }
            HotSetTable(hs, c, st.tbl);
            HotSetState(hs, c, ReadBE32(&st.buf[st.hl]));
            for (uint32_t i = static_cast<uint32_t>(st.hl) + 4u; i < static_cast<uint32_t>(st.bufLen); ++i) {
                if (!HotPushFifo(hs, c, st.buf[i])) {
                    return fail("init_fifo_overflow");
                }
            }
            hs.rem[c] = st.tot - static_cast<uint32_t>(st.bufLen);
        }
    }

    // -------------------------------------------------------------------------
    // Phase 3: Steady-State Interleaved Decode + Online Block Reconstruction
    // -------------------------------------------------------------------------
    const bool useAvx2 = HasAvx2();

    auto startRehead = [&](uint32_t ch) noexcept {
        ChannelRhState& rh = rhs[ch];
        hs.inRhMask |= (1u << ch);
        rh.rhBufLen = 0u;
        rh.rhHl = 0u;
        rh.rhHasTot = false;
        rh.rhTot = 0u;
        rh.rhHasTgt = false;
        rh.rhTgt = 0u;
        rh.rhTbl = nullptr;
    };

    alignas(16) uint8_t stepSyms[16]{};
    uint32_t emittedMask = 0u;

    auto stepCh = [&](uint32_t ch) noexcept -> bool {
        uint32_t x = hs.state[ch];
        const uint32_t rv = x & 0xFFFFu;
        const FastRansTable* t = hs.tbl[ch];
        if (rv == 0u || x < kRansL || !t) {
            return false;
        }
        const RansStep rs = DecodeRansSymbol(x, *t);
        stepSyms[ch] = rs.sym;
        emittedMask |= (1u << ch);
        hs.blkFs[ch] = rs.freq;
        x = rs.nextX;
        while (x < kRansL && !HotFifoEmpty(hs, ch)) {
            x = (x << 8u) | static_cast<uint32_t>(HotPopFifo(hs, ch));
        }
        if (x < kRansL && hs.rem[ch] == 0u) {
            if (rs.freq <= 256u && (x == (kRansL >> 8u) || x == (kRansL >> 16u))) {
                x = kRansL;
            } else {
                return false;
            }
        }
        HotSetState(hs, ch, x);
        return true;
    };

    auto pull = [&](uint32_t ch) noexcept -> bool {
        if (pos >= rawLen) {
            return false;
        }
        const uint8_t v = raw[pos++];
        if (HotIsInRh(hs, ch)) {
            ChannelRhState& rh = rhs[ch];
            if (rh.rhBufLen >= sizeof(rh.rhBuf)) {
                return false;
            }
            rh.rhBuf[rh.rhBufLen++] = v;
            if (!rh.rhHasTot) {
                if (rh.rhBufLen == 1u && (rh.rhBuf[0] & 0x10u) == 0u) {
                    return false;
                }
                const bool l16 = ((rh.rhBuf[0] >> 5u) & 1u) != 0u;
                rh.rhHl = l16 ? 3u : 2u;
                if (!l16 && rh.rhBufLen == 2u) {
                    const uint32_t pay = static_cast<uint32_t>(rh.rhBuf[1]) + 1u;
                    if (pay < 4u) {
                        return false;
                    }
                    rh.rhTot = 2u + pay;
                    rh.rhHasTot = true;
                } else if (l16 && rh.rhBufLen == 3u) {
                    const uint32_t pay =
                        (static_cast<uint32_t>(rh.rhBuf[1]) | (static_cast<uint32_t>(rh.rhBuf[2]) << 8u)) + 257u;
                    rh.rhTot = 3u + pay;
                    rh.rhHasTot = true;
                }
            }
            if (rh.rhHasTot && !rh.rhHasTgt && rh.rhHl != 0u &&
                static_cast<uint32_t>(rh.rhBufLen) >= static_cast<uint32_t>(rh.rhHl) + 4u) {
                const uint8_t b0 = rh.rhBuf[0];
                const int eff = static_cast<int>(bw[ch]) - static_cast<int>((b0 >> 6u) & 3u);
                const uint8_t cv = static_cast<uint8_t>(b0 & 0x0Fu);
                rh.rhTbl = LookupRansTable(eff, cv);
                if (!rh.rhTbl) {
                    return false;
                }
                rh.rhTgt = (std::min)(rh.rhTot, static_cast<uint32_t>(rh.rhHl) + 4u);
                rh.rhHasTgt = true;
            }
            if (rh.rhHasTgt && static_cast<uint32_t>(rh.rhBufLen) >= rh.rhTgt) {
                HotSetTable(hs, ch, rh.rhTbl);
                HotSetState(hs, ch, ReadBE32(&rh.rhBuf[rh.rhHl]));
                HotClearFifo(hs, ch);
                for (uint32_t i = static_cast<uint32_t>(rh.rhHl) + 4u; i < static_cast<uint32_t>(rh.rhBufLen); ++i) {
                    if (!HotPushFifo(hs, ch, rh.rhBuf[i])) {
                        return false;
                    }
                }
                hs.rem[ch] = rh.rhTot - static_cast<uint32_t>(rh.rhBufLen);
                hs.inRhMask &= ~(1u << ch);
                rh.rhBufLen = 0u;
            }
            return true;
        }

        if (hs.rem[ch] == 0u) {
            return false;
        }
        --hs.rem[ch];
        uint32_t x = hs.state[ch];
        if (x < kRansL) {
            x = (x << 8u) | static_cast<uint32_t>(v);
            if (x < kRansL && hs.rem[ch] == 0u) {
                if (hs.blkFs[ch] <= 256u && (x == (kRansL >> 8u) || x == (kRansL >> 16u))) {
                    x = kRansL;
                } else {
                    return false;
                }
            }
            HotSetState(hs, ch, x);
        } else {
            if (!HotPushFifo(hs, ch, v)) {
                return false;
            }
        }
        return true;
    };

    constexpr uint32_t kAllChMask = (1u << kNumChannels) - 1u;

    for (uint32_t blk = 1u; blk <= tb + 4u; ++blk) {
        bool slowTailFromBurst = false;
        uint32_t burstEbMask = 0u;
        uint32_t burstRemZeroEvent = 0u;

        // Fast steady-state burst when all channels are active, non-stalled, and far from re-header/EOF.
        if (blk > 1u && blk < tb && hs.inRhMask == 0u && hs.ltLMask == 0u) {
            uint32_t remZeroMask = 0u;
            bool canBurst = true;
            for (uint32_t c = 0u; c < kNumChannels; ++c) {
                if (hs.fifoCount[c] > 1u) {
                    canBurst = false;
                    break;
                }
                const uint32_t r = hs.rem[c];
                if (r == 0u) {
                    if (hs.state[c] == kRansL && hs.fifoCount[c] == 0u) {
                        canBurst = false;
                        break;
                    }
                    remZeroMask |= (1u << c);
                }
            }
            if (canBurst) {
                const uint32_t blkBudget = tb - blk;
                const size_t availBytes = (rawLen > pos) ? (rawLen - pos) : 0u;
                const uint32_t posBudget = (remZeroMask == kAllChMask)
                    ? blkBudget
                    : static_cast<uint32_t>((std::min)(availBytes >> 5u, static_cast<size_t>(tb)));
                const uint32_t burst = (std::min)(posBudget, blkBudget);
                if (burst > 0u) {
                    if (outTouchedDst) {
                        *outTouchedDst = true;
                    }
                    const uint32_t prevBlk = blk;
                    const BurstStatus st = useAvx2
                        ? DispatchFastBurstAvx2(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, stepSyms, burstEbMask, burstRemZeroEvent, emitter)
                        : RunFastBurstScalar<kNumChannels>(hs, rhs, bw, raw, pos, blk, burst, remZeroMask, stepSyms, burstEbMask, burstRemZeroEvent, emitter);
                    if (st == BurstStatus::DecFailed) {
                        return fail("dec1_failed");
                    }
                    if (st == BurstStatus::EmitterFailed) {
                        return fail("emitter_invalid_symbol");
                    }
                    if (st == BurstStatus::PullFailed) {
                        return fail("p1_pull_failed");
                    }
                    if (st == BurstStatus::StepChDoneNeedSlowTail) {
                        slowTailFromBurst = true;
                    } else if (blk > prevBlk) {
                        --blk; // loop increment advances to next unprocessed blk
                        continue;
                    }
                }
            }
        }

        emittedMask = 0u;
        uint32_t skipB1Mask = 0u;
        uint32_t actMask = 0u;
        uint32_t ebMask = 0u;
        uint32_t stalledMask = 0u;
        uint32_t inRhMask = 0u;
        int rhBlockCyc[kNumChannels];

        if (slowTailFromBurst) {
            emittedMask = kAllChMask;
            actMask = kAllChMask;
            ebMask = burstEbMask;
            for (uint32_t c = 0u; c < kNumChannels; ++c) {
                rhBlockCyc[c] = -1;
            }
            uint32_t ev = burstRemZeroEvent;
            while (ev != 0u) {
                const uint32_t ch = Ctz32(ev);
                const uint32_t bit = 1u << ch;
                ev &= (ev - 1u);
                uint32_t x = hs.state[ch];
                if (x < kRansL) {
                    if (hs.blkFs[ch] <= 256u && (x == (kRansL >> 8u) || x == (kRansL >> 16u))) {
                        HotSetState(hs, ch, kRansL);
                    } else {
                        return fail("dec1_failed");
                    }
                }
                if (blk < tb && HotIsDone(hs, ch)) {
                    startRehead(ch);
                    if (hs.prevP2UChMask & bit) {
                        rhBlockCyc[ch] = 0;
                    }
                }
            }
        } else {
        if (blk == 1u) {
            for (uint32_t c = 0u; c < kNumChannels; ++c) {
                if (init[c].doneBlk0) {
                    skipB1Mask |= (1u << c);
                    stepSyms[c] = init[c].blk0Sym;
                    emittedMask |= (1u << c);
                }
            }
        }

        for (uint32_t c = 0u; c < kNumChannels; ++c) {
            const uint32_t bit = 1u << c;
            rhBlockCyc[c] = -1;
            if (HotIsInRh(hs, c)) {
                actMask |= bit;
                stalledMask |= bit;
                inRhMask |= bit;
            } else if (!(hs.state[c] == kRansL && HotFifoEmpty(hs, c) && hs.rem[c] == 0u)) {
                actMask |= bit;
                if (hs.state[c] < kRansL) {
                    stalledMask |= bit;
                }
                if (!(skipB1Mask & bit) && HotFifoEmpty(hs, c) && hs.rem[c] > 0u) {
                    ebMask |= bit;
                }
            }
        }

        uint32_t readyDecodeMask = actMask & ~stalledMask & ~skipB1Mask;
        while (readyDecodeMask != 0u) {
            const uint32_t ch = Ctz32(readyDecodeMask);
            const uint32_t bit = 1u << ch;
            readyDecodeMask &= ~bit;
            if (!stepCh(ch)) {
                return fail("dec1_failed");
            }
            if (blk < tb && HotIsDone(hs, ch)) {
                startRehead(ch);
                if (hs.prevP2UChMask & bit) {
                    rhBlockCyc[ch] = 0;
                }
            }
        }
        } // !slowTailFromBurst

        uint32_t needP1Mask = ebMask | (stalledMask & inRhMask & ~skipB1Mask);
        uint32_t unDecMask = stalledMask & ~skipB1Mask;

        if (needP1Mask != 0u || hs.prevP2Urg) {
            const uint32_t eligBaseMask = actMask & ~skipB1Mask;
            for (int cyc = 0; cyc < 256; ++cyc) {
                uint8_t p1W[kNumChannels]{};
                uint32_t p1WCount = 0u;
                for (uint32_t c = 0u; c < kNumChannels; ++c) {
                    const uint32_t bit = 1u << c;
                    if (!(eligBaseMask & bit)) {
                        continue;
                    }
                    if ((HotIsInRh(hs, c) && rhBlockCyc[c] != cyc) ||
                        (!HotIsInRh(hs, c) && hs.rem[c] > 0u && ((needP1Mask & bit) || hs.state[c] < kRansL))) {
                        p1W[p1WCount++] = static_cast<uint8_t>(c);
                    }
                }
                if (p1WCount == 0u) {
                    break;
                }
                const bool hadUndecCyc = (unDecMask != 0u);
                uint32_t clearScan = needP1Mask & ~unDecMask;
                while (clearScan != 0u) {
                    const uint32_t c = Ctz32(clearScan);
                    const uint32_t bit = 1u << c;
                    clearScan &= ~bit;
                    if (!HotIsInRh(hs, c) && hs.rem[c] == 0u) {
                        needP1Mask &= ~bit;
                    }
                }
                const uint32_t serve = (std::min)(p1WCount, kFetchSlots);
                for (uint32_t i = 0u; i < serve; ++i) {
                    const uint32_t ch = p1W[i];
                    const uint32_t bit = 1u << ch;
                    const bool wasRh = HotIsInRh(hs, ch);
                    if (!pull(ch)) {
                        return fail("p1_pull_failed");
                    }
                    if (unDecMask & bit) {
                        if (!HotIsInRh(hs, ch) && hs.state[ch] >= kRansL) {
                            unDecMask &= ~bit;
                            if (!HotIsDone(hs, ch)) {
                                if (!stepCh(ch)) {
                                    return fail("dec2_failed");
                                }
                                if (blk < tb && HotIsDone(hs, ch)) {
                                    startRehead(ch);
                                    needP1Mask &= ~bit;
                                    rhBlockCyc[ch] = cyc + 1;
                                }
                            }
                            if (!HotIsInRh(hs, ch) && !wasRh &&
                                (hs.rem[ch] == 0u || (hs.state[ch] >= kRansL && !HotFifoEmpty(hs, ch)))) {
                                needP1Mask &= ~bit;
                            } else if (!HotIsInRh(hs, ch) && wasRh &&
                                       (hs.state[ch] >= kRansL && !HotFifoEmpty(hs, ch))) {
                                needP1Mask &= ~bit;
                            }
                        }
                    } else {
                        if (!wasRh && blk < tb && HotIsDone(hs, ch)) {
                            startRehead(ch);
                        }
                        if (!(hadUndecCyc && !wasRh && hs.state[ch] < kRansL && hs.rem[ch] > 0u)) {
                            needP1Mask &= ~bit;
                        }
                    }
                }
                if (needP1Mask == 0u) {
                    break;
                }
            }
        }

        if (blk <= tb) {
            if (emittedMask != kAllChMask) {
                return fail("incomplete_step_symbols");
            }
            if (outTouchedDst) {
                *outTouchedDst = true;
            }
            if (!EmitStep(emitter, blk - 1u, stepSyms)) {
                return fail("emitter_invalid_symbol");
            }
        }

        bool p2u = false;
        uint32_t curP2UChMask = 0u;
        uint32_t p2Served = 0u;
        for (uint32_t c = 0u; c < kNumChannels; ++c) {
            const uint32_t bit = 1u << c;
            if (!(actMask & bit)) {
                continue;
            }
            if (HotIsInRh(hs, c) || (hs.rem[c] > 0u && (hs.state[c] < kRansL || HotFifoEmpty(hs, c)))) {
                if (HotIsInRh(hs, c) || hs.state[c] < kRansL) {
                    p2u = true;
                    if (!HotIsInRh(hs, c)) {
                        curP2UChMask |= bit;
                    }
                }
                if (!pull(c)) {
                    return fail("p2_pull_failed");
                }
                if (!HotIsInRh(hs, c) && blk < tb && HotIsDone(hs, c)) {
                    startRehead(c);
                }
                if (++p2Served == kFetchSlots) {
                    break;
                }
            }
        }
        hs.prevP2Urg = p2u;
        hs.prevP2UChMask = curP2UChMask;

        if (blk >= tb) {
            uint32_t doneCount = 0u;
            for (uint32_t c = 0u; c < kNumChannels; ++c) {
                if (HotIsDone(hs, c)) {
                    ++doneCount;
                }
            }
            if (doneCount == kNumChannels) {
                if (pos == rawLen) {
                    return true;
                }
                if (pos < rawLen) {
                    bool allZeroTail = true;
                    for (size_t t = pos; t < rawLen; ++t) {
                        if (raw[t] != 0u) {
                            allZeroTail = false;
                            break;
                        }
                    }
                    if (allZeroTail) {
                        return true;
                    }
                }
                return fail("trailing_nonzero_bytes");
            }
        }
    }

    return fail("did_not_terminate");
}

#endif // !SCARLETT_BCPACK_AVX2_TU
} // namespace

#ifndef SCARLETT_BCPACK_AVX2_TU

namespace bcpack_detail {

const FastRansTable* LookupRansTable(int eff, uint8_t curve) noexcept {
    if (eff < 1 || eff > 8 || curve > 15u) {
        return nullptr;
    }
    const FastRansTable& tbl = kFastRansTables[static_cast<size_t>((eff - 1) * 16) + static_cast<size_t>(curve)];
    return tbl.valid ? &tbl : nullptr;
}

} // namespace bcpack_detail

const char* BcPackCodecName(uint8_t rawCodec) noexcept {
    switch (static_cast<BcPackCodecId>(rawCodec)) {
    case BcPackCodecId::Bc1:  return "BC1";
    case BcPackCodecId::Bc2:  return "BC2";
    case BcPackCodecId::Bc3:  return "BC3";
    case BcPackCodecId::Bc4:  return "BC4";
    case BcPackCodecId::Bc5:  return "BC5";
    case BcPackCodecId::Bc6H: return "BC6H";
    case BcPackCodecId::Bc7:  return "BC7";
    default:                  return "Unknown";
    }
}

uint32_t BcPackBlockBytes(uint8_t rawCodec) noexcept {
    switch (static_cast<BcPackCodecId>(rawCodec)) {
    case BcPackCodecId::Bc1:
    case BcPackCodecId::Bc4:
        return 8u;
    case BcPackCodecId::Bc2:
    case BcPackCodecId::Bc3:
    case BcPackCodecId::Bc5:
    case BcPackCodecId::Bc6H:
    case BcPackCodecId::Bc7:
        return 16u;
    default:
        return 0u;
    }
}

bool CanDecodeBcPackCodec(uint8_t rawCodec) noexcept {
    return BcPackBlockBytes(rawCodec) != 0u;
}

bool ValidateScarlettBcPackHeader(
    const uint8_t* payload,
    size_t payloadBytes,
    uint8_t rawCodec,
    uint32_t expectedUncompBytes) noexcept {
    const uint32_t blockBytes = BcPackBlockBytes(rawCodec);
    if (blockBytes == 0u || !payload || payloadBytes < 48u ||
        expectedUncompBytes == 0u || (expectedUncompBytes % blockBytes) != 0u) {
        return false;
    }

    uint64_t sumInitialBytes = 0ULL;
    for (size_t s = 0u; s < 8u; ++s) {
        const uint8_t b0 = payload[s];
        if ((b0 & 0x10u) == 0u) {
            return false;
        }
        const uint8_t b1 = payload[8u + s];
        const uint8_t b2 = payload[16u + s];
        const bool isLen16 = ((b0 & 0x20u) != 0u);
        const uint32_t headerBytes = isLen16 ? 3u : 2u;
        const uint32_t streamPayloadBytes = isLen16
            ? ((static_cast<uint32_t>(b1) | (static_cast<uint32_t>(b2) << 8u)) + 257u)
            : (static_cast<uint32_t>(b1) + 1u);
        if (streamPayloadBytes < 4u) {
            return false;
        }
        sumInitialBytes += static_cast<uint64_t>(headerBytes) + static_cast<uint64_t>(streamPayloadBytes);
    }
    return sumInitialBytes <= static_cast<uint64_t>(payloadBytes);
}

bool DecodeScarlettBcPackChunkInto(
    const uint8_t* payload,
    size_t payloadBytes,
    uint8_t rawCodec,
    uint8_t* dst,
    size_t dstSize,
    BcPackDecodeResult* outResult,
    bool* outTouchedDst) {
    if (outTouchedDst) {
        *outTouchedDst = false;
    }
    if (outResult) {
        *outResult = BcPackDecodeResult{};
        outResult->codec = rawCodec;
        outResult->outputIsRdna2Tiled = true;
    }

    if (!CanDecodeBcPackCodec(rawCodec)) {
        if (outResult) {
            outResult->diag = "unsupported_codec";
        }
        return false;
    }

    const uint32_t blockBytes = BcPackBlockBytes(rawCodec);
    if (!payload || payloadBytes < 48u || !dst || blockBytes == 0u ||
        dstSize == 0u || dstSize > UINT32_MAX || (dstSize % blockBytes) != 0u) {
        if (outResult) {
            outResult->diag = "invalid_header_or_size";
        }
        return false;
    }

    const uint32_t tb = static_cast<uint32_t>(dstSize / 8u);
    const char* diag = nullptr;
    bool localTouched = false;
    bool* const touchedDst = outTouchedDst ? outTouchedDst : &localTouched;
    bool ok = false;

    switch (static_cast<BcPackCodecId>(rawCodec)) {
    case BcPackCodecId::Bc1: {
        Bc1EmitterState emitter;
        InitEmitter(emitter, dst);
        ok = DecodeChannelStream<12u>(payload, payloadBytes, kBwBc1, tb, emitter, &diag, touchedDst);
        break;
    }
    case BcPackCodecId::Bc2: {
        Bc2EmitterState emitter;
        InitEmitter(emitter, dst);
        ok = DecodeChannelStream<15u>(payload, payloadBytes, kBwBc2, tb, emitter, &diag, touchedDst);
        break;
    }
    case BcPackCodecId::Bc3: {
        Bc3EmitterState emitter;
        InitEmitter(emitter, dst);
        ok = DecodeChannelStream<12u>(payload, payloadBytes, kBwBc3, tb, emitter, &diag, touchedDst);
        break;
    }
    case BcPackCodecId::Bc4: {
        Bc4EmitterState emitter;
        InitEmitter(emitter, dst);
        ok = DecodeChannelStream<12u>(payload, payloadBytes, kBwBc4, tb, emitter, &diag, touchedDst);
        break;
    }
    case BcPackCodecId::Bc5: {
        Bc5EmitterState emitter;
        InitEmitter(emitter, dst);
        ok = DecodeChannelStream<12u>(payload, payloadBytes, kBwBc5, tb, emitter, &diag, touchedDst);
        break;
    }
    case BcPackCodecId::Bc6H: {
        Bc6HEmitterState emitter{};
        InitEmitter(emitter, dst);
        ok = DecodeChannelStream<16u>(payload, payloadBytes, kBwBc6H, tb, emitter, &diag, touchedDst);
        break;
    }
    case BcPackCodecId::Bc7: {
        Bc7EmitterState emitter{};
        InitEmitter(emitter, dst);
        ok = DecodeChannelStream<16u>(payload, payloadBytes, kBwBc7, tb, emitter, &diag, touchedDst);
        break;
    }
    default:
        diag = "unsupported_codec";
        ok = false;
        break;
    }

    if (!ok) {
        if (*touchedDst) {
            std::memset(dst, 0, dstSize);
        }
        if (outResult) {
            outResult->ok = false;
            outResult->bytesDecoded = 0u;
            outResult->diag = diag ? diag : "decode_failed";
        }
        return false;
    }

    if (outResult) {
        outResult->ok = true;
        outResult->bytesDecoded = static_cast<uint32_t>(dstSize);
        outResult->diag = "ok";
    }
    return true;
}

#endif // !SCARLETT_BCPACK_AVX2_TU

} // namespace pc_compat
