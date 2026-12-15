#pragma once

#include "native_compute_fixture.h"

namespace pc_compat::test_fixtures {

// The first insertion leaves bits 2 and 4 undefined. Root value 20
// supplies both, but value 4 must fault before publishing either word.
inline std::vector<uint8_t> CheckedBitfield()
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,0x12345678,0x7e0602ff,0x87654321,
        0xd54a0004,255u|(258u<<9)|(260u<<18),0xffffffeb,
        0xd54a0004,6u|(259u<<9)|(260u<<18),0x7da40080,
        0x7e000214,0x7e020304,0xe0740000,0x80040000
    },9,32,0,0,0,1,6,true);
}

template<class Reject, class CheckPair>
bool CheckNativeHalfAlu(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // Compact unary forms write the low half in place. The extended
    // CEIL selects and rewrites the high half independently.
    const auto unary=[](UINT op, UINT bits, UINT extra=0xbf800000) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0202ff,bits,
            op,extra,0x7e000214,0xe0740000,0x80040000
        });
    };
    if (!checkPair(unary(0x7e02b701,0xace0bf00),canary,0xace0c000u) || // floor(-1.75)
        !checkPair(unary(0xd5dc4801,0x3f00ace0,257),canary,0x4000ace0u) ||
        !checkPair(unary(0x7e02bb01,0xace0bf00),canary,0xace0bc00u) ||
        !checkPair(unary(0x7e02bd01,0xace04100),canary,0xace04000u) || // round-even(2.5)
        !checkPair(unary(0x7e02bd01,0xace0c300),canary,0xace0c400u) || // round-even(-3.5)
        !checkPair(unary(0x7e02bd01,0xace0b800),canary,0xace08000u) || // round-even(-0.5)
        !checkPair(unary(0x7e02bf01,0xace08001),canary,0xace03bffu) ||
        !checkPair(unary(0x7e02c101,0xace0b800),canary,0xace00000u) ||
        !checkPair(unary(0x7e02c101,0xace0b400),canary,0xace0bc00u) ||
        !checkPair(unary(0x7e02c301,0xace03400),canary,0xace00000u) ||
        !checkPair(unary(0x7e02c301,0xace07bff),canary,0xace03c00u) ||
        !reject(unary(0xd5dc5801,0x3f00ace0,257)) ||
        !reject(unary(0x7e02bb04,0xace0bf00))) return false;

    // A NaN makes MED3 select the numeric minimum. Order signed zeros
    // even if the host would ordinarily return either sign on a tie.
    const auto order=[](UINT op,UINT x,UINT y,UINT z,UINT mods=0) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0202ff,x,0x7e0402ff,y,0x7e0602ff,z,
            op,257u|(258u<<9)|(259u<<18)|mods,0x7e000214,0xe0740000,0x80040000
        });
    };
    if (!checkPair(unary(0xd7570001,0xace04000,257u|(243u<<9)|(242u<<18)),canary,0xace03c00u) ||
        !checkPair(order(0xd7570001,0xace04000,0x4200,0x7e00),canary,0xace04000u) ||
        !checkPair(order(0xd7570001,0xace07e00,0x8000,0),canary,0xace08000u) ||
        !checkPair(order(0xd7510001,0xace00000,0x8000,0x7e00),canary,0xace08000u) ||
        !checkPair(order(0xd7540001,0xace08000,0x7e00,0),canary,0xace00000u) ||
        !checkPair(order(0xd7577901,0xc2001234,0x40000000,0xbc000000,1u<<31),canary,0x40001234u) ||
        !checkPair(order(0xd7570001,0xace03800,0x3a00,0x3400,1u<<27),canary,0xace03c00u) ||
        !reject(unary(0xd7570001,0xace04000,257u|(243u<<9)|(261u<<18)))) return false;

    // XOR changes the low sign. PACK consumes only the two selected
    // halves and overwrites its aliased input. The missing high half
    // cannot be used as the source of a generic DWORD arithmetic op.
    const auto partial=[](UINT op, UINT arg) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,0x40003c00,
            0xd54a0004,255u|(258u<<9)|(260u<<18),0xffff,
            0x3a0208ff,0x8000,op,arg,0x7da40080,
            0x7e000214,0xe0740000,0x80040000
        },9,64);
    };
    if (!checkPair(partial(0xd7110001,257u|(260u<<9)),canary,0x3c00bc00u) ||
        !reject(partial(0xd5250001,257u|(260u<<9)))) return false;

    // Wave 1 parks at END. Wave 0 re-enters the barrier and packs the
    // second iteration's low word twice. A checked field read may park
    // a faulting wave, but cannot justify a live exit past the barrier.
    const auto fieldLoop=[](bool liveExit, bool nested=false) {
        std::vector<UINT> code{
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe880380,
            0xbf8a0000,0x80088108,0x7da40080,0xbf88000a,
            0xd54a0004,255u|(8u<<9)|(260u<<18),0xffff,
            0xd7110003,260u|(260u<<9),0x7e040214,0xe0740000,0x80040200,
            0xbf0a8208,0xbf85fff2
        };
        if (nested) {
            // Repeat the checked PACK in a child loop. The outer
            // rendezvous is still owed after the child finishes.
            code.insert(code.begin()+8,0xbe890380);
            code.insert(code.begin()+14,{0x80098109,0xbf0a8209,0xbf85fff8});
            code[7]=0xbf88000e;
            code.back()=0xbf85ffee;
        }
        if (liveExit) code.push_back(0x80088108);
        return TwoTableProgram(code,9,64,0,0,0,1,6,true);
    };
    for (bool nested:{false,true})
        if (!checkPair(fieldLoop(false,nested),canary,0x00020002u) ||
            !reject(fieldLoop(true,nested))) return false;

    // An empty scalar-selected mask preserves the undefined v1. A
    // subsequent full mask must replace it before any store observes it.
    const auto selectedWord=[](UINT compare) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e060214,
            0xbf068180,0x858a807e,0xd5010001,257u|(259u<<9)|(10u<<18),
            compare,0x858a807e,0xd5010001,257u|(259u<<9)|(10u<<18),
            0x7da40080,0x7e000214,0xe0740000,0x80040000
        },9,64);
    };
    if (!checkPair(selectedWord(0xbf068080),canary,canary) ||
        !reject(selectedWord(0xbf068180)) || !reject(selectedWord(0xbf068014))) return false;

    // Shuffle a half-precision source while preserving the destination's
    // high bits. Lane zero reads lane one via DPP8 and 15 via ROW_MIRROR.
    const auto shuffled=[](UINT op,UINT control) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x4a0400ff,0x3c00,0x7e0202ff,0xcafe0000,
            op,control,0x7da40080,0x7e000214,0xe0740000,0x80040000
        },9,32,0,0,0,1,6,true);
    };
    if (!checkPair(shuffled(0x640202e9,0xde54c102),canary,0xcafe3c01u) ||
        !checkPair(shuffled(0x640202fa,0xff094002),canary,0xcafe3c0fu) ||
        !reject(shuffled(0x640202fa,0xff094006))) return false;

    // NUM_RECORDS comes from the visible UAV (one 16-byte element),
    // independently of the SRV (two elements). The adjacent control
    // word cannot be read as a length.
    const auto records=[](UINT word) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7da80000u|word,
            0x7e000214,0x7e020212,0xe0740000,0x80040000
        });
    };
    if (!checkPair(records(18),canary,1) || !reject(records(19))) return false;

    // The compact CMPX compares +1 with a positive half subnormal.
    // VOP3 selects the high half, applies ABS and compares with +1.
    // NaN takes the unordered branch only.
    const auto halfTest=[](UINT op,UINT bits) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,bits,
            0x7db804ff,0x00003c00,op,258u|(242u<<9),
            0x7e000214,0xd5010001,128u|(6u<<9)|(22u<<18),0xe0740000,0x80040000
        });
    };
    if (!checkPair(halfTest(0xd4cc0916,0xc0000001),canary,20) ||
        !checkPair(halfTest(0xd4cc0916,0x7e000001),canary,0) ||
        !checkPair(halfTest(0xd4ec0916,0x7e000001),canary,20) ||
        !reject(halfTest(0xd4cc4916,0xc0000001))) return false;

    // Pass 2.0 through VCC_LO and a saved predicate. Only lane zero
    // executes FMAC, but lane 30 still contributes its bit to the word.
    const auto ballotMac=[](UINT threads) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe9503ff,0x40000000,
            0xbe9603ff,0x40400000,0xbf069406,0x856a1615,0xbf068106,0x85176a16,
            0x7e0402f2,0x7e0202f6,0x7da40080,0xd52b0001,0x20002f02,
            0x7e000214,0xe0740000,0x80040000
        },9,threads,0,0,0,1,6,true);
    };
    if (!checkPair(ballotMac(32),canary,0x40000000u) || !reject(ballotMac(31))) return false;

    // VCC_LO and VCC_HI hold +1 and -2 as binary16. Preserve the
    // second word when writing the first, then read both from lane 0.
    const auto halfBallot=[](UINT threads) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7d840080,
            0x886b80ff,0xc000,0x886a80ff,0x3c00,
            0x7e04166a,0x7e06166b,0x7da40080,
            0x7e000302,0x7e020303,0xe0740000,0x80040000
        },9,threads,0,0,0,1,6,false);
    };
    if (!checkPair(halfBallot(64),0x3f800000u,0xc0000000u) || !reject(halfBallot(63))) return false;

    // VCC is both SRC0 and SDST. Select lane zero from the old VCC,
    // retain all bits of the pre-intersection EXEC (including wave64's
    // upper half) and test SCC from the nonempty result.
    const auto saveVcc=[](bool single,UINT save) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7d840080,save,0x85168006,
            0x7e000214,0x4a000016,single ? 0x7e02026au : 0x7e02026bu,
            0xe0740000,0x80040000
        },9,single ? 32u : 64u,0,0,0,1,6,single);
    };
    if (!checkPair(saveVcc(true,0xbeea3c6a),canary+20,UINT_MAX) ||
        !checkPair(saveVcc(false,0xbeea246a),canary+20,UINT_MAX) ||
        !reject(saveVcc(false,0xbeeb246a))) return false;

    // SDWA reads s23.hi (-2), VOP3 reads v2.lo (+1) and negates it.
    // A wait after the conversion cannot satisfy its scalar dependency.
    const auto widen=[](UINT select, UINT setup=0xbe9703ff, UINT data=0xc0004000) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,0x42003c00,setup,data,
            0x7e0016f9,select,0xd58b0001,0x20000102,0xbf8cc07f,
            0x4a000014,0xe0740000,0x80040000
        });
    };
    if (!checkPair(widen(0x00850617),canary+0xc0000000u,0xbf800000u) ||
        !checkPair(widen(0x00a52617),canary+0x3f800000u,0xbf800000u) ||
        !reject(widen(0x00850617,0xf42005c6,0xfa000000)) ||
        !reject(widen(0x0085060c)) || !reject(widen(0x008d0617))) return false;

    // 19 wraps to a halfword shift of 3. The second operation reads the
    // preserved sign of v0.hi, replacing only the upper word of v1.
    const auto shift=[](UINT op, UINT arg) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0002ff,0x8001fff8,0x7e0202ff,0x1337beef,
            op,arg,0xd7085001,0x00020083,0x4a000014,0xe0740000,0x80040000
        });
    };
    if (!checkPair(shift(0xd7070000,0x00020093),canary+0x80011fffu,0xf000beefu) ||
        !checkPair(shift(0xd7140000,0x00020093),canary+0x8001ffc0u,0xf000beefu) ||
        !reject(shift(0xd7070100,0x00020093)) || !reject(shift(0xd7070000,0x00060093))) return false;

    // PAD clears the high half after 1+2. The second SDWA input is an
    // SGPR. RCP and FMA then preserve the high half of a different VGPR.
    const auto arithmetic=[](UINT add) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,0x40003c00,0xbe9703ff,0x3c00,
            0x7e0002ff,0xff000000,0x640004f9,add,0x7e0202ff,0xabcdffff,0x6a022ef9,0x86051402,
            0x7e02a901,0xd74b0001,257u|(244u<<9)|(256u<<18),
            0x4a000014,0xe0740000,0x80040000
        });
    };
    if (!checkPair(arithmetic(0x05060602),canary+0x4200u,0xabcd4400u) ||
        !reject(arithmetic(0x03060602)) || !reject(arithmetic(0x05060702))) return false;

    // Only the nonempty EXEC path initializes v4. MAC reads it after
    // the join and rounds (1+2^-23)*(1-2^-23) to one before adding -1.
    // FMAC consumes a separate accumulator. XNOR compares their raw bits.
    const auto mac=[](UINT op) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,0x3f7ffffe,
            0x7da40080,0xbf880001,0x7e0802f3,op,0x3f800001,
            0x7e0202f2,0x7e0602f4,0x560206f4,0x3c000304,0x4a000014,0xe0740000,0x80040000
        },9,32,0,0,0,1,6,true);
    };
    return checkPair(mac(0x3e0804ff),canary+~0x40a00000u,0x40a00000u) &&
           reject(mac(0x3e0a04ff)); // v5 was never initialized.
}

template<class Reject, class CheckPair>
bool CheckNativeAluWidths(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    if (!CheckNativeHalfAlu(reject,checkPair,canary)) return false;
    // MUL writes a complete VCC_LO offset. BFM widths 32 and 35 wrap
    // to 0 and 3, and the latter's shift wraps from 62 to 30. Neither
    // operation may alter the SCC tested by the following CSELECT.
    const auto masks=[](UINT lanes) {
        return TwoTableProgram({
            0xbf069406,0x936a8006,0xf4200506,0xd4000000,0xbf8cc07f,
            0x921580a0,0x85168006,0xbe9703a3,0x9217be17,0x7da40080,
            0x7e000214,0x4a000015,0x7e020216,0x4a020217,0xe0740000,0x80040000
        },9,lanes,0,0,0,1,6,true);
    };
    if (!checkPair(masks(32),canary,0xc0000014u) || !reject(masks(31))) return false;

    // Shift s[24:25] in place. Add the canary to the low result and
    // s6 (20) to the high result only when either word set SCC. A
    // pending high word must block the shift even for a count of zero.
    const auto shiftPair=[](UINT op, UINT lo, UINT hi, UINT count, bool pending=false) {
        std::vector<UINT> words{
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe9803ff,lo,0xbe9903ff,hi,0xbe9603ff,count
        };
        if (pending) words.insert(words.end(),{0xf4200646,0xfa000000});
        words.insert(words.end(),{
            op,0x85178006,0xbf8cc07f,0x7e000218,0x4a000014,0x7e020219,0x4a020217,
            0xe0740000,0x80040000
        });
        return TwoTableProgram(words);
    };
    constexpr UINT lshr=0x90981618, ashr=0x91981618;
    if (!checkPair(shiftPair(lshr,0x12345678,0x89abcdef,8),canary+0xef123456u,0x0089abcdu+20) ||
        !checkPair(shiftPair(lshr,0,0x80000000,64),canary,0x80000000u+20) ||
        !checkPair(shiftPair(lshr,1,0,32),canary,0) ||
        !checkPair(shiftPair(lshr,0,0x80000000,63),canary+1,20) ||
        !checkPair(shiftPair(ashr,0,0x80000001,68),canary+0x10000000u,0xf8000000u+20) ||
        !checkPair(shiftPair(ashr,0,0x80000001,32),canary+0x80000001u,19) ||
        !reject(shiftPair(lshr,0,1,0,true)) || !reject(shiftPair(ashr|1,0,1,8)) ||
        !reject(shiftPair(lshr|0x10000,0,1,8))) return false;

    // SDWA compares the upper half of v2 with s6. The low half is -1
    // signed and 65535 unsigned, so the LT predicates must disagree.
    const auto compare16=[](UINT op) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,0x0014ffff,
            0x7d540cf9,0x86059602,op,258u|(6u<<9),
            0xd5010000,128u|(20u<<9)|(22u<<18),0xd5010001,128u|(6u<<9)|(24u<<18),
            0xe0740000,0x80040000
        });
    };
    if (!checkPair(compare16(0xd4890018),canary,20) ||
        !checkPair(compare16(0xd4a90018),canary,0) ||
        !reject(compare16(0xd4a94018))) return false;
    // MIN/MAX consume an aliased operand and publish a strict comparison.
    // Both source widths and CMPK signedness matter when the high bit is set.
    const auto scalar=[](UINT kind, UINT other, UINT compare) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe950306,
            0x8015ff15u|(kind<<23),other,0x85168014,compare,0x85178006,
            0x7e000215,0x4a000016,0x7e020217,0xe0740000,0x80040000
        });
    };
    if (!checkPair(scalar(7,UINT_MAX,0xb4950014),canary+20,20) ||
        !checkPair(scalar(8,20,0xb495ffff),20,0) ||
        !checkPair(scalar(6,UINT_MAX,0xb195ffff),UINT_MAX,20) ||
        !checkPair(scalar(9,UINT_MAX,0xb495ffff),UINT_MAX,0)) return false;

    // Round both directions at a binary16 tie. The high half is an
    // independently initialized -2.0, extracted with SDWA WORD_1.
    const auto narrow=[](UINT bits, UINT select=0x00050600) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0002ff,0xc000ffff,
            0x7e0014ff,bits,0x7e0216f9,select,0x4a000014,0xe0740000,0x80040000
        });
    };
    if (!reject(narrow(0,0x00030600)) ||
        !checkPair(narrow(0x3f801000),canary+0xc0003c00u,0xc0000000) ||
        !checkPair(narrow(0x3f803000),canary+0xc0003c02u,0xc0000000) ||
        !checkPair(narrow(0x33000001,0x00040600),canary+0xc0000001u,0x33800000) ||
        !checkPair(narrow(0x477ff000),canary+0xc0007c00u,0xc0000000) ||
        !checkPair(narrow(0xff800001),canary+0xc000fe00u,0xc0000000)) return false;

    // PKRTZ aliases its high input. These pairs distinguish truncation
    // from nearest-even, saturation from infinity and a quieted NaN
    // payload from a canonical NaN. Retain the sign of underflow.
    const auto pack=[](UINT lo,UINT hi,UINT lo2,UINT hi2) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0002ff,hi,0x5e0000ff,lo,
            0x7e0202ff,hi2,0x5e0202ff,lo2,0x4a000014,0xe0740000,0x80040000
        });
    };
    if (!checkPair(pack(0x3f801800,0xc7800000,0x7f800000,0xffa44000),canary+0xfbff3c00u,0xff227c00u) ||
        !checkPair(pack(0x33ffffff,0xb37fffff,0x7f7fffff,0xff800000),canary+0x80000001u,0xfc007bffu))
        return false;

    // Clamp follows the scale: saturate(3 * .5) is 1, not .5.
    // The high half contains 5, scaled by four without saturation.
    const auto scaled=[](UINT selection) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,0x00050003,
            0x7e000cf9,selection,0x7e020cf9,0x00058602,0x4a000014,
            0xe0740000,0x80040000
        });
    };
    if (!checkPair(scaled(0x0004e602),canary+0x3f800000u,0x41a00000u) ||
        !reject(scaled(0x0004fe02))) return false;

    // Select WORD_1 before XOR. XAD adds after XOR. The upper bytes
    // of both MAD factors are ignored, while the addend is full width.
    const auto mixed=[](UINT selection, UINT op) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,0xa5fffffe,
            0x7e0602ff,0xb0000003,0x3a0004f9,selection,
            0xd7450000,256u|(6u<<9)|(20u<<18),op,258u|(259u<<9)|(20u<<18),
            0xe0740000,0x80040000
        });
    };
    const UINT expected=(0xa5fffffeu^0xa5ffu^20u)+canary;
    if (!reject(mixed(0x06070602,0xd5430001)) || !reject(mixed(0x06050602,0xd5430101)) ||
        !checkPair(mixed(0x06050602,0xd5430001),expected,canary+0x2fffffau) ||
        !checkPair(mixed(0x06050602,0xd5420001),expected,canary-6)) return false;

    // Spill four immutable descriptor words in v2, reuse their source
    // SGPRs and reload to a different tuple. Both edges must agree on
    // the saved lane. Overwriting a lane or the entire VGPR invalidates it.
    const auto spill=[](UINT source, UINT overwrite=0xbe8c0380, UINT lane=1) {
        return TwoTableProgram({
            0xd7610002,0x0001000c,0xd7610002,0x0001020d,
            0xd7610002,0x0001040e,0xd7610002,0x0001060f,
            0xbf069406,0xbf840002,0xd7610002,0x00010200u|source,
            overwrite,0xbe8d0380,0xbe8e0380,0xbe8f0380,
            0xd7600018,0x00010102,0xd7600019,258u|((128u+lane)<<9),
            0xd760001a,0x00010502,0xd760001b,0x00010702,
            0xf420050c,0xfa000000,0xbf8cc07f,0x7da40080,
            0x7e000214,0x7e020206,0xe0740000,0x80040000
        },9,32,0,0,0,1,6,true);
    };
    if (!reject(spill(17)) || !reject(spill(6)) || !reject(spill(13,0x7e040280)) ||
        !reject(spill(13,0xbe8c0380,2)) || !checkPair(spill(13),canary,20)) return false;

    // v2 holds a descriptor component and the original value of s6.
    // Reverse the write order on wave64 and read across host waves.
    // Reusing both SGPRs must not change either saved word.
    const auto mixedLanes=[](bool w32, UINT index, bool pending=false, bool conditional=false) {
        const UINT desc=0x0001000c, data=6u|((128u+(w32 ? 4u : 47u))<<9);
        std::vector<UINT> words{0xd7610002,w32 ? desc : data};
        if (conditional) words.insert(words.end(),{0xbf069406,0xbf840002});
        words.insert(words.end(),{0xd7610002,w32 ? data : desc,0xbe8c0380,0xbe860380});
        if (pending) words.insert(words.end(),{0xf4200586,0xfa000000});
        words.insert(words.end(),{
            0xd7600016,258u|(index<<9),0xd760000c,0x00010102,
            0xf4200506,0xfa000000,0xbf8cc07f,0x7da40080,
            0x7e000214,0x7e020216,0xe0740000,0x80040000
        });
        return TwoTableProgram(words,9,w32 ? 32 : 64,0,0,0,1,6,w32);
    };
    if (!checkPair(mixedLanes(true,132),canary,20) || !checkPair(mixedLanes(false,175),canary,20) ||
        !reject(mixedLanes(true,133)) || !reject(mixedLanes(true,6)) ||
        !reject(mixedLanes(true,132,true)) || !reject(mixedLanes(true,132,false,true))) return false;

    // The iteration counter may use an empty lane, but not the
    // descriptor lane read at the start of every iteration.
    const auto laneLoop=[](UINT lane) {
        const UINT index=(128u+lane)<<9;
        return TwoTableProgram({
            0xd7610002,0x0001000c,0xbe8c0380,0xbe950380,
            0xd760000c,0x00010102,0x81158115,0xd7610002,21u|index,
            0xd7600016,258u|index,0xbf068215,0xbf84fff7,
            0xf4200506,0xfa000000,0xbf8cc07f,0x7da40080,
            0x7e000214,0x7e020216,0xe0740000,0x80040000
        },9,32,0,0,0,1,6,true);
    };
    if (!checkPair(laneLoop(1),canary,2) || !reject(laneLoop(0))) return false;

    // FF1 supplies a dynamic lane in the upper half of a guest wave64.
    // The source mask, returned SGPR and selected VGPR are independent.
    const auto dynamic=[](bool w32) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x4a040006,
            0xd4c20016,256u|((128u+(w32 ? 17u : 47u))<<9),
            w32 ? 0xbe981316u : 0xbe981416u,0xd7600018,258u|(24u<<9),
            0x7da40080,0x7e000214,0x7e020218,0xe0740000,0x80040000
        },9,w32 ? 32 : 64,0,0,0,1,6,w32);
    };
    if (!checkPair(dynamic(true),canary,37) || !checkPair(dynamic(false),canary,67)) return false;

    // Select one nonzero lane per logical wave. Broadcast its word back
    // across the physical wave boundary before lane zero writes it out.
    // The tail of the 96-thread group has no second 32-lane half.
    const auto elected=[](UINT threads, UINT lane, bool narrow=false) {
        std::vector<UINT> words{
            0xf4200506,0xfa000000,0xbf8cc07f,0x4a040006,0x360a00bf,
            narrow ? 0xbe88037eu : 0xbe88047eu,0x7da40a80u|lane,0x7e2c0502,
            narrow ? 0xbefe0308u : 0xbefe0408u,0x7da40a80
        };
        if (threads>64)
            words.insert(words.end(),{0x7e060216,0x2c0a0084,0xe0701000,0x80040305});
        else
            words.insert(words.end(),{0x7e000214,0x7e020216,0xe0740000,0x80040000});
        return TwoTableProgram(words,9,threads,0,0,0,1,6,narrow);
    };
    if (!checkPair(elected(32,17,true),canary,37) || !checkPair(elected(64,47),canary,67) ||
        !checkPair(elected(96,7),27,91) || !checkPair(elected(128,47),67,131)) return false;

    // Exercise the generated source limit with a real data dependency.
    // Lane 0 increments its word while lane 1 retains the original SRV
    // value. READLANE must still see that value after all masked writes.
    const auto longUpdates=[](UINT count) {
        std::vector<UINT> words{0xf4200506,0xfa000000,0xbf8cc07f,0x7e040214,0x7da40080};
        words.insert(words.end(),count,0x4a040481); // v_add_nc_u32 v2, 1, v2
        words.insert(words.end(),{0xd7600019,0x00010302,0x7e000302,0x7e020219,0xe0740000,0x80040000});
        return TwoTableProgram(words,9,32,0,0,0,1,6,true);
    };
    if (!checkPair(longUpdates(16384),canary+16384,canary) || !reject(longUpdates(65536))) return false;

    // A saved mask reloaded with READLANE is ordinary SGPR data. The
    // single wave32 word may be odd. The two wave64 words deliberately
    // disagree at bits 0 and 31, so repeating the low half cannot pass.
    constexpr UINT selected=0x3a83126f;
    const auto reloadedMask=[](bool w32, UINT mask, UINT firstLane, UINT lastLane,
                               UINT highOp=0xd7600017, UINT highArg=0x00010103) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,
            0x7e040281,0x7e0602ff,0x80000000,0xbe980380,
            0xd7600016,0x00010102,highOp,highArg,
            0xd5010004,128u|(255u<<9)|(mask<<18),selected,0xbf8cc07f,
            0xd7600018,260u|((128u+firstLane)<<9),
            0xd7600019,260u|((128u+lastLane)<<9),
            0x7da40080,0x7e000218,0x4a000014,0x7e020219,0xe0740000,0x80040000
        },9,w32 ? 32 : 64,0,0,0,1,6,w32);
    };
    if (!checkPair(reloadedMask(true,23,0,31),canary,selected) ||
        !checkPair(reloadedMask(false,22,31,63),canary,selected) ||
        !checkPair(reloadedMask(false,22,0,32),canary+selected,0) ||
        !reject(reloadedMask(false,22,0,32,0xd760001a)) || // missing high word
        !reject(reloadedMask(false,22,0,32,0xf42005c6,0xfa000000)) || // pending high word
        !reject(reloadedMask(true,23,0,31,0xf42005c6,0xfa000000)) ||
        !reject(reloadedMask(false,23,0,32)) || !reject(reloadedMask(true,12,0,31)) ||
        !reject(reloadedMask(true,128,0,31))) return false;

    // MADMK computes 2*3+4. MADAK computes 2*4+3.
    return checkPair(TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402f6,
        0x400004f4,0x40400000,0x420204f4,0x40400000,
        0x4a000014,0xe0740000,0x80040000
    }),canary+0x41200000u,0x41300000u);
}

// The root's low bits control a scheduled loop. Count four reaches v5
// (the SRV word), count five reads never-written v6. All stores follow
// the loop, so a fault must leave both previous output words intact.
inline std::vector<uint8_t> CheckedRelativeLoop(UINT source=0x7e0a0214)
{
    return TwoTableProgram({
        0xf4200506,0xfa000000,0xbf8cc07f,0x87168706,0xbe950380,
        0x7e0202a5,0x7e040285,0x7e060287,0x7e08028d,source,
        0xbefc0315,0x7e008702,0x4a020300,0x81158115,
        0xbf091615,0xbf850001,0xbf82fff9,
        0xe0740000,0x80040000
    });
}

template<class Reject, class CheckPair>
bool CheckNativeWaveOps(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // Relocate both halves of a table SRV, overwrite its source, then
    // consume the copy. Mixing in the UAV tail must fail at the load.
    const auto moveBuffer=[](bool wave32, UINT high=0xbe96040e, UINT wait=0xbf8cc07f) {
        return TwoTableProgram({
            0xf4080302,0xfa000000,wait,0xbe94040c,high,0xbe8c0380,
            0xf424060a,0xfa000000,0xbf8cc07f,0x7e000218,0x7e020219,0xe0740000,0x80040000
        },9,1,0,0,0,1,6,wave32);
    };
    if (!checkPair(moveBuffer(true),canary,canary+1) ||
        !checkPair(moveBuffer(false),canary,canary+1) ||
        !reject(moveBuffer(true,0xbe960412)) || !reject(moveBuffer(false,0xbe96040e,0xbf800000)))
        return false;

    // GETPC returns word 12, the counted data starts at word 26.
    // Overwrite the pointer itself and read the last result first:
    // neither aliasing nor a missing LGKM wait may lose a tail word.
    const auto codeLoad=[](UINT kind,UINT wait=0xbf8cc07f,UINT high=0x82158015,UINT dst=20) {
        const UINT width=1u<<kind;
        return TwoTableProgram({
            0xf4200a06,0xfa000000,0xbf8cc07f,0xbe941f00,0x8014ff14,4u*(26u-12u),high,
            0xf400000au|(kind<<18)|(dst<<6),0xfa000000,wait,
            0x7e020200u|(dst+width-1),0x7e000200u|dst,0x4a000028,0xe0740000,0x80040000,
            0xbf810000,0xbf810000,16,
            0x200,0x201,0x202,0x203,0x204,0x205,0x206,0x207,
            0x208,0x209,0x20a,0x20b,0x20c,0x20d,0x20e,0x20f
        });
    };
    for (UINT kind=1;kind<=4;++kind)
        if (!checkPair(codeLoad(kind),canary+0x200,0x1ff+(1u<<kind))) return false;
    if (!reject(codeLoad(2,0xbf800000)) || !reject(codeLoad(1,0xbf8cc07f,0xbe950380)) ||
        !reject(codeLoad(1,0xbf8cc07f,0x82158015,21))) return false;

    // A pair must wait for its high DWORD too. Both literal selectors
    // consume the same extension word, leaving the next CSELECT intact.
    const auto scalarPair=[](UINT wait,UINT compare) {
        return TwoTableProgram({
            0xbe940380,0xf4200546,0xfa000000,wait,compare,0x85168081,
            0xbf12ffff,0x80000000,0x85178015,0x7e000216,0x7e020217,0xe0740000,0x80040000
        });
    };
    if (!checkPair(scalarPair(0xbf8cc07f,0xbf138014),1,canary) ||
        !reject(scalarPair(0xbf800000,0xbf138014)) ||
        !reject(scalarPair(0xbf8cc07f,0xbf12800c))) return false;

    // Wave 1 has empty EXEC. It may skip the NOP, not the group
    // barrier. Synchronization alone cannot retire a pending SMEM load.
    const auto uavBarrier=[](UINT branch, UINT wait=0xbf8cc07f, UINT gap=0xbf800000) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,wait,0x7da40080,branch,gap,
            0xbbfd0000,0xbf8a0000,0x7e000214,0x7e020286,0xe0740000,0x80040000
        },9,64,0,0,0,1,6,true);
    };
    // A wave targeting END directly participates in the host fence
    // while parked. A jump to the post-barrier MOV is still unsafe.
    if (!checkPair(uavBarrier(0xbf880001),canary,6) ||
        !checkPair(uavBarrier(0xbf880007),canary,6) ||
        !reject(uavBarrier(0xbf880003)) ||
        !reject(uavBarrier(0xbf880001,0xbf800000)) ||
        !reject(uavBarrier(0xbf880001,0xbf8cc07f,0xbf810000))) return false;

    // Only one arm loads s20. On the bypass v2 stays zero, so an
    // all-lane match to -1 proves the load ran before reading s20.
    // A replacement VGPR, a different comparison or a pending load
    // cannot establish that proof, even for a one-thread group.
    const auto guardedLoad=[](bool wave32, bool bypass, UINT change=0xbf800000,
                              UINT compare=0x7d8404c1, UINT wait=0xbf8cc07f, UINT lateWait=0xbf800000,
                              UINT clobber=0) {
        std::vector<UINT> words;
        // On the first iteration save EXEC, clear it, then restore it
        // before the latch. Clobbering the save lets the next iteration
        // reach the VCCZ exit empty. SCC on the bypass proves no lanes.
        if (clobber) words={
            0x7e060280,0x4a060681,0x7d840681,0xbf860004,
            wave32 ? 0xbe883c80u : 0xbe882480u,clobber,
            wave32 ? 0xbefe0308u : 0xbefe0408u,0xbf82fff9
        };
        words.insert(words.end(),{
            0x7e040280,0x7e020285,
            clobber ? (bypass ? 0xbf069406u : 0xbf068106u) : (bypass ? 0x7d840080u : 0x7d840081u),
            clobber ? 0xbf850004u : 0xbf870004u,
            0xf4200506,0xfa000000,wait,0x7e0402c1,
            change,compare,wave32 ? 0x8a6a6a7eu : 0x8aea6a7eu,0xbf870003,
            lateWait,0x7e000214,0x7e020286,0xe0740000,0x80040000
        });
        return TwoTableProgram(words,9,1,0,0,0,1,6,wave32);
    };
    const auto loopLoad=[&](bool wave32,bool bypass,UINT clobber) {
        return guardedLoad(wave32,bypass,0xbf800000,0x7d8404c1,0xbf8cc07f,0xbf800000,clobber);
    };
    if (!checkPair(loopLoad(true,false,0xbf800000),canary,6) ||
        !checkPair(loopLoad(false,true,0xbf800000),0,5) ||
        !reject(loopLoad(true,true,0xbe88037e)) || !reject(loopLoad(false,true,0xbe88047e)) ||
        !checkPair(guardedLoad(true,false),canary,6) ||
        !checkPair(guardedLoad(false,true),0,5) ||
        !checkPair(guardedLoad(false,false,0xbf800000,0x7d8404c1,0xbf800000,0xbf8cc07f),canary,6) ||
        !reject(guardedLoad(true,true,0x7e0402c1)) ||
        !reject(guardedLoad(true,true,0xbefe0380)) ||
        !reject(guardedLoad(false,true,0xbf800000,0x7d840480)) ||
        !reject(guardedLoad(true,false,0xbf800000,0x7d8404c1,0xbf800000))) return false;

    // Compute the offset while every ballot bit exists. The load must
    // preserve ADD's overflow or OR's nonzero SCC until CSELECT.
    const auto vccAddress=[](UINT op,UINT literal,UINT lanes=32u) {
        return TwoTableProgram({
            op,literal,0xf4200506,0xd4000000,0xbf8cc07f,0x85168081,
            0x7da40080,0x7e000214,0x7e020216,0xe0740000,0x80040000
        },9,lanes,0,0,0,1,6,true);
    };
    if (!checkPair(vccAddress(0x816aff06,0xfffffff0u),canary+1,0) ||
        !checkPair(vccAddress(0x886aff84,8),canary+3,1) ||
        !checkPair(vccAddress(0x816aff06,0x7fffffffu),0,1) ||
        !reject(vccAddress(0x816aff06,0xfffffff0u,31)) ||
        !reject(vccAddress(0x8115ff06,0xfffffff0u))) return false;

    // One full wave and a tail wave share an EXECNZ loop. Guest lanes
    // 0 and 64 count two visits and one visit respectively. Adding the
    // saved EXEC population also checks the missing high half of the tail.
    const auto visitCount=[](UINT edge) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe88047e,
            0x7e040300,0x7e060280,0x4a060681,0x4a0404ff,96,0x7da804ff,130,edge,
            0xbefe0408,0xbe961008,0x4a060614,0x4a060616,
            0x360a00bf,0x7da40a80,0x2c0a0084,0xe0701000,0x80040305
        },9,96);
    };
    if (!reject(visitCount(0xbf89fffc)) || // Target is the literal 96.
        !checkPair(visitCount(0xbf89fffa),canary+66u,canary+33u)) return false;

    // Only the empty mask arm defines s22. Repeating its nonzero test
    // after narrowing EXEC to a single lane is valid on a nonempty
    // wave. Inverting the second edge would read an undefined word.
    const auto savedCondition=[](UINT compare, UINT edge) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe970306,
            compare,0x8588807e,0x87ea087e,0xbf870001,0xbe960314,
            0x7da40080,0xbf880003,0x87ea087e,edge,0xbe970316,
            0x7e000217,0x7e020214,0xe0740000,0x80040000
        },9,64);
    };
    if (!reject(savedCondition(0xbf069406,0xbf860001)) ||
        !checkPair(savedCondition(0xbf069406,0xbf870001),20u,canary) ||
        !checkPair(savedCondition(0xbf068106,0xbf870001),canary,canary)) return false;

    // Copy the low three bits of the root into M0, then clobber its
    // source. Offset four reads v6 and writes it back through v[2+M0].
    // Offset twenty lies outside the declared seven-register file.
    // Seed v0 with 37 to distinguish hardware fallback from a zero fill.
    const auto relative=[](UINT select,UINT middle,UINT readBack) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,select,0xbefc0315,0xbe950380,
            0x7e0002a5,0x7e040285,0x7e060295,middle,0x7e0a0280,0x7e0c0214,
            0x7e008702,0x7e048503,readBack,0xe0740000,0x80040000
        });
    };
    if (!reject(relative(0x87158706,0xbf800000,0x7e028702)) ||
        !checkPair(relative(0x87158706,0x7e080280,0x7e028702),canary,21u) ||
        !checkPair(relative(0xbe950306,0x7e080280,0x7e020306),37u,canary) ||
        !checkPair(relative(0xbe950394,0x7e080280,0x7e020306),37u,canary)) return false;

    // Only bit 17 of s21 is set. Preserve s20 and s22, save the complete
    // ballot in lane 31 and select the old EXEC using BCNT's nonzero SCC.
    // FF1 between BCNT and CSELECT must leave that SCC unchanged.
    const auto save=[](UINT count, UINT lane, bool wave32=true) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe960306,
            0xd4c20015,0x00020091,count,0xbe981315,0x8519807e,0xbe9a0f19,
            0xd7610002,21u|((128u+lane)<<9),0xd760001b,258u|(159u<<9),
            0x7da40080,0x7e000214,0x4a000016,0x4a000017,0x4a000018,
            0x7e02021b,0x4a02021a,0xe0740000,0x80040000
        },9,32,0,0,0,1,6,wave32);
    };
    if (!reject(save(0xbe971015,31)) || !reject(save(0xbe970f15,32)) ||
        !reject(save(0xbe970f15,31,false)) ||
        !checkPair(save(0xbe970f15,31),canary+20u+1u+17u,(1u<<17)+32u)) return false;

    // v0 < 34 gives masks of 32 and 2 bits in two different waves. At
    // lane 31 the exclusive ranks are 31 and 2. MBCNT_HI adds zero and
    // MBCNT_LO(-1) contributes 31 in each wave. Store one word per wave.
    const auto ranks=[](UINT low) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xd4c10015,256u|(162u<<9),
            low,21u|(128u<<9),0xd7660002,193u|(258u<<9),
            0xd7650003,193u|(128u<<9),0xd7600017,258u|(159u<<9),
            0xd7600018,259u|(159u<<9),0x7e080217,0x4a080818,0x4a080814,
            0x360a009f,0x7da40a80,0x2c0a0083,0xe0701000,0x80040405
        },9,64,0,0,0,1,6,true);
    };
    if (!reject(ranks(0xd7650102)) ||
        !checkPair(ranks(0xd7650002),canary+62u,canary+33u)) return false;

    // v0 < 34 gives s[22:23] = {~0,3}. READLANE replaces just one
    // DWORD with 5. Lane 63's rank must agree with the pair's popcount
    // since bit 63 is clear. A missing or pending half stays unreadable.
    const auto splitRank=[](UINT overwrite, UINT compare=0xd4c10016, bool pending=false) {
        std::vector<UINT> words{
            0xf4200506,0xfa000000,0xbf8cc07f,compare,256u|(162u<<9),
            overwrite,256u|(133u<<9)
        };
        if (pending) words.insert(words.end(),{0xf42005c6,0xfa000000});
        words.insert(words.end(),{
            0xd7650002,22u|(128u<<9),0xd7660002,23u|(258u<<9),
            0xd7600018,258u|(191u<<9),0xbe991016,
            0x7da40080,0x7e000218,0x4a000014,0x7e020219,0xe0740000,0x80040000
        });
        return TwoTableProgram(words,9,64,0,0,0,1,6,false);
    };
    if (!checkPair(splitRank(0xd7600016),canary+4u,4u) ||
        !checkPair(splitRank(0xd7600017),canary+34u,34u) ||
        !reject(splitRank(0xd7600016,0xd4c1001a)) ||
        !reject(splitRank(0xd7600016,0xd4c10016,true))) return false;

    // A load still owns s23 until LGKM retires it. Both a compare and a
    // carry-out write the full s[22:23] pair before its population count.
    const auto maskHazard=[](UINT op,bool waitFirst) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xf42005c6,0xfa000000,
            waitFirst ? 0xbf8cc07fu : 0xbf800000u,op,256u|(193u<<9),
            0xbf8cc07f,0xbe991016,0x7da40080,
            0x7e000214,0x7e020219,0xe0740000,0x80040000
        },9,64);
    };
    // v0 < UINT_MAX is true on all lanes. v0 + UINT_MAX carries on
    // all but lane zero. A wait after either write is too late.
    if (!checkPair(maskHazard(0xd4c10016,true),canary,64u) ||
        !checkPair(maskHazard(0xd70f1602,true),canary,63u) ||
        !reject(maskHazard(0xd4c10016,false)) ||
        !reject(maskHazard(0xd70f1602,false))) return false;
    // The same ownership rule applies to plain SALU writes. Each
    // instruction sets s23 to one without reading the pending value.
    for (UINT write : {0xbe970381u,0xb0170001u,0x81178081u}) {
        const auto replace=[&](bool waitFirst) {
            return TwoTableProgram({
                0xf4200506,0xfa000000,0xf42005c6,0xfa000000,
                waitFirst ? 0xbf8cc07fu : 0xbf800000u,write,
                0xbf8cc07f,0x7e000214,0x7e020217,0xe0740000,0x80040000
            });
        };
        if (!checkPair(replace(true),canary,1) || !reject(replace(false))) return false;
    }

    // MOV_B64 copies zero and an independent wave32 ballot to s[28:29].
    // Its first set bit is 63. Copying that same pair to VCC drops the
    // high half. EXEC also reads as zero in its high half. FF1 of zero
    // returns UINT_MAX. An unequal root value selects zero instead of EXEC.
    const auto pair=[](UINT first, UINT move=0xbe9c0416) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe960380,
            0xd4c20017,0x0002009f,move,0xbe98101c,first,0xbe9a1316,
            0xbe9e047e,0xbea00f1f,0xbeea041c,0xbea1106a,0xbefe041e,
            0xbf068106,0x8500807e,0xbe9b0f00,0x7da40080,
            0x7e000214,0x4a000018,0x4a00001a,0x7e020219,0x4a02021b,
            0x4a020220,0x4a020221,
            0xe0740000,0x80040000
        },9,32,0,0,0,1,6,true);
    };
    if (!reject(pair(0xbe99141d)) || !reject(pair(0xbe99141c,0xbe9d0416)) ||
        !reject(pair(0xbe99141c,0xbe9c0417)) || !checkPair(pair(0xbe99141c),canary,63u)) return false;

    // ANDN2 modifies a data SGPR in place. The low word is 20 & ~mask.
    // A zero result must clear SCC even though the group has active lanes.
    const auto clearBits=[](UINT mask, bool w32) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0xbe950306,0x8a15ff15,mask,
            0x85168014,0x7e000215,0x7e020216,0xe0740000,0x80040000
        },9,1,0,0,0,1,6,w32);
    };
    if (!checkPair(clearBits(4,true),16,canary) || !checkPair(clearBits(20,false),0,0)) return false;

    // Flip five low lane bits in place under a scalar branch. Read the
    // last 32-lane domain of each guest wave. Wave64 must keep bit 5.
    const auto swizzle=[](bool w32, UINT arg=0x02000002, UINT wait=0xbf8cc07f) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e040300,
            0xbf069406,0xbf840002,0xd8d47c1f,arg,wait,
            0xd7600017,258u|((w32 ? 128u : 160u)<<9),0x7e080217,0x4a080814,
            0x360a00ff,w32 ? 31u : 63u,0x7da40a80,0x2c0a0080u|(w32 ? 3u : 4u),
            0xe0701000,0x80040405
        },9,w32 ? 64 : 128,0,0,0,1,6,w32);
    };
    if (!reject(swizzle(true,0x02000102)) || !reject(swizzle(false,0x02000003)) ||
        !reject(swizzle(true,0x02000002,0xbf8cc17f)) ||
        !checkPair(swizzle(true),canary+31,canary+63) ||
        !checkPair(swizzle(false),canary+63,canary+127)) return false;

    // Lane zero reads inactive lane one (zero). The inactive destination
    // still contains the original 21. READLANE ignores the new EXEC mask.
    if (!checkPair(TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x4a040006,0x7da40080,
            0xd8d48001,0x02000002,0xbf8cc07f,0xd7600017,258u|(129u<<9),
            0x4a000414,0x7e020217,0xe0740000,0x80040000
        },9,32,0,0,0,1,6,true),canary,21)) return false;

    // Only lane zero replaces the opaque words in v8/v9. The first
    // LGKM(1) retires v8, while v9 must still wait. Swizzling inactive
    // lane one yields zero. BPERMUTE then reads v8 under the same EXEC.
    const auto imageExchange=[](UINT older=0xbf8cc17f, UINT younger=0xbf8cc07f,
                                 UINT finalWait=0xbf8cc07f, UINT change=0xbf800000,
                                 UINT initial=0x7da40080) {
        std::vector<UINT> words{
            0xf4200706,0xfa000000,0xbe880307,0x8f148506,0xf40c0504,0x28000000,0xbf8cc07f
        };
        for (UINT i=0;i<8;++i) words.push_back(0x7e000200u|((8u+i)<<17)|(20u+i));
        words.insert(words.end(),{
            0x4a040006,initial,0xd8d48000,0x08000002,0xd8d48055,0x09000002,
            // A self-select preserves lane zero's v8. Then insert bit
            // zero into the existing local value, changing 20 to 21.
            older,0x7d840080,0x02101080,0xd54a0008,129u|(129u<<9)|(264u<<18),
            0x4a06101c,younger,0x4a081302,change,0xdacc0000,0x09000800,
            finalWait,0x4a021304,0x7e000303,0xe0740000,0x80040000
        });
        return TwoTableProgram(words,9,32,0,0,5,1,6,true,16);
    };
    if (!reject(imageExchange(0xbf8cc27f)) ||
        !reject(imageExchange(0xbf8cc17f,0xbf8cc17f)) ||
        !reject(imageExchange(0xbf8cc17f,0xbf8cc07f,0xbf800000)) ||
        !reject(imageExchange(0xbf8cc17f,0xbf8cc07f,0xbf8cc07f,0xbefe03c1)) ||
        // Start with lanes 0 and 1, then retain only lane 0. The early
        // read of lane 1 contributes 21 before the narrowing CMPX.
        !checkPair(imageExchange(0xbf8cc17f,0xbf8cc07f,0xbf8cc07f,0x7da40080,0x7da80082),
                   canary+21,62) ||
        !checkPair(imageExchange(),canary+21,41)) return false;
    // Compare the raw float bits, including the signed major coordinate.
    // The third component aliases the second result. Z wins a three-way
    // tie, Y wins an X/Y tie. ABS and NEG apply before selecting the face.
    const auto cube=[](UINT x, UINT y, UINT z, UINT op0, UINT op1, UINT mods=0) {
        const UINT src=258u|(259u<<9)|(257u<<18)|mods;
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,
            0x7e0402ff,x,0x7e0602ff,y,0x7e0202ff,z,op0,src,op1|1u,src,
            0x4a000014,0xe0740000,0x80040000
        });
    };
    constexpr UINT one=0x3f800000,two=0x40000000,minusOne=0xbf800000,minusTwo=0xc0000000;
    if (!reject(cube(one,two,one,0xd5440800,0xd5470000)) ||
        !checkPair(cube(one,one,minusOne,0xd5440000,0xd5470000),canary+0x40a00000u,minusTwo) ||
        !checkPair(cube(one,one,minusOne,0xd5450000,0xd5460000),canary+minusOne,minusOne) ||
        !checkPair(cube(two,minusTwo,one,0xd5450000,0xd5460000),canary+two,minusOne) ||
        !checkPair(cube(two,one,one,0xd5450000,0xd5460000,1u<<29),canary+one,minusOne) ||
        !checkPair(cube(minusTwo,one,one,0xd5440100,0xd5470100),canary,0x40800000u)) return false;

    // The first selection uses an explicit predicate and the second
    // uses VCC. An adjacent class bit must not match the same value.
    const auto classify=[](UINT bits, UINT bit, UINT compare=0xd4880016) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0402ff,bits,0x7e0602ff,bit^1023u,
            compare,258u|(255u<<9),bit,0xd5010000,128u|(20u<<9)|(22u<<18),
            0x7d100702,0xd5010001,6u|(128u<<9)|(106u<<18),0xe0740000,0x80040000
        });
    };
    constexpr UINT examples[]{0x7f800001,0xffc00000,0xff800000,minusOne,0x80000001,
                              0x80000000,0,1,one,0x7f800000};
    if (!reject(classify(one,256,0xd4880216))) return false;
    for (UINT i=0;i<10;++i)
        if (!checkPair(classify(examples[i],1u<<i),canary,20)) return false;

    // One lane writes LDS, modifies the DWORD, then exchanges it with
    // the SRV word. The result aliases the address register. The next
    // LDS read uses an independent zero and sees the exchanged value.
    const auto atomic=[](UINT op, UINT arg=0x00000200, UINT operand=34) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e020206,0x7e0402ff,operand,0x7e060214,
            0xd8340004,0x00000100,0xbf8cc07f,op,arg,0xbf8cc07f,
            0xd8b40004,0x00000300,0xbf8cc07f,0x7e080280,
            0xd8d80004,0x01000004,0xbf8cc07f,0xe0740000,0x80040000
        },9,1,8,1);
    };
    if (!reject(atomic(0xd8000004,0x01000200)) || !reject(atomic(0xd8200004,0x00010200)) ||
        !reject(atomic(0xd8010004)) || !reject(atomic(0xd8000200)) ||
        !checkPair(atomic(0xd8000004),54,canary) || !checkPair(atomic(0xd8040004),20u-34u,canary) ||
        !checkPair(atomic(0xd8200004),34,canary) || !checkPair(atomic(0xd8240004),0,canary) ||
        !checkPair(atomic(0xd82c0004),54,canary) ||
        !checkPair(atomic(0xd8140004,0x200,0x80000000),0x80000000,canary) ||
        !checkPair(atomic(0xd8180004,0x200,0xffffffff),20,canary)) return false;

    // SDWA selects signed WORD_1 (-2) and truncates the other
    // factor to 24 bits (3). WRXCHG returns the prior DWORD in its
    // address register. The independent read must see the product.
    const auto exchangeProduct=[](UINT selection, UINT wait=0xbf8cc07f, UINT exchange=0xd8b40400) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e020214,0x7e0402ff,0xfffe0011,
            0x7e0602ff,0xa0000003,0x120606f9,selection,0x7e0a0280,
            0xd8340400,0x00000100,0xbf8cc07f,exchange,0x00000300,wait,
            0x7e080300,0xd8d80400,0x01000005,0xbf8cc07f,0x7e000304,
            0xe0740000,0x80040000
        },9,1,1028,3);
    };
    if (!checkPair(exchangeProduct(0x060d0602),canary,0xfffffffau) ||
        !checkPair(exchangeProduct(0x060d1502),canary,0xfffa0003u) ||
        !reject(exchangeProduct(0x060f0602)) || !reject(exchangeProduct(0x060d1d02)) ||
        !reject(exchangeProduct(0x060d0602,0xbf800000)) ||
        !reject(exchangeProduct(0x060d0602,0xbf8cc07f,0xd8b40600))) return false;

    // DATA and VDST alias. Read the old value before issuing the next LDS
    // request so a missing LGKM wait cannot be hidden by the final wait.
    const auto signedReturn=[](UINT op, UINT initial, UINT operand, UINT wait=0xbf8cc07f) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e0202ff,initial,0x7e0402ff,operand,
            0xd8340004,0x00000100,0xbf8cc07f,op,0x02000200,wait,
            0x7e060302,0xd8d80004,0x01000000,0xbf8cc07f,0x7e000303,
            0xe0740000,0x80040000
        },9,1,8,1);
    };
    if (!checkPair(signedReturn(0xd8940004,7,0xfffffffe),7,0xfffffffe) ||
        !checkPair(signedReturn(0xd8980004,0x80000000,7),0x80000000,7) ||
        !checkPair(signedReturn(0xd8980004,7,0xfffffffe),7,7) ||
        !reject(signedReturn(0xd8940004,7,0xfffffffe,0xbf800000))) return false;

    // At guest lane 32, DPP8 selects 33 and DPP16 reads 34. BPERMUTE
    // adds a byte offset before reducing the index to this 32-lane half.
    const auto permute=[](UINT op, UINT control=0xff0cb604, UINT perm=0x05000000) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e040d00,
            op,0xde54c102,0x7e0802fa,control,0x7e080f04,
            0xdacc0004,perm,0xbf8cc07f,0xd7600016,260u|(160u<<9),
            0xd7600017,261u|(160u<<9),0x7da40080,0x7e000216,0x4a000014,
            0x7e020217,0xe0740000,0x80040000
        },9,64);
    };
    return reject(permute(0x200804e9,0xff0eb604)) &&
           reject(permute(0x200804e9,0xff0cb604,0x05010000)) &&
           checkPair(permute(0x200804e9),canary+35,41) &&
           checkPair(permute(0x1e0804e9),canary+34,41) &&
           checkPair(permute(0x060804e9),canary+69,41) &&
           CheckNativeAluWidths(reject,checkPair,canary);
}

} // namespace pc_compat::test_fixtures
