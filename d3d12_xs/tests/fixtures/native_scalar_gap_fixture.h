#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

template<class Reject, class CheckPair>
bool CheckNativeScalarGap(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // The bypass leaves v2 at zero and s20 undefined. Every lane
    // failing the compare survives XOR, OR and intersection with EXEC.
    // Only the empty vote may read s20. A destructive intersection or
    // a replacement predicate breaks that implication.
    const auto guardedWord=[](bool wave32, bool bypass, UINT combine=0x88080908,
                              UINT change=0xbf800000, UINT condition=0xbf068106,
                              UINT select=0x8508807e, UINT wait=0xbf8cc07f) {
        const UINT wide=wave32 ? 0u : 0x00800000u;
        return TwoTableProgram({
            0x7e040280,0x7e020285,bypass ? 0xbf069406u : 0xbf068106u,0xbf850004,
            0xf4200506,0xfa000000,wait,0x7e0402c1,
            0x7d8404c1,condition,select|wide,
            wave32 ? 0x8909c16au : 0x898ac16au,change,
            wave32 ? combine : 0x88880a08u,0x876a087eu|wide,
            0xbf870002,0x7e000214,0x7e020286,0xe0740000,0x80040000
        },9,1,0,0,0,1,6,wave32);
    };
    if (!checkPair(guardedWord(true,false),canary,6) ||
        !checkPair(guardedWord(false,true),0,5) ||
        !reject(guardedWord(true,true,0x87080908)) ||
        !reject(guardedWord(true,true,0x88080908,0x8709807e)) ||
        !reject(guardedWord(true,true,0x88080908,0x7d840480))) return false;

    // The comparison itself now consumes the conditional word. Its
    // result is only observable where VCC matched. Test both outcomes
    // and the bypass, then reject a scalar escape, stale VCC, a missing
    // wait, or an operation that depends on the missing mask bits.
    if (!checkPair(guardedWord(true,false,0x88080908,0xbf800000,0xbf071414),canary,6) ||
        !checkPair(guardedWord(true,false,0x88080809,0xbf800000,0xbf061414),0,5) ||
        // Test the actual loaded value and swap EXEC/zero on the select.
        // Equality to zero is false for the table canary, even in wave64.
        !checkPair(guardedWord(false,false,0x88080908,0xbf800000,0xbf068014),canary,6) ||
        !checkPair(guardedWord(true,false,0x88080908,0xbf800000,0xbf068014,0x85087e80),0,5) ||
        !checkPair(guardedWord(false,true,0x88080908,0xbf800000,0xbf068014),0,5) ||
        // An inline all-ones peer covers the missing bits in both operand orders.
        !checkPair(guardedWord(true,true,0x8808c108,0xbf800000,0xbf068014),0,5) ||
        !checkPair(guardedWord(true,false,0x880808c1,0xbf800000,0xbf068014),0,5) ||
        !reject(guardedWord(true,true,0x88088008,0xbf800000,0xbf068014)) ||
        // Losing a high word or restoring EXEC invalidates the proof.
        !reject(guardedWord(false,false,0x88080908,0xbe890380,0xbf068014)) ||
        !reject(guardedWord(true,false,0x88080908,0xbefe037e,0xbf068014)) ||
        !reject(guardedWord(true,true,0x88080908,0xbf800000,0xbf068014,0xbf840000)) ||
        !reject(guardedWord(true,true,0x88080908,0x7d840480,0xbf068014)) ||
        !reject(guardedWord(true,false,0x88080908,0xbf800000,0xbf068014,0x8508807e,0xbf800000)) ||
        !reject(guardedWord(true,true,0x87080908,0xbf800000,0xbf068014))) return false;

    // Arithmetic and SOPC consume the entire mask. EXEC selects only
    // lane 0 before the MOVK, so none of bit 3, bit 7 or bit 31 can be
    // recovered by a ballot restricted to active guest lanes.
    const auto numericMask=[](UINT immediate,UINT lanes=32) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7da40080,
            0xb06a0000u|immediate,0x93156a06,0x816ab66a,0x871d6a06,
            0xbf06941d,0x85168015,0x8117b66a,
            0x7e000216,0x4a000014,0x7e020217,0xe0740000,0x80040000
        },9,lanes,0,0,0,1,6,true);
    };
    // Both 136 and -1 satisfy ((input+54)&20)==20. Ten does not.
    if (!checkPair(numericMask(136),canary+2720u,244) ||
        !checkPair(numericMask(0xffff),canary-20u,107) ||
        !checkPair(numericMask(10),canary,118) ||
        !reject(numericMask(136,31))) return false;

    // Only lanes 3 and 7 pass EXEC & VCC. Both carry instructions
    // need the wave-wide nonzero SCC and all 32 VCC bits inside a
    // scalar branch. Lane 0 alone writes the two observed results.
    const auto guardedCarry=[](bool bypass) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xb06a0088,
            0xbe950393,0xbe960395,bypass ? 0xbf069406u : 0xbf068106u,0xbf850004,
            0x87086a7e,0x82156a14, // s21 = canary + VCC + carry
            0x87086a7e,0x8296066a, // s22 = VCC - 20 - borrow
            0x7da40080,0x7e000215,0x7e020216,0xe0740000,0x80040000
        },9,32,0,0,0,1,6,true);
    };
    if (!checkPair(guardedCarry(false),canary+137u,115u) ||
        !checkPair(guardedCarry(true),19u,21u)) return false;

    // Wave64 starts with VCC={~0,3}. FF1(20) writes 2 to the low
    // word, then two in-place shifts produce {4,1}. Either word can
    // select an SMEM byte address. An absent peer must not be invented.
    const auto halfVcc=[](UINT offset,UINT predicate=0xd4c1006a,UINT wait=0xbf8cc07f) {
        return TwoTableProgram({
            predicate,256u|(162u<<9),0xbeea1306,0x906b816b,0x8f6a816a,
            0xf4200506,offset,wait,0x8116856b,
            0x7da40080,0x7e000214,0x7e020216,0xe0740000,0x80040000
        },9,64);
    };
    if (!checkPair(halfVcc(0xd4000000),canary+1u,6) ||
        !checkPair(halfVcc(0xd6000000),canary,6) ||
        !reject(halfVcc(0xd4000000,0xd4c10018)) ||
        !reject(halfVcc(0xd4000000,0xd4c1006a,0xbf800000))) return false;

    // Read each DWORD of a wave64 comparison as data. Replacing its
    // low word must leave the high ballot at the original mask base.
    const auto halfMove=[](UINT lanes) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,
            0xd4c1001a,256u|(162u<<9),0xbea8031a,0xbe9a0306,0xbea9031b,
            0x7da40080,0x7e000228,0x7e020229,0xe0740000,0x80040000
        },9,lanes);
    };
    if (!checkPair(halfMove(64),UINT_MAX,3) || !reject(halfMove(32))) return false;

    // Shift 0x12345ab0 by s4=4, then place the result in v1. PAD,
    // SEXT and PRESERVE have different effects on the unselected bits.
    const auto field=[](UINT placement, bool defined=true) {
        std::vector<uint32_t> words{
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe840384,0x7e0402ff,0x12345ab0
        };
        if (defined) words.insert(words.end(),{0x7e0202ff,0xa12345efu});
        words.insert(words.end(),{
            0x2c0204f9,0x06860004u|(placement<<8),0x7e000214,0xe0740000,0x80040000
        });
        return TwoTableProgram(words);
    };
    if (!checkPair(field(3,false),canary,0xab000000u) ||
        !checkPair(field(9),canary,0xffffab00u) ||
        !checkPair(field(17),canary,0xa123abefu) ||
        !checkPair(field(21),canary,0x45ab45efu) ||
        !reject(field(17,false)) || !reject(field(7)) || !reject(field(24))) return false;

    // S_SUB_U32 is SOP2 kind 1 and S_SUBB_U32 is kind 5, the subtract
    // counterparts of the handled S_ADD_U32/S_ADDC_U32 kinds 0/4. Both
    // publish the unsigned borrow in SCC; the kind 5 form consumes the
    // incoming SCC first. The setup is the ScalarBitSet prologue: s24
    // holds the first input DWORD (canary) and s6 holds the root
    // constant 20 written by the dispatch in checkPair.
    const auto sop2=[](UINT kind, UINT dst, UINT a, UINT b) {
        return ((0x100u|kind)<<23)|(dst<<16)|(b<<8)|a;
    };
    // Aliased DWORD logic publishes SCC from the final result. The
    // B64 ORN2 case produces zero in the low word and ones in the high.
    const auto logic=[&](UINT kind,UINT a,UINT b,UINT wait=0xbf8cc07f) {
        return TwoTableProgram({
            0xf4200606,0xfa000000,wait,sop2(kind,24,a,b),0x85178006,
            0x7e000218,0x7e020217,0xe0740000,0x80040000
        });
    };
    if (!checkPair(logic(22,24,6),canary|~20u,20u) ||
        !checkPair(logic(24,24,6),~(canary&20u),20u) ||
        !checkPair(logic(26,24,193),0u,0u) ||
        !checkPair(logic(28,24,24),UINT_MAX,20u) ||
        !reject(logic(22,24,6,0xbf800000)) ||
        !checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,sop2(23,24,128,255),UINT_MAX,0x85178006,
            0x7e000218,0x7e020217,0xe0740000,0x80040000
        }),0u,20u)) return false;

    // 0x85178006 is S_CSELECT_B32 s23, s6, 0: it publishes the borrow
    // as the root constant 20, or zero when there was no borrow.
    if (!checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,sop2(1,24,24,6),0x85178006,
            0x7e000218,0x7e020217,0xe0740000,0x80040000
        }),canary-20u,canary<20u ? 20u : 0u) ||
        !checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,sop2(1,24,6,24),0x85178006,
            0x7e000218,0x7e020217,0xe0740000,0x80040000
        }),20u-canary,20u<canary ? 20u : 0u) ||
        !checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,sop2(1,24,24,255),7u,0x85178006,
            0x7e000218,0x7e020217,0xe0740000,0x80040000
        }),canary-7u,canary<7u ? 20u : 0u) ||
        // Inline 0-1 borrows into the high word; inline 1-0 does not.
        // 0xbe990380 is S_MOV_B32 s25, 0.
        !checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,0xbe990380,sop2(1,24,128,129),sop2(5,25,25,128),
            0x7e000218,0x7e020219,0xe0740000,0x80040000
        }),UINT_MAX,UINT_MAX) ||
        !checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,0xbe990380,sop2(1,24,129,128),sop2(5,25,25,128),
            0x7e000218,0x7e020219,0xe0740000,0x80040000
        }),1u,0u)) return false;

    // S_SUBB_U32 requires a uniform incoming SCC, and both subtract
    // forms keep the S_ADD_U32 destination range below SGPR 106.
    return reject(TwoTableProgram({
               0xf4200606,0xfa000000,0xbf8cc07f,0xbe990380,sop2(5,25,25,128),
               0x7e000218,0x7e020219,0xe0740000,0x80040000
           })) &&
           reject(TwoTableProgram({
               0xf4200606,0xfa000000,0xbf8cc07f,sop2(1,106,24,6),
               0x7e000218,0x7e020217,0xe0740000,0x80040000
           })) &&
           reject(TwoTableProgram({
               0xf4200606,0xfa000000,0xbf8cc07f,sop2(1,124,24,6),
               0x7e000218,0x7e020217,0xe0740000,0x80040000
           }));
}

} // namespace pc_compat::test_fixtures
