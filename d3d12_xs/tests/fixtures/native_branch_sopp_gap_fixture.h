#pragma once

#include "native_compute_fixture.h"
#include "native_raw_buffer_read_fixture.h"

namespace pc_compat::test_fixtures {

template<class Reject, class CheckPair>
bool CheckNativeBranchSoppGap(const Reject& reject, const CheckPair& checkPair, UINT canary)
{
    // S_NOT sets SCC before the hint. CSELECT observes it afterward
    // as the root constant 20, next to the unmodified table canary.
    const auto program=[](UINT word) {
        return TwoTableProgram({
            0xf4200606,0xfa000000,0xbf8cc07f,0xbe960780,word,0x85198006,
            0x7e000218,0x7e020219,0xe0740000,0x80040000
        });
    };
    // Baseline forms accepted before this fixture: s_nop (kind 0) and
    // s_inst_prefetch (kind 32, any immediate).
    if (!checkPair(program(0xbf800000),canary,20u) ||
        !checkPair(program(0xbfa0ffff),canary,20u)) return false;
    // No-operand fallthrough forms, canonical zero immediate only:
    // s_wakeup (3), s_icache_inv (19), and s_round_mode (36) at the
    // default rounding the reference FloatMode starts from.
    for (const UINT word : {0xbf830000u,0xbf930000u,0xbfa40000u})
        if (!checkPair(program(word),canary,20u)) return false;
    // Dropped scheduling, priority, performance and tracing hints.
    // Their immediates are operands the reference discards, so a
    // nonzero value (bit 15 set for s_sleep) must still fall through
    // instead of being read as a backward branch delta: s_sleep (14),
    // s_setprio (15), s_incperflevel (20), s_decperflevel (21),
    // s_ttracedata (22), s_clause (33), s_wait_idle (34),
    // s_waitcnt_depctr (35) and s_ttracedata_imm (40).
    for (const UINT word : {0xbf8effffu,0xbf8f0003u,0xbf940001u,0xbf950001u,
                            0xbf960001u,0xbfa10002u,0xbfa20000u,0xbfa30010u,0xbfa81234u})
        if (!checkPair(program(word),canary,20u)) return false;
    // The same fallthrough inside a scheduled backward loop:
    // WaveLoopShader with s_wakeup and s_sleep inserted before the
    // latch and its s_cbranch_scc1 delta widened by the two words.
    // The loop atomically adds to both output words, so prime them
    // with the (2, permuted) pair ScalarLoopShader stores in the
    // main suite before running WaveLoopShader there.
    {
        const UINT high=static_cast<UINT>((static_cast<uint64_t>(canary)*canary)>>32);
        const UINT permuted=(high&0xff000000u)|(canary&0x00ffffffu);
        constexpr UINT waveStarts=2u*64u*64u*(15u*16u/2u);
        if (!checkPair(ScalarLoopShader(),2u,permuted)) return false;
        const auto loop=TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e020281,0x7e040300,
            0xbe88047e,0xbf820001,
            0x87fe080a,0xbe8a047e,0x7e2c0500,0x7e060216,
            0xe0c80000,0x80040100,0xe0c80004,0x80040300,
            0x4a0404ff,1024,0x7da604ff,2050,0x8a887e08,
            0xbf830000,0xbf8e0001,0xbf850000u|(65536-16)
        },9,1024);
        if (!checkPair(loop,2u+2050u,permuted+waveStarts)) return false;
    }
    // Two wave32s visit the first barrier. Only lane zero of wave 0
    // stores and repeats. Wave 1 parks at END and still participates in
    // the second rendezvous. Spill the counter into a fresh lane on
    // every pass: no value may be inferred from a previous iteration.
    const auto barrierLoop=[](bool liveExit, bool skipWrite, UINT wait=0xbf8cc07f) {
        std::vector<UINT> code{
            0xf4200506,0xfa000000,wait,0xbe880380,
            0xbf8a0000,skipWrite ? 0xbf880002u : 0xbf800000u,
            0xd7610006,0x00010008,0xd7600009,0x00010106,0x80088109,
            0x7da40080,0xbf880006,0x7e040214,0x7e060208,0xe0740000,0x80040200,
            0xbf0a8208,0xbf85fff1
        };
        if (liveExit) code.push_back(0x80088108);
        return TwoTableProgram(code,9,64,0,0,0,1,6,true);
    };
    if (!checkPair(barrierLoop(false,false),canary,2u) ||
        !reject(barrierLoop(true,false)) || !reject(barrierLoop(false,true)) ||
        !reject(barrierLoop(false,false,0xbf800000))) return false;
    // One edge saves both scalar words, increments only the saved high
    // word and restores the pair. Both edges then spill to opposite
    // halves of a guest wave64. Neither word is an EXEC predicate.
    const auto scalarPair=[](bool bypass, UINT high=0xbe950395, UINT wait=0xbf8cc07f) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,high,wait,bypass ? 0xbf069406u : 0xbf068106u,0xbf850005,
            0xbe960414,0xbe940380,0xbe950380,0x81178117,0xbe940416,
            0xd7610002,0x00010214,0xd7610002,0x00015e15,
            0xd7600018,0x00010302,0xd7600019,0x00015f02,
            0x7da40080,0x7e000218,0x7e020219,0xe0740000,0x80040000
        },9,64);
    };
    if (!checkPair(scalarPair(false),canary,22u) || !checkPair(scalarPair(true),canary,21u) ||
        !reject(scalarPair(false,0xbf800000)) || !reject(scalarPair(false,0xbe950395,0xbf800000)))
        return false;
    // After CMPX selected lane zero, AND with a saved full entry
    // mask cannot make EXEC empty. A tail wave or a changed saved
    // mask must retain the edge bypassing the only load of s20.
    const auto entryMask=[](UINT threads, UINT update=0xbf800000) {
        return TwoTableProgram({
            0xbe9a047e,0x7da40080,0xbf88000b,update,0xbe9c241a,0xbf880003,
            0xf4200506,0xfa000000,0xbf8cc07f,0xbefe041c,
            0x7e000214,0x7e020206,0xe0740000,0x80040000
        },9,threads);
    };
    if (!checkPair(entryMask(64),canary,20u) || !reject(entryMask(63)) ||
        !reject(entryMask(64,0xbe9a0480))) return false;
    // The path skipping s20 has empty EXEC but saved a nonempty
    // entry mask in s28. Its complement must take the fallback MOV.
    // Overwriting either mask invalidates this conditional definition.
    const auto complement=[](bool selected, UINT update=0xbf800000, UINT wait=0xbf8cc07f) {
        return TwoTableProgram({
            0xbe9a047e,selected ? 0xbe9c24c1u : 0xbe9c2480u,0xbf880003,
            0xf4200506,0xfa000000,wait,update,0x8afe7e1c,0xbf880001,
            0xbe940395,0xbefe041a,0x7da40080,
            0x7e000214,0x7e020206,0xe0740000,0x80040000
        },9,64);
    };
    if (!checkPair(complement(true),canary,20u) || !checkPair(complement(false),21u,20u) ||
        !reject(complement(false,0xbe9c0480)) || !reject(complement(false,0xbefe04c1)) ||
        !reject(complement(true,0xbf800000,0xbf800000))) return false;
    // ADDK changes VCC_HI from four to zero for an SMEM offset. Then
    // INT_MIN - 1 sets overflow and MULK by -1 must preserve that SCC.
    // VCC_LO retains lane zero throughout all the high-half updates.
    const auto offsetPair=[](UINT threads, UINT init=0x7d840080) {
        return TwoTableProgram({
            init,0xb06b0004,0xb7ebfffc,0xf4200506,0xd6000000,0xbf8cc07f,
            0x886b80ff,0x80000000,0xb7ebffff,0xb86bffff,0x85168006,
            0x7e04026a,0x7e06026b,0x7da40080,0x4a000414,0x4a020616,0xe0740000,0x80040000
        },9,threads);
    };
    if (!checkPair(offsetPair(64),canary+1u,0x80000015u) ||
        !reject(offsetPair(63)) || !reject(offsetPair(64,0xbf800000))) return false;
    // A predicate selects lane 0. The two numeric DWORDs select lane
    // 33. Test either predecessor arriving first and a second jump to
    // the same target. A missing high word cannot establish a full pair.
    const auto maskJoin=[](bool numericFirst, bool first, UINT high=0x81899206,
                           UINT threads=64, bool secondJump=true) {
        std::vector<UINT> code{0xf4200506,0xfa000000,0xbf8cc07f,0x7d840080};
        const auto define=[&](bool numeric) {
            if (numeric) code.insert(code.end(),{0x81880606,high});
            else code.push_back(0xbe88046a);
        };
        define(numericFirst);
        code.push_back(first ? 0xbf069406u : 0xbf068106u);
        const auto jump=code.size();
        code.push_back(0xbf850000);
        define(!numericFirst);
        if (!numericFirst && secondJump) code.insert(code.end(),{0xbf069406,0xbf850001,0xbf800000});
        code[jump]|=UINT(code.size()-jump-1);
        if (threads==64) code.insert(code.end(),{0xbefe0408,0x7e020300});
        // S_NOT_B64 reads the entire high DWORD. Lane 33 is absent in
        // a short wave, so a per-lane predicate would return ~0, not ~2.
        else code.insert(code.end(),{0xbe960808,0x7da40080,0x7e020217});
        code.insert(code.end(),{0x7e000214,0xe0740000,0x80040000});
        return TwoTableProgram(code,9,threads);
    };
    for (bool numericFirst:{false,true})
        if (!checkPair(maskJoin(numericFirst,false),canary,numericFirst ? 0u : 33u) ||
            !checkPair(maskJoin(numericFirst,true),canary,numericFirst ? 33u : 0u) ||
            !reject(maskJoin(numericFirst,false,0xbf800000))) return false;
    for (bool secondJump:{false,true})
        if (!reject(maskJoin(false,false,0x81899206,32,secondJump))) return false;
    // READFIRSTLANE requires a nonempty EXEC. A write to either half
    // of its saved mask on the backedge invalidates the proof.
    const auto savedExec=[](UINT op) { return FirstLaneCodeTable(0x01a81680,0xbf8cc07f,op); };
    if (!checkPair(savedExec(0xbf800000),canary&1 ? 0x31578423u : 0x12345678u,
                                        canary&1 ? 0xfcba8213u : 0x89abcdefu) ||
        !reject(savedExec(0xbe9a0480)) || !reject(savedExec(0xbe9b0380))) return false;
    for (const auto path:{FirstLanePath::Loop,FirstLanePath::Survivors}) {
        const auto read=[&](UINT op) { return FirstLaneCodeTable(0x01a81680,0xbf8cc07f,op,path); };
        if (!checkPair(read(0xbf800000),canary&1 ? 0x31578423u : 0x12345678u,
                                        canary&1 ? 0xfcba8213u : 0x89abcdefu)) return false;
        if (path==FirstLanePath::Loop) {
            if (!reject(read(0xbefe0480))) return false;
        } else if (!reject(read(0xbe9c0480)) || !reject(read(0xbe9a0480))) return false;
    }
    // Non-canonical immediates of the zero-only forms, a non-default
    // s_round_mode (round16 bits 3:2 = 3, the reference example
    // immediate 12), and s_denorm_mode (37), which stays rejected at
    // every immediate until this emitter carries FP mode state.
    for (const UINT word : {0xbf830001u,0xbf930001u,0xbfa4000cu,0xbfa50000u,0xbf810001u})
        if (!reject(program(word))) return false;
    // Forms with no provable host equivalent: s_setkill (11),
    // s_sethalt (13), s_sendmsg (16, mesh allocation only),
    // s_sendmsghalt (17), s_trap (18), the debug-signal conditional
    // branches (23..26), s_endpgm_saved (27),
    // s_endpgm_ordered_ps_done (30) and a mid-stream s_code_end (31,
    // accepted only as the trailing marker handled by the caller).
    for (const UINT word : {0xbf8b0000u,0xbf8d0000u,0xbf900009u,0xbf910000u,0xbf920000u,
                            0xbf970001u,0xbf980001u,0xbf990001u,0xbf9a0001u,
                            0xbf9b0000u,0xbf9e0000u,0xbf9f0000u})
        if (!reject(program(word))) return false;
    // Unnamed kinds in the reference SOPP table: 28, 29, 38, 39, the
    // first kind past the table (41) and the top of the space (127).
    for (const UINT word : {0xbf9c0000u,0xbf9d0000u,0xbfa60000u,0xbfa70000u,0xbfa90000u,0xbfff0000u})
        if (!reject(program(word))) return false;
    return true;
}

} // namespace pc_compat::test_fixtures
