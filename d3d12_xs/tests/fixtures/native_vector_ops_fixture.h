#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

template<class Reject, class CheckPair>
bool CheckNativeIntegerOps(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // Compare v[2:3] with v[4:5] into s22, then test the same left
    // operand with a short CMPX. Only the high DWORD of v[2:3] is set
    // in the first two cases. A low-word-only test would skip the store.
    const auto pair=[](UINT kind, UINT lo, UINT hi, UINT otherLo, UINT otherHi,
                       UINT src=258, UINT wait=0xbf8cc07f, bool wave32=false) {
        return TwoTableProgram({
            0xf4240506,0xfa000000,wait,
            0x7e0402ff,lo,0x7e0602ff,hi,0x7e0802ff,otherLo,0x7e0a02ff,otherHi,
            0xd4000016u|(kind<<16),src|(260u<<9),
            0xd5010000,128u|(20u<<9)|(22u<<18),
            0x7e020206,0x7dea0480,0xe0740000,0x80040000
        },9,1,0,0,0,1,6,wave32);
    };
    if (!checkPair(pair(0xa1,0,UINT_MAX,1,0),canary,20) ||
        !checkPair(pair(0xe1,0,UINT_MAX,1,0),0,20) ||
        !checkPair(pair(0xa4,UINT_MAX,2,1,2,258,0xbf8cc07f,true),canary,20) ||
        !checkPair(pair(0xe2,7,0,UINT_MAX,UINT_MAX,193),canary,20) ||
        !checkPair(pair(0xe6,1,1,0,0x3ff00000,242),canary,20) ||
        !reject(pair(0xa1,1,0,1,0,511)) || !reject(pair(0xe5,1,0,1,0,104,0xbf800000)) ||
        !reject(pair(0xe5,1,0,1,0,20,0xbf800000)) ||
        !reject(pair(0xe5,1,0,1,0,105))) return false;

    // Select a signed byte of v2 and compare against inline -1. Choose
    // s23 in wave32 and ensure a shift of four bytes drops the high word.
    const auto selected=[](UINT ext) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,0x12ffabcd,
            0x7d8400f9u|(193u<<9),ext,
            0xd54e0003,258u|(20u<<9)|(6u<<18),
            0xd5010000,128u|(259u<<9)|(23u<<18),
            0xd54f0001,258u|(20u<<9)|(132u<<18),
            0xe0740000,0x80040000
        },9,1,0,0,0,1,6,true);
    };
    if (!checkPair(selected(0x860a9702),(canary>>20)|(0x12ffabcdu<<12),canary) ||
        !checkPair(selected(0x86029702),0,canary) ||
        !reject(selected(0x86079702)) || !reject(selected(0x86129702))) return false;

    // The same nonzero high bit puts the first operand on opposite
    // sides of the two clamps for signed and unsigned medians.
    if (!checkPair(TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,
            0xd5580000,20u|(6u<<9)|(129u<<18),
            0xd5590001,20u|(6u<<9)|(129u<<18),
            0xd54a0001,143u|(20u<<9)|(257u<<18),0xe0740000,0x80040000
        }),1,(canary&15u)|(20u&~15u))) return false;

    // Only lane 1 survives SAVEEXEC. WQM expands it to lanes 0..3,
    // and the neighboring SGPR still holds the root constant.
    const auto quads=[](UINT save) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe960306,0x7e040280,
            0x7d840081,save,0xbefe097e,0x7e040216,0xbefe0315,
            0xd7600018,258u|(131u<<9),0xd7600019,258u|(132u<<9),
            0x7da40080,0x7e000214,0x4a000018,0x7e020219,0xe0740000,0x80040000
        },9,32,0,0,0,1,6,true);
    };
    return reject(quads(0xbe95246a)) && checkPair(quads(0xbe953c6a),canary+20,0);
}

template<class Reject, class CheckPair, class Check>
bool CheckNativePermutations(const Reject& reject, const CheckPair& checkPair,
                             const Check& check, UINT canary)
{
    // Reduce the lane indices in aligned groups of 8, 16 and 32, then
    // read lane 32 across the guest wave. Keep the low half separately.
    // Using overlapping bits distinguishes OR from ADD. The scalar guard
    // selects the entire reduction using a root constant read at dispatch.
    const auto reducePermuted = [](UINT op) {
        return TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,0x7e020300,0x7e040300,
            0xbf069406,0xbf84000f,
            op|0xe9,0xde54c102,op|0xe9,0xb3e21a02,op|0xe9,0x688fac02,
            op|0xfa,0xff094002,0xd7780003,0x02010102,op|0x103,
            0xd7600019,0x00014102,0x7e020302,op|25,
            0x7da40080,0x4a000418,0xe0740000,0x80040000
        },9,64);
    };
    if (!check(checkPair(reducePermuted(0x38040400),canary+63,31) &&
               checkPair(reducePermuted(0x4a040400),canary+2016,496),
               "DPP8 and DPP16 OR/ADD, opposite row and guest lane 32")) return false;
    // v2 starts as all ones. A suppressed write preserves it, whereas
    // BOUND_CTRL substitutes zero for source 0 and adds the root value.
    const auto rowRead = [](UINT fields, UINT pick) {
        return TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,0x7e020206,0x7e0402c1,
            0x4a0402fa,fields,0xd7600019,0x00010102u|(pick<<9),
            0x7da40080,0x4a000418,0x7e020219,0xe0740000,0x80040000
        },9,64);
    };
    if (!check(reject(rowRead(0xff011000,33)) &&
               reject(rowRead(0xff031100,33)) &&
               checkPair(rowRead(0xff011100,33),canary-1,52) &&
               checkPair(rowRead(0xff091100,33),canary+20,52) &&
               checkPair(rowRead(0xff010200,63),canary+22,UINT_MAX) &&
               checkPair(rowRead(0xff012200,32),canary+34,66) &&
               checkPair(rowRead(0x41015300,32),canary-1,55) &&
               checkPair(rowRead(0x41015300,36),canary-1,UINT_MAX) &&
               checkPair(rowRead(0xff016300,63),canary+23,80) &&
               checkPair(rowRead(0xff001b00,63),canary+23,80),
               "DPP control, quad, shift, rotate, share, XOR, row and bank masks")) return false;
    // Only lane zero is active. FI chooses whether to fetch lane one's
    // initialized source or supply zero without skipping the destination.
    if (!check(checkPair(TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,0x7e020206,0x7da40080,
            0x380402e9,0xde54c100,0x380202ea,0xde54c100,
            0x4a000418,0xe0740000,0x80040000
        },9,64),canary+20,21),"DPP8 fetch inactive and EXEC")) return false;
    std::puts("PASS: DPP8/16 OR and ADD, guest wave64 exchange, write masks and inactive lanes");
    return true;
}

} // namespace pc_compat::test_fixtures
