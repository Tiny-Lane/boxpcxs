#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

template<class Reject, class CheckPair>
bool CheckNativeDppBinary(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // DPP8 swaps adjacent lanes (extension word 0xde54c102). At guest
    // lane 0 the permuted source 0 therefore reads lane 1, whose v2
    // holds the integer bit pattern 1. Source 1 is the literal in v1.
    // Reading lane 0 back through READLANE distinguishes the permuted
    // operand from the unpermuted lane 0 value 0 in every case below.
    // The second output word is the scalar-load canary in s20.
    const auto program=[](UINT tag, UINT src1, bool normalFloat=false) {
        const UINT op=(tag<<25)|(1u<<17)|(1u<<9)|233u;
        // normalFloat replaces the lane-id move with v2 = lane + 1.0f
        // (V_ADD_I32 with a literal), so the permuted source is the
        // normal float just above 1.0f on lane 1 instead of a denormal.
        std::vector<UINT> words{0xf4200506,0xfa000000,0xbf8cc07f};
        if (normalFloat) {
            words.push_back(0x4a0400ffu);
            words.push_back(0x3f800000u);
        } else {
            words.push_back(0x7e040300u);
        }
        words.insert(words.end(),{0x7e0202ffu,src1,op,0xde54c102,
            0xd7600019,257u|(128u<<9),0x7e000219,0x7e020214,0xe0740000,0x80040000});
        return TwoTableProgram(words,9,32,0,0,0,1,6,true);
    };
    // Floating cases use normal floats: lane 1 holds 1.0f+1ulp, source 1
    // is 2.0f, so sub/rsu/mul results differ from the unpermuted lane 0
    // values (-1.0f, 1.0f, 2.0f) in the last bit.
    if (!checkPair(program(38,10u),0xfffffff7u,canary) ||
        !checkPair(program(39,10u),9u,canary) ||
        !checkPair(program(4,0x40000000u,true),0xBF7FFFFEu,canary) ||
        !checkPair(program(5,0x40000000u,true),0x3F7FFFFEu,canary) ||
        !checkPair(program(7,0x40000000u,true),0x40000001u,canary) ||
        !checkPair(program(8,0x40000000u,true),0x40000001u,canary) ||
        !checkPair(program(17,5u),1u,canary) ||
        !checkPair(program(18,0u),1u,canary) ||
        !checkPair(program(22,0x80000000u),0x40000000u,canary) ||
        !checkPair(program(24,0x80000000u),0xc0000000u,canary) ||
        !checkPair(program(26,0x40000000u),0x80000000u,canary) ||
        !checkPair(program(30,0u),0xfffffffeu,canary)) return false;
    // Tags without a corresponding Vector kind remain rejected.
    return reject(program(0,10u)) && reject(program(21,10u));
}

} // namespace pc_compat::test_fixtures
