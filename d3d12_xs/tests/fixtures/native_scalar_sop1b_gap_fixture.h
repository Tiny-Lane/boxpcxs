#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

template<class Reject, class CheckPair>
bool CheckNativeScalarSop1bGap(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // Setup follows native_scalar_sop1_gap_fixture.h: the prologue loads the
    // dispatch canary into s24 and the root constant 20 is in s6.
    // SOP1 words are 0xbe800000|(opcode<<8)|(dst<<16)|src, with one
    // trailing literal word when src is 255. Opcode numbers used here:
    // s_mov_b32 3, s_cmov_b32 5, s_cmov_b64 6, s_not_b32 7,
    // s_ff0_i32_b32 17, s_ff0_i32_b64 18, s_flbit_i32_i64 24,
    // s_bitset0_b64 28, s_bitset1_b64 30, s_quadmask_b32 44 and
    // s_quadmask_b64 45. NOT_B32 of inline 0 sets SCC, and of inline
    // -1 clears it, which presets SCC without touching s24.
    const auto sop1=[](UINT opcode, UINT dst, UINT src) {
        return 0xbe800000u|(opcode<<8)|(dst<<16)|src;
    };
    const auto firstZero32=[](UINT value) {
        for (UINT bit=0;bit<32;++bit)
            if (!((value>>bit)&1u)) return bit;
        return UINT_MAX;
    };
    const auto firstZero64=[](UINT lo, UINT hi) {
        for (UINT bit=0;bit<64;++bit) {
            const UINT word=bit<32 ? lo : hi;
            if (!((word>>(bit&31u))&1u)) return bit;
        }
        return UINT_MAX;
    };
    const auto flbitSigned64=[](UINT lo, UINT hi) {
        const UINT sign=hi>>31;
        for (int bit=63;bit>=0;--bit) {
            const UINT word=bit<32 ? lo : hi;
            if (((word>>UINT(bit&31))&1u)!=sign) return UINT(63-bit);
        }
        return UINT_MAX;
    };
    const auto packQuad=[](UINT value) {
        UINT result=0;
        for (UINT bit=0;bit<8;++bit)
            if ((value>>(bit*4))&15u) result|=1u<<bit;
        return result;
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

    if (!checkPair(program({sop1(7,22,128),sop1(17,24,24),sccSelect},24,23),
                   firstZero32(canary),20u) ||
        // FF0_B32 of all ones finds no zero bit and preserves SCC clear.
        !checkPair(program({sop1(7,22,193),sop1(17,24,255),UINT_MAX,sccSelect},24,23),
                   UINT_MAX,0u) ||
        !checkPair(program({sop1(7,22,128),sop1(3,24,255),UINT_MAX,sop1(3,25,128),
                            sop1(18,24,24),sccSelect},24,23),
                   firstZero64(UINT_MAX,0u),20u) ||
        // FF0_B64 of the all-ones pair preserves the cleared SCC.
        !checkPair(program({sop1(7,22,193),sop1(3,24,193),sop1(3,25,193),
                            sop1(18,24,24),sccSelect},24,23),
                   firstZero64(UINT_MAX,UINT_MAX),0u) ||
        // The canary pair is positive, so its highest set bit is the
        // first bit differing from the zero sign. SCC stays set.
        !checkPair(program({sop1(7,22,128),sop1(3,25,128),sop1(24,24,24),sccSelect},24,23),
                   flbitSigned64(canary,0u),20u) ||
        // -2 differs from its all-ones sign only in bit zero.
        !checkPair(program({sop1(3,24,255),0xfffffffEu,sop1(3,25,193),sop1(24,24,24)},24,6),
                   flbitSigned64(0xfffffffEu,UINT_MAX),20u) ||
        // All sign bits and no differing bits: both the all-ones
        // inline pair and the zero inline pair yield the sentinel.
        !checkPair(program({sop1(24,24,193)},24,6),UINT_MAX,20u) ||
        !checkPair(program({sop1(24,24,128)},24,6),UINT_MAX,20u) ||
        // The wrapped index 104&63=40 sets bit 8 of the high word.
        !checkPair(program({sop1(3,25,128),sop1(30,24,255),104u},24,25),canary,256u) ||
        !checkPair(program({sop1(3,24,193),sop1(3,25,193),sop1(28,24,255),0u},24,25),
                   UINT_MAX-1u,UINT_MAX) ||
        // Clearing bit 63 of the all-ones pair preserves SCC clear.
        !checkPair(program({sop1(7,22,193),sop1(3,24,193),sop1(3,25,193),
                            sop1(28,24,255),63u,sccSelect},25,23),
                   0x7fffffffu,0u) ||
        // CMOV_B32 picks the literal source with SCC set and keeps
        // SCC set for the following select.
        !checkPair(program({sop1(7,22,128),sop1(5,24,255),0x12345678u,sccSelect},24,23),
                   0x12345678u,20u) ||
        // With SCC clear it keeps the canary destination.
        !checkPair(program({sop1(3,25,255),0x12345678u,sop1(7,22,193),
                            sop1(5,24,25),sccSelect},24,23),
                   canary,0u) ||
        !checkPair(program({sop1(3,25,128),sop1(3,26,255),0x11111111u,
                            sop1(3,27,255),0x22222222u,sop1(7,22,128),
                            sop1(6,24,26)},24,25),
                   0x11111111u,0x22222222u) ||
        !checkPair(program({sop1(3,25,128),sop1(3,26,255),0x11111111u,
                            sop1(3,27,255),0x22222222u,sop1(7,22,193),
                            sop1(6,24,26)},24,25),
                   canary,0u) ||
        // A literal B64 source is the low word; the high word is zero.
        !checkPair(program({sop1(3,25,128),sop1(7,22,128),
                            sop1(6,24,255),0x89abcdefu},24,25),
                   0x89abcdefu,0u) ||
        !checkPair(program({sop1(44,24,24),sccSelect},24,23),
                   packQuad(canary),packQuad(canary) ? 20u : 0u) ||
        // A zero source overwrites the preset SCC set with clear.
        !checkPair(program({sop1(7,22,128),sop1(3,24,255),0u,sop1(44,24,24),sccSelect},24,23),
                   0u,0u) ||
        !checkPair(program({sop1(44,24,255),0x10u,sccSelect},24,23),
                   packQuad(0x10u),20u) ||
        // The B64 destination high word is zeroed, not preserved.
        !checkPair(program({sop1(3,25,193),sop1(45,24,24)},24,25),
                   packQuad(canary)|(packQuad(UINT_MAX)<<8),0u) ||
        !checkPair(program({sop1(7,22,128),sop1(3,24,255),0u,sop1(3,25,128),
                            sop1(45,24,24),sccSelect},24,23),
                   0u,0u) ||
        !checkPair(program({sop1(45,24,255),0x80000420u,sccSelect},24,23),
                   packQuad(0x80000420u),20u)) return false;

    // Single-word results keep the BCNT1/FLBIT destination range
    // below SGPR 106. Pair results additionally require an even
    // destination below 106, rejecting predicates at 106 and 126.
    // CMOV also requires a defined SCC before it can read it.
    // Always export initialized words on the rejection path. A read
    // of an undefined SGPR would otherwise hide an accepted opcode.
    // Also check writes to a still-pending SMEM destination: a later
    // WAIT cannot repair two overlapping definitions.
    for (const UINT opcode : {17u,18u,24u}) {
        if (!reject(TwoTableProgram({0xf4200606,0xfa000000,sop1(opcode,24,128),
             0xbf8cc07f,0x7e000218,0x7e020206,0xe0740000,0x80040000}))) return false;
    }
    return reject(program({sop1(17,106,24)},24,6)) &&
           reject(program({sop1(18,106,24)},24,6)) &&
           reject(program({sop1(24,106,24)},24,6)) &&
           reject(program({sop1(3,25,128),sop1(3,26,128),sop1(30,25,24)},24,6)) &&
           reject(program({sop1(28,106,24)},24,6)) &&
           reject(program({sop1(7,22,128),sop1(5,106,24)},24,6)) &&
           reject(program({sop1(7,22,128),sop1(3,25,128),sop1(3,26,128),sop1(6,25,128)},24,6)) &&
           reject(program({sop1(3,25,128),sop1(5,24,25)},24,6)) &&
           reject(program({sop1(44,106,24)},24,6)) &&
           reject(program({sop1(45,25,128)},24,6)) &&
           reject(program({sop1(45,126,128)},24,6));
}

} // namespace pc_compat::test_fixtures
