#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

template<class Reject, class CheckPair>
bool CheckNativeScalarSop1Gap(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // Setup follows native_scalar_gap_fixture.h: the prologue loads the
    // dispatch canary into s24 and the root constant 20 is in s6.
    // SOP1 words are 0xbe800000|(opcode<<8)|(dst<<16)|src, with one
    // trailing literal word when src is 255. Opcode numbers used here:
    // s_mov_b32 3, s_not_b32 7, s_not_b64 8, s_brev_b64 12,
    // s_bcnt0_i32_b32 13, s_bcnt0_i32_b64 14, s_flbit_i32_b64 22,
    // s_sext_i32_i8 25, s_sext_i32_i16 26 and s_abs_i32 52.
    const auto sop1=[](UINT opcode, UINT dst, UINT src) {
        return 0xbe800000u|(opcode<<8)|(dst<<16)|src;
    };
    const auto pop32=[](UINT value) {
        UINT count=0;
        while (value) { count+=value&1u; value>>=1; }
        return count;
    };
    const auto rev32=[](UINT value) {
        UINT result=0;
        for (UINT bit=0;bit<32;++bit) result|=((value>>bit)&1u)<<(31-bit);
        return result;
    };
    const auto sext=[](UINT value, UINT width) {
        UINT result=value&((1u<<width)-1u);
        return result&(1u<<(width-1)) ? result|(~0u<<width) : result;
    };
    // 0x85178006 is S_CSELECT_B32 s23, s6, 0: it publishes the outgoing
    // SCC as the root constant 20, or zero when SCC is clear, and it
    // leaves SCC unchanged for a following observation.
    constexpr UINT sccSelect=0x85178006u;
    const auto program=[&](const std::vector<uint32_t>& body, UINT out0, UINT out1) {
        std::vector<uint32_t> words{0xf4200606,0xfa000000,0xbf8cc07f};
        words.insert(words.end(),body.begin(),body.end());
        words.push_back(0x7e000200u|out0);
        words.push_back(0x7e020200u|out1);
        words.push_back(0xe0740000u);
        words.push_back(0x80040000u);
        return TwoTableProgram(words);
    };
    const UINT absCanary=(canary&0x80000000u) ? 0u-canary : canary;

    if (!checkPair(program({sop1(13,24,24),sccSelect},24,23),
                   32u-pop32(canary),(32u-pop32(canary))!=0 ? 20u : 0u) ||
        !checkPair(program({sop1(13,24,255),0u,sccSelect},24,23),32u,20u) ||
        // BCNT0 over all ones counts zero bits and clears SCC.
        !checkPair(program({sop1(13,24,255),UINT_MAX,sccSelect},24,23),0u,0u) ||
        !checkPair(program({sop1(3,25,128),sop1(14,24,24),sccSelect},24,23),
                   64u-pop32(canary),20u) ||
        // The inline pair for src 193 is the all-ones 64-bit value.
        !checkPair(program({sop1(14,24,193),sccSelect},24,23),0u,0u) ||
        // NOT_B64 sets SCC from either inverted half; the high half of
        // the canary pair is zero, so its inversion makes SCC true.
        !checkPair(program({sop1(3,25,128),sop1(8,24,24),sccSelect},24,23),~canary,20u) ||
        // A literal source is the low word; the high word is zero.
        !checkPair(program({sop1(8,24,255),0x12345678u},24,25),~0x12345678u,UINT_MAX) ||
        !checkPair(program({sop1(3,24,193),sop1(3,25,193),sop1(8,24,24),sccSelect},24,23),0u,0u) ||
        // BREV_B64 of the canary pair leaves zero in the low word and
        // the bit-reversed canary in the high word.
        !checkPair(program({sop1(3,25,128),sop1(12,24,24)},25,24),rev32(canary),0u) ||
        // NOT_B32 of inline zero sets SCC; BREV_B64 must preserve it.
        !checkPair(program({sop1(3,24,255),0x12345678u,sop1(3,25,128),sop1(7,23,128),
                            sop1(12,24,24),sccSelect},25,23),rev32(0x12345678u),20u) ||
        // NOT_B32 of inline zero sets SCC; SEXT_I32_I8 must preserve it.
        !checkPair(program({sop1(7,23,128),sop1(25,24,24),sccSelect},24,23),sext(canary,8),20u) ||
        // NOT_B32 of inline -1 clears SCC; SEXT_I32_I16 must preserve it.
        !checkPair(program({sop1(7,23,193),sop1(26,24,24),sccSelect},24,23),sext(canary,16),0u) ||
        !checkPair(program({sop1(52,24,24)},24,6),absCanary,20u) ||
        !checkPair(program({sop1(52,24,255),0u,sccSelect},24,23),0u,0u) ||
        // The negation of INT_MIN wraps to itself and is nonzero.
        !checkPair(program({sop1(52,24,255),0x80000000u,sccSelect},24,23),0x80000000u,20u) ||
        // NOT_B32 of inline zero sets SCC; FLBIT_B64 must preserve it.
        // The canary's highest set bit is bit 31, position 32 from the
        // 64-bit MSB.
        !checkPair(program({sop1(3,25,128),sop1(7,22,128),sop1(22,24,24),sccSelect},24,23),
                   32u,20u) ||
        !checkPair(program({sop1(22,23,193)},23,24),0u,canary)) return false;

    // The new B64 forms require an even destination pair below SGPR
    // 106, and the single-word forms keep the BCNT1/FLBIT/NOT_B32
    // destination range below SGPR 106.
    return reject(program({sop1(8,25,24)},24,23)) &&
           reject(program({sop1(12,106,24)},24,23)) &&
           reject(program({sop1(14,106,24)},24,23)) &&
           reject(program({sop1(52,124,24)},24,23));
}

} // namespace pc_compat::test_fixtures
