#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

template<class Reject, class CheckPair>
bool CheckNativeSdwaBinary(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // v2 is source 0 and v3 is source 1. The SDWA word selects a byte
    // or halfword of each operand before the operation, with a whole
    // DWORD destination in v0. The first store word is the result plus
    // the canary in s20, and the second store word is the canary.
    // A preset accumulator in v0 is used only by the FMAC cases.
    const auto sdwa=[](UINT tag, UINT a, UINT b, UINT select0, UINT select1, UINT acc=UINT_MAX) {
        std::vector<uint32_t> words{
            0xf4200506,0xfa000000,0xbf8cc07f,
            0x7e020214,0x7e0402ff,a,0x7e0602ff,b
        };
        if (acc!=UINT_MAX) words.insert(words.end(),{0x7e0002ff,acc});
        // Tag 1 is CNDMASK. Comparing v2 with itself sets VCC, which
        // selects source 1 as the result.
        if (tag==1) words.push_back(0x7d040502);
        words.insert(words.end(),{
            (tag<<25)|(3u<<9)|249u,(select1<<24)|(select0<<16)|(6u<<8)|2u,
            0x4a000014,0xe0740000,0x80040000
        });
        return TwoTableProgram(words,9,1,0,0,0,1,6,true);
    };
    // Selecting the low half of 1.0 gives zero, so ADD returns 2.0.
    // SUB selects the high half of 2.0, a denormal far below the ULP
    // of 5.0, so SUB returns 5.0. SUBREV selects the low half of 2.0
    // as zero, so it returns the full second operand 5.0.
    // MUL_LEGACY selects byte 2 of 3.0, the value 64 as a denormal,
    // and doubling it gives 128. MUL selects byte 3 of 2.0, again a
    // denormal 64, and multiplying by 3.0 gives 192.
    // MIN selects the high half of -1.0 as the positive denormal
    // 0xbf80 instead of -1.0. MAX selects byte 0 of 2.0 as zero.
    // The signed integer cases select byte 0 with sign extension.
    if (!checkPair(sdwa(1,0x11223344u,0x55667788u,3,0),canary+0x88u,canary) ||
        !checkPair(sdwa(3,0x3f800000u,0x40000000u,4,6),canary+0x40000000u,canary) ||
        !checkPair(sdwa(4,0x40a00000u,0x40000000u,6,5),canary+0x40a00000u,canary) ||
        !checkPair(sdwa(5,0x40000000u,0x40a00000u,4,6),canary+0x40a00000u,canary) ||
        !checkPair(sdwa(7,0x40400000u,0x40000000u,2,6),canary+128u,canary) ||
        !checkPair(sdwa(8,0x40400000u,0x40000000u,6,3),canary+192u,canary) ||
        !checkPair(sdwa(15,0xbf800000u,0x40000000u,5,6),canary+0xbf80u,canary) ||
        !checkPair(sdwa(16,0xbf800000u,0x40000000u,6,0),canary,canary) ||
        !checkPair(sdwa(17,0x000000feu,5u,8,6),canary+0xfffffffeu,canary) ||
        !checkPair(sdwa(18,0x00000080u,0xffffff00u,8,6),canary+0xffffff80u,canary)) return false;
    // Each FMAC case presets the accumulator in v0 to 10.0. The first
    // form selects a zero or denormal factor whose product cannot
    // change 10.0 at its ULP, so the result is the accumulator alone.
    // The second form selects whole operands and gives 2.0*3.0+10.0.
    constexpr UINT acc=0x41200000u;
    if (!checkPair(sdwa(6,0x40000000u,0x40400000u,6,4,acc),canary+acc,canary) ||
        !checkPair(sdwa(6,0x40000000u,0x40400000u,6,6,acc),canary+0x41800000u,canary) ||
        !checkPair(sdwa(31,0x40000000u,0x40400000u,3,6,acc),canary+acc,canary) ||
        !checkPair(sdwa(31,0x40000000u,0x40400000u,6,6,acc),canary+0x41800000u,canary) ||
        !checkPair(sdwa(43,0x40000000u,0x40400000u,6,5,acc),canary+acc,canary) ||
        !checkPair(sdwa(43,0x40000000u,0x40400000u,6,6,acc),canary+0x41800000u,canary)) return false;
    // Tag 0 has no operation, and the MADK form needs a trailing
    // literal word that the SDWA word cannot also provide.
    return reject(sdwa(0,0x40000000u,0x40400000u,6,6)) &&
           reject(sdwa(32,0x40000000u,0x40400000u,6,6));
}

template<class Reject, class CheckPair>
bool CheckNativeDppFmac(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // DPP8 swaps adjacent lanes. Lane 0 therefore reads lane 1 of v2
    // as source 0. Building v2 as lane + 1.0f bits makes v2 equal
    // 1.0f on lane 0 and 1.0f+1ulp on lane 1, so the permuted source
    // at lane 0 differs from the unpermuted value by one float ulp.
    // The accumulator is the pre-instruction destination on the same
    // lane. READLANE lane 0 of the destination becomes the first
    // store word, and the canary in s20 is the second store word.
    const auto dpp=[](UINT tag, UINT dst, UINT src1, UINT b, UINT acc=UINT_MAX) {
        std::vector<uint32_t> words{
            0xf4200506,0xfa000000,0xbf8cc07f,
            0x4a0400ff,0x3f800000u,
            0x7e0202ff,b
        };
        if (acc!=UINT_MAX) words.insert(words.end(),{0x7e0602ff,acc});
        words.insert(words.end(),{
            (tag<<25)|(dst<<17)|(src1<<9)|233u,0xde54c102,
            0xd7600019,(256u+dst)|(128u<<9),
            0x7e000219,0x7e020214,0xe0740000,0x80040000
        });
        return TwoTableProgram(words,9,32,0,0,0,1,6,true);
    };
    // With source 1 at 2.0 and the accumulator in v3 at 0.5, both
    // FMAC forms give (1.0f+1ulp)*2.0+0.5 = 2.5f+1ulp. Aliasing the
    // destination with source 1 makes both the factor and the
    // accumulator 3.0, for (1.0f+1ulp)*3.0+3.0 = 6.0f+1ulp. Aliasing
    // it with the permuted source register makes the accumulator
    // the lane 0 value 1.0, for (1.0f+1ulp)*3.0+1.0 = 4.0f+1ulp.
    // Reading either aliased operand after the write, ignoring the
    // accumulator, or ignoring the permutation changes every result.
    if (!checkPair(dpp(6,3,1,0x40000000u,0x3f000000u),0x40200001u,canary) ||
        !checkPair(dpp(31,3,1,0x40000000u,0x3f000000u),0x40200001u,canary) ||
        !checkPair(dpp(6,1,1,0x40400000u),0x40c00001u,canary) ||
        !checkPair(dpp(31,1,1,0x40400000u),0x40c00001u,canary) ||
        !checkPair(dpp(6,2,1,0x40400000u),0x40800001u,canary) ||
        !checkPair(dpp(31,2,1,0x40400000u),0x40800001u,canary)) return false;
    // Without a preset, v3 has no accumulator value to read.
    return reject(dpp(31,3,1,0x40000000u));
}

} // namespace pc_compat::test_fixtures
