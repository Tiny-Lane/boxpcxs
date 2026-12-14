#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

template<class Reject, class CheckPair>
bool CheckNativeSdwaUnary(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // Save the table base in two lanes, overwrite both SGPRs and
    // restore to a different pair before issuing a real descriptor load.
    const auto tableSpill=[](UINT high) {
        return TwoTableProgram({
            0xd7610002,0x00010004,0xd7610002,0x00010200u|high,
            0xbe840380,0xbe850381,0xd7600018,0x00010102,0xd7600019,0x00010302,
            0xf408060c,0xfa000000,0xbf8cc07f,0xf420050c,0xfa000000,0xbf8cc07f,
            0x7da40080,0x7e000214,0x7e020206,0xe0740000,0x80040000
        },9,32,0,0,0,1,6,true);
    };
    if (!checkPair(tableSpill(5),canary,20) || !reject(tableSpill(6))) return false;

    // Overwrite one half of a wave64 predicate. MOV must broadcast
    // the intact half even after CMPX leaves only lane zero active.
    const auto splitBroadcast=[](UINT overwrite, UINT lanes=64) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xd4c10016,256u|(162u<<9),
            overwrite,0x7da40080,0x7e000216,0x7e020217,0xe0740000,0x80040000
        },9,lanes);
    };
    if (!checkPair(splitBroadcast(0xbe960306),20,3) ||
        !checkPair(splitBroadcast(0xbe970306),UINT_MAX,20) ||
        !reject(splitBroadcast(0xbe960306,32))) return false;

    // 1.0 + 2^-52 cannot survive a float intermediate. The literal
    // occupies the high half and the result aliases the paired source.
    const auto doubleAdd=[](UINT src) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e000280,0x7e0202ff,0x3ff00000,
            0xd5640000,src|(255u<<9),0x3cb00000,0xe0740000,0x80040000
        },9,1,0,0,0,1,6,true);
    };
    if (!checkPair(doubleAdd(256),1,0x3ff00000u) ||
        !reject(doubleAdd(257)) || !reject(doubleAdd(511))) return false;
    // The root word is 20. Convert to binary64, multiply by -0.5 and
    // narrow the pair with ABS into its own high word.
    if (!checkPair(TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0x7e002c06,
        0xd5650000,256u|(241u<<9),0xd58f0101,256u,0xe0740000,0x80040000
    },9,1,0,0,0,1,6,true),0,0x41200000u)) return false;
    // A packed operation writes two results using independent OP_SEL
    // fields. The source high half is negative and the count wraps to 4.
    const auto packed=[](UINT op, UINT extra=0) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e020214,
            0x7e0002ff,0x80017ffe,op,148u|(256u<<9)|extra,0xe0740000,0x80040000
        },9,1,0,0,0,1,6,true);
    };
    if (!checkPair(packed(0xcc040000,1u<<28),0x0010ffe0u,canary) ||
        !checkPair(packed(0xcc050000,1u<<28),0x080007ffu,canary) ||
        !checkPair(packed(0xcc060000,1u<<28),0xf80007ffu,canary) ||
        !checkPair(packed(0xcc071000),0x7ffe0014u,canary) ||
        !checkPair(packed(0xcc0c1000),0x7ffe8001u,canary) ||
        !reject(packed(0xcc058000)) || !reject(packed(0xcc050000,1u<<29))) return false;
    // V_BFM_B32 aliases the width source. Both counts wrap at bit 5.
    const auto field=[](UINT width,UINT shift,UINT extra=0) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e020214,0x7e0002ff,width,
            0xd7630000u|extra,256u|((128u+shift)<<9),0xe0740000,0x80040000
        },9,1,0,0,0,1,6,true);
    };
    if (!checkPair(field(35,36),0x70u,canary) ||
        !checkPair(field(32,0),0u,canary) ||
        !checkPair(field(4,31),0x80000000u,canary) ||
        !reject(field(3,0,0x8000))) return false;
    // v2 holds the literal source and v1 the canary in s20. The SDWA
    // word selects a byte or halfword of v2, or of s20 when the SGPR
    // bit is set, before the unary operation. The destination is the
    // full DWORD v0, the first store word is the result plus the
    // canary in s20, and the second store word is the canary.
    const auto unary=[](UINT opcode, UINT value, UINT select, UINT dstSel=6,
                        UINT extraHigh=0, UINT regField=2) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,
            0x7e020214,0x7e0402ff,value,
            (63u<<25)|(opcode<<9)|249u,
            regField|(dstSel<<8)|(select<<16)|extraHigh,
            0x4a000014,0xe0740000,0x80040000
        },9,1,0,0,0,1,6,true);
    };
    // MOV selects byte 2; a sign-extended WORD_0 keeps its sign bit.
    // NOT of byte 1, BFREV of byte 3, and the three bit scans each
    // select a field whose whole-DWORD result differs.
    if (!checkPair(unary(1,0x11223344u,2),canary+0x22u,canary) ||
        !checkPair(unary(1,0x11228000u,12),canary+0xffff8000u,canary) ||
        !checkPair(unary(0x37,0x11223344u,1),canary+0xffffffccu,canary) ||
        !checkPair(unary(0x38,0x01000000u,3),canary+0x80000000u,canary) ||
        !checkPair(unary(0x39,0x000f0000u,5),canary+28u,canary) ||
        !checkPair(unary(0x3a,0x12345600u,1),canary+1u,canary) ||
        !checkPair(unary(0x3b,0xff000000u,3),canary+24u,canary)) return false;
    // The SGPR form selects s20 itself: WORD_1 with sign extension.
    const UINT highHalf=(canary>>16)&0xffffu;
    const UINT sgprWord=(highHalf&0x8000u) ? highHalf|0xffff0000u : highHalf;
    if (!checkPair(unary(1,0,13,6,1u<<23,20),canary+sgprWord,canary)) return false;
    // Truncating WORD_1 of 2.4 must yield zero with either device
    // denormal mode. An unselected source would instead yield 2.0.
    if (!checkPair(unary(0x20,0x3fc00000u,6),canary+0x3f000000u,canary) ||
        !checkPair(unary(0x21,0x4019999au,5),canary,canary) ||
        !checkPair(unary(0x21,0x4019999au,6),canary+0x40000000u,canary) ||
        !checkPair(unary(0x22,0x4019999au,6),canary+0x40400000u,canary) ||
        !checkPair(unary(0x23,0x40600000u,6),canary+0x40800000u,canary) ||
        !checkPair(unary(0x24,0xc019999au,6),canary+0xc0400000u,canary) ||
        !checkPair(unary(0x25,0x40400000u,6),canary+0x41000000u,canary) ||
        !checkPair(unary(0x27,0x41000000u,6),canary+0x40400000u,canary) ||
        !checkPair(unary(0x2a,0x40800000u,6),canary+0x3e800000u,canary) ||
        !checkPair(unary(0x2b,0x40a00000u,6),canary+0x3e4ccccdu,canary) ||
        !checkPair(unary(0x2e,0x40800000u,6),canary+0x3f000000u,canary) ||
        !checkPair(unary(0x33,0x40800000u,6),canary+0x40000000u,canary) ||
        !checkPair(unary(0x35,0x3e800000u,6),canary+0x3f800000u,canary) ||
        !checkPair(unary(0x36,0x3f000000u,6),canary+0xbf800000u,canary)) return false;
    // A partial destination, a reserved selection, a source-1 field on
    // a unary form, READFIRSTLANE and SWAP stay rejected.
    return reject(unary(0x33,0x40800000u,6,4)) &&
           reject(unary(0x33,0x40800000u,7)) &&
           reject(unary(0x33,0x40800000u,6,6,1u<<24)) &&
           reject(unary(2,0x40800000u,6)) &&
           reject(unary(0x65,0x40800000u,6));
}

template<class Reject, class CheckPair>
bool CheckNativeSdwaCarry(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // v2 and v3 are the SDWA sources. A preceding VOPC equality sets
    // VCC as the carry-in: v2 against itself for one, and v2 against
    // the different v3 for zero. The SDWA word follows the carry op,
    // so a form that did not consume it could not reach the store.
    const auto carry=[](UINT tag, UINT a, UINT b, UINT select0, UINT select1,
                        bool carryIn, UINT dstSel=6, UINT regField=2, bool sgpr=false) {
        std::vector<uint32_t> words{
            0xf4200506,0xfa000000,0xbf8cc07f,
            0x7e020214,0x7e0402ff,a,0x7e0602ff,b,
            carryIn ? 0x7d040502u : 0x7d040702u,
            (tag<<25)|(3u<<9)|249u,
            regField|(dstSel<<8)|(select0<<16)|(select1<<24)|(sgpr ? 1u<<23 : 0u),
            0x4a000014,0xe0740000,0x80040000
        };
        return TwoTableProgram(words,9,1,0,0,0,1,6,true);
    };
    // ADD_CO_CI: byte 3 (1) + 2 + carry 1, and byte 0 (0x44) +
    // WORD_0 (0x7788) with no carry. SUB_CO_CI: sign-extended
    // WORD_1 (0xffff8005) - 5 - 1. SUBREV_CO_CI: 100 - byte 3 (42) - 1.
    if (!checkPair(carry(40,0x01000000u,2u,3,6,true),canary+4u,canary) ||
        !checkPair(carry(40,0x11223344u,0x55667788u,0,4,false),canary+0x77ccu,canary) ||
        !checkPair(carry(41,0x80050000u,5u,13,6,true),canary+0xffff7fffu,canary) ||
        !checkPair(carry(42,0x2a000000u,100u,3,6,true),canary+57u,canary)) return false;
    return reject(carry(40,0x01000000u,2u,6,6,true,4)) &&
           reject(carry(40,0x01000000u,2u,7,6,true)) &&
           reject(carry(40,0x01000000u,2u,6,6,true,6,255,true));
}

template<class Reject, class CheckPair>
bool CheckNativeSdwaMulHi(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // v2 and v3 are the sources. Tags 9 and 11 are the low i24/u24
    // products and tags 10 and 12 the high products. The 0x01800001
    // and 0x02800002 factors are -8388607 and -8388606 as i24, whose
    // product has low word 0xfe800002; using the whole DWORDs would
    // give the low word 0x05800002 instead. Tag 47 packs f32 sources to
    // f16 halves by truncation toward zero.
    const auto binary=[](UINT tag, UINT a, UINT b, UINT select0, UINT select1, bool sdwaForm=true) {
        std::vector<uint32_t> words{
            0xf4200506,0xfa000000,0xbf8cc07f,
            0x7e020214,0x7e0402ff,a,0x7e0602ff,b
        };
        if (sdwaForm) {
            words.push_back((tag<<25)|(3u<<9)|249u);
            words.push_back(2u|(6u<<8)|(select0<<16)|(select1<<24));
        } else {
            words.push_back((tag<<25)|(3u<<9)|258u);
        }
        words.insert(words.end(),{0x4a000014,0xe0740000,0x80040000});
        return TwoTableProgram(words,9,1,0,0,0,1,6,true);
    };
    if (!checkPair(binary(10,0x01800000u,0x02800000u,6,6,false),canary+0x4000u,canary) ||
        !checkPair(binary(10,0x01800000u,0x02800000u,6,6),canary+0x4000u,canary) ||
        !checkPair(binary(12,0x01800001u,0x02800002u,6,6),canary+0x4000u,canary) ||
        !checkPair(binary(9,0x01800001u,0x02800002u,6,6),canary+0xfe800002u,canary) ||
        !checkPair(binary(11,0x01800001u,0x02800002u,6,6),canary+0x01800002u,canary) ||
        !checkPair(binary(47,0x3f800000u,0x40000000u,6,6,false),canary+0x40003c00u,canary) ||
        // WORD_1 of 1.0 is the denormal 0x3f80, which truncates to
        // f16 zero in the low half; the high half keeps 2.0 as 0x4000.
        !checkPair(binary(47,0x3f800000u,0x40000000u,5,6),canary+0x40000000u,canary)) return false;
    return reject(binary(10,0x01800000u,0x02800000u,7,6));
}

template<class Reject, class CheckPair>
bool CheckNativeDppExtra(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // DPP8 swaps adjacent lanes, so lane 0 reads lane 1 of v2 as
    // source 0. Building v2 as lane + base makes lane 1 of the
    // default base 0x3f800001; the shifted form makes it 0x3f808000
    // and the 0x3c00 base makes its low half 0x3c01. Source 1 is the
    // uniform v1. READLANE lane 0 of the destination is the first
    // store word and the canary in s20 is the second.
    const auto dpp=[](UINT tag, UINT dst, UINT src1, UINT b, UINT acc=UINT_MAX,
                      UINT base=0x3f800000u, bool shiftSrc=false) {
        std::vector<uint32_t> words{
            0xf4200506,0xfa000000,0xbf8cc07f
        };
        // The unshifted form adds the lane in v0 directly. The shifted
        // form first shifts v0 into v2, then adds the base to v2.
        if (shiftSrc) words.push_back(0x34040097u);
        words.insert(words.end(),{shiftSrc ? 0x4a0404ffu : 0x4a0400ffu,base,0x7e0202ff,b});
        if (acc!=UINT_MAX) words.insert(words.end(),{0x7e0602ff,acc});
        words.insert(words.end(),{
            (tag<<25)|(dst<<17)|(src1<<9)|233u,0xde54c102,
            0xd7600019,(256u+dst)|(128u<<9),
            0x7e000219,0x7e020214,0xe0740000,0x80040000
        });
        return TwoTableProgram(words,9,32,0,0,0,1,6,true);
    };
    // The permuted i24 factor is -8388607 and the u24 factor is
    // 8388609. Their products with 2 and with 0x800000 give the low
    // and high words below; lane 0 would use the factor zero or
    // 8388608 instead if the permutation were ignored.
    if (!checkPair(dpp(9,3,1,2u),0xff000002u,canary) ||
        !checkPair(dpp(10,3,1,2u),0xffffffffu,canary) ||
        !checkPair(dpp(11,3,1,2u),0x01000002u,canary) ||
        !checkPair(dpp(12,3,1,0x800000u),0x4000u,canary)) return false;
    // FMAC uses the pre-instruction destination as accumulator:
    // (1.0f+1ulp)*2.0+0.5, and with the destination aliasing source 1,
    // (1.0f+1ulp)*3.0+3.0.
    if (!checkPair(dpp(43,3,1,0x40000000u,0x3f000000u),0x40200001u,canary) ||
        !checkPair(dpp(43,1,1,0x40400000u),0x40c00001u,canary)) return false;
    // PKRTZ truncates the permuted source to f16 in the low half:
    // lane 0 holds 0x3f801fff (f16 0x3c00) and lane 1 holds one ulp
    // more (f16 0x3c01), so the permuted result differs in the low
    // half while 2.0 truncates to 0x4000 in the high half.
    // FMAC_F16 forms mad(1.0009765625, 2.0, 0.5) = 2.501953125 in
    // the low half (0x4101) and preserves the preset high half.
    if (!checkPair(dpp(47,3,1,0x40000000u,UINT_MAX,0x3f801fffu),0x40003c01u,canary) ||
        !checkPair(dpp(54,3,1,0x99994000u,0x12343800u,0x3c00u),0x12344101u,canary)) return false;
    // DOT2C has no VOP2 expression here, and the DPP carry form has
    // no predicate machinery in PermutedBinary; both stay rejected.
    return reject(dpp(2,3,1,0x40000000u)) &&
           reject(dpp(40,3,1,2u));
}

} // namespace pc_compat::test_fixtures
