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

    // S_SUB_U32 is SOP2 kind 1 and S_SUBB_U32 is kind 5, the subtract
    // counterparts of the handled S_ADD_U32/S_ADDC_U32 kinds 0/4. Both
    // publish the unsigned borrow in SCC; the kind 5 form consumes the
    // incoming SCC first. The setup is the ScalarBitSet prologue: s24
    // holds the first input DWORD (canary) and s6 holds the root
    // constant 20 written by the dispatch in checkPair.
    const auto sub=[](UINT kind, UINT dst, UINT a, UINT b) {
        return ((0x100u|kind)<<23)|(dst<<16)|(b<<8)|a;
    };
    // 0x85178006 is S_CSELECT_B32 s23, s6, 0: it publishes the borrow
    // as the root constant 20, or zero when there was no borrow.
    if (!checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,sub(1,24,24,6),0x85178006,
            0x7e000218,0x7e020217,0xe0740000,0x80040000
        }),canary-20u,canary<20u ? 20u : 0u) ||
        !checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,sub(1,24,6,24),0x85178006,
            0x7e000218,0x7e020217,0xe0740000,0x80040000
        }),20u-canary,20u<canary ? 20u : 0u) ||
        !checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,sub(1,24,24,255),7u,0x85178006,
            0x7e000218,0x7e020217,0xe0740000,0x80040000
        }),canary-7u,canary<7u ? 20u : 0u) ||
        // Inline 0-1 borrows into the high word; inline 1-0 does not.
        // 0xbe990380 is S_MOV_B32 s25, 0.
        !checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,0xbe990380,sub(1,24,128,129),sub(5,25,25,128),
            0x7e000218,0x7e020219,0xe0740000,0x80040000
        }),UINT_MAX,UINT_MAX) ||
        !checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,0xbe990380,sub(1,24,129,128),sub(5,25,25,128),
            0x7e000218,0x7e020219,0xe0740000,0x80040000
        }),1u,0u)) return false;

    // S_SUBB_U32 requires a uniform incoming SCC, and both subtract
    // forms keep the S_ADD_U32 destination range below SGPR 106.
    return reject(TwoTableProgram({
               0xf4200606,0xfa000000,0xbf8cc07f,0xbe990380,sub(5,25,25,128),
               0x7e000218,0x7e020219,0xe0740000,0x80040000
           })) &&
           reject(TwoTableProgram({
               0xf4200606,0xfa000000,0xbf8cc07f,sub(1,106,24,6),
               0x7e000218,0x7e020217,0xe0740000,0x80040000
           })) &&
           reject(TwoTableProgram({
               0xf4200606,0xfa000000,0xbf8cc07f,sub(1,124,24,6),
               0x7e000218,0x7e020217,0xe0740000,0x80040000
           }));
}

} // namespace pc_compat::test_fixtures
