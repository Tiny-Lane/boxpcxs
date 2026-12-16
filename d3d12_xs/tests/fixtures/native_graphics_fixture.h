#pragma once
#include "../../d3d12_xs_abi.h"
#include "native_compute_fixture.h"
#include "buffer_readback_fixture.h"
#include "../../scarlett_pipeline_binding.h"
#include "../../translated/native_program.h"
#include <algorithm>
#include <array>

namespace pc_compat::test_fixtures {

// Four group lanes, three vertices, one triangle. The spare lane must
// never index either output. A count past the record's limit is malformed.
enum class MeshCase { Static, Dynamic, Duplicate, NoM0, NoIndices, NoPosition, NullOnly, Unbounded,
                      PositionOnlyPS, GuardedCounts, EarlyOverwrite, MaskOutsideExec, VoteOutsideExec, LooseCounts, VaryingCounts, WaveTailCounts,
                      WaveTailMismatch, CheckedTail, MissingTail, Bitset, BitsetMask,
                      GuardedPrimitive, WrongPrimitiveGuard, EscapedPrimitive, ExtraGuard, LooseExtraGuard, StaleGuard,
                      VoteLoopClobber, MissingBypassWord, ChangedPredicateSave, WrongVoteNz, WrongVoteZ,
                      ChangedLaneShift, ChangedNestedRestore, EarlyLdsPair, EscapedSiblingWord,
                      WaveMin, WaveMinMissingHalf, WaveMinWrongMask, WaveMinScratch, WaveMinLoop, WaveMinBadLatch,
                      WaveMinForward, WaveMinCrossing, RetiredValue, RetiredWrongEdge,
                      RetiredOverwrite, RetiredEscape, RelativeKey, RelativeMismatch,
                      RelativeStale, RelativeSparse, RelativeFault, RelativeNoV0, RelativeNoV0Fault,
                      RelativeOverflow, RelativeDrain, ScalarPark, ScalarParkStale,
                      ScalarAlias, ScalarAliasSingle, ComplementValue, ComplementWrongFlag,
                      ComplementWrongEdge, ComplementStale, UnloadedSrv, UnloadedWrongRoot,
                      UnloadedWrongPriv, UnloadedWrongUsers, UnloadedSampler, UnloadedWrongSampler, LoadedWithoutUse,
                      SharedFirst, SharedSecond, SharedMissing };
inline std::vector<uint8_t> NativeMeshShader(bool overflow=false, MeshCase mode=MeshCase::Static)
{
    constexpr UINT record=112, code=record+84+0x45c;
    std::vector<UINT> ops{
        0xbefc03ff, overflow ? 0x1004u : 0x1003u, 0xbf900009, // GS_ALLOC_REQ
        0xd7650000,0x000100c1,0xd7660000,0x000200c1, // MBCNT_LO / HI -> group lane
        0x34020081,0x36020282,0x36000082,0x7e020d01,0x7e000d00,
        0xd54b0008,257u|(244u<<9)|(243u<<18),0xd54b0009,256u|(245u<<9)|(242u<<18),
        0x7e140280,0x7e1602f2,0x7e0802ff,(1u<<10)|(2u<<20),
        0xf8000941,4,0xf80008cf,0x0b0a0908,0xbf810000
    };
    if (mode==MeshCase::Dynamic || mode==MeshCase::Unbounded) {
        // Read the group base through the launch ABI. The mask proves
        // that OR cannot raise either field above the declared capacity.
        ops.erase(ops.begin(),ops.begin()+2);
        ops.insert(ops.begin(),{0x7e000505,0x87008100,0x8800ff00,0x1003,0xbefc0300});
        if (mode==MeshCase::Unbounded) ops.erase(ops.begin()+1);
    }
    if (mode==MeshCase::Bitset || mode==MeshCase::BitsetMask) {
        // Clear the cull flag, set index 2 with bit (53 & 31), then
        // select the triangle only if BITSET preserved a false SCC.
        // A saved EXEC in the same SGPR pair is not a numeric word.
        ops.erase(ops.end()-7,ops.end()-5);
        ops.insert(ops.end()-5,{0xbe8403ff,0x80000400,0xbf068180,
            0xbe841b9f,0xbe841db5,0x85040480,0x7e080204});
        if (mode==MeshCase::BitsetMask) ops.insert(ops.end()-9,0xbe84047e);
    }
    if (mode==MeshCase::Duplicate) ops.insert(ops.begin()+3,0xbf900009);
    if (mode==MeshCase::NoM0) ops.erase(ops.begin(),ops.begin()+2);
    if (mode==MeshCase::NoIndices) ops.erase(ops.end()-5,ops.end()-3);
    if (mode==MeshCase::NoPosition) ops.erase(ops.end()-3,ops.end()-1);
    if (mode==MeshCase::NullOnly) ops[ops.size()-3]=0xf80008c0;
    if (mode==MeshCase::PositionOnlyPS) {
        // Each first lane supplies zero. Using the current invocation
        // instead would change W to 3 on vertices 1 and 2, losing pixels.
        ops.insert(ops.end()-3,{0x7e000501,0x7e020500,0x06161600,0x06161601});
        ops.insert(ops.end()-1,{0xf800020f,0x0b0a0001});
    }
    const bool guardedPrim=mode==MeshCase::GuardedPrimitive || mode==MeshCase::WrongPrimitiveGuard ||
                           mode==MeshCase::EscapedPrimitive;
    const bool checked=guardedPrim || mode==MeshCase::CheckedTail || mode==MeshCase::MissingTail;
    const bool tail=mode==MeshCase::WaveTailCounts || mode==MeshCase::WaveTailMismatch || checked;
    const bool extra=mode==MeshCase::ExtraGuard || mode==MeshCase::LooseExtraGuard || mode==MeshCase::StaleGuard;
    const bool exchange=mode==MeshCase::GuardedCounts || mode==MeshCase::EarlyOverwrite ||
                        mode==MeshCase::MaskOutsideExec || mode==MeshCase::VoteOutsideExec ||
                        mode==MeshCase::VoteLoopClobber || mode==MeshCase::MissingBypassWord ||
                        mode==MeshCase::ChangedPredicateSave || mode==MeshCase::WrongVoteNz ||
                        mode==MeshCase::WrongVoteZ || mode==MeshCase::ChangedLaneShift ||
                        mode==MeshCase::ChangedNestedRestore || mode==MeshCase::EarlyLdsPair ||
                        mode==MeshCase::EscapedSiblingWord;
    const bool reduction=mode>=MeshCase::WaveMin && mode<=MeshCase::WaveMinCrossing;
    const bool retirement=mode>=MeshCase::RetiredValue && mode<=MeshCase::RetiredEscape;
    const bool relative=mode>=MeshCase::RelativeKey && mode<=MeshCase::RelativeDrain;
    const bool borrow=mode>=MeshCase::ScalarPark && mode<=MeshCase::ScalarAliasSingle;
    const bool complement=mode>=MeshCase::ComplementValue && mode<=MeshCase::ComplementStale;
    const bool shared=mode>=MeshCase::SharedFirst && mode<=MeshCase::SharedMissing;
    const bool guarded=shared || complement || borrow || relative || retirement || reduction || extra ||
                       exchange || mode==MeshCase::LooseCounts ||
                       mode==MeshCase::VaryingCounts || tail;
    if (guarded) {
        // Two guest waves. Read the group base into s0, form the group
        // lane in v12, and broadcast the candidate counts into s16/17.
        // Changing the input to v12 makes lane 64 disagree with lane 0.
        // For the tail case each wave's first invocation computes
        // (lane & 63)+65 and (lane & 63)+1. Referencing vertex 64
        // exercises the second wave. Retaining the wave bit instead
        // changes its counts to 129/65, leaving that vertex unwritten.
        const UINT vertexLimit=tail ? 65u : (mode==MeshCase::LooseCounts || mode==MeshCase::LooseExtraGuard) ? 4u : 3u;
        const UINT source=mode==MeshCase::WaveTailMismatch || checked ? 0x7e0c030cu :
                          tail ? 0x360c18bfu : 0x7e0c0200u;
        std::vector<UINT> program{
            0xbefe04c1,0x7e000505,0x9381ff03,0x00040018,
            0xd7650000,0x000100c1,0xd7660000,0x000200c1,0xd746000c,0x04010c01,
            0xb00b0000u|vertexLimit,source,
            tail ? 0x4a0e0c0bu : mode==MeshCase::VaryingCounts ? 0x4a0e1883u : 0x4a0e0c83u,
            0x4a100c81,0x7e200507,0x7e220508,
            guardedPrim ? 0x7e2602ffu : 0x7e0802ffu,(1u<<10)|(2u<<20)|(tail ? 64u : 0u),0xbe92047e,
            tail && !checked ? 0x7da81810u : 0x7da20f0cu
        };
        if (borrow) program.insert(program.end()-2,0xbe9c0383);
        if (shared) {
            // Two scalar arms converge on the same pair of successors
            // in opposite physical order. The first must use v20, the
            // second must jump backwards to v21. Each wrong choice
            // produces a degenerate triangle. Drop one incoming word
            // to ensure the common test does not invent a definition.
            program.insert(program.end()-2,{
                0xbf06830b,mode==MeshCase::SharedFirst ? 0xbf840006u : 0xbf850006u,
                0x7e280304,0x7e2a0280,0xbf06830b,0xbf850006,
                0x7e080315,0xbf820005,
                0x7e280280,mode==MeshCase::SharedMissing ? 0xbf800000u : 0x7e2a0304u,
                0xbf06840b,0xbf84fffa,0x7e080314});
        }
        if (relative) {
            const bool noV0=mode==MeshCase::RelativeNoV0 || mode==MeshCase::RelativeNoV0Fault;
            const bool wide=mode==MeshCase::RelativeFault || mode==MeshCase::RelativeNoV0Fault ||
                            mode==MeshCase::RelativeOverflow;
            if (noV0) {
                // Produce the lane number in v2. The only v0 read
                // before its later definition is the MOVRELS overflow.
                program[4]=0xd7650002;
                program[6]=0xd7660002;
                program[7]=0x000204c1;
                program[9]=0x04090c01;
            }
            // M0 = ((lane & 1) ^ 1) << 1 selects v10 on lane zero.
            // v9 is undefined and v8 is a degenerate triangle. A stale
            // shift, a different key or a different drain must fail.
            // In the larger file v14 is a hole. With mask 3, lane 2
            // selects that hole even though lane 0 has valid indices.
            program.insert(program.end()-2,{
                0x7e140304,0x7e100280,
                wide ? 0x360c1883u : 0x360c1881u,
                0x3a0c0c81,0xbe970381,
                0x340c0cf9,0x00860617,
                mode==MeshCase::RelativeStale ? 0x7e0c030cu : 0xbf800000u,
                0xbe94047e,0x7e2c0506,
                mode==MeshCase::RelativeMismatch ? 0x7d840e16u : 0x7d840c16u,
                0xbeea246a,0xbefc0316,0x7e168708,
                mode==MeshCase::RelativeDrain ? 0x89fe147eu : 0x89fe6a7eu,
                0xbf89fff9,0xbefe0414,0x7e08030b});
            if (noV0) program.insert(program.end()-2,0x7e000302);
        }
        if (reduction) {
            // The only minimum (3) is in lane 63 of each guest wave.
            // A reduction confined to the first host half yields 35.
            std::vector<UINT> fold{
                0xbe9425c1,0xd5010016,0x005228c1,
                0x262c2ce9,0xde54c116,0x262c2ce9,0x93601216,0x262c2ce9,0x00092416,
                0x262c2cfa,0xff094016,0xd7780017,0x02010116,0x262c2d17,
                0xd7600016,mode==MeshCase::WaveMinMissingHalf ? 0x00010116u : 0x00014116u,
                0x262c2c16,0xd7600016,0x00010116,
                mode==MeshCase::WaveMinWrongMask ? 0xbefe0412u : 0xbefe0414u,
                mode==MeshCase::WaveMinScratch ? 0x7e320316u : 0x7e320216u};
            if (mode>=MeshCase::WaveMinLoop) {
                // The first wave runs twice and the second once. Threads
                // that finish early still owe every group rendezvous.
                // The continuation subtracts only terminal lanes from s28.
                fold.insert(fold.begin(),{0x2c341886,0x7e320280,0x7e360282,
                    0xbe98047e,0x7dac18c1,0xbf880000,0xbe9c047e,0xbf820001,0x87fe1c1e});
                fold.insert(fold.end(),{0x4a343481,0xbe9e047e,0x7dac371a,
                    mode==MeshCase::WaveMinBadLatch ? 0x8a9c7e18u : 0x8a9c7e1cu,0xbf850000});
                fold.back()|=UINT(65536+8-fold.size());
                fold[5]|=UINT(fold.size()-6);
                fold.push_back(0xbefe0418);
                // Lane zero must have completed the second iteration.
                fold.insert(fold.end(),{0x7d843482,0x02080880});
                if (mode>=MeshCase::WaveMinForward) {
                    // The two scalar edges retain different destination
                    // PCs across the suspended outer EXEC guard. A jump
                    // into the loop would bypass its convergence point.
                    const auto skip=static_cast<UINT>(fold.size())+1u;
                    fold.insert(fold.begin(),{0x7e320280,0xbea0047e,0x7dac18c1,0xbf880000u|(skip+3u),
                        0xbf068080,0xbf840000u|(mode==MeshCase::WaveMinCrossing ? 14u : skip),
                        0xbf840000u|skip});
                    fold.insert(fold.end(),{0xbf800000,0xbefe0420});
                }
            }
            // Suppress the triangle if the full-wave minimum was lost.
            fold.insert(fold.begin(),{0x362818bf,0x3a2828bf,0x4a282883});
            fold.insert(fold.end(),{0x7d843283,0x02080880});
            program.insert(program.end()-2,fold.begin(),fold.end());
        }
        if (exchange) {
            // Lane 0 keeps 63. Lane 1 enters only the outer guard and
            // must resume after the nested exchanges to add 1 to 62.
            // The inner wave elects lane 2 and counts the other 61
            // lanes across both halves. Replacing EXEC by -1 includes
            // bits outside the inner arm and must still be rejected.
            program.insert(program.end()-2,{
                0x7e2002bf,0xbe98047e,0x7da21880,0xbf880012,
                0x7e2002be,0xbe9a047e,0x7da21881,0xbf88000c,
                0x7e28050c,0x7d841814,
                mode==MeshCase::MaskOutsideExec ? 0x89966ac1u : 0x89966a7eu,
                0xbe961016,0x81141416,
                // BCNT(0) contributes zero and BCNT(-1) contributes
                // all 64 bits even with lanes 0 and 1 disabled.
                // 2 + 61 + 0 + 64 - 64 - 1 = 62 before the parent add.
                0xbe951080,0x81141415,0xbe9510c1,0x81141415,0x8194c014,0x81948114,
                0x7e200214,0xbefe041a,0x4a202081,0xbefe0418});
            // Only lane 63 votes true. Lanes 1 and 2 must see that
            // whole-wave result at VCCNZ, then their own false bits at
            // CNDMASK. Either wrong interpretation clears the checked W.
            // Two scalar edges skip to the same copy of v21. A third
            // skips beyond it. Keep that PC live across both votes and
            // reject a missing v21 on the outer bypass even though the
            // inner edge and the fallthrough both have it.
            program.insert(program.end()-2,{
                0xbe98047e,0x7da21880,0xbf880015,0xbf068080,
                mode==MeshCase::MissingBypassWord ? 0xbf800000u : 0x7e2a0280u,
                0xbf840010,0x7e2a0280,0xbf84000e,0xbf84000e,
                0x7d8418bf,mode==MeshCase::VoteOutsideExec ? 0x88eac16au : 0x87ea6a7eu,
                0xbf870001,0x7e200280,0xd5010010,0x01a90110,
                0x7d8c18bf,0x8aea6a7e,0xbf870001,0x7e200280,0xd5010010,0x01a90110,
                0xbf820001,0x7e200315,0xbf800000,0xbefe0418});
            // Repeat the vote twice using s[2:3] = (lane != 63).
            // Replacing it with EXEC after the first use would clear
            // v16 on trip two and must invalidate the preheader vote.
            program.insert(program.end()-2,{
                0xbe960380,0xbe98047e,0x7da21880,0xbf880009,0xd4c60002,0x000218bf,
                0x8aea027e,0xbf870001,0x7e200280,
                mode==MeshCase::VoteLoopClobber ? 0xbe82047eu : 0xbf800000u,
                0x81168116,0xbf068216,0xbf84fff9,0xbefe0418});
            // Save the full mask across two nested subsets. A new
            // predicate of the same type in the saved pair is not the
            // original: lane zero would lose its checked value of 63.
            program.insert(program.end()-2,{
                0xbe9e047e,0xbe98047e,0x7da21880,0xbf880008,
                0xbe9a047e,0x7da21881,0xbf880004,0xbea0041e,0xbe9e0480,
                mode==MeshCase::ChangedPredicateSave ? 0xbea0047eu : 0xbf800000u,
                0xbe9e0420,0xbefe041a,0xbefe0418,0xd5010010,0x007a2080});
            // Only the -1 arm initializes the temporary. The zero arm
            // must reach the fallback write. Exercise both VCCNZ on EQ
            // -1 and VCCZ on EQ 0, taking the first bypass and executing
            // the second fallback. Flipping either branch leaves a hole.
            program.insert(program.end()-2,{
                0xbf06830b,0xbf850002,0x7e2c0280,0xbf820002,0x7e2c02c1,0x7e2e0310,
                0x7d842cc1,0x87ea6a7e,mode==MeshCase::WrongVoteNz ? 0xbf860001u : 0xbf870001u,
                0x7e2e0280,0x7e200317,
                0xbf06830b,0xbf840002,0x7e2c0280,0xbf820002,0x7e2c02c1,0x7e300280,
                0x7d842c80,0x87ea6a7e,mode==MeshCase::WrongVoteZ ? 0xbf870001u : 0xbf860001u,
                0x7e300310,0x7e200318});
            // The count is shifted between two producers using the same
            // predicate. Only (lane >> s28) < s29 writes v26 and v27.
            // The later unscaled prefix must be a subset of both.
            program.insert(program.end()-2,{
                0xbe9c0381,0xbe9d0382,0x2c32181c,0xd4c4001e,0x0002321d,
                0xbea0241e,0xbf880001,0x7e340310,0xbefe0420,
                0x8f221c1d,0xbea0241e,0xbf880001,0x7e360310,0xbefe0420,
                mode==MeshCase::ChangedLaneShift ? 0xbea20388u : 0xbf800000u,
                0xbea4047e,0x7da81822,0xbf880002,0x7d84351b,0x02203680,0xbefe0424});
            // Two crossing scalar edges keep the outer block PC live.
            // Both alternatives narrow EXEC twice and then share the
            // v28 read and one restore. Lanes 0 and 1 bypass the read;
            // lane 2 must get the sibling's original v16, not zero.
            program.insert(program.end()-2,{
                0xbf06830b,0xbf840013,0xbf840013,0xbf850007,
                0xbea8047e,0x7da21880,0xbf88000d,0x7da21881,0xbf88000b,0x7e380280,0xbf820008,
                mode==MeshCase::ChangedNestedRestore ? 0xbeaa047eu : 0xbea8047eu,
                0x7da21880,0xbf880006,0x7da21881,0xbf880004,0x7e380310,0xbf800000,0xbf800000,
                0x7e20031c,0xbefe0428,0xbf800000,0xbf800000});
            // Each lane stores (value,lane) in its own two DWORDs.
            // The first READ2 retires at LGKM(1); a full wait on only
            // one edge cannot make the second pair safe on the bypass.
            program.insert(program.end()-2,{
                0x34341883,0xd8380100,0x000c101a,0xbf8cc07f,0xbf8a0000,
                0xd8dc0100,0x1b00001a,0xd8dc0100,0x1d00001a,
                0x7e3e030c,0xbf06830b,0xbf850001,0xbf8cc07f,0xbf8cc17f,
                0x7d84391f,0x02203680,
                mode==MeshCase::EarlyLdsPair ? 0x7e20031eu : 0xbf800000u,
                0xbf8cc07f,0x7d843d1f,0x02202080,0x7d843b10,0x02202080});
            // The scalar sibling lies between the nested arms and
            // jumps past their EXEC restore. Take the sibling for v32
            // and the masked path for v33. Both must preserve 63,
            // including on lane zero which bypasses the inner split.
            program.insert(program.end()-2,{
                0xbf06830b,0xbf850007,0x7e400280,0xbeac047e,0x7da21880,0xbf880007,
                0xbf850004,0x7e400310,0xbf820003,
                mode==MeshCase::EscapedSiblingWord ? 0xbf800000u : 0x7e400310u,
                0xbf820003,0x7e400280,0xbf800000,0xbefe042c,0x7e200320,
                0xbf06830b,0xbf840007,0x7e420310,0xbeac047e,0x7da21880,0xbf880007,
                0xbf850004,0x7e420280,0xbf820003,0x7e420280,
                0xbf820003,0x7e420310,0xbf800000,0xbefe042c,0x7e200321});
        }
        // Mask the copied group index before the two READFIRSTLANEs.
        // Both variants request vertex 64. Keeping bit 6 causes the
        // second wave to reject its counts, so no EXP supplies vertex 64.
        if (checked)
            program.insert(program.begin()+12,mode==MeshCase::MissingTail ? 0x360c0cc0u : 0x360c0cbfu);
        if (guardedPrim) {
            // Only the primitive producer supplies v4. A vertex-count
            // guard instead cannot authorize a primitive-count use.
            program.insert(program.end()-1,{
                mode==MeshCase::WrongPrimitiveGuard ? 0x7da20f0cu : 0x7da2110cu,
                0xbf880001,0x7e080313,0xbefe0412});
        }
        // Only the vertex prefix produces the position. Reuse the
        // existing full-screen triangle instructions and recompute the
        // branch extent from that shared body.
        const auto first=ops.begin()+7,last=ops.end()-7;
        const auto skip=program.size();
        program.push_back(0xbf880000u);
        if (complement) {
            // Only lane zero produces v25. Both the complementary
            // EXEC and the scalar bypass must mark all other lanes.
            // CMPX NE writes the missing values and preserves lane
            // zero's triangle through its inactive edge.
            program.insert(program.end(),{
                0xbf06830b,0xbf840009,0xbe98047e,0x7da41880,0xbf880002,
                0x7e320304,0x7e340280,0x8afe7e18,0x7e340281,0xbefe0418,0xbf820001,
                mode==MeshCase::ComplementWrongFlag ? 0x7e340280u : 0x7e340281u,
                mode==MeshCase::ComplementStale ? 0x7e340280u : 0xbf800000u,
                0xbe98047e,mode==MeshCase::ComplementWrongEdge ? 0x7da43480u : 0x7daa3480u,
                0x7e320280,0xbefe0418,0x7e080319});
        }
        if (borrow) {
            // Borrow s28 inside the vertex prefix. Recover its entry
            // value either from a parked lane or from the identical
            // save on both edges of a scalar diamond. A matching type
            // or an equal literal alone cannot restore the identity.
            if (mode==MeshCase::ScalarPark || mode==MeshCase::ScalarParkStale) {
                program.insert(program.end(),{0xbf06830b,0xbf850002,0xbf800000,0xbf820000});
                const auto bypass=program.size()-1;
                program.insert(program.end(),{
                    mode==MeshCase::ScalarParkStale ? 0xbe9c0384u : 0xbf800000u,
                    0xd7610018,0x0001001c,0xbe9c0385,0xd760001c,0x00010118});
                // Both lane instructions include a second DWORD. The
                // bypass must resume after the READLANE operand.
                program[bypass]|=static_cast<UINT>(program.size()-bypass-1);
            } else program.insert(program.end(),{
                0xbf06830b,0xbf840002,0xbe9b031c,0xbf820001,
                mode==MeshCase::ScalarAliasSingle ? 0xbe9b0383u : 0xbe9b031cu,
                0xbe9c0384,0xbe9c031b});
        }
        if (retirement) {
            // Lanes 0 and 1 retire on successive trips. Lane 2 falls
            // through the scalar limit and has no v25. The primitive
            // index word saved by lane 0 must survive the loop in v25.
            program.insert(program.end(),{
                0xbe98047e,0xbe9a047e,0xbe9c0380,
                0x7d84181c,0xbe9e246a,0x7e320304,0x7e080280,0x7e3402c1,
                0x8a9a7e1a,0xbf840005,0x87fe1a1e,0x811c811c,0xbf06821c,
                0xbf84fff5,0x7e340280,0xbefe0418,
                mode==MeshCase::RetiredOverwrite ? 0x7e3402c1u : 0xbf800000u,
                0xbe98047e,mode==MeshCase::RetiredWrongEdge ? 0x7da43480u : 0x7da434c1u,
                0xbf880001,0x7e080319,0xbefe0418,
                mode==MeshCase::RetiredEscape ? 0x7e080319u : 0xbf800000u});
        }
        program.insert(program.end(),first,last);
        if (exchange) {
            // The three active vertices select group lanes 2 and 3.
            // Lane 3 holds index 3 outside EXEC, so the second exchange
            // must supply zero. Check both address modes and partial
            // LGKM retirement through the existing triangle readback.
            program.insert(program.end(),{
                0xd8d480aa,0x0d00000c,0xd8d4007c,0x0e00000c,
                // Only v13 has retired at LGKM(1). Writing v14 here
                // must fail even if the next instruction drains LGKM.
                0xbf8cc17f,0x7e1e030d,mode==MeshCase::EarlyOverwrite ? 0x7e1c030du : 0xbf800000u,
                0xbf8cc07f,0x4a1a1d0f,
                0x7d841a82,0x02161680,
                // Require first-lane value + popcount == 63 on each vertex.
                0x7d8420bf,0x02161680});
        }
        if (mode==MeshCase::ExtraGuard || mode==MeshCase::StaleGuard) {
            // Nested scalar children of the vertex EXEC guard borrow
            // s16. The post-join count comparison needs the original
            // value on the taken edge and on both scalar bypasses.
            program.insert(program.end(),{
                0xbf068010,0xbf850004,0xbf850003,0xbe980310,0xbe900380,
                mode==MeshCase::StaleGuard ? 0xbe900311u : 0xbe900318u});
        }
        program[skip]|=static_cast<UINT>(program.size()-skip-1);
        program.push_back(0xbefe0412);
        if (borrow) program.insert(program.end(),{0xbf06831c,0xbf850001,0x7e080280});
        program.insert(program.end(),{
            // Reject v==0 || v>s11 || p==0 || p>1. A bound of 4 must
            // fail statically even though dispatch group zero produces 3.
            0xbf068010,0x8582807e,
            // CMPK reads s16 without replacing it. A loose immediate
            // bound is just as unsafe as a loose SGPR bound.
            extra ? 0xb5900000u|vertexLimit : 0xbf080b10u,
            0x8584807e,0x88820402});
        // A third predicate s11==0 must not displace either count bound.
        if (extra) program.insert(program.end(),{0xbf06800b,0x8584807e,0x88820402});
        program.insert(program.end(),{
            0xbf068011,0x8584807e,0x88820402,
            0xbf088111,0x8584807e,0x88820402,
            // Materialize the predicate as a bit and re-select 1/1 on
            // rejection. The allocating group lane sends the packed M0.
            0xd501000d,0x00090280,0x7e1c050d,0x870e810e,0xbf06810e,0x8582807e,
            0xd5010006,0x00090210,0xd5010007,0x00090211,0x8984c102,
            0x7e0c0506,0x7e0e0507,0xbe80047e,0x7da41880,0xbf88000d,
            0x8f078c07,0x8aea027e,0x88060607,0xbefc0306,0xbf900009,
            0xbf8c0000,0xbf870006,0xbf8a0000,0x7e0e7081,0xf80008c0,0,0xf8000941,7,
            0xbf8cff0f,0xbefe0400,0xbf8a0000,
            // Normal exports use the complement of the same rejection
            // predicate and the original primitive/vertex count words.
            0x7d881811,0x8780046a,0xbe862400});
        if (guardedPrim) {
            // Unpack index 1 and cull if it is out of range. Writing
            // v8 instead would let this temporary escape into POS0.
            const UINT tmp=mode==MeshCase::EscapedPrimitive ? 8u : 20u;
            program.insert(program.end(),{0xbf880008,0xd5480000u|tmp,0x02291504,
                0x7d860010u|(tmp<<9),0xd5010000u|tmp,0x01a9ff04,0x80000000,0xf8000941,tmp});
        } else program.insert(program.end(),{0xbf880002,0xf8000941,4});
        program.insert(program.end(),{
            0xbf8cff0f,0xbefe0406,0x7d881810,0x8780046a,0xbe802400,0xbf880002,
            0xf80008cf,0x0b0a0908,0xbf810000
        });
        ops.swap(program);
    }
    if (mode==MeshCase::ExtraGuard) {
        // Constants after the only reachable ENDPGM resemble a loop
        // latch and a truncated VOP3. Neither belongs to the CFG.
        ops.insert(ops.end(),{0xbf84fffe,0xd5010001});
    }
    const bool reflected=mode>=MeshCase::UnloadedSrv && mode<=MeshCase::LoadedWithoutUse;
    const bool sampler=mode==MeshCase::UnloadedSampler || mode==MeshCase::UnloadedWrongSampler;
    // s16 is the table pointer. A real SMEM fetch into s32:39 must
    // disqualify the declaration even though no MIMG consumes it.
    if (mode==MeshCase::LoadedWithoutUse)
        ops.insert(ops.begin(),{0xbe910380,0xf40c0808,0xfa000000,0xbf8cc07f});
    const UINT length=static_cast<UINT>(ops.size()*4);
    std::vector<UINT> raw((16+code+length+(sampler ? 80u : reflected ? 40u : 0u))/4);
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=static_cast<UINT>(raw.size()*4-16);
    auto* p=raw.data()+4;
    p[0]=6;
    std::fill(p+2,p+26,0xdeadbeefu);
    p[18]=record; p[19]=0;
    auto* r=p+record/4;
    r[0]=code; r[2]=length; r[20]=shared || complement || borrow || retirement ? 32u : 12u;
    if (mode==MeshCase::RelativeSparse || mode==MeshCase::RelativeFault) r[20]=16;
    if (exchange) r[19]=128*2*sizeof(UINT);
    auto* io=r+21;
    io[0x448/4]=(guarded ? 128u : 4u)|((tail ? 65u : 3u)<<16);
    io[0x44c/4]=1u|(2u<<24);
    if (mode==MeshCase::PositionOnlyPS) {
        io[0x188/4]=1;
        io[0xc8/4]=6u|(1u<<8);
    }
    std::memcpy(p+code/4,ops.data(),length);
    if (reflected) {
        // The actual root supplies t3. Use a consistent t4 in all
        // three shader records to isolate the creation-time root check.
        const UINT reg=mode==MeshCase::UnloadedWrongRoot ? 4u : 3u;
        r[5]=9u<<16;
        io[0x44c/4]|=(mode==MeshCase::UnloadedWrongUsers ? 8u : 9u)<<16;
        if (sampler) {
            // s3 space 1 is reflected but not sampled. The negative
            // case changes only its U addressing mode in PRIV.
            r[10]=code+length; r[12]=r[10]+40; r[14]=r[15]=2;
            const UINT binding[]{3,0,1,reg,8, 4,0,0,3,0, 0x300,0,reg,4,0x808, 0x401,0,3,0,4};
            std::memcpy(p+r[10]/4,binding,sizeof(binding));
            const UINT psv[]{0x30565350,112,52,0,0,0,0x10003,0,UINT_MAX,13,0,0,4,1,1,0,
                             2,24,3,0,reg,reg,2,0,1,1,3,3,14,0};
            const uint8_t priv[]{0xdc,0xe2,1,0,0,1,0,1,0x10,0,0x10,0,0x60,0,0,0,
                                 0,0,uint8_t(mode==MeshCase::UnloadedWrongSampler ? 0x31 : 0x33),
                                 0x13,1,24,24,32,0x43,0,0,0};
            return AttachComputePriv(AttachComputePsv(PackNativeShader(raw,13),psv),priv);
        }
        r[10]=code+length; r[12]=r[10]+20; r[14]=r[15]=1;
        const UINT binding[]{3,0,1,reg,8, 0x300,0,reg,4,0x808};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,88,52,0,0,0,0x10003,0,UINT_MAX,13,0,0,4,1,1,0,
                         1,24,3,0,reg,reg,2,0};
        const uint8_t priv[]{0xdc,0xe2,1,0,0,1,0,0,0x10,0,0x10,0,
                             static_cast<uint8_t>((mode==MeshCase::UnloadedWrongPriv ? 5u : reg)<<5),0,0,0};
        return AttachComputePriv(AttachComputePsv(PackNativeShader(raw,13),psv),priv);
    }
    return PackNativeShader(raw,13);
}

enum class NativeLinkCase {
    Single, Multiple, MissingExport, DuplicateExport, UnknownParameter, WrongRows,
    DuplicateRow, DuplicateAttribute, MaskedChannel, MismatchedPair, ReplacedBarycentric,
    PixelPosition, InvalidFlatSource, OverlappingPatch, SparseTargets, DualSource, Quad, MissingQuadWait,
    Discard32, Discard64, InvalidEmptyPath, IndexedCbv, MissingCbvWait,
    RootSampler, MisalignedSampler, IndexedStructured, VaryingFirstLane, VaryingFirstVote, VaryingBufferIndex, InvalidStride,
    VccOffset, VccOffsetNoWait, VccOffsetPredicate, PixelVccWord, PixelVccStale, PixelVccBallot,
    RelativeHole, RelativeUnproven, RelativeWrongMask, RelativeWideMask,
    SelectedVccWord, EscapedVccWord,
    PixelCounter, WrongCounterRoot, QuadCounter, ImageCounter, ImageMax64, MissingAtomic64Flag, MissingAtomic64Sfi,
    SelectedCounter, QuadSelectedCounter, CoveredCounter, OverwrittenCoverageCounter,
    NullCounter, NullCounterLate, NullCounterMask,
    TypedHeap, HeapMissingFlag, HeapMissingFeature, HeapMetadataConflict,
    HeapPendingDescriptor, HeapPendingBias, HeapVaryingBias, HeapVaryingBackEdge, HeapIncompleteJoin,
    HeapWrongPartitionKey, HeapWrongScalarRestore, HeapWrongContinueMask,
    HeapWrongRemaining, HeapWrongEarlyExit, HeapClobberedRemaining, HeapSplitLiteral, HeapLostJumpMask,
    HeapIslandLiteral,
    HeapWrongBranchRestore, HeapClobberedBranchSave, HeapOverwrittenBranchRestore,
    HeapMissingSibling, HeapVaryingSibling, HeapEscapedSibling,
    HeapTailMissingWait, HeapTailMissingWord, HeapTailWrongSave,
    HeapExtentNoWait, HeapExtentBits, HeapExtentLastClass,
    VertexSamplerGroup, VertexSamplerWord, VertexSamplerCompare, VertexSamplerSaved,
    VertexSampleNeighbor, VertexSampleOverlap,
    VertexSampleVaryingLod, VertexSampleVaryingMix, VertexSampleVaryingMad, VertexSamplePending,
    Loop32, Loop64, VaryingLatch, BadBackEdge, MaskedImage, PendingImage,
    RootSrvStatic, RootSrvOffen, RootSrvWrongSpace, RootSrvWrongRegister, RootSrvBadStride,
    RootSrvMissingScalarWait, RootSrvMissingVectorWait,
    MovedParameter, ClobberedParameter, WrongParameter, NumericParameter,
    ScalarMask32, ScalarMask64, MissingElseWord, OverwrittenSave, EscapedMask, WaveScc,
    SecondDiscard32, SecondDiscard64, BadDiscardTarget, LostSurvivors,
    VoteKeep, VoteRemove, VoteVarying, VoteOutside, ArmInterpolation, SplitInterpolation, MaskedInterpolation, EscapedParameter,
    LoopInterpolation, LoopOverwrittenBary,
    ReenterQuad32, ReenterQuad64, DppQuad, DppPartialBank, QuadRows, LiveSpill, LiveSpillWrongLane,
    DynamicLaneLive, CrossArmFree32, CrossArmLoop32,
    UnprovenHelpers, QuadBeforeCoverage,
    StaticAndHeap, StaticWrongAddress, StaticWrongVisibility, PositionOnly,
    DynamicSampler, DynamicSamplerPending, DynamicSamplerMissingFeature,
    SdwaVote, SdwaVarying, QuadCoverage, QuadCoverageClobbered, LiveQuadVarying, PixelPartition, PixelWrongKey, PixelWrongRestore,
    PixelPartition32, PixelPartitionWrongWidth, PixelPartitionWrongRestore32, PixelSparseInput,
    SelectedCompare, SelectedOverwrite, InlineCompare, InlineClobber, InlineMaskClobber, PixelWrongVisibility, DynamicSamplerStaleMask,
    SplitDefinition, MissingFirst, MissingSecond,
    CoverageDiamond, CoverageMismatch,
    NestedTexture, NestedWrongRestore, NestedMissingGradient, NestedFlat, NestedFlatOverwrite,
    NestedFlatJoin, NestedUniformOuter, NestedOuterOverwrite, SplitGradient, SplitChangedUV, SplitPartialUV,
    SelectedLod, SelectedLodPartialUV, SelectedLodHeap,
    DualSampler, DualSamplerEarly, DualResourceFirst, DualResourceLate, DualReusedKey, DualClobberedSampler,
    DualUnaligned, DualWrongRestore, LoopReload, LoopStaleBinding,
    LoopHeaderWait, LoopMissingHeaderWait, LoopMissingExitWait, CrossLoop, CrossLoopEntry,
    UniformMaskRead, UniformVccRead, VaryingMaskRead, VaryingMaskValue, MissingMaskRead, ExpandedMaskRead,
    OppositeRead, OppositeNarrowed, OppositeEscaped, OppositeVaryingFma,
    LiveSplit32, LiveSplit64, LiveChangedVote, LiveMissingWord, LiveStaleParent,
    LiveIf, LiveElse, LiveCross, LiveBadNull, LiveBadMask, LiveEscapesArm,
    ScalarBits, ScalarBallot, ScalarMissingCarry, NestedScc, NestedStale, StaticScc, StaleScc, EndlessScc, LiteralSccTarget, SpillImage, SpillWrongWord, SpillMissingLane,
    DppLiveVote, DppLiveVarying, BiasVote, BiasVarying, TexelVote, TexelVarying, TexelPackedMip,
    ReduceMin32, ReduceMax32, ReduceOr32, ReduceBranch32, ReduceBranchWqm, ReduceBranchEscape,
    ReduceBound32, ReduceBoundWide, ReduceBoundClobber, ReduceWrongNeutral, ReduceMissingLanes,
    ReduceWrongRestore, ReduceEscapedVector, ReduceEscapedScalar, FirstQuad32, FirstCovered32, FirstGuard32, FirstGuardWrong32,
    FirstParent32, FirstParent64, FirstBadModifier,
    QuadArm, QuadArmBypass, QuadArmMissingWait, QuadArmFetch, QuadArmMasked, QuadArmLate,
    QuadSum, QuadOneAxis, QuadTexel, QuadTexelVarying,
    NestedLiveFlat, NestedLiveVarying,
    NestedSharedTail, NestedSharedWrongMask,
    LoopCarry32, LoopCarryMissingWait32, LoopCarryMissingExit32,
    RepeatCarry32, RepeatOverwrite32, RepeatMissingExit32,
    SharedQuadGradient, SharedPartialGradient,
    NestedDimensions, NestedDimensionsPending, NestedDimensionsKey, NestedDimensionsBits,
    NestedVoteNsa, NestedVaryingNsa,
    CrossPartition, CrossPartitionEntry, CrossPartitionVaryingHigh, LiveBallot32,
    SplitLod, SplitLodPartialUV, FlatSelector, FlatSelectorClobbered, FlatSaveExec,
    NestedSplitGradient, NestedSplitPartial, KillSibling, KillWrongSubset, KillWrongCoverage,
    RepeatExit64, RepeatStaleHigh64, RepeatMissingValue64, RepeatWrongMask64,
    RepeatTwoExits, RepeatWrongUpdate, RepeatWrongLatch, RepeatOverwriteVcc,
    InlineAncestor, InlineAncestorClobber, InlineAncestorMissing,
    RepeatTopTest, RepeatBadUpdate, RepeatBadRestore, PendingRelative, ScalarOffset,
    ArmDrain, ArmDrainNoLimit, ArmDrainClobber, ArmDrainMissingZero,
    RepeatGuard, RepeatGuardEscape,
    FlatHalf, FlatHalfClobbered, FlatHalfWhole, FlatHalfSave,
    ColdPredicated, ColdPredicatedWrong, LiveCoverage, LiveCoverageBypass, LiveCoverageUnknown, LiveCoverageEscape,
    LiveCarryClobber,
    SelectedDrain32, SelectedDrainClobber32,
    SelectedBitDrain64, SelectedBitZero64, SelectedBitPair64, SelectedBitWrong64,
    SelectedVoteAlias32, SelectedVoteClobber32, SelectedVoteHalf64,
    SelectedDrainPair64, SelectedDrainHalf64, SelectedDrainReversed64,
    SelectedDrainRestoreFirst64, SelectedDrainLostRestore64,
    SelectedDrainPending64, SelectedDrainPendingOverwrite64, SelectedDrainPendingExit64,
    InlineScalar32, InlineScalar64, InlineScalarEndless64, InlineScalarOverwrite64,
    OppositeScalar32, OppositeScalar64, OppositeScalarClobber, OppositeScalarUnknown,
    FlatHalfVop3, FlatHalfHigh, LiveTopTest, LiveTopEnd, FlatHalfHeapClobber,
    LiveMaskNot, LiveMaskClobber, SurvivorLiteral, SurvivorStale, SurvivorAdd, SelectedMux, SelectedMuxMissing,
    FixedScalarRaw, ReleasedMask, ReleasedMaskStale, LiveChild, LiveChildStale,
    PixelPrefix32, PixelPrefixMask32, PixelPrefix64, PixelQuadPrefix64, PixelQuadEscape64,
    PixelReloadMask64, PixelReloadStale64,
    PixelArmLane64, PixelArmEscape64, PixelReleasedLane64,
    PixelBindingLane64, PixelBindingMismatch64,
    LiveSharedExit, LivePrivateExit, LivePrivateBypass, LivePrivateUndefined,
    LiveTailSkip, LiveTailTake, LiveTailMissing,
    AlternateExit, AlternateContinue, AlternateUndefined,
    AlternateEarly, AlternateLate, AlternateMissing,
    AlternateAfterExit, AlternateAfterMissing,
    AlternateBypass, AlternateLoaded, AlternateEscape,
    OuterLoopCounter, OuterLoopStalled, OuterLoopWrongRestore,
    CountMask32, CountEmptyQuad32, CountOutside32, CountEscaped32,
    ElectExec32, ElectClobber32, ElectUndefined32, ElectBranch32,
    ElectRaster32, ElectSaved32, ElectWordEscape32, ElectVoteEscape32,
    VoteSplitThen32, VoteSplitElse32, VoteSplitStale32, VoteSplitWrongRestore32,
    VoteCount32, VoteCountLane32, VoteCountRange32, VoteCountStalled32,
    VoteDrainSplit32, VoteDrainGuard32, VoteDrainClobber32, VoteDrainSkip32, VoteDrainMask32,
    SentinelLoad, SentinelBypass, SentinelBadBypass, SentinelEscape,
    SentinelMoves, SentinelStaleVote, SentinelNumericLoad, SentinelNumericBypass, SentinelNumericFall,
    InterleavedFirst, InterleavedSecond, InterleavedUndefined,
    FlatMaskJoin, FlatMaskVarying, FlatMaskBypass, FlatMaskOverwrite,
    FlatSdwa, FlatSdwaLeft, FlatSdwaRight, FlatSdwaPartial,
    FlatCarry, FlatCarryLive, FlatCarryHigh, FlatCarryClobber, FlatCarryUv, FlatCarryBypass,
    ScalarTable32, ScalarTable64, ScalarTableWrap, ScalarTableClobber,
    UniformVoteSample32, PartialSample32, LaneParameter, LoopUniformVoteSample32,
    LoopPartialVoteSample32, NumericMaskCopy32
};

inline bool UsesSplitGradient(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::SplitGradient || link==Case::SplitChangedUV || link==Case::SplitPartialUV ||
           link==Case::NestedSplitGradient || link==Case::NestedSplitPartial ||
           link==Case::UniformVoteSample32 || link==Case::PartialSample32 ||
           link==Case::LoopUniformVoteSample32 || link==Case::LoopPartialVoteSample32 ||
           link==Case::NumericMaskCopy32;
}

inline bool UsesSelectedLod(NativeLinkCase link)
{
    return link==NativeLinkCase::SelectedLod || link==NativeLinkCase::SelectedLodPartialUV ||
           link==NativeLinkCase::SelectedLodHeap || link==NativeLinkCase::SplitLod ||
           link==NativeLinkCase::SplitLodPartialUV;
}

inline bool UsesStaticSampler(NativeLinkCase link)
{
    return link==NativeLinkCase::SpillImage || link==NativeLinkCase::SpillWrongWord ||
           link==NativeLinkCase::SpillMissingLane || link==NativeLinkCase::BiasVote ||
           link==NativeLinkCase::BiasVarying || UsesSelectedLod(link) ||
           link==NativeLinkCase::StaticAndHeap || link==NativeLinkCase::StaticWrongAddress ||
           link==NativeLinkCase::StaticWrongVisibility;
}

inline bool UsesVertexRootSrv(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::RootSrvStatic || link==Case::RootSrvOffen || link==Case::RootSrvWrongSpace ||
           link==Case::RootSrvWrongRegister || link==Case::RootSrvBadStride ||
           link==Case::RootSrvMissingScalarWait || link==Case::RootSrvMissingVectorWait;
}

inline bool UsesVertexBufferTable(NativeLinkCase link)
{
    return link==NativeLinkCase::VccOffset || link==NativeLinkCase::VccOffsetNoWait ||
           link==NativeLinkCase::VccOffsetPredicate || link==NativeLinkCase::FixedScalarRaw ||
           link==NativeLinkCase::RelativeHole || link==NativeLinkCase::RelativeUnproven ||
           link==NativeLinkCase::RelativeWrongMask || link==NativeLinkCase::RelativeWideMask ||
           link==NativeLinkCase::IndexedStructured || link==NativeLinkCase::PendingRelative ||
           link==NativeLinkCase::ScalarOffset ||
           link==NativeLinkCase::VaryingFirstLane ||
           link==NativeLinkCase::VaryingFirstVote ||
           link==NativeLinkCase::VaryingBufferIndex || link==NativeLinkCase::InvalidStride;
}

inline constexpr UINT vertexTypedSlots[]{3,13};

inline bool UsesPixelPartition(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::PixelPartition || link==Case::PixelWrongKey || link==Case::PixelWrongRestore ||
           link==Case::PixelWrongVisibility || link==Case::PixelPartition32 ||
           link==Case::PixelPartitionWrongWidth || link==Case::PixelPartitionWrongRestore32 ||
           link==Case::PixelSparseInput;
}

inline bool UsesVertexPartition(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::TypedHeap || link==Case::HeapWrongContinueMask ||
           link==Case::HeapWrongRemaining || link==Case::HeapWrongEarlyExit ||
           link==Case::HeapClobberedRemaining || link==Case::HeapSplitLiteral || link==Case::HeapLostJumpMask ||
           link==Case::HeapIslandLiteral ||
           link==Case::HeapWrongPartitionKey || link==Case::HeapWrongScalarRestore ||
           link==Case::HeapWrongBranchRestore || link==Case::HeapClobberedBranchSave ||
           link==Case::HeapOverwrittenBranchRestore || link==Case::HeapMissingSibling ||
           link==Case::HeapVaryingSibling || link==Case::HeapEscapedSibling ||
           link==Case::HeapTailMissingWait || link==Case::HeapTailMissingWord ||
           link==Case::HeapTailWrongSave || link==Case::HeapExtentNoWait ||
           link==Case::HeapExtentBits || link==Case::HeapExtentLastClass;
}

inline bool UsesVertexTypedHeap(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return UsesVertexPartition(link) || link==Case::HeapMissingFlag || link==Case::HeapMissingFeature ||
           link==Case::HeapMetadataConflict || link==Case::HeapPendingDescriptor ||
           link==Case::HeapPendingBias || link==Case::HeapVaryingBias ||
           link==Case::HeapVaryingBackEdge || link==Case::HeapIncompleteJoin || UsesPixelPartition(link);
}

inline bool UsesDynamicPixelSampler(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::DynamicSampler || link==Case::DynamicSamplerPending ||
           link==Case::DynamicSamplerMissingFeature || link==Case::DynamicSamplerStaleMask;
}

inline bool UsesDualSampler(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link>=Case::DualSampler && link<=Case::DualWrongRestore;
}

inline bool UsesLiveGradient(NativeLinkCase link)
{
    return link==NativeLinkCase::NestedLiveFlat || link==NativeLinkCase::NestedLiveVarying ||
           link==NativeLinkCase::FlatCarryLive;
}

inline bool UsesSharedTail(NativeLinkCase link)
{
    return link==NativeLinkCase::NestedSharedTail || link==NativeLinkCase::NestedSharedWrongMask;
}

inline bool UsesExtendedFlatHalf(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::FlatHalfVop3 || link==Case::FlatHalfHigh || link==Case::FlatHalfHeapClobber;
}

inline bool UsesFlatMaskJoin(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::FlatMaskJoin || link==Case::FlatMaskVarying ||
           link==Case::FlatMaskBypass || link==Case::FlatMaskOverwrite;
}

inline bool UsesFlatSdwa(NativeLinkCase link)
{
    return link>=NativeLinkCase::FlatSdwa && link<=NativeLinkCase::FlatSdwaPartial;
}

inline bool UsesFlatCarry(NativeLinkCase link)
{
    return link>=NativeLinkCase::FlatCarry && link<=NativeLinkCase::FlatCarryBypass;
}

inline bool UsesFlatGradient(NativeLinkCase link)
{
    return link==NativeLinkCase::NestedFlat || link==NativeLinkCase::NestedFlatOverwrite ||
           link==NativeLinkCase::NestedFlatJoin || UsesLiveGradient(link) || UsesSharedTail(link) ||
           link==NativeLinkCase::FlatSelector || link==NativeLinkCase::FlatSelectorClobbered ||
           link==NativeLinkCase::FlatSaveExec || link==NativeLinkCase::FlatHalf ||
           link==NativeLinkCase::FlatHalfClobbered || link==NativeLinkCase::FlatHalfWhole ||
           link==NativeLinkCase::FlatHalfSave || UsesExtendedFlatHalf(link) || UsesFlatMaskJoin(link) ||
           UsesFlatSdwa(link) || UsesFlatCarry(link);
}

inline bool UsesNestedTexture(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return UsesDualSampler(link) || UsesFlatGradient(link) || link==Case::NestedTexture ||
           (link>=Case::NestedDimensions && link<=Case::NestedVaryingNsa) ||
           link==Case::SharedQuadGradient || link==Case::SharedPartialGradient ||
           (link>=Case::CrossPartition && link<=Case::CrossPartitionVaryingHigh) ||
           link==Case::NestedUniformOuter || link==Case::NestedOuterOverwrite ||
           link==Case::NestedWrongRestore || link==Case::NestedMissingGradient;
}

inline bool UsesMaskRead(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::UniformMaskRead || link==Case::UniformVccRead || link==Case::VaryingMaskRead ||
           link==Case::VaryingMaskValue || link==Case::MissingMaskRead || link==Case::ExpandedMaskRead ||
           link==Case::OppositeRead || link==Case::OppositeNarrowed || link==Case::OppositeEscaped ||
           link==Case::OppositeVaryingFma;
}

inline bool UsesVertexSamplerGroup(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::VertexSamplerGroup || link==Case::VertexSamplerWord ||
           link==Case::VertexSamplerCompare || link==Case::VertexSamplerSaved ||
           (link>=Case::VertexSampleNeighbor && link<=Case::VertexSamplePending);
}

inline bool UsesLoopCarry(NativeLinkCase link)
{
    return link>=NativeLinkCase::LoopCarry32 && link<=NativeLinkCase::RepeatMissingExit32;
}

inline bool UsesTexelVote(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return link==Case::TexelVote || link==Case::TexelVarying || link==Case::TexelPackedMip ||
           link==Case::QuadTexel || link==Case::QuadTexelVarying;
}

inline bool UsesPixelSampler(NativeLinkCase link)
{
    using Case=NativeLinkCase;
    return UsesVertexSamplerGroup(link) || UsesDynamicPixelSampler(link) ||
           UsesStaticSampler(link) || UsesNestedTexture(link) ||
           UsesTexelVote(link) ||
           link==Case::RootSampler || link==Case::MisalignedSampler || link==Case::Loop32 ||
           link==Case::PixelBindingLane64 || link==Case::PixelBindingMismatch64 ||
           link==Case::Loop64 || link==Case::VaryingLatch || link==Case::BadBackEdge ||
           link==Case::LoopReload || link==Case::LoopStaleBinding || link==Case::LoopHeaderWait ||
           link==Case::CrossLoop || link==Case::CrossLoopEntry ||
           link==Case::LoopMissingHeaderWait || link==Case::LoopMissingExitWait || UsesMaskRead(link) ||
           UsesLoopCarry(link) ||
           (link>=Case::SelectedDrainPending64 && link<=Case::SelectedDrainPendingExit64) ||
           link==Case::MaskedImage || link==Case::PendingImage ||
           UsesSplitGradient(link) ||
           link==Case::ScalarMask32 || link==Case::ScalarMask64 || link==Case::MissingElseWord ||
           link==Case::OverwrittenSave || link==Case::EscapedMask || link==Case::WaveScc;
}

// Authored register program. Derive an oversized triangle from SV_VertexID
// and replace the PS export slot with a color selected by the caller.
inline std::vector<uint8_t> NativeGraphicsShader(bool vertex, bool green, bool corrupt = false,
                                                 uint8_t row = 0, NativeLinkCase link = NativeLinkCase::Single,
                                                 UINT polygonIa = 0, std::span<const UINT> beforeExport = {},
                                                 std::span<const UINT> trailer = {})
{
    using Case = NativeLinkCase;
    // Both stages use the same two real typed slots and root constant.
    if (vertex && UsesPixelPartition(link)) link=Case::TypedHeap;
    const bool samplerGroup=vertex && UsesVertexSamplerGroup(link);
    if (!vertex && UsesVertexSamplerGroup(link)) link=Case::RootSampler;
    const bool pixelPartition=!vertex && UsesPixelPartition(link);
    const bool multiple = link != Case::Single;
    const bool reduce32=!vertex && link>=Case::ReduceMin32 && link<=Case::ReduceEscapedScalar;
    const bool position = link == Case::PixelPosition || link == Case::InvalidFlatSource;
    const bool sparse = link == Case::SparseTargets || link == Case::OverlappingPatch;
    const bool secondKill=link==Case::SecondDiscard32 || link==Case::SecondDiscard64 ||
                          link==Case::BadDiscardTarget || link==Case::LostSurvivors;
    const bool vote=link==Case::VoteKeep || link==Case::VoteRemove ||
                    link==Case::VoteVarying || link==Case::VoteOutside;
    const bool survivorLiteral=link==Case::SurvivorLiteral || link==Case::SurvivorStale ||
        link==Case::SurvivorAdd;
    const bool kill=survivorLiteral || link==Case::Discard32 || link==Case::Discard64 || link==Case::InvalidEmptyPath ||
                    secondKill || vote;
    const bool liveSplit=link>=Case::LiveSplit32 && link<=Case::LiveStaleParent;
    const bool liveTop=link==Case::LiveTopTest || link==Case::LiveTopEnd;
    const bool liveBranch=liveTop || (link>=Case::LiveIf && link<=Case::LiveEscapesArm);
    const bool liveCoverage=link>=Case::LiveCoverage && link<=Case::LiveCarryClobber;
    const bool selectedDrain=link==Case::SelectedDrain32 || link==Case::SelectedDrainClobber32;
    const bool killSibling=link==Case::KillSibling || link==Case::KillWrongSubset || link==Case::KillWrongCoverage;
    const bool liveMask=link==Case::LiveMaskNot || link==Case::LiveMaskClobber;
    const bool liveChild=link==Case::LiveChild || link==Case::LiveChildStale;
    const bool liveExit=link>=Case::LiveSharedExit && link<=Case::LiveTailMissing;
    const bool reenter=killSibling || liveSplit || liveBranch || liveCoverage || liveMask || liveChild || liveExit ||
                       link==Case::ReenterQuad32 || link==Case::ReenterQuad64 ||
                       link==Case::LiveBallot32 ||
                       link==Case::UnprovenHelpers || link==Case::QuadBeforeCoverage ||
                       link==Case::LiveQuadVarying || link==Case::DppQuad || link==Case::DppPartialBank ||
                       link==Case::DppLiveVote || link==Case::DppLiveVarying ||
                       link==Case::LiveSpill || link==Case::LiveSpillWrongLane ||
                       link==Case::DynamicLaneLive || link==Case::CrossArmFree32 ||
                       link==Case::CrossArmLoop32;
    const bool kill32=link==Case::Discard32 || link==Case::SecondDiscard32 ||
                      link==Case::VoteRemove || link==Case::ReenterQuad32 || link==Case::LiveSplit32 ||
                      link==Case::LiveBallot32;
    const bool cbv = vertex && (link==Case::IndexedCbv || link==Case::MissingCbvWait);
    const bool structured=vertex && UsesVertexBufferTable(link);
    const bool typedHeap=vertex && UsesVertexTypedHeap(link);
    size_t islandBlock=0,vertexTablePc=0;
    const bool rootSrv=vertex && UsesVertexRootSrv(link);
    constexpr uint32_t record = 112, code = 4096;
    constexpr auto mov = [](unsigned dest, unsigned src) { return 0x7e000200u | (dest<<17) | src; };
    constexpr auto fma = [](unsigned v, unsigned scale, unsigned offset) {
        return (256u+v) | (scale<<9) | (offset<<18);
    };
    std::vector<uint32_t> vs{
        0x34020081, 0x36020282, 0x36000082, // x=(id<<1)&2, y=id&2
        0x7e020d01, 0x7e000d00, // convert to float
        0xd54b0008, fma(1,244,243), 0xd54b0009, fma(0,245,242),
        mov(10,128), mov(11,242), 0xf80008cf, 0x0b0a0908, 0xbf810000
    };
    std::vector<uint32_t> ps{
        mov(4,242), mov(5,128), 0xffffffff, 0xffffffff, 0xbf810000
    };
    if (vertex && link>=Case::VertexSampleNeighbor && link<=Case::VertexSamplePending) {
        // U is zero or two. Clamp selects the red or green texel, so
        // clip X = 4 * green - 1 reproduces the full-screen triangle.
        // DMASK=G compacts to v6 and leaves the local vote in v7 intact.
        // DMASK=RG replaces v7 with varying green and cannot drive VCCNZ.
        vs.insert(vs.end()-3,{
            0xbe890380,0xbe8c030b,0xbe8d0380,0xf4080406,0xfa000000,
            0xf40c0004,0xfa000000,0xbf8cc07f,mov(4,257),mov(5,240),
            0xbe94047e,0x7da416f2,0xbf88000a,mov(7,242),
            link==Case::VertexSampleOverlap ? 0xf09c0308u : 0xf09c0208u,
            0x00800604,0xbf8c3f70,0xd54b0008,fma(6,246,243),
            0x7d840ef2,0x87ea6a7e,0xbf870001,mov(11,128),0xbefe0414,
            // The second load uses a fixed (0,0) address. Both returned
            // components overwrite the coordinates. After the VM wait,
            // READFIRSTLANE must supply red=1 and green=0 to W*R-G.
            mov(4,128),mov(5,128),0xf0001308,0x00000404,0xbf8c3f70,
            0x7e280504,0x7e2a0505,0x0e161614,0x0a161615,
            // Both explicit mip reads clamp to the single red texel
            // at (0,0). The result aliases the NSA mip input on each
            // trip. A varying initial mip, a varying MIX addend or an
            // outstanding VM read must not authorize the final vote.
            mov(4,128),mov(5,128),mov(6,link==Case::VertexSampleVaryingLod ? 257 : 128),
            0xbe980380,0xf090010a,0x00800604,0x00000605,
            link==Case::VertexSamplePending ? 0xbf8c3f71u : 0xbf8c3f70u,
            0x81188118,0xbf068218,0xbf84fff9,
            0xcc200006,fma(6,242,link==Case::VertexSampleVaryingMix ? 257 : 128),
            0x7d840cf2,0x87ea6a7e,0xbf870001,mov(11,128),
            // The signed MAD yields 1, then the unsigned MAD aliases
            // both a factor and its addend. Only the fixed addend makes
            // (1*1+1)>>1 a uniform clip-W multiplier for READFIRSTLANE.
            mov(7,129),0xd5420007,fma(7,193,130),
            0xd5430007,fma(7,129,link==Case::VertexSampleVaryingMad ? 257 : 263),
            0x2c0e0e81,0x7e0e0d07,0x7e280507,0x0e161614});
    } else if (samplerGroup) {
        // The existing red/green SRV and wrap/clamp sampler heap drive
        // vertex positions as well as pixel colors. At U=1.25 only the
        // wrapped vertex (ID 1) sees red. Broadcasting either sampler
        // collapses the triangle to a line. Both halves execute a draw.
        // The image load may reuse comparison s2:3 after selection.
        // Using that same pair for the EXEC save leaves it live instead.
        const bool alias=link==Case::VertexSamplerSaved;
        vs.erase(vs.begin(),vs.begin()+5);
        vs.insert(vs.begin(),{
            0xbe890380,0xbe8c030b,0xbe8d0380, // t3 table in s8:9, sampler heap in s12:13
            0xbe80047e,0x7da40081,0xbf880007, // EXEC = id == 1
            0xf4080406,0xfa000010,0xbf8cc07f,mov(19,19),mov(18,18),mov(17,17),mov(16,16),
            0x8afe7e00,0xbf880007, // complement
            0xf4080406,0xfa000000,0xbf8cc07f,mov(16,16),
            mov(17,link==Case::VertexSamplerWord ? 18u : 17u),mov(18,18),mov(19,19),
            0xbefe0400,mov(4,255),0x3fa00000,mov(5,240),0xbe94047e,
            0x7e300510,0x7e320511,0x7e340512,0x7e360513, // representative s24:27
            0x7dc42018,0xd4e20002,link==Case::VertexSamplerCompare ? 0x0002201au : 0x0002241au,
            0x8782026a,alias ? 0xbe822402u : 0xbe962402u,0xf40c0004,0xfa000000,0xbf8cc07f,
            0xf09c0108,0x00c00104,alias ? 0x89fe027eu : 0x89fe167eu,0xbf89fff0,0xbefe0414,0xbf8c3f70,
            0x06020301,0x36000082,0x7e000d00}); // x=2*red, y=float(id&2)
    }
    if (vertex && polygonIa) {
        // Three unit corners cover only half the target without the GS.
        // For four vertices, XOR x with y so IDs 2,3 trace the bottom
        // edge in reverse order before the quad is split along 0-2.
        vs[6]=fma(1,242,243);
        vs[8]=fma(0,243,242);
        if (polygonIa==19) vs.insert(vs.begin()+3,0x3a020300u);
    }
    if (cbv) {
        // Row id+1 supplies position. Both VMEM loads overwrite their
        // indices. UINT_MAX+1 must read OOB, not the nonzero first row.
        vs={0xbe890380,0xf4080004,0xfa000000,mov(8,256),mov(12,193),
            0x34020081,0x36020282,0x36000082,0x7e020d01,0x7e000d00,
            0xbf8cc07f,0xe0382010,0x80000808,0xe0382010,0x80000c0c,
            link==Case::IndexedCbv ? 0xbf8c3f70u : 0xbf8c3f71u,
            0x06161f0b,0xf80008cf,0x0b0a0908,0xbf810000};
    }
    if (link==Case::FixedScalarRaw && vertex) {
        // Clip W comes from the last DWORD of a reflected 16-byte record.
        // No vertex-indexed fetch may participate in the fixed SMEM proof.
        vs={0xbe890380,0xf4080004,0xfa000000,0xbf8cc07f,
            0xf4200100,0xfa00000c,0xbf8cc07f,mov(11,4),
            0x34020081,0x36020282,0x36000082,0x7e020d01,0x7e000d00,
            0xd54b0008,fma(1,244,243),0xd54b0009,fma(0,245,242),
            mov(10,128),0xf80008cf,0x0b0a0908,0xbf810000};
    } else if (structured || typedHeap) {
        const bool offset=link==Case::VccOffset || link==Case::VccOffsetNoWait ||
                          link==Case::VccOffsetPredicate;
        if (typedHeap) {
            // s8 is the draw's byte offset. Move the implicit heap base
            // from s9 to s6:s7, then load a four-word descriptor at s8+32.
            // FORMAT_X with a uniform index supplies the bias in v6.
            vs={0xbe860309,0xbe870380,0xf4080003,0x10000020,
                link==Case::HeapPendingDescriptor ? 0xbf800000u : 0xbf8cc07fu,
                mov(6,link==Case::HeapVaryingBias ? 256u : 128u),
                0xe0002000,0x80000606,
                link==Case::HeapPendingBias ? 0xbf8c3f71u : 0xbf8c3f70u};
        } else if (offset) {
            // VCC_LO=3*4 survives the subsequent VCC_HI=0. Read the
            // bias (2) and element 3 (1) via the two byte offsets.
            vs={0xbe890380,0xf4080004,0xfa000000,0xbf8cc07f,
                0x936aff83,4u,0x816b8080};
            if (link==Case::VccOffsetPredicate) vs.push_back(0x7d840081);
            vs.insert(vs.end(),{0xf4200100,0xd6000000,0xf4200140,0xd4000000,
                link==Case::VccOffsetNoWait ? 0xbf800000u : 0xbf8cc07fu});
        } else {
            // The fixed SRV supplies bias=2 via SMEM and element 3=1
            // via VMEM. VDATA aliases VADDR. Only a uniform original
            // index permits the subsequent READFIRSTLANE.
            vs={0xbe890380,0xf4080004,0xfa000000,0xbf8cc07f,
                0xf4200100,0xfa000000,0xbf8cc07f,mov(6,link==Case::VaryingBufferIndex ? 256u : 131u),
                0xe0302000,0x80000606,0xbf8c3f70};
        }
        // The compact CNDMASK aliases its uniform VMEM source. A
        // comparison on s4 selects element 3 on every lane. A test on
        // the vertex ID cannot authorize the following READFIRSTLANE.
        if (link==Case::IndexedStructured) vs.insert(vs.end(),{0xd4c2006a,0x00000804,0x020c0c80});
        if (link==Case::VaryingFirstVote) vs.insert(vs.end(),{0x7d840080,0x020c0c80});
        if (!offset) vs.push_back(link==Case::VaryingFirstLane ? 0x7e0a0500u : 0x7e0a0506u);
        if (structured) vs.insert(vs.end(),{0x81050405,0x8105c105}); // bias + element[3] - 1
        if (link==Case::IndexedStructured) {
            // Round-trip the draw's bias through an aliased pair across
            // the 32-bit boundary: (bias << 33) ASHR 32 LSHR 1.
            vs.insert(vs.end(),{0xbe8c0305,0xbe8d0380,0x8f8ca10c,0x918ca00c,0x908c810c,0xbe85030c});
            // The dynamic prefix spans v6:v8. Bias=2 selects the last
            // word, bias=3 must fault before v9 is ever initialized.
            vs.insert(vs.end(),{mov(7,129),mov(8,131),0xbe8c047e,
                0xbf060505,0x858e807e,0xbe8e240e,0xbefc0305,0x7e108706,
                0x89fe0e7e,0xbf89fff9,0xbefe040c,0x4a000108,0x4a0000c3});
        }
        if (link==Case::IndexedStructured || link==Case::PendingRelative) {
            // The same selector under a subset EXEC can reach v10 past
            // the uninitialized or pending v9. The second draw selects
            // v9 and must fault before the later VM wait can retire it.
            if (link==Case::PendingRelative)
                vs.insert(vs.end(),{mov(7,129),mov(8,131),0xe0302000,0x80000907});
            vs.insert(vs.end(),{mov(10,129),0xbe90047e,0x7dac0081,0xbf88000b,
                0xbe8c047e,0xbf060505,0x858e807e,0xbe8e240e,0xbefc0305,0x7e168706,
                0x89fe0e7e,0xbf89fff9,0xbefe040c,0x4a00010b,0x4a0000c3,0xbefe0410});
            if (link==Case::PendingRelative) vs.push_back(0xbf8c3f70);
        }
        if (link==Case::ScalarOffset) {
            // On bias=2 the backward edge reuses the other arm's GETPC.
            // It must still point at the original three-word table. The
            // second draw's bias=3 must fault before s14 is overwritten.
            vs.insert(vs.end(),{0xbf068205,0xbf85000c});
            vertexTablePc=vs.size();
            vs.insert(vs.end(),{0xbe8c1f00,0x800cff0c,0u,0x820d800d,
                0x8f0e8205,0x910f9f0e,0x800e0c0e,0x820f0d0f,
                0xf4000387,0xfa000000,0xbf8cc07f,0xbf820002,
                0xbf82fff3,0xbf800000,0x4a00000e,0x4a0000c2});
        }
        if (link==Case::VccOffset) {
            // The signed variable index feeds both halves of a GETPC
            // address. Add and subtract the varying vertex ID before
            // loading the last table word into the address VGPR.
            vertexTablePc=vs.size();
            vs.insert(vs.end(),{0xbe8c1f00,0x800cff0c,0u,0x820d800d,
                mov(6,5),0x4a0c0d00,0x4c0c0106,0x300e0c9f,0xd6ff0006,0x00020c82,
                0xd70f0e06,0x00001906,0xd5280e07,0x00381b07,
                0xdc308000,0x067d0006,0xbf8c3f70,0x4a000106,0x4a0000c2});
        }
        if (link==Case::IndexedStructured || link==Case::RelativeHole ||
            link==Case::RelativeUnproven || link==Case::RelativeWrongMask || link==Case::RelativeWideMask) {
            // ((bias & 1) ^ 1) addresses only v6:v7. Widening the
            // mask would also select the still undefined v8 and v9.
            vs.insert(vs.end(),{mov(7,130),link==Case::RelativeWideMask ? 0x87108305u : 0x87108105u,
                0x89118110,0xbe8c047e,0xbf061111,0x858e807e,0xbe8e240e,0xbefc0311,
                0x7e0e8706,0x89fe0e7e,0xbf89fff9,0xbefe040c,0x4a000107,0x4a0000c2});
            // bias | 64 always addresses beyond the twelve VGPRs.
            // The relative read must copy the actual vertex ID from
            // v0; returning a literal zero collapses the triangle.
            vs.insert(vs.end(),{mov(7,128),0x881105c0,0xbe8c047e,
                0xbf061111,0x858e807e,0xbe8e240e,0xbefc0311,0x7e0e8706,
                0x89fe0e7e,0xbf89fff9,0xbefe040c,mov(0,263)});
            // (bias << 1) | 1 selects v7, v9 or v11 from base v6.
            // v8 and v10 are still undefined. An absent v9 must fail
            // even though the draw uses bias=2 and therefore v11.
            vs.insert(vs.end(),{mov(7,128),link==Case::RelativeHole ? 0xbf800000u : mov(9,129),
                mov(11,130),0x8f108105,0x88111081,0xbe8c047e,
                0xbf061111,0x858e807e,0xbe8e240e,0xbefc0311,0x7e168706,
                0x89fe0e7e,0xbf89fff9,0xbefe040c,0x4a00010b,0x4a0000c2});
            // Index v8..11 with the bias read through the SRV. The
            // selected v10 aliases one source. Even an unselected hole
            // is invalid because the bias is only known at draw time.
            vs.insert(vs.end(),{mov(8,128),link==Case::RelativeHole ? 0xbf800000u : mov(9,129),
                mov(10,130),mov(11,131),0xbe8c047e,
                link==Case::RelativeUnproven ? 0xbf060405u : 0xbf060505u,
                0x858e807e,0xbe8e240e,0xbefc0305,0x7e148708,
                link==Case::RelativeWrongMask ? 0x89fe007eu : 0x89fe0e7eu,
                0xbf89fff9,0xbefe040c,0x4a00010a,0x4a0000c2});
        }
        const bool partition=UsesVertexPartition(link);
        if (partition) {
            // The first draw reaches the shared tail with a pending
            // formatted load of 2. The second reaches it once with 1
            // and an incremented ID, then bypasses it on a scalar vote.
            // All three paths must preserve the actual vertex index.
            vs.push_back(mov(17,128));
            for (const UINT compare:{0xbf068205u,0xbf068505u})
                vs.insert(vs.end(),{0xbf068505,0xbf850006,
                    0xbe90047e,0x7dac0081,0xbf880010,0xe0002000,0x80001311,0xbf820007,
                    link==Case::HeapTailWrongSave ? 0xbe92047eu : 0xbe90047eu,
                    0x7dac0081,0xbf88000a,0x4a000081,compare,0xbf850005,
                    link==Case::HeapTailMissingWord ? 0xbf800000u : mov(19,129),
                    link==Case::HeapTailMissingWait ? 0xbf8c3f71u : 0xbf8c3f70u,
                    0x4a000113,0x4a0000c2,0xbf820002,0x4a0000c1,0xbf800000,0xbefe0410});
            // The inner guard borrows the bias in s5. Both bypasses
            // keep its original value. An unrelated initialized SGPR
            // cannot restore that identity across the two EXEC joins.
            vs.insert(vs.end(),{0xbe930380,0xbe90047e,0x7dac0081,0xbf880007,
                0xbe94047e,0x7da40081,0xbf880003,0xbe920305,0xbe850380,
                link==Case::HeapWrongScalarRestore ? 0xbe850313u : 0xbe850312u,
                0xbefe0414,0xbefe0410});
            // Both draws borrow the bias, taking opposite scalar edges
            // inside a subset. The same saved value must be the last
            // write to s5 on both edges before the EXECZ bypass joins.
            vs.insert(vs.end(),{0xbe90047e,0x7dac0081,0xbf880009,
                0xbe920305,0xbe850380,0xbf068212,0xbf850002,0xbe850312,0xbf820003,
                link==Case::HeapClobberedBranchSave ? 0x81128112u : 0xbf800000u,
                link==Case::HeapWrongBranchRestore ? 0xbe850313u : 0xbe850312u,
                link==Case::HeapOverwrittenBranchRestore ? 0xbe850380u : 0xbf800000u,
                0xbefe0410});
            // Vertex 0 overwrites v19, vertex 2 retains the parent's
            // five. The opposite READFIRSTLANE adjusts the vertex index
            // by (v19-5). Neither value is uniform after reconvergence.
            vs.insert(vs.end(),{0xbe90047e,0x7dac0081,0xbf88000b,
                link==Case::HeapMissingSibling ? 0xbf800000u : mov(19,link==Case::HeapVaryingSibling ? 256u : 133u),
                0xbe94047e,0x7da40080,mov(19,128),0x8afe7e14,0xbf880003,
                0x7e2c0513,0x4a000016,0x4a0000c5,0xbefe0414,
                link==Case::HeapEscapedSibling ? 0x7e2c0513u : 0xbf800000u,0xbefe0410});
            // The short draw reconstructs vertex ID from a per-lane
            // accumulator, retiring after one, two and three trips.
            // The long draw copies id+1 in the scalar sibling placed
            // before the backedge update. Only a continuing lane runs
            // the update of s26 from s27, never the sibling copy.
            // Replacing the shrinking s22 mask with the original s20
            // would restart completed lanes and must be rejected.
            vs.insert(vs.end(),{0x4a240081,mov(19,128),0xbf068505,0xbf850007,
                0xbe9c047e,0x7dac0083,0xbf88000f,0xbe94047e,0xbe96047e,
                0xbe9a0380,0xbf820004,mov(19,274),0xbf82000a,
                link==Case::HeapWrongContinueMask ? 0x87fe1418u : 0x87fe1618u,
                0xbe9a031b,0x4a262681,0x811b811a,0xbe98047e,
                0x7da4241b,0x8a967e16,0xbf85fff8,0xbefe0414,0xbefe041c,0x4a0026c1});
            // Independent exits on remaining lanes and a scalar trip
            // limit. Each vertex must publish its own final iteration.
            vs.insert(vs.end(),{0x4a240081,mov(19,128),0xbe9c047e,0x7dac0083,0xbf88000d,
                0xbe94047e,0xbe96047e,0xbe9a0380,0x4a262681,0x811a811a,0xbe98047e,
                0x7da4241a,0x8a967e16,link==Case::HeapWrongEarlyExit ? 0xbf840002u : 0xbf840003u,
                link==Case::HeapWrongRemaining ? 0x87fe1418u : 0x87fe1618u,
                0xbf06841a,0xbf84fff7,0xbefe0414,0xbefe041c,0x4a0026c1});
            // The first vertex exits before the continuation update.
            // Vertices one and two leave at the latch on trips two
            // and three. Both subtractions must own the same s22:23.
            vs.insert(vs.end(),{0x4a240081,mov(19,128),0xbe9c047e,0x7dac0083,0xbf88000f,
                0xbe96047e,0xbe9a0380,0xbf820001,0x87fe1618,0x4a262681,0x811a811a,
                0xbe98047e,0x7da42481,0x8a967e16,0xbf840005,0x87fe1618,
                link==Case::HeapClobberedRemaining ? 0xbe96047eu : 0xbe98047eu,
                0x7da4241a,0x8a967e16,0xbf85fff4,0xbefe041c,0x4a0026c1});
            // A scalar branch preserves EXEC. Even a redundant EXECZ
            // must not target the literal inside the add instruction.
            vs.insert(vs.end(),{0xbe9c047e,0x7dac0083,0xbf880005,0xbf068505,0xbf850003,
                link==Case::HeapSplitLiteral ? 0xbf880001u : 0xbf880002u,
                0x4a0000ff,0u,0xbefe041c});
            // The long draw enters the EXECZ arm. The short draw
            // jumps directly to its restore. A third scalar edge skips
            // that restore. Only the first two paths must save s28:29.
            vs.insert(vs.end(),{mov(19,128),0xbf068505,0xbf850005,
                0xbf068405,0xbf850008,
                link==Case::HeapLostJumpMask ? 0xbe9c0380u : 0xbe9c047eu,
                mov(19,256),0xbf820004,0xbe9c047e,0x7dac0083,0xbf880001,
                mov(19,256),0xbefe041c,mov(0,275)});
            // Vertex zero takes the arm physically after the complement.
            // The island returns to ANDN2, then the long draw enters a
            // separate cold scalar block. Both must preserve the ID.
            islandBlock=vs.size();
            vs.insert(vs.end(),{0xbe9c047e,0x7da40080,0xbf880001,0xbf820004,
                0x8afe7e1c,0xbf880005,mov(19,256),0xbf820003,
                0x4a2600ff,0u,0xbf820000,0xbefe041c,mov(0,275),
                mov(19,193),0xbf068505,0xbf850000,mov(19,256),mov(0,275)});
        }
        if (partition || link==Case::HeapVaryingBackEdge || link==Case::HeapIncompleteJoin) {
            // The two live slots drive two and five trips respectively.
            // s4 counts the trips, while s7 reads the previous v6 on every
            // trip. Using vertex ID as the increment instead of one breaks
            // READFIRSTLANE's uniformity proof only at the back edge.
            vs.insert(vs.end(),{0xbe840380,mov(6,128),
                0x7e0e0506,0x81048104,link==Case::HeapVaryingBackEdge ? 0x4a0c0d00u : 0x4a0c0c81u,
                0xbf090504,0xbf84fffb});
            // Crossing SCC edges select s7*2 for the short loop, s7+1
            // for the long loop. Omitting s12 on one arm must invalidate
            // the common index even when the other arm defines it.
            vs.insert(vs.end(),{0xbf0a8305,0xbf850004,0xbf088405,0xbf850004,
                0xbe8c0380,0xbf820003,link==Case::HeapIncompleteJoin ? 0x8f0d8107u : 0x8f0c8107u,
                0xbf820001,0x810c8107,0xbe85030c});
        }
        if (partition) {
            // Keep the draw-selected bias in s5 for the red channel. Fetch
            // packed XY using two different slots *within* each draw.
            // Vertex 1 needs slot 13[6], vertices 0 and 2 use slot 3[2,4].
            // Broadcasting either slot to all lanes degenerates the triangle.
            // v7 is adjacent to the single returned DWORD in v6.
            vs.insert(vs.end(),{0xbe870380,0x7d840081, // s7=0, VCC=(id==1)
                mov(7,255),(vertexTypedSlots[1]-1)*32,0x020e0eff,(vertexTypedSlots[0]-1)*32});
            // The adjacent texture views have widths 3 and 6. ALIGNBIT
            // packs width-1 below height-1. With a uniform second
            // key the scalar height-1 is 1, which cancels the subtraction.
            // A varying key cannot export the final class's scalar.
            vs.insert(vs.end(),{0xbe8c047e,0xbe8e047e,0x7e080507,0x7da40e04,
                0xf40c0403,0x08000040,
                link==Case::HeapExtentNoWait ? 0xbf800000u : 0xbf8cc07fu,
                0xd54e0006,link==Case::HeapExtentBits ? 0x02742212u : 0x02782212u,
                0xbe8e3a0e,0xbf89fff7,0xbefe040c,0x360c0cff,0x0000ffff,
                mov(8,255),(vertexTypedSlots[0]-1)*32,0xbe8c047e,0xbe8e047e,
                link==Case::HeapExtentLastClass ? 0x7e080507u : 0x7e080508u,
                link==Case::HeapExtentLastClass ? 0x7da40e04u : 0x7da41004u,
                0xf40c0403,0x08000040,0xbf8cc07f,0x9390ff12,0x0010000e,
                0xbe8e3a0e,0xbf89fff7,0xbefe040c,
                0x4a0c0c10,0x4a0c0cc1,0x4a0c0d00,
                0xbe8c047e,0xbe8e047e, // initial and remaining EXEC
                0x7e080507,link==Case::HeapWrongPartitionKey ? 0x7da40004u : 0x7da40e04u,
                0xf4080003,0x08000020,0xbf8cc07f, // s[0:3]=heap[s4+32]
                0xe0002000,0x80000606,0xbe8e3a0e,0xbf89fff7,0xbefe040c});
        } else vs.insert(vs.end(),{0x4a0c0005,typedHeap ? 0xe0002000u : 0xe0302000u,0x80000606});
        vs.insert(vs.end(),{0xbf8c3f70,
            0x7e020cf9,0x00044606,0x7e000cf9,0x00054606,
            0xd54b0008,fma(1,244,243),0xd54b0009,fma(0,245,242),
            mov(10,128),mov(11,242),0xf80008cf,0x0b0a0908,0xbf810000});
    }
    if (rootSrv) {
        // Assemble a byte-stride RAW descriptor in s0:s3 from the two
        // user words s8:s9. The last DWORD at byte 12 supplies clip W.
        vs={0xbe8303ff,0x11014fac,0xbe8203c1,0xbe800308,0x8801ff09,0x00010000,
            0xf4200100,0xfa00000c,link==Case::RootSrvMissingScalarWait ? 0xbf800000u : 0xbf8cc07fu,
            mov(11,4)};
        if (link==Case::RootSrvStatic || link==Case::RootSrvMissingScalarWait) {
            vs.insert(vs.end(),{0x34020081,0x36020282,0x36000082,0x7e020d01,0x7e000d00});
        } else {
            // OFFEN consumes the byte offset before replacing it with the
            // packed XY. A second load uses (-4u)+16. Wrapping to byte 12
            // would add W a second time and distort the entire gradient.
            vs.insert(vs.end(),{0x340c0082,mov(7,196),
                0xe0301000,0x80000606,0xe0301010,0x80000707,
                // Two scalar trips leave the incoming VMEM writers
                // untouched. Both loads still need their original wait:
                // VM_CNT(1) leaves the younger v7 read unavailable.
                0xbe850380,0x81058105,0xbf068205,0xbf84fffd,
                link==Case::RootSrvMissingVectorWait ? 0xbf8c3f71u : 0xbf8c3f70u,
                0x06160f0b,0x7e020cf9,0x00044606,0x7e000cf9,0x00054606});
        }
        vs.insert(vs.end(),{0xd54b0008,fma(1,244,243),0xd54b0009,fma(0,245,242),
            mov(10,128),0xf80008cf,0x0b0a0908,0xbf810000});
    }
    if (row) {
        // Interpolate the unscaled XY at the pixel center. Apply a literal
        // offset and a saturating multiply on X, and a fractional part on Y.
        vs.pop_back();
        vs.insert(vs.end(), {0xf800020f,0x0b0a0001,0xbf810000});
        ps = {0xbefc0308,0xc8100000,0xc8140100,0xc8110001,0xc8150101,
              0x060808ff,0xbe800000,0xd5078004,0x208f4,0x7e0a4105,
              mov(6,128),mov(7,242),0xffffffff,0xffffffff,0xbf810000};
        if (multiple) {
            // Two sparse rows carry X and Y in their respective first
            // channels. Neither declaration order nor slot number links them.
            vs.resize(vs.size()-3);
            // Export bias / 8 as the red input. The two views must give
            // distinct colors even though they cover the same triangle.
            if (typedHeap) vs.insert(vs.end(),{0x7e020c05,0x0e0202ff,0x3e000000});
            vs.insert(vs.end(), {0xf800021f,0x0b0a0a01}); // PARAM1.x = X
            if (link != Case::MissingExport) {
                const UINT slot = link == Case::DuplicateExport ? 1 : link == Case::UnknownParameter ? 3 : 4;
                vs.insert(vs.end(), {0xf800020fu | (slot<<4),0x0b0a0a00}); // PARAM4.x = Y
            }
            vs.push_back(0xbf810000);
            ps[1] = 0xc8100000 | (2u<<10); // P1 v4, v0, attr2.x
            ps[2] = 0xc8140000 | (5u<<10); // P1 v5, v0, attr5.x
            ps[3] = 0xc8110001 | ((link == Case::MismatchedPair ? 5u : 2u)<<10);
            ps[4] = 0xc8150001 | (5u<<10);
            if (link == Case::ReplacedBarycentric) ps.insert(ps.begin()+3, mov(1,128));
            if (link==Case::StaticScc || link==Case::EndlessScc || link==Case::LiteralSccTarget) {
                // Each trip contributes one quarter of alpha. A stride of
                // two cannot reach seven; an edge into the literal is invalid.
                ps.insert(ps.end()-3,{mov(7,128),0xbe940380,0x81148214,
                    link==Case::EndlessScc ? 0xbf068714u : 0xbf068814u,
                    0x060e0eff,0x3e800000,link==Case::LiteralSccTarget ? 0xbf84fffeu : 0xbf84fffbu});
            }
            if (link>=Case::RepeatExit64 && link<=Case::RepeatWrongMask64) {
                // Right pixels leave after adding 0.5 once. The other
                // pixels exhaust the two-trip limit and receive zero.
                // Neither exit alone is sufficient to define v18.
                ps.insert(ps.end()-3,{mov(19,128),0xbe94047e,0x7da40c80,0xbf880019,
                    0xbe98047e,0xbe9a047e,0xbe960380,
                    link==Case::RepeatStaleHigh64 ? 0xbe990380u : 0xbf800000u,
                    0x062626f0,0x7c0208f0,0xbe9c246a,mov(18,275),
                    0x8a9a7e1a,0xbf840005,
                    link==Case::RepeatWrongMask64 ? 0x87fe181cu : 0x87fe1a1cu,
                    0x81168116,0xbf068216,0xbf84fff5,
                    mov(link==Case::RepeatMissingValue64 ? 17u : 18u,128),
                    0xbefe0418,
                    // Compare v18 bit-for-bit with either +0 or 0.5.
                    // On mismatch clear alpha. Encode blue as 128/255
                    // to avoid the halfway UNORM8 conversion of 0.5.
                    mov(20,240),0x7c0208f0,0x02282880,0x7d842514,0x020e0e80,
                    0x7d8424f0,mov(6,255),0x3f008081,0x020c0c80,0xbefe0414});
            }
            if (link>=Case::RepeatTwoExits && link<=Case::RepeatOverwriteVcc) {
                // Enter below the update. Right pixels retire at the
                // first split, lower left at the second. Only upper
                // left pixels take the counter limit on the next trip.
                // The VCC computed before the loop must reach alpha
                // unless an explicit compare overwrote it on a trip.
                const bool overwrite=link==Case::RepeatOverwriteVcc;
                ps.insert(ps.end()-3,{0x7d840c80,0xbe94047e,0x7da40c80,0xbf88001e,
                    0xbe98047e,0xbe9a047e,0xbe960380,0xbf820002,
                    link==Case::RepeatWrongUpdate ? 0x87fe181cu : 0x87fe1a1cu,
                    0x81168116,overwrite ? 0xd406006au : 0xd406001eu,0x000208f0,
                    overwrite ? 0xbe9e086au : 0xbe9e081eu,0xbe9c241e,mov(18,242),
                    0x8a9a7e1a,0xbf84000e,0x87fe1a1c,0x81168116,
                    0xbf068316,0xbf840002,mov(18,128),0xbf820008,
                    0xd401001e,0x00020af0,0xbe9c241e,mov(18,255),0x3e800000,
                    link==Case::RepeatWrongLatch ? 0x8a987e18u : 0x8a9a7e1au,
                    0xbf85ffea,0xbf800000,0xbefe0418,mov(6,274),0x020e0e80,0xbefe0414});
            }
            if (link>=Case::InlineAncestor && link<=Case::InlineAncestorMissing) {
                // Two branchless CMPX operations write only the lower
                // right quadrant. Restore both splits at once. Neither
                // a clobbered parent nor an inner-only v18 may escape.
                const bool missing=link==Case::InlineAncestorMissing;
                ps.insert(ps.end()-3,{0xbe94047e,0x7da40c80,0xbf880008,
                    0xbe98047e,0x7c2208f0,0xbe9a047e,0x7c220af0,mov(missing ? 18 : 6,242),
                    link==Case::InlineAncestorClobber ? 0xbe990380u : 0xbf800000u,
                    0xbefe0418,mov(6,missing ? 274 : 262),0xbefe0414});
            }
            if (link>=Case::ScalarTable32 && link<=Case::ScalarTableClobber) {
                // The high byte gives a limit of three. The unsigned LT
                // guard or the two EQ guards exclude zero and one. On
                // the second trip CSELECT picks two, so blue is 2/8.
                const bool narrowTable=link==Case::ScalarTable32;
                ps.insert(ps.end()-3,{narrowTable ? 0xbe8c037eu : 0xbe8c047eu,0x7da40c80,0xbf880013,
                    0xbf068080,0xbf840010,0xbe9803ff,0x03000000,0x90169818,
                    narrowTable ? 0xbf0a8216u : 0xbf068016u,0xbf85000b,
                    narrowTable ? 0xbf800000u : 0xbf068116u,narrowTable ? 0xbf800000u : 0xbf850009u,
                    // Entering at the lower bound does not prove an
                    // equality latch can exit without a DWORD wrap.
                    link==Case::ScalarTableWrap ? 0xbe940382u : 0xbe940381u,
                    0xbf068114,0x851a8281,
                    link==Case::ScalarTableClobber ? 0x81168114u : 0x81148114u,
                    narrowTable ? 0xbf091614u : 0xbf061614u,
                    0x7e240c1a,0x0e0c24ff,0x3e000000,0xbf84fff8,
                    0xbf800000,narrowTable ? 0xbefe030cu : 0xbefe040cu});
            }
            if (link>=Case::SelectedBitDrain64 && link<=Case::SelectedBitWrong64) {
                // Snapshot s20 through v18 before reusing s20 as the
                // shift count. s23 must survive the entire guarded arm,
                // including the high half of a possible s[22:23] write.
                // Only the right half adds 1/8 per trip. Zero takes two
                // trips: FF1 returns -1 and the first XOR sets bit 31.
                ps.insert(ps.end()-3,{0xbe8c047e,0x7da40c80,0xbf880014,
                    0xbf068080,0xbf840011,0xbe9403ff,
                    link==Case::SelectedBitZero64 ? 0u : 0x80000005u,
                    mov(18,20),0xbe98047e,0x7e2e0512,0xbe9a1317,
                    link==Case::SelectedBitWrong64 ? 0x87148f1au : 0x87149f1au,
                    0x8f1c1481,0x7c2208f0,0xbf880003,
                    link==Case::SelectedBitPair64 ? 0xbe960480u : 0xbf800000u,
                    0x060c0cff,0x3e000000,0xbefe0418,0x89141c17,0xbf061c17,
                    0xbf84fff1,0xbf800000,0xbefe040c});
            }
            if (link>=Case::SelectedVoteAlias32 && link<=Case::SelectedVoteHalf64) {
                // READFIRSTLANE writes s20, while the VCCZ target lives
                // in v20. A real v20 write must invalidate that proof.
                // A target elected from v4 may differ between physical
                // halves of a logical Wave64, even through an SGPR.
                const bool wideVote=link==Case::SelectedVoteHalf64;
                if (wideVote) ps.insert(ps.end()-3,{0x7e2c0504,mov(20,22)});
                else ps.insert(ps.end()-3,mov(20,131));
                ps.insert(ps.end()-3,{wideVote ? 0xbe8c047eu : 0xbe8c037eu,0x7da40c80,0xbf88000c,
                    0xbf068080,0xbf840009,0xbe940380,
                    0x81158114,mov(18,21),0x7e280512,0x060c0cff,0x3e000000,
                    link==Case::SelectedVoteClobber32 ? mov(20,130) : 0xbf800000u,
                    0x7d842814,0xbf86fff8,0xbf800000,wideVote ? 0xbefe040cu : 0xbefe030cu});
            }
            if (link>=Case::OppositeScalar32 && link<=Case::OppositeScalarUnknown) {
                // v6 is zero. The complement therefore contains no lanes,
                // but SALU still computes 1*3 for the restored parent.
                // Neither a missing source nor a write to EXEC_HI is legal.
                const bool narrow=link==Case::OppositeScalar32;
                ps.insert(ps.end()-3,{0xbe960381,narrow ? 0xbe98037eu : 0xbe98047eu,
                    0x7da40c80,0xbf800000,narrow ? 0x8a7e7e18u : 0x8afe7e18u,
                    link==Case::OppositeScalarClobber ? 0x9319ff16u :
                    link==Case::OppositeScalarUnknown ? 0x9316ff57u : 0x9316ff16u,3u,
                    narrow ? 0xbefe0318u : 0xbefe0418u,
                    mov(18,22),0x7e0c0d12,0x100c0cff,0x3e000000});
            }
            if (link>=Case::InlineScalar32 && link<=Case::InlineScalarOverwrite64) {
                // CMPX removes every lane (v6 is zero) without EXECZ.
                // All pixels must see three scalar increments after the
                // restore, even inside a scalar guard. Step two cannot
                // reach three. A write to s25 destroys Wave64's save.
                const bool narrow=link==Case::InlineScalar32;
                if (narrow) ps.insert(ps.end()-3,{0xbf068080,0xbf84000c});
                ps.insert(ps.end()-3,{narrow ? 0xbe98037eu : 0xbe98047eu,0x7da40c81,
                    0xbe960380,link==Case::InlineScalarEndless64 ? 0x81168216u : 0x81168116u,
                    link==Case::InlineScalarOverwrite64 ? 0x81198116u : 0xbf800000u,
                    0xbf068316,0xbf84fffcu,narrow ? 0xbefe0318u : 0xbefe0418u,
                    mov(18,22),0x7e0c0d12,0x100c0cff,0x3e000000});
            }
            if (link>=Case::SelectedDrainPair64 && link<=Case::SelectedDrainLostRestore64) {
                // The right half retires immediately via VCC. The left
                // half remains until the scalar count reaches three.
                // A low-word CSELECT cannot retire both halves of EXEC.
                // The two EXEC copies can issue in either order. The
                // restore must still use the untouched copy, never the
                // shrinking mask whose bits were consumed by ANDN2.
                const bool restoreFirst=link>=Case::SelectedDrainRestoreFirst64;
                ps.insert(ps.end()-3,{0xbe8c047e,0xbefe0a7e,0xbf068080,0xbf840012,
                    restoreFirst ? 0xbe9a047eu : 0xbe98047eu,
                    restoreFirst ? 0xbe98047eu : 0xbe9a047eu,0xbe960380,0xbf820002,
                    0x87fe181c,0x81168116,mov(18,22),0x7c0208f0,0xbf0b1683,
                    link==Case::SelectedDrainHalf64 ? 0x8514807eu :
                    link==Case::SelectedDrainReversed64 ? 0x85947e80u : 0x8594807eu,
                    0x88946a14,0xbe9c2414,0x8a987e18,0xbf85fff6,
                    link==Case::SelectedDrainLostRestore64 ? 0xbefe0418u : 0xbefe041au,
                    0x7e0c0d12,0x100c0cff,0x3e000000,0x87fe0c7e});
            }
            if (selectedDrain || (link>=Case::ArmDrain && link<=Case::ArmDrainMissingZero)) {
                // Two local EXEC copies survive the inner EXECZ. Left
                // pixels keep counter zero, right pixels increment twice.
                // At UINT_MAX the strict unsigned test must be false,
                // including lanes bypassing the selected CSELECT.
                // Run the same loop under a selected Wave32 interval.
                // A NOP preserves both saves; a write to the exit copy
                // in this gap invalidates the entire drain.
                if (selectedDrain) ps.insert(ps.end()-3,{0xbe8c037e,0x7da40c80,0xbf88001a});
                else ps.insert(ps.end()-3,{0xbe8c047e,0xbefe0a7e,0xbf068080,0xbf84001a});
                ps.insert(ps.end()-3,{selectedDrain ? 0xbe98037eu : 0xbe98047eu,
                    selectedDrain ? 0xbe9a037eu : 0xbe9a047eu,0xbe960380,0xbf820002,
                    selectedDrain ? 0x877e181cu : 0x87fe181cu,
                    0x81168116,mov(18,22),mov(19,link==Case::ArmDrainMissingZero ? 193 : 128),
                    0x7c0208f0,selectedDrain ? 0xbe9e3c6au : 0xbe9e246au,0xbf880003,
                    link==Case::ArmDrainNoLimit ? 0xbf0916c1u : 0xbf081682u,
                    0x851480c1,mov(19,20),selectedDrain ? 0xbefe031eu : 0xbefe041eu,
                    0xd4c20000,0x000226c1,selectedDrain ? 0x8900c100u : 0x8980c100u,
                    selectedDrain ? 0xbe9c3c00u : 0xbe9c2400u,
                    link==Case::ArmDrainClobber ? 0xbe990380u :
                    link==Case::SelectedDrainClobber32 ? 0xbe9a0380u : 0xbf800000u,
                    selectedDrain ? 0x8a187e18u : 0x8a987e18u,
                    0xbf85ffee,selectedDrain ? 0xbefe031au : 0xbefe041au,
                    0x7e0c0d12,0x100c0cff,0x3e000000,selectedDrain ? 0xbefe030cu : 0x87fe0c7eu});
            }
            if ((link>=Case::RepeatTopTest && link<=Case::RepeatBadRestore) ||
                link==Case::RepeatGuard || link==Case::RepeatGuardEscape) {
                // The scalar bypass must skip the local save and its
                // restore together. Landing on MOV EXEC leaks the save.
                if (link==Case::RepeatGuard || link==Case::RepeatGuardEscape)
                    ps.insert(ps.end()-3,{0xbf068080,
                        link==Case::RepeatGuard ? 0xbf840017u : 0xbf840016u});
                // Test the limit before each body. Retired pixels keep
                // one, while the cold arm must see both 1/8 increments
                // carried by the backedge and return to the same save.
                ps.insert(ps.end()-3,{mov(19,128),0xbe94047e,0x7da40c80,0xbf880012,
                    0xbe98047e,0xbe9a047e,0xbe960380,0xbf820002,
                    0x87fe1a1c,mov(19,link==Case::RepeatBadUpdate ? 277 : 276),
                    0x81168116,0xbf028216,0xbf85000d,0x062826ff,0x3e000000,
                    0xbe9c047e,0x7c2208f0,mov(18,242),0x8a9a7e1a,0xbf85fff4,
                    link==Case::RepeatBadRestore ? 0xbefe041au : 0xbefe0418u,
                    mov(6,274),0xbefe0414});
            }
            if (link==Case::ScalarBits || link==Case::ScalarBallot || link==Case::ScalarMissingCarry) {
                // Both high words must be one: (~0 + 1) carries and
                // (0 - 1) borrows. ADDC cannot consume an absent SCC.
                ps.insert(ps.end()-3,{link==Case::ScalarMissingCarry ? 0xbf800000u : 0x801481c1u,
                    0x82158080,0x80968180,0x82978082,
                    0xbf068115,0xbf850001,mov(7,128),0xbf068117,0xbf850001,mov(7,128)});
                // BCNT writes SCC, FF1 preserves it. Both counts equal
                // three, otherwise alpha is cleared. EXEC is not a number.
                ps.insert(ps.end()-3,{0xbe9403ff,0x80000011,
                    link==Case::ScalarBits ? 0xbe940f14u : 0xbe940f7eu,
                    0xbe951388,0xbf850001,mov(7,128),
                    0xbf061514,0xbf850001,mov(7,128)});
            }
            if (link>=Case::CountMask32 && link<=Case::CountEscaped32) {
                // Only the right half participates. Count the selected
                // set or its XOR with itself. CSELECT checks SCC and the
                // following compare checks the self-aliased numeric word.
                const bool empty=link==Case::CountEmptyQuad32;
                if (empty) ps.insert(ps.begin(),{0xbe98037e,0xbefe097e});
                ps.insert(ps.end()-3,{0xbe94037e,0x7c2208f0,0xbf880009,
                    0x870a7e7e,0x870b7e0a,
                    link==Case::CountOutside32 ? 0x890ac10au : empty ? 0x890a0b0au : 0x880a0b0au,
                    0xbe8a0f0a,empty ? 0x850cf280u : 0x850c80f2u,mov(6,12),
                    empty ? 0xbf06800au : 0xbf07800au,0xbf850001,mov(7,128),0xbefe0314});
                if (empty) ps.insert(ps.end()-3,0x877e187e);
                if (link==Case::CountEscaped32) ps.insert(ps.end()-3,mov(7,10));
            }
            if (link>=Case::ElectExec32 && link<=Case::ElectVoteEscape32) {
                // The selected right half writes v9. Elect from EXEC or
                // from EXEC intersected with pre-WQM raster coverage.
                // Self-aliased FF1 and READLANE must honor both lifetimes.
                const bool raster=link>=Case::ElectRaster32;
                if (raster) ps.insert(ps.begin(),{0xbe98037e,0xbefe097e});
                std::vector<UINT> arm{mov(9,242)};
                if (raster) arm.insert(arm.end(),{0x870a7e18,0xbe8a130a});
                else arm.insert(arm.end(),{0xbf078080,0xbe8a137e}); // Keep false SCC.
                if (link==Case::ElectClobber32) arm.push_back(0xbe8a0381);
                if (link==Case::ElectBranch32) arm.insert(arm.end(),{0xbf850001,mov(9,128)});
                if (link==Case::ElectSaved32) arm.push_back(0x870b7e18);
                arm.insert(arm.end(),{0xbf8c3f70,0xd760000a,
                    link==Case::ElectUndefined32 ? 0x0000151fu : 0x00001509u});
                if (!raster) arm.insert(arm.end(),{0x850cf280,mov(7,12),mov(6,10)});
                else {
                    // Only the intersection may consume the equality
                    // result. No mismatch means a zero count and blue=1.
                    if (link==Case::ElectWordEscape32) arm.push_back(mov(6,10));
                    arm.push_back(0x7c04120a);
                    if (link!=Case::ElectSaved32) arm.push_back(0x870b7e18);
                    arm.insert(arm.end(),{link==Case::ElectVoteEscape32 ? 0x870c7e6au : 0x870c0b6au,
                        0x890a0b0c,0xbe8a0f0a,0x850cf280,mov(6,12)});
                }
                ps.insert(ps.end()-3,{0xbe94037e,0x7c2208f0,0xbf880000u|UINT(arm.size())});
                ps.insert(ps.end()-3,arm.begin(),arm.end());
                ps.insert(ps.end()-3,0xbefe0314);
                if (raster) ps.insert(ps.end()-3,0x877e187e);
            }
            if (link>=Case::VoteSplitThen32 && link<=Case::VoteSplitWrongRestore32) {
                // Each SCC successor sees the same empty VCC on entry.
                // CMPX and a fresh compare in THEN must not change the
                // ELSE vote. Setting inactive bits invalidates a vote.
                ps.insert(ps.end()-3,{0xbe94037e,0x7c2208f0,0xbf88000f,
                    0x7d840c80,0x8a6a6a7e,
                    link==Case::VoteSplitElse32 ? 0xbf078080u : 0xbf068080u,0xbf840008,
                    0xbf870006,0xbe8e037e,0x7c2208f0,0x7c040c80,0xd5010006,0x01a9e480,
                    link==Case::VoteSplitWrongRestore32 ? 0xbefe0314u : 0xbefe030eu,
                    0xbf820003,link==Case::VoteSplitStale32 ? 0x886ac16au : 0xbf800000u,
                    0xbf870001,mov(6,242),0xbefe0314});
            }
            if (link>=Case::VoteCount32 && link<=Case::VoteCountStalled32) {
                // Scalar and vector selection both give the signed GE
                // latch a nonnegative bound. Two trips add 1/4 in blue.
                // No widening to an unbounded word or stalled induction.
                std::vector<UINT> arm;
                if (link==Case::VoteCountLane32)
                    arm={0x7d840c80,0xd5010008,0x01a90483,0x7e180508};
                else arm={0xbf068080,link==Case::VoteCountRange32 ? 0x850cc182u : 0x850c8382u};
                arm.insert(arm.end(),{0xbe8e0380,0xbf800000,
                    0xbe8f037e,0x7c2208f0,0x7c040c80,0x060c0cff,0x3e000000,0xbefe030f,
                    link==Case::VoteCountStalled32 ? 0x810e800eu : 0x810e810eu,
                    0xbf030c0e,0xbf84fff7});
                const UINT count=UINT(arm.size());
                ps.insert(ps.end()-3,{0xbe94037e,0x7c2208f0,0xbf880000u|(count+2),
                    0xbf068080,0xbf840000u|count});
                ps.insert(ps.end()-3,arm.begin(),arm.end());
                ps.insert(ps.end()-3,0xbefe0314);
            }
            if (link>=Case::VoteDrainSplit32 && link<=Case::VoteDrainMask32) {
                // The right half visits indices 0, 1 and 2. The top
                // of the loop copies v10 back to v8. A child CMPX may
                // affect blue but must restore EXEC before incrementing.
                // A predicate clobber must also retire the remaining set.
                const bool skip=link==Case::VoteDrainSkip32;
                std::vector<UINT> loop{0x877e1617,mov(8,266),0xbe97037e,0x7c220af0};
                if (link==Case::VoteDrainGuard32)
                    loop.insert(loop.end(),{0xbf880002,0x060c0cff,0x3e000000});
                else {
                    if (link==Case::VoteDrainMask32) loop.insert(loop.end(),{0xd4020016,0x00020c80});
                    loop.insert(loop.end(),{0x060c0cff,0x3e000000,0x8a7e7e17,mov(6,128)});
                }
                loop.insert(loop.end(),{skip ? 0x4a141081u : 0xbefe0317u,
                    skip ? 0xbefe0317u : 0x4a141081u});
                if (link==Case::VoteDrainClobber32) loop.push_back(mov(10,128));
                loop.insert(loop.end(),{0xbe97037e,0x7d2c1308,0x8a167e16});
                loop.push_back(0xbf850000u|(65535u-UINT(loop.size())));
                const UINT count=UINT(loop.size());
                ps.insert(ps.end()-3,{0xbe94037e,0x7c2208f0,0xbf880000u|(count+8),
                    0xbe95037e,0x7c2208f0,0xbf880000u|(count+4),
                    0xbe96037e,mov(8,128),mov(9,130),0xbf820002});
                ps.insert(ps.end()-3,loop.begin(),loop.end());
                ps.insert(ps.end()-3,{0xbefe0315,0xbefe0314});
            }
            if (link==Case::PixelVccWord || link==Case::PixelVccStale || link==Case::PixelVccBallot) {
                // LO=3+4. HI=(LO|8)>>1. The two independent DWORDs
                // yield ((LO<<1)^HI)+1 = 10. Neither a stale ballot
                // nor a missing numeric source may supply those bits.
                ps.insert(ps.end()-3,{0x7d840c80,
                    link==Case::PixelVccBallot ? 0xbf800000u : 0x816a8483u,
                    0x886b886a,0x906b816b,0x8f6a816a,0x896a6b6a,0x8114816a,0xbf068a14,
                    link==Case::PixelVccStale ? 0xbf870001u : 0xbf850001u,mov(7,128)});
            }
            if (link==Case::SelectedVccWord || link==Case::EscapedVccWord) {
                // Alpha depends on the selected numeric word. After
                // EXECZ rejoins, bypass lanes cannot read that word.
                ps.insert(ps.end()-3,{mov(7,128),0xbe94047e,0x7da40c80,0xbf880003,
                    0x816af280,0x8116806a,mov(7,22),0xbefe0414});
                if (link==Case::EscapedVccWord) ps.insert(ps.end()-3,0x8116806a);
            }
            if (link==Case::PixelPrefix32 || link==Case::PixelPrefixMask32 || link==Case::PixelPrefix64) {
                // Add one in LO, then update the same VGPR in HI. In
                // Wave32 HI has no predecessors. Scale by 1/128 so UNORM
                // resolves each valid count to an exact even byte.
                ps.insert(ps.end()-3,{0xbe8a0381,0xd765000a,
                    link==Case::PixelPrefixMask32 ? 0x0001020au : 0x000102c1u,
                    0xd766000a,0x000214c1,0x7e0c0d0a,0x0e0c0cff,0x3c000000});
            }
            if (link==Case::PixelQuadPrefix64 || link==Case::PixelQuadEscape64) {
                // Add one, fork the low bit and the shifted prefix, then
                // extract bit one. A third observable bit escapes the quad.
                ps.insert(ps.end()-3,{0xd765000a,0x000100c1,0xbe8a0381,
                    0xd766000a,0x000214c1,0x4a14140a,0x36161481,0x2c141481,
                    link==Case::PixelQuadPrefix64 ? 0x36141481u : 0x36141483u,
                    0x34141481,0x4a14150b,0x7e0c0d0a,0x0e0c0cff,0x3c000000});
            }
            if (link==Case::PixelReloadMask64 || link==Case::PixelReloadStale64) {
                // Park alpha in lane 47. Reusing the low SGPR of a dead
                // comparison is valid, but the predicate itself is gone.
                ps.insert(ps.end()-3,{0xbe8a03f2,0xd7610015,0x00015e0a,
                    0xd4c2000a,0x00020c80,0xd760000a,0x00015f15,mov(7,10)});
                if (link==Case::PixelReloadStale64) ps.insert(ps.end()-3,{0xd5010007,0x002a0e80});
            }
            if (link==Case::PixelArmLane64 || link==Case::PixelArmEscape64) {
                // Lane 47 dominates both arms, lane 46 is local to the
                // scalar branch. Even a known SCC cannot lend its local
                // declaration to a read past the state intersection.
                ps.insert(ps.end()-3,{mov(7,128),0xbe8a03f2,0xd7610015,0x00015e0a,
                    0xbe8a0380,0xbf068080,0xbf840007,0xd760000a,0x00015f15,
                    0xd7610015,0x00015c0a,0xd760000c,0x00015d15,mov(7,12)});
                if (link==Case::PixelArmEscape64)
                    ps.insert(ps.end()-3,{0xd760000e,0x00015d15,mov(7,14)});
            }
            if (link==Case::PixelReleasedLane64) {
                // WRITELANE ignores the CMPX selection. After restoring
                // EXEC, s10 is free for a scalar reload on every pixel.
                ps.insert(ps.end()-3,{0xbe8c03f2,0xbe8a047e,0x7c2208f0,
                    0xd7610015,0x00015e0c,0xbefe040a,0xd760000a,0x00015f15,mov(7,10)});
            }
            if (link==Case::FirstParent32 || link==Case::FirstParent64 || link==Case::FirstBadModifier) {
                // The interpolated Y is strictly positive in every covered
                // lane. All possible winners therefore saturate blue after
                // adding one, irrespective of hardware raster lane order.
                if (link==Case::FirstParent32) ps.insert(ps.begin(),{0xbe8c037e,0xbefe097e});
                if (link==Case::FirstBadModifier) ps.insert(ps.end()-3,{0xd5820101,0x105});
                else ps.insert(ps.end()-3,0x7e020505);
                ps.insert(ps.end()-3,{mov(6,1),0x060c0cf2});
                if (link==Case::FirstParent32) ps.insert(ps.end()-3,0x877e0c7e);
            }
            if (link==Case::FirstQuad32 || link==Case::FirstCovered32 ||
                link==Case::FirstGuard32 || link==Case::FirstGuardWrong32) {
                // Select the right half. All selected lanes have bit 0
                // set after truncating 1.75*x. Reading the first host lane
                // without the EXEC predicate can select the left half.
                const bool quad=link==Case::FirstQuad32;
                if (quad) ps.insert(ps.begin(),{0xbe8c037e,0xbefe097e});
                ps.insert(ps.end()-3,{0x0e1408ff,0x3fe00000,0x7e140f0a,0x36141481,
                    0xbe94037e,0x7c2208f0,0xbf880002,0x7e02050a,0x7e0c0c01,0xbefe0314});
                // A scalar bypass can skip the entire EXECZ interval,
                // but cannot jump directly to its locally saved EXEC.
                if (link==Case::FirstGuard32 || link==Case::FirstGuardWrong32)
                    ps.insert(ps.end()-9,{0xbf068080,
                        link==Case::FirstGuard32 ? 0xbf840006u : 0xbf840005u});
                if (quad) ps.insert(ps.end()-3,0x877e0c7e);
            }
            if (reduce32) {
                // Every covered quad contains both row parities. The
                // selected right half contains complete quads, so its
                // inputs are 1 and 2 regardless of host lane order.
                // Save the outer EXEC in s20 and the selection in s2.
                const bool branch=link>=Case::ReduceBranch32 && link<=Case::ReduceBranchEscape;
                const bool bounded=link>=Case::ReduceBound32 && link<=Case::ReduceBoundClobber;
                const UINT op=link==Case::ReduceMax32 || bounded ? 0x28101000u :
                              (link==Case::ReduceOr32 || branch) ? 0x38101000u : 0x26101000u;
                const UINT neutral=op==0x26101000u && link!=Case::ReduceWrongNeutral ? 193u : 128u;
                std::vector<UINT> arm{
                    0xbe823dc1,0xd5010008,0x000a1400u|neutral, // v8 = s2 ? v10 : neutral
                    op|0xe9,0xde54c108,op|0xe9,0x93601208,
                    op|0xe9,link==Case::ReduceMissingLanes ? 0x93601208u : 0x00092408u,
                    op|0xfa,0xff094008,0xd7780009,0x02010108,op|0x109,
                    0xd7600001,0x00010108,link==Case::ReduceWrongRestore ? 0xbefe0314u : 0xbefe0302u,
                    // Avoid a 127.5 UNORM tie. The three integer answers
                    // must produce exact, distinct bytes in the same RTV.
                    0x7e0c0c01,0x0e0c0cff,0x3e400000};
                if (link==Case::ReduceEscapedVector) arm.push_back(mov(6,264));
                if (link==Case::ReduceMin32) {
                    // Local uniformity holds through an unrelated SALU
                    // write, even though the EXECZ bypass has no v11.
                    arm.resize(arm.size()-3);
                    arm.insert(arm.end(),{0xbf068101,0xbf840006,mov(11,1),0xbe8f0380,
                        0x7e08050b,0x7e0c0c04,0x0e0c0cff,0x3e400000});
                }
                if (bounded) {
                    // The selected maximum is two. A strict GT latch
                    // exits at three. A wider extraction or a replacement
                    // before the reduction loses the unsigned bound.
                    arm.insert(arm.begin(),{0x34141490,
                        link==Case::ReduceBoundWide ? 0x2c14148fu : 0x2c141490u});
                    if (link==Case::ReduceBoundClobber) arm.insert(arm.begin()+2,mov(10,193));
                    arm.resize(arm.size()-3);
                    arm.insert(arm.end(),{0xbf068080,0xbf840007,0xbe900380,
                        0x81108110,0xbf080110,0xbf84fffd,
                        0x7e0c0c10,0x0e0c0cff,0x3e400000});
                }
                if (link==Case::ReduceMax32) {
                    // Repeat twice with a fresh EXEC save on both trips.
                    const UINT length=UINT(arm.size())+3;
                    arm.insert(arm.begin(),0xbe900380);
                    arm.insert(arm.end(),{0x81108110,0xbf068210,0xbf840000u|(65536u-length)});
                }
                if (link==Case::ReduceOr32) {
                    // Intersect with the saved coverage after entering
                    // WQM. READLANE may overwrite the extra gate only
                    // after CNDMASK has selected the contributing lanes.
                    ps.insert(ps.begin(),{0xbe8c037e,0xbefe097e});
                    arm.insert(arm.begin()+1,0x8701020c);
                    arm[3]=0x00061480;
                }
                if (branch) {
                    // The first selected row contributes 1 or 2. Enter
                    // the first OR arm, then skip a second OR and the
                    // destructive color write only if the result was 3.
                    if (link==Case::ReduceBranchWqm) ps.insert(ps.begin(),{0xbe8c037e,0xbefe097e});
                    const auto body=arm;
                    const UINT span=UINT(body.size());
                    // A jump to MOV EXEC would restore an undefined s2.
                    // Read inside the selected scalar arm too. A zero
                    // result must destroy the blue channel here.
                    arm.insert(arm.end(),{0x7e06050a,0xbf068003,0xbf840001,mov(6,128)});
                    const UINT first=link==Case::ReduceBranchEscape ? span-4 : UINT(arm.size());
                    arm.insert(arm.begin(),{0x7e02050a,0xbf068001,0xbf850000u|first});
                    arm.insert(arm.end(),{0xbf068301,0xbf850000u|(span+1)});
                    arm.insert(arm.end(),body.begin(),body.end());
                    arm.push_back(mov(6,128));
                }
                ps.insert(ps.end()-3,{0x0e140aff,0x41000000,0x7e140f0a,0x36141481,0x4a141481,
                    0xbe94037e,0x7c2208f0,0xbf880000u|UINT(arm.size())});
                ps.insert(ps.end()-3,arm.begin(),arm.end());
                ps.insert(ps.end()-3,0xbefe0314);
                if (link==Case::ReduceOr32 || link==Case::ReduceBranchWqm) ps.insert(ps.end()-3,0x877e0c7e);
                if (link==Case::ReduceEscapedScalar) ps.insert(ps.end()-3,mov(6,1));
            }
            if (link>=Case::AlternateExit && link<=Case::AlternateUndefined) {
                // The first arm must execute its continuation (blue=0).
                // The second leaves blue=1 by jumping over both the last
                // write in its own arm and the first arm's continuation.
                ps.insert(ps.end()-3,{mov(22,242),0xbf068080,
                    link==Case::AlternateContinue ? 0xbf840002u : 0xbf850002u,
                    mov(22,242),0xbf820004,0xbf068080,0xbf850003,mov(22,128),0xbf820001,
                    mov(22,link==Case::AlternateUndefined ? 279 : 128),mov(6,278)});
            }
            if (link>=Case::AlternateEarly && link<=Case::AlternateMissing) {
                // Both callers jump backward into a continuation skipped
                // on entry. Only the first executes its initial MOV. The
                // second must define v22 itself before entering at +1.
                ps.insert(ps.end()-3,{0xbf820005,0xbf800000,mov(22,242),mov(6,278),
                    0xbf820005,0xbf800000,0xbf068080,
                    link==Case::AlternateEarly ? 0xbf85fffau : 0xbf84fffau,
                    mov(link==Case::AlternateMissing ? 23 : 22,128),0xbf82fff9});
            }
            if (link==Case::AlternateAfterExit || link==Case::AlternateAfterMissing) {
                // The same continuation can physically follow its exit.
                // The exit consumes v23, which the continuation takes from
                // the caller's v22 or the private first word.
                ps.insert(ps.end()-3,{0xbf068080,0xbf850004,
                    mov(link==Case::AlternateAfterMissing ? 23 : 22,128),0xbf820003,
                    mov(6,279),0xbf820003,mov(22,242),mov(23,278),0xbf82fffb});
            }
            if (link>=Case::AlternateBypass && link<=Case::AlternateEscape) {
                // The incoming zero forces VCCNZ. Its reset to one must
                // precede the common ELSE, which cannot use loaded s20.
                ps.insert(ps.end()-3,{mov(22,128),0xbf068080,
                    link==Case::AlternateLoaded ? 0xbf840002u : 0xbf850002u,
                    0xbe940380,mov(22,193),0x7d842cc1,mov(22,242),0x8aea6a7e,
                    0xbf870002,mov(6,20),0xbf820001,mov(6,link==Case::AlternateEscape ? 20 : 278)});
            }
            if (link>=Case::OuterLoopCounter && link<=Case::OuterLoopWrongRestore) {
                // Two outer scalar trips each select only the right half.
                // The inner loop adds 3/32 twice, up to the high byte of
                // s18. All lanes rejoin the outer loop using its own save.
                ps.insert(ps.end()-3,{0xbe980380,0xbe9203ff,0x02000000,
                    0xbf068080,0xbf84000d,0xbe94047e,0x7c2208f0,0xbf880009,
                    0xbf068080,0xbf840007,0x901a9812,0xbe900380,
                    link==Case::OuterLoopStalled ? 0x81108010u : 0x81108110u,
                    0x060c0cff,0x3dc00000,0xbf091a10,0xbf84fffb,
                    link==Case::OuterLoopWrongRestore ? 0xbefe0416u : 0xbefe0414u,
                    0x81188118,0xbf068218,0xbf84ffee});
            }
            if (link>=Case::SentinelLoad && link<=Case::SentinelEscape) {
                // Only the first edge defines s20. A zero sentinel on the
                // bypass forces VCCNZ even though MOV resets the tested
                // VGPR before the branch. Both edges export the reset.
                ps.insert(ps.end()-3,{mov(22,link==Case::SentinelBadBypass ? 193 : 128),
                    0xbf068080,link==Case::SentinelLoad ? 0xbf840002u : 0xbf850002u,
                    0xbe9403f2,mov(22,193),0x7d842cc1,mov(22,128),0x8aea6a7e,
                    0xbf870002,0xbf068014,mov(6,20),0x060c2d06});
                if (link==Case::SentinelEscape) ps.insert(ps.end()-3,mov(7,20));
            }
            if (link==Case::SentinelMoves || link==Case::SentinelStaleVote) {
                // The bypass must publish both new words. Blue = v22-v23
                // is one only if the old zero and one were both replaced.
                // A second CMP after replacing v22 with -1 instead makes
                // VCCNZ fall through to an undefined s20 on this edge.
                const bool stale=link==Case::SentinelStaleVote;
                ps.insert(ps.end()-3,{mov(22,128),mov(23,242),0xbf068080,0xbf850002,
                    0xbe9403f2,mov(22,193),0x7d842cc1,mov(22,stale ? 193 : 242),mov(23,128)});
                if (stale) ps.insert(ps.end()-3,0x7d842cc1);
                ps.insert(ps.end()-3,{0x8aea6a7e,0xbf870002,0xbf068014,mov(6,20),0x080c2f16});
            }
            if (link>=Case::SentinelNumericLoad && link<=Case::SentinelNumericFall) {
                // Both arms have numeric s18, only the loaded arm has s20.
                // OR with the inverse sentinel forces the bypass regardless
                // of SCC. AND permits a fallthrough and must be rejected.
                ps.insert(ps.end()-3,{0xbe9203f2,mov(22,128),0xbf068080,
                    link==Case::SentinelNumericLoad ? 0xbf840002u : 0xbf850002u,
                    0xbe9403f2,mov(22,193),0x7d842cc1,0xbf068012,0x858c807e,0x898ec16a,
                    link==Case::SentinelNumericFall ? 0x878c0e0cu : 0x888c0e0cu,
                    0x87ea0c7e,0xbf870003,0x8710ff14,0x3f800000,mov(6,16)});
            }
            if (link>=Case::InterleavedFirst && link<=Case::InterleavedUndefined) {
                // Both arms continue after the opposite arm's first
                // block. The first defines v23, the second must not
                // inherit it when the independent runs are reordered.
                ps.insert(ps.end()-3,{mov(22,242),0xbf068080,
                    link==Case::InterleavedFirst ? 0xbf840002u : 0xbf850002u,
                    mov(23,128),0xbf820004,0xbf068080,0xbf850004,mov(22,128),0xbf820002,
                    mov(22,279),0xbf820002,mov(24,link==Case::InterleavedUndefined ? 279 : 278),
                    mov(22,280),mov(6,278)});
            }
            if (link==Case::NestedScc || link==Case::NestedStale) {
                // Even when the outer branch has a known SCC, the
                // loop must establish its own condition on every trip.
                ps.insert(ps.end()-3,{0xbf068080,0xbf840007,mov(7,128),0xbe940380,
                    link==Case::NestedStale ? 0xbf800000u : 0x81148214u,
                    link==Case::NestedStale ? 0xbf800000u : 0xbf068814u,
                    0x060e0eff,0x3e800000,0xbf84fffb});
            }
            if (link==Case::StaleScc)
                ps.insert(ps.end()-3,{0xbf068080,0x060e0eff,0x3e800000,0xbf84fffd});
            if (link==Case::ArmInterpolation || link==Case::SplitInterpolation) {
                // A branch may refresh M0 and issue a complete pair. P2
                // cannot consume a P1 defined on just one incoming edge.
                ps.insert(ps.begin()+5,{0xbf068080,
                    link==Case::SplitInterpolation ? 0xbf840002u : 0xbf840003u,
                    0xbefc0308,0xc8141400,0xc8151401});
            }
            if (link==Case::LoopInterpolation || link==Case::LoopOverwrittenBary) {
                // Refresh M0 on every trip and interpolate green into
                // blue. A write to v1 after P2 poisons the next trip.
                ps.insert(ps.end()-3,{0xbf068080,0xbf840008,0xbe940380,
                    0xbefc0308,0xc8181400,0xc8191401,
                    link==Case::LoopOverwrittenBary ? mov(1,128) : 0xbf800000u,
                    0x81148214,0xbf068814,0xbf84fff9});
            }
            if (link==Case::MovedParameter || link==Case::ClobberedParameter ||
                link==Case::WrongParameter || link==Case::NumericParameter) {
                // Move the first system SGPR past an overwrite of the
                // original. Only the copy may now supply VINTRP's M0.
                ps[0]=0xbefc0302;
                ps.insert(ps.begin(),{link==Case::WrongParameter ? 0xbe820309u : 0xbe820308u,
                    link==Case::ClobberedParameter ? 0xbe820380u : 0xbe880380u});
                if (link==Case::NumericParameter) ps.insert(ps.begin()+2,mov(12,2));
            }
            if (link==Case::LaneParameter) {
                // The primitive-mask token survives a lane round trip.
                // Lanes 0..127 are not physical pixel lanes, so the
                // parked word can only be read back by the same lane.
                ps[0]=0xbefc0302;
                ps.insert(ps.begin(),{0xd7610010,0x00010008,0xbe880380,
                    0xd7600002,0x00010110});
            }
            if (position) {
                // Red still interpolates X. Green comes from position.y
                // (v3 after the center pair) divided by the viewport size.
                // Blue is the provoking vertex's Y, zero only for P0.
                ps={0xbefc0308,ps[1],ps[3],0x060808ff,0xbe800000,0xd5078004,0x208f4,
                    0x0e0a06ff,0x3e000000,link==Case::PixelPosition ? 0xc81a1402u : 0xc81a1401u,
                    mov(7,242),0xffffffff,0xffffffff,0xbf810000};
            }
            if (link==Case::MaskedInterpolation) {
                // Only pixels with red > 1/4 copy interpolated Y to blue.
                ps.insert(ps.end()-3,{0xbe8c047e,0x7c2208ff,0x3e800000,0xbf880003,
                    0xbefc0308,0xc8181400,0xc8191401,0xbefe040c});
            }
            if (link==Case::EscapedParameter) {
                // The scalar bypass reaches P1 without initializing M0.
                ps.insert(ps.begin(),{0xbf068080,0xbf850001});
            }
            if (link==Case::ColdPredicated || link==Case::ColdPredicatedWrong) {
                // The taken cold block after END tests Y, while the hot
                // path tests X. Both enter the same predicated blue write
                // or bypass it directly to the restore of s[10:11].
                ps.insert(ps.end()-3,{0xbf068080,0xbf850008,0xbe8a047e,0x7c2208f0,
                    0xbf880001,mov(6,242),0xbefe040a});
            }
            if (link==Case::CoverageDiamond || link==Case::CoverageMismatch) {
                // The same coverage must reach the export on both
                // edges, even when the scalar condition is constant.
                ps.insert(ps.begin(),{0xbe9a047e,0xbefe0a7e});
                ps.insert(ps.end()-3,{0xbf068080,0xbf840002,0x87fe1a7e,0xbf820002,
                    link==Case::CoverageMismatch ? 0xbf800000u : 0x87fe1a7eu,mov(6,128)});
            }
            if (link==Case::SplitDefinition || link==Case::MissingFirst || link==Case::MissingSecond) {
                // v10 has no prior value. Every covered lane must reach
                // exactly one definition before the shared blue export.
                ps.insert(ps.end()-3,{0xbe88047e,0x7c2208ff,0x3e800000,0xbf880001,
                    mov(link==Case::MissingFirst ? 11 : 10,242),0x8afe7e08,0xbf880001,
                    mov(link==Case::MissingSecond ? 11 : 10,128),0xbefe0408,mov(6,266)});
            }
            if (link==Case::ReleasedMask || link==Case::ReleasedMaskStale) {
                // The first split consumed s8:s9. A comparison in the
                // second split may reuse it, but cannot restore it.
                ps.insert(ps.end()-3,{0xbe88047e,0x7c220880,0xbefe0408,
                    0xbe8a047e,0x7c220af0,0xd4020008,0x00010080,
                    0xd5010006,0x0021e480,
                    link==Case::ReleasedMaskStale ? 0xbefe0408u : 0xbefe040au});
            }
            if (link==Case::SelectedMux || link==Case::SelectedMuxMissing) {
                // A uniform comparison chooses one for all selected
                // pixels. The explicit predicate must actually exist.
                ps.insert(ps.end()-3,{0xbe88047e,0x7c2208ff,0x3e800000,0xbf880006,
                    0xd4020010,0x00010080,0xd5010014,
                    link==Case::SelectedMuxMissing ? 0x0049e480u : 0x0041e480u,
                    0x7e020514,mov(6,1),0xbefe0408});
            }
            if (link==Case::SelectedCompare || link==Case::SelectedOverwrite) {
                // Compare the top byte of interpolated green against s2.
                // SDWA writes its result to s[2:3] after reading s2=0.
                // The negative case targets the saved EXEC instead.
                // BFM(31,0) + 0x80000000 + that bit carries iff it
                // was set. VOP3B reads s[2:3], then compact ADDC
                // consumes and replaces VCC while overwriting v10.
                ps.insert(ps.end()-3,{0xbe88047e,0x7c2208ff,0x3e800000,0xbf88000b,
                    0xbe820380,0x7d8804f9,link==Case::SelectedOverwrite ? 0x86038805u : 0x86038205u,
                    0x9204809f,mov(10,255),0x80000000,0xd5286a0b,0x000a1404,0x50141404,
                    0xd5010006,0x01a9e480,0xbefe0408});
            }
            if (link==Case::InlineCompare || link==Case::InlineClobber || link==Case::InlineMaskClobber) {
                // Both arms run without EXECZ. Compare the high byte of
                // green with zero, first for GT and then for EQ.
                // Each SDWA reads s2 before replacing the pair s[2:3].
                // With no EXECZ, -1 + 0 + the compare carries exactly
                // on its true lanes. Intersect both masks before CNDMASK.
                // Neither the mask ALU nor the carry can target saved EXEC.
                ps.insert(ps.end()-3,{0xbe88047e,0x7c2208ff,0x3e800000,
                    0xbe820380,0x7d8804f9,0x86038205,mov(10,128),0xd5286a0a,0x000a14c1,
                    link==Case::InlineMaskClobber ? 0x87886a02u : 0x87826a02u,
                    0xd5010006,0x0009e480,0x8afe7e08,0xbf800000,0xbf8cc07f,0xbe820380,0x7d8404f9,0x86038205,
                    mov(10,128),link==Case::InlineClobber ? 0xd528080au : 0xd5286a0au,
                    0x000a14c1,0xd5010006,0x01a9e480,0xbefe0408});
            }
            if (link==Case::SdwaVote || link==Case::SdwaVarying) {
                // SDWA selects inline zero and a VGPR. A constant blue
                // allows both votes, interpolated red cannot certify VCC.
                // An independent s[18:19] comparison must also survive.
                ps.insert(ps.end()-3,{0xd4020012,0x00010080,
                    link==Case::SdwaVote ? 0x7d840cf9u : 0x7d8408f9u,0x06860080,
                    0xbf870001,mov(7,128),0x87ea127e,0xbf870001,mov(7,128)});
            }
            if (link==Case::QuadCoverage || link==Case::QuadCoverageClobbered) {
                // A half-target triangle leaves real helper lanes beyond
                // its diagonal. Exchange the initial helper bit across X
                // while in WQM, then export only the original coverage.
                vs[6]=fma(1,242,243);
                vs[8]=fma(0,243,242);
                ps.insert(ps.begin(),{0xbe8c047e,0xbefe0a7e});
                ps.insert(ps.end()-3,{link==Case::QuadCoverage ? 0xbf800000u : 0xbe8d0380u,
                    0x8a800c7e,0xd5010006,0x0001e480,mov(6,250),0xff0cb106,
                    mov(4,242),mov(5,128),0x87fe0c7e});
            }
            if (link==Case::QuadSum || link==Case::QuadOneAxis) {
                // X then Y sums green across a whole quad. Testing that
                // sum keeps all four corners together, including a fresh
                // source inside the scalar arm. X twice only agrees per row.
                ps.insert(ps.begin(),{0xbe9e047e,0xbefe0a7e});
                ps.insert(ps.end()-3,{0xbe8a047e,mov(20,250),0xff0cb105,0x06280b14,
                    mov(21,250),link==Case::QuadSum ? 0xff0c4e14u : 0xff0cb114u,0x062a2915,
                    0xbf8cc07f,0x7c222a80,0xbf880005,0xbf068080,0xbf840003,mov(22,261),
                    mov(6,250),0xff0c0016,0xbefe040a,0x87fe1e7e});
            }
            if (link==Case::QuadArmFetch || link==Case::QuadArmMasked || link==Case::QuadArmLate) {
                // Column three reads the inactive top-left corner only
                // with FI. A word defined after CMPX cannot supply it.
                const bool late=link==Case::QuadArmLate;
                ps.insert(ps.begin(),{0xbe9e047e,0xbefe0a7e});
                ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0xbf880005,
                    0xbf068080,0xbf840003,late ? mov(20,261) : 0xbf800000u,mov(6,250),
                    late ? 0xff0c0014u : link==Case::QuadArmFetch ? 0xff0c0005u : 0xff080005u,
                    0xbefe040a,0x87fe1e7e});
            }
            if (link==Case::QuadArm || link==Case::QuadArmBypass || link==Case::QuadArmMissingWait) {
                // The scalar arm executes only on columns 3..7. Column
                // three has no participating top-left source and must
                // receive zero; columns 4..7 receive green from that
                // corner. On the bypass no destination may be written.
                ps.insert(ps.begin(),{0xbe9e047e,0xbefe0a7e});
                ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0xbf880005,
                    link==Case::QuadArmBypass ? 0xbf068180u : 0xbf068080u,0xbf840003,
                    0xd8d48000,0x06000005,
                    link==Case::QuadArmMissingWait ? 0xbf8cc17fu : 0xbf8cc07fu,0xbefe040a,0x87fe1e7e});
            }
            if (link==Case::Quad || link==Case::QuadRows || link==Case::MissingQuadWait) {
                // Only red > .25 participates. The first selected column
                // has an inactive lane 0 in its quad. All other selected
                // pixels copy the top-left green value to the blue channel.
                ps.insert(ps.end()-3,{0xbe88047e,0xbefe0a7e,0xbe8a047e,
                    0x7c2208ff,0x3e800000,0xbf880003,
                    // Row broadcast reads the left corner on each row.
                    link==Case::QuadRows ? 0xd8d480a0u : 0xd8d48000u,0x06000005,
                    link==Case::MissingQuadWait ? 0xbf8cc17fu : 0xbf8cc07fu,0xbefe040a,0x87fe087e});
            }
            if (reenter) {
                // Column 3 loses coverage, but still supplies red to
                // column 2 during WQM. Restore live coverage before EXP.
                const bool wide=!kill32;
                const UINT restore=wide ? 0x87fe0c7eu : 0x877e0c7eu;
                ps.insert(ps.begin(),{wide ? 0xbe8c047eu : 0xbe8c037eu,
                                      wide ? 0xbefe0a7eu : 0xbefe097eu});
                // Raster inputs exist for helpers. A guest write to
                // position.x before WQM destroys that proof.
                if (link==Case::UnprovenHelpers) ps.insert(ps.begin(),mov(2,128));
                const auto start=ps.size()-3;
                ps.insert(ps.end()-3,{wide ? 0xbe8a047eu : 0xbe8a037eu,0x7c2208ff,0x3e800000,
                    wide ? 0x8a8c7e0cu : 0x8a0c7e0cu,0xbf84001d,
                    wide ? 0xbe880a0cu : 0xbe88090cu,wide ? 0x87fe080au : 0x877e080au,
                    // The remaining whole quads derive alpha from a
                    // uniform VGPR. The interpolated Y is not uniform.
                    // Any elected Y is positive. Y+1 saturates alpha
                    // independently of the rasterizer's lane order.
                    mov(20,242),link==Case::LiveQuadVarying ? 0x7e1c0505u : 0x7e1c0514u,
                    link==Case::LiveQuadVarying ? 0x060e280eu : mov(7,14),
                    // CSELECT must preserve the scalar condition and
                    // the null destination must not overwrite a mask.
                    0xbf068080,0x850e8081,0xbefd0380,0xbf06810e,0xbf84000f,
                    // A second conditional exclusion restores the same
                    // live quad. Its empty edge shares the first EXP_NULL.
                    0x7c020af4,wide ? 0xbe8a246au : 0xbe8a3c6au,
                    wide ? 0x8a8c7e0cu : 0x8a0c7e0cu,0xbf84000f,
                    wide ? 0xbe880a0cu : 0xbe88090cu,wide ? 0x87fe087eu : 0x877e087eu,
                    wide ? 0xbe880a0cu : 0xbe88090cu,wide ? 0x87fe080au : 0x877e080au,
                    // Uniform VCC must be qualified by the current EXEC.
                    0xd402006a,0x00010080,wide ? 0x87ea6a7eu : 0x876a6a7eu,0xbf860003,
                    0xd8d480b1,0x06000004,0xbf8cc07f,
                    link==Case::QuadBeforeCoverage ? 0xbf800000u : restore});
                if (liveMask) {
                    // An inverted predicate supplies blue on the lower
                    // half. It cannot replace the live coverage pair.
                    ps[start+4]+=8;
                    ps[start+14]+=8;
                    ps[start+18]+=8;
                    ps.insert(ps.end()-4,{0xbe8e047e,0x7c220af0,0xd4020010,0x00010080,
                        link==Case::LiveMaskClobber ? 0x898cc110u : 0x8990c110u,
                        0xd5010006,0x004100f2,0xbefe040e});
                }
                if (liveChild) {
                    // The child selects positive red inside the lower
                    // half of the live quads. Only column 2 survives
                    // both tests. Neither save may stand in for the other.
                    ps[start+4]+=7;
                    ps[start+14]+=7;
                    ps[start+18]+=7;
                    ps.insert(ps.end()-4,{0xbe8e047e,0x7c220af0,0xbe90047e,0x7c220880,
                        mov(6,242),link==Case::LiveChildStale ? 0xbefe0412u : 0xbefe0410u,0xbefe040e});
                }
                if (liveCoverage) {
                    // Both scalar paths leave WQM and must initialize
                    // alpha. The first also predicates MOV/FMAC/MOV
                    // on Y without EXECZ before restoring its live mask.
                    ps.erase(ps.begin()+start+7,ps.end()-3);
                    ps.insert(ps.end()-3,{mov(20,242),0xbf068080,0xbf840014,
                        restore,mov(22,242),0xbe8e047e,0x7c220af0,mov(23,262),0x562e28f2,mov(6,279),
                        // Both compact and extended compares use the same
                        // selected EXEC. Check the FMAC result before MOV.
                        0x7d840cf2,0xd4020010,0x00010080,0x87906a10,
                        // (-1u + 1u) wraps to zero with carry. ADDC
                        // must consume the old VCC and produce one on
                        // the selected lanes before blue can be written.
                        link==Case::LiveCarryClobber ? 0xd70f0e18u : 0xd70f6a18u,0x000102c1,
                        0x50303080,0x7d843081,0x87906a10,0xd5010006,0x0041e480,
                        link==Case::LiveCoverageEscape ? 0xbefe040au : 0xbefe040eu,0xbf820002,
                        link==Case::LiveCoverageBypass ? 0xbf800000u : restore,
                        mov(link==Case::LiveCoverageUnknown ? 23 : 22,242),mov(7,278)});
                    ps[start+4]=0xbf840000u|UINT(ps.size()-start-5);
                }
                if (killSibling) {
                    // Split the live quads by green. The lower half
                    // drops positive red and the opposing arm drops all
                    // its rows. Only x=0..1, y=4..7 can reach the export.
                    // Each local restore must use s14, and the sibling
                    // must intersect the complement with coverage s12.
                    ps.erase(ps.begin()+start+7,ps.end()-3);
                    ps[start+4]=0xbf84001e;
                    ps.insert(ps.end()-3,{0x7c020af0,0xbe8a246a,0xbf880008,
                        0xbe8e047e,0x7c220880,0x8a8c7e0c,0xbf840015,
                        0xbe900a0c,0x87fe107e,0xbe900a0c,
                        link==Case::KillWrongSubset ? 0x87fe100au : 0x87fe100eu,
                        0x8afe7e0a,link==Case::KillWrongCoverage ? 0x87fe0a7eu : restore,
                        0xbf880008,0xbe8e047e,0x7c280af0,0x8a8c7e0c,0xbf84000a,
                        0xbe900a0c,0x87fe107e,0xbe900a0c,0x87fe100e,
                        0xbe900a0c,0x87fe100a,restore});
                }
                if (link==Case::CrossArmLoop32) {
                    // The external guard enters the loop body ahead
                    // of its header copy. Duplication must give that
                    // entry its own header copy and retarget the
                    // latch back edge to it.
                    ps.insert(ps.begin()+start+9,{mov(19,128),0x7e3c0514,0xbe9e031e,
                        0xd760000e,0x00003d14,0xbf061e80,0xbf850003,0xbf850004,0xbf820003,
                        0x4a262681,0x7d822682,0xbf86fffd});
                    ps[start+4]+=12;
                }
                if (link==Case::CrossArmFree32) {
                    // Two scalar guards enter the shared alpha move
                    // from different offsets while the fallthrough
                    // unconditional branch joins it directly. The
                    // scalar move first clears any lane-fact interval
                    // so the READLANE uses the general path.
                    ps.insert(ps.begin()+start+9,{0x7e3c0514,0xbe9e031e,
                        0xd760000e,0x00003d14,0xbf061e80,0xbf850002,0xbf850001,0xbf820000});
                    ps[start+4]+=8;
                }
                if (link==Case::DynamicLaneLive) {
                    // A scalar move clears any lane-fact interval, so
                    // the dynamic READLANE must enter through the
                    // whole-quad general path on its own. Lane 30 is
                    // an ordinary Data index into uniform v20.
                    ps.insert(ps.begin()+start+9,{0x7e3c0514,0xbe9e031e,
                        0xd760000e,0x00003d14});
                    ps[start+4]+=4;
                }
                if (link==Case::LiveSpill || link==Case::LiveSpillWrongLane) {
                    // Save the uniform alpha in guest lane 47 and clobber
                    // its SGPR. Only the original lane can supply it.
                    ps.insert(ps.begin()+start+9,{0xd7610015,0x00015e0e,0xbe8e0380,
                        0xd760000e,link==Case::LiveSpill ? 0x00015f15u : 0x00015d15u});
                    ps[start+4]+=5;
                }
                if (link==Case::LiveBallot32) {
                    // Column 3 lost coverage but still runs under WQM.
                    // Only it votes true, enabling column 2 to read its
                    // red value. A per-lane VCC test loses that result.
                    ps[start+23]=0x7c0208ff;
                    ps[start+24]=0x3e800000;
                }
                if (link==Case::DppLiveVote || link==Case::DppLiveVarying) {
                    // Exchange v20 in place and vote on the comparison
                    // directly. Interpolated green cannot establish the
                    // wave-wide agreement of the uniform alpha source.
                    ps[start+23]=mov(20,250);
                    ps[start+24]=link==Case::DppLiveVote ? 0xff0cb114u : 0xff0cb105u;
                    ps[start+25]=0x7d8428f2; // V_CMP_EQ_U32 VCC, 1.0, v20
                }
                if (link==Case::DppQuad || link==Case::DppPartialBank) {
                    // DPP exchanges adjacent red values without LGKM. A
                    // partial bank mask would preserve some old destinations.
                    ps[start+27]=mov(6,250);
                    ps[start+28]=link==Case::DppQuad ? 0xff0cb104u : 0xfe0cb104u;
                    ps[start+29]=0x8a800c7e; // temporary EXEC & ~survivors
                    // A scalar select of current EXEC agrees on all live
                    // quad lanes. CNDMASK may use that proof for a VCC vote.
                    ps.insert(ps.begin()+start+23,{0xbf068080,0x8592807e,0xd5010016,0x0049e480,
                        0x7d842cf2,0x87ea6a7e,0xbf870001,mov(7,128)});
                    ps[start+4]+=8;
                    ps[start+14]+=8;
                    ps[start+18]+=8;
                }
                if (liveSplit) {
                    // Split the live quads by Y. Only the lower half turns
                    // blue; the other arm must retain the swizzled red.
                    // A mask saved before the second kill is stale.
                    const bool stale=link==Case::LiveStaleParent;
                    const UINT save=wide ? 0xbe90047eu : 0xbe90037eu;
                    if (stale) ps[start+12]=save;
                    const bool voteAgain=link==Case::LiveSplit64 || link==Case::LiveChangedVote;
                    const bool changed=link==Case::LiveChangedVote;
                    const UINT extra=7+(voteAgain ? 5u : 0u)+(changed ? 2u : 0u);
                    ps[start+4]+=extra;
                    ps[start+18]+=extra;
                    // The all-true parent vote survives both partitions
                    // only when neither arm has overwritten s[18:19].
                    if (voteAgain) ps.insert(ps.end()-4,{0xd4020012,0x00010080});
                    ps.insert(ps.end()-4,{stale ? 0xbf800000u : save,0x7c220af0,
                        mov(22,242),wide ? 0x8afe7e10u : 0x8a7e7e10u,
                        mov(link==Case::LiveMissingWord ? 23 : 22,262),
                        wide ? 0xbefe0410u : 0xbefe0310u,mov(6,278)});
                    if (changed) ps.insert(ps.end()-8,{0xd4020012,0x00020a80});
                    if (voteAgain) ps.insert(ps.end()-4,{0x87ea127e,0xbf870001,mov(6,128)});
                }
                if (link>=Case::LiveTailSkip && link<=Case::LiveTailMissing) {
                    // S_BRANCH and ELSE share the last MOV, while the
                    // inner guard skips it. EXP_NULL lies between arms.
                    // Each arm must supply its own v23 to the shared MOV.
                    ps.erase(ps.begin()+start+7,ps.end()-3);
                    ps[start+4]=0xbf840009;
                    ps.insert(ps.end()-3,{mov(22,128),0xbf068080,0xbf840009,
                        0xbf068080,link==Case::LiveTailSkip ? 0xbf850009u : 0xbf840009u,
                        mov(link==Case::LiveTailMissing ? 24 : 23,242),0xbf820006,
                        restore,0xbefe040c,0xf8001890,0u,0xbf810000,
                        mov(23,128),mov(22,279),mov(6,278),restore});
                } else if (liveExit) {
                    // A scalar guard in the first arm jumps across a
                    // sibling containing the empty-wave terminal. It
                    // reaches either the shared export path directly or
                    // a private blue definition just before that path.
                    const bool shared=link==Case::LiveSharedExit;
                    const UINT extra=shared ? 0u : 1u;
                    ps.erase(ps.begin()+start+7,ps.end()-3);
                    ps[start+4]=0xbf84000d;
                    ps.insert(ps.end()-3,{mov(22,shared ? 242 : 128),0xbf068080,0xbf840004,
                        0xbf068080,link==Case::LivePrivateBypass ? 0xbf84000du : 0xbf85000du,
                        mov(22,128),0xbf82000bu+extra,
                        0xbf068080,0xbf840007,mov(22,128),0xbf820007u+extra,
                        restore,0xbefe040c,0xf8001890,0u,0xbf810000,
                        mov(22,128),0xbf820000u+extra});
                    if (!shared) ps.insert(ps.end()-3,mov(22,link==Case::LivePrivateUndefined ? 279 : 242));
                    ps.insert(ps.end()-3,{mov(6,278),restore});
                } else if (liveBranch) {
                    // Both empty edges land on the single null block
                    // between IF and ELSE. Live lanes must jump over it.
                    ps[start+4]=0xbf84001a;
                    ps[start+18]=0xbf84000c;
                    ps[start+14]=0xbf840016;
                    ps[start+26]=(link==Case::LiveElse || link==Case::LiveCross) ? 0xbf870009 : 0xbf860009;
                    ps[start+30]=link==Case::LiveEscapesArm ? 0xbf820007 : 0xbf820006;
                    ps.insert(ps.end()-3,{restore,link==Case::LiveBadMask ? 0xbefe040au : 0xbefe040cu,
                        0xf8001890,link==Case::LiveBadNull ? 1u : 0u,0xbf810000,mov(6,242),restore});
                    if (link==Case::LiveCross) {
                        // The surviving arm starts after EXP_NULL. A
                        // crossing SCC bypass and the color arm
                        // must reconverge before coverage is restored.
                        ps[start+14]+=6;
                        ps[start+30]+=6;
                        ps.insert(ps.end()-5,{0xbf068080,0xbf840004,0xbf068080,0xbf840003});
                        ps.insert(ps.end()-4,{0xbf820001,mov(6,128)});
                    }
                    if (liveTop) {
                        // The empty wave has already returned. Skip INC
                        // on entry, then add one eighth of blue twice.
                        // An END inside the update cannot be rotated.
                        ps.insert(ps.end()-3,{mov(6,128),0xbe940380,0xbf820001,
                            link==Case::LiveTopEnd ? 0xbf810000u : 0x81148114u,
                            0xbf068214,0xbf850003,0x060c0cff,0x3e000000,0xbf82fffa});
                    }
                } else ps.insert(ps.end(),{restore,wide ? 0xbefe040cu : 0xbefe030cu,0xf8001890,0u,0xbf810000});
            }
            if (kill) {
                // Subtract selected lanes from the original coverage. The
                // scalar empty edge terminates without any live exports.
                const bool wide=!kill32;
                const bool nested=link==Case::SecondDiscard64;
                ps.insert(ps.end()-3,{wide ? 0xbe88047eu : 0xbe88037eu,
                    wide ? 0xbe8a047eu : 0xbe8a037eu,0x7c2208ff,0x3e800000,
                    wide ? 0x8a887e08u : 0x8a087e08u,
                    nested ? 0xbf840015u : secondKill ? 0xbf84000du : vote ? 0xbf84000fu : 0xbf840004u,
                    nested ? 0x87fe087eu : wide ? 0x87fe080au : 0x877e080au});
                if (survivorLiteral) {
                    // Reuse the old low word after narrowing to survivors.
                    // Only the separate empty-wave edge still owns s8:s9.
                    // SurvivorAdd then adds to the retired pair; the
                    // live EXEC copy can still reconstruct coverage.
                    ps[ps.size()-5]+=link==Case::SurvivorAdd ? 5 : 4;
                    if (link==Case::SurvivorAdd) {
                        ps.insert(ps.end()-3,{0xbe8803ff,0x3f800000,0x80088008,mov(6,8),0xbf800000u});
                    } else {
                        ps.insert(ps.end()-3,{0xbe8803ff,0x3f800000,mov(6,8),
                            link==Case::SurvivorStale ? 0xbefe0408u : 0xbf800000u});
                    }
                }
                if (vote) {
                    // For the bottom half, a uniform v11 chooses blue
                    // or discard. The upper half must keep the gradient.
                    ps.insert(ps.begin(),mov(11,link==Case::VoteRemove ? 128 : 242));
                    ps.insert(ps.end()-3,{0x7c020af0,wide ? 0xbe8a246au : 0xbe8a3c6au,0xbf880007,
                        link==Case::VoteVarying ? 0x7c0a0a80u : 0x7c0a1680u,
                        link==Case::VoteOutside ? 0x89eac16au : wide ? 0x87ea6a7eu : 0x876a6a7eu,
                        0xbf870003,wide ? 0x8a887e08u : 0x8a087e08u,0xbf840006,
                        wide ? 0x87fe087eu : 0x877e087eu,mov(6,242),
                        wide ? 0x87fe080au : 0x877e080au});
                }
                if (nested) {
                    // EXEC intersects the just-excluded lanes. A write
                    // to red under that empty mask must have no effect.
                    // Save a subset of the remaining lanes, then kill
                    // the entire subset via a positive-green compare.
                    ps.insert(ps.begin(),0xbe8c0308);
                    ps.insert(ps.end()-3,{mov(4,128),0x8afe7e0a,0x87fe087e,0xbf88000c,
                        0xbefc030c,0xc8141400,0xc8151401,0x7c020af0,0xbe8a246a,
                        0xbe8e047e,0x7c220a80,0xbf8cc07f,0x8a887e08,0xbf840006,
                        0x87fe080e,mov(6,242),0x87fe080a});
                } else if (secondKill) {
                    // Re-interpolate Y under the first live mask and
                    // exclude the bottom half. Both exits share EXP_NULL.
                    ps.insert(ps.begin(),0xbe8c0308);
                    ps.insert(ps.end()-3,{link==Case::LostSurvivors ? 0xbe880380u : 0xbefc030cu,
                        0xc8141400,0xc8151401,0x7c020af0,wide ? 0xbe8a246au : 0xbe8a3c6au,
                        wide ? 0x8a887e08u : 0x8a087e08u,
                        link==Case::BadDiscardTarget ? 0xbf840006u : 0xbf840005u,
                        wide ? 0x87fe080au : 0x877e080au,mov(6,128)});
                }
                ps.insert(ps.end(),{wide ? 0xbefe0408u : 0xbefe0308u,
                    link==Case::InvalidEmptyPath ? 0xf800180fu : 0xf8001890u,0u,0xbf810000});
            }
        }
    }
    const bool sample=!vertex && UsesPixelSampler(link);
    const bool nested=sample && UsesNestedTexture(link);
    if (sample) {
        // Capture root word 1, overwrite the adjacent word with the high
        // half of the SRV table and scale the index to a sampler offset.
        ps={0xbe8f030a,0xbe890380,0xbe8c030b,0xbe8d0380,0xf40c0004,0xfa000000,
            link==Case::MisalignedSampler ? 0x8f0e830fu : 0x8f0e840fu,0xf4080406,0x1c000000,
            mov(0,255),0x3fa00000,mov(1,240),0xbf8cc07f,0xf0800f08,0x00800400,
            0xbf8c3f70,0xffffffff,0xffffffff,0xbf810000};
        if (nested) ps.insert(ps.begin(),{0xbea8047e,0xbefe0a7e,mov(3,257),0xbe96030c,0xbe970380});
        if (UsesDualSampler(link)) {
            // The two independent EXECNZ loops index the sampler by
            // row and the SRV by v12. Clamp returns green on rows 0..3,
            // wrap returns red below. The first sample still tests both
            // root-selected samplers on the two separate draws.
            // SMEM captures its byte offset at issue. Reuse s20 either
            // for the other key or for EXEC, never a live sampler word.
            const bool lateResource=link==Case::DualResourceLate;
            const bool resourceFirst=link==Case::DualResourceFirst || lateResource;
            const bool recycle=link==Case::DualReusedKey || link==Case::DualClobberedSampler;
            const bool early=link==Case::DualResourceFirst || recycle || link==Case::DualSamplerEarly;
            const UINT mask=recycle ? (link==Case::DualReusedKey ? 20u : 16u) : 36u;
            const UINT inner=recycle ? 36u : early ? 20u : 21u;
            ps.insert(ps.end()-3,{mov(13,256),mov(14,257),mov(12,128),
                0x7c0206ff,0x40800000,mov(11,129),0x02161680,
                link==Case::DualUnaligned ? 0x34161683u : 0x34161684u,
                0xbf068080,0xbf840017,0xbea0047e,0xbea2047e,
                resourceFirst ? 0x7e28050cu : 0x7e28050bu,resourceFirst ? 0x7da41814u : 0x7da41614u});
            if (early) ps.insert(ps.end()-3,{resourceFirst ? 0xf40c060bu : 0xf4080406u,0x28000000});
            ps.insert(ps.end()-3,{0xbe80047eu|(mask<<16),0xbea6047e,
                (resourceFirst ? 0x7e00050bu : 0x7e00050cu)|(inner<<17),
                (resourceFirst ? 0x7da41600u : 0x7da41800u)|inner});
            if (!early) ps.insert(ps.end()-3,{0xf4080406,lateResource ? inner<<25 : 0x28000000u});
            ps.insert(ps.end()-3,{resourceFirst && early ? 0xf4080406u : 0xf40c060bu,
                lateResource ? 0x28000000u : inner<<25,
                0xbf8cc07f,0xf0800208,0x0086060d,0xbea63a26,
                early ? 0xbf89fff7u : 0xbf89fff5u,0xbf800000,
                0xbefe0400u|(link==Case::DualWrongRestore ? 32u : mask),
                early ? 0xbea03a20u : 0xbea23a22u,0xbf89ffed,
                early ? 0xbefe0422u : 0xbefe0420u,0xbf8c3f70,0x87fe287e});
        } else if (nested) {
            // Retain position.y before the ordinary sample replaces v1.
            // Nested EXECZ normally limits the second sample to rows
            // 1..6. v13 must exist before the first partial selection.
            const bool flat=UsesFlatGradient(link);
            const bool extendedHalf=UsesExtendedFlatHalf(link);
            const bool halfFlat=extendedHalf || link==Case::FlatHalf || link==Case::FlatHalfClobbered ||
                                link==Case::FlatHalfWhole || link==Case::FlatHalfSave;
            const bool shared=link==Case::SharedQuadGradient || link==Case::SharedPartialGradient;
            const bool voteNsa=link==Case::NestedVoteNsa || link==Case::NestedVaryingNsa;
            const bool outer=link==Case::NestedUniformOuter || link==Case::NestedOuterOverwrite || shared || voteNsa;
            const bool late=link==Case::NestedMissingGradient || flat || outer;
            if (link>=Case::NestedDimensions && link<=Case::NestedDimensionsBits) {
                // A separate partition reads the 8x8 extent from s[25:26].
                // Alpha requires both decremented fields, including the
                // two low width bits. Shifting by 29 would expose an
                // address bit instead. Neither a pending tuple nor a
                // destination aliasing the loop key is safe to collapse.
                ps.insert(ps.end()-3,{mov(11,128),0xbea4047e,0xbea6047e,
                    0x7e24050b,0x7da41612,0xf40c060b,0x24000000,
                    link==Case::NestedDimensionsPending ? 0xbf800000u : 0xbf8cc07fu,
                    link==Case::NestedDimensionsKey ? 0xd54e000bu : 0xd54e000fu,
                    link==Case::NestedDimensionsBits ? 0x0274321au : 0x0278321au,
                    0xbea63a26,0xbf89fff7,0xbefe0424,
                    link==Case::NestedDimensionsKey ? 0x7d8416ffu : 0x7d841effu,0x00070007,
                    0xd5010007,0x01a9e480});
            }
            if (outer) {
                // 1 < 2 keeps every corner until the inner y < 7 test.
                // Replacing 2 by position.y leaves row zero without v13.
                ps.insert(ps.end()-3,mov(12,244));
                if (link==Case::NestedOuterOverwrite || link==Case::NestedVaryingNsa)
                    ps.insert(ps.end()-3,mov(12,259));
                if (voteNsa) {
                    // MED3 clamps the positive float bits as integers.
                    // Its third input determines whether the subsequent
                    // SAVEEXEC keeps all four corners, even though it
                    // aliases the destination.
                    ps.insert(ps.end()-3,{0xbe9403ff,0x7fffffff,0xd558000c,0x04302880});
                }
            }
            if (flat) {
                // P0.x is zero for this triangle. Read the primitive mask
                // before s13 becomes the high word of the sampler heap.
                ps.insert(ps.begin()+2,{0xbefc030d,0xc8320802});
                if (halfFlat) {
                    // v15 keeps a varying position in its high half.
                    // Only v15.lo is a converted copy of flat P0.x.
                    ps.insert(ps.end()-3,{mov(15,259),0x7e1e150cu});
                    if (link==Case::FlatHalfClobbered) ps.insert(ps.end()-3,mov(15,259));
                } else if (UsesFlatCarry(link)) {
                    // P0.x.byte3 is zero. popcount((1ull << n) - 1)
                    // must equal n for shifts on both sides of bit 32.
                    // The low add carries only on the n=1 draw. The
                    // high source, carry mask and retained words each
                    // need an independent quad proof.
                    const bool live=link==Case::FlatCarryLive;
                    ps.insert(ps.end()-3,{mov(15,193),mov(16,193),mov(18,129),
                        mov(19,link==Case::FlatCarryHigh ? 259 : 128),
                        live ? 0xbe9403a1u : 0xbe940381u,0xbe9e047e,0x7da41880,
                        0x4a1e18f9,0x03860614,0xd6ff000f,live ? 0x0001030fu : 0x0002250fu,
                        0xd70f6a0f,0x0001830f});
                    if (link==Case::FlatCarryClobber) ps.insert(ps.end()-3,0x7c0206f2);
                    // The clamp sample at U=0 returns green=0. A
                    // nonzero error changes the following EXEC and
                    // loses blue in the nested readback. Only the
                    // scalar bypass can retain the old v17.
                    ps.insert(ps.end()-3,{0x502020c1,0xbefe041e,
                        0xd764000f,0x0001010f,0xd764000f,0x00021f10,
                        0x4e1e1e14,0x7e1e0d0f});
                    // Adding a varying offset to a flat index destroys
                    // agreement even when V_ADD_F32 aliases that index.
                    if (link==Case::FlatCarryUv) ps.insert(ps.end()-3,0x061e070f);
                    ps.insert(ps.end()-3,{0xf4080606,0xfa000000,0xbf8cc07f,
                        mov(17,link==Case::FlatCarryBypass ? 259 : 242),
                        0xbf068080,0xbf840004,0xf080020a,0x00c0110f,1u,0xbf8c3f70});
                } else if (UsesFlatSdwa(link)) {
                    // In the P0.x==0 arm compute v15 = (1024 + P0.x.byte3).byte1 - 4.
                    // The result must be zero for the nested sample. Each
                    // source bank independently swaps between scalar and
                    // vector. Position.y on either side loses quad agreement.
                    ps.insert(ps.end()-3,{mov(15,129),0xbe9403ff,1024,0xbe950384,
                        0xbe9e047e,0x7da41880,0xbf880004,
                        link==Case::FlatSdwaRight ? 0x4a1e06f9u : 0x4a1e18f9u,0x03860614,
                        0x4c1e2af9,link==Case::FlatSdwaLeft ? 0x86010603u :
                                    link==Case::FlatSdwaPartial ? 0x8601050fu : 0x8601060fu,
                        0xbefe041e});
                } else if (UsesFlatMaskJoin(link)) {
                    // Two tests of P0.x select v16 through OR into VCC.
                    // Keep the comparison of v16 across an unrelated
                    // EXECZ and invert it before AND_SAVEEXEC.
                    ps.insert(ps.end()-3,{mov(15,link==Case::FlatMaskBypass ? 259 : 129),
                        0xd4c20014,0x00021880,link==Case::FlatMaskVarying ? 0x7c0206f2u : 0x7d841881u,
                        0x88ea146a,0x02201881,0xd4c50014,0x00022080,
                        0xbe9e047e,0x7da42080});
                    if (link==Case::FlatMaskOverwrite)
                        ps.insert(ps.end()-3,{0xbf880002,0xd4c20014,0x00020680});
                    else ps.insert(ps.end()-3,{0xbf880001,mov(17,128)});
                    // On each quad v15 keeps the incoming word or takes
                    // the flat value. A varying bypass cannot qualify.
                    ps.insert(ps.end()-3,{0xbefe041e,0x8994c114,0xbe9e2414,
                        0xbf880001,mov(15,268),0xbefe041e});
                } else if (link==Case::FlatSelector || link==Case::FlatSelectorClobbered) {
                    // One scalar edge retains P0.x and the other writes
                    // a wave constant. Both agree inside a quad. Only VCC
                    // carries that fact into CNDMASK of two constants.
                    ps.insert(ps.end()-3,{0xbf068080,0xbf840001,mov(12,128),0x7d841880,
                        mov(14,128)});
                    // Replacing VCC with a varying position test before
                    // CNDMASK must invalidate the earlier quad proof.
                    if (link==Case::FlatSelectorClobbered) ps.insert(ps.end()-3,0x7c0206f2);
                    ps.insert(ps.end()-3,0x02181c81);
                } else if (link==Case::NestedFlat) {
                    // Mixing a flat index with a numeric SGPR preserves
                    // agreement within the quad, never a full wave vote.
                    ps.insert(ps.end()-3,{0xbe940381,0x36181814});
                }
                if (link==Case::NestedFlatJoin) ps.insert(ps.end()-3,{0xbf068080,0xbf840001});
                if (link==Case::NestedFlatJoin || link==Case::NestedFlatOverwrite ||
                    link==Case::NestedLiveVarying)
                    ps.insert(ps.end()-3,mov(12,259));
            }
            const auto setup=ps.size()-3;
            ps.insert(ps.end()-3,{mov(14,257),late ? mov(11,128) : mov(13,256),
                0xbea0047e,flat ? 0x7da41880u : outer ? 0x7c2218f2u : 0x7c2206f2u,
                0xbf880015,late ? mov(13,256) : mov(11,128),
                0xbea2047e,flat ? 0xbf800000u : 0x7c2806ffu,flat ? 0x7da41880u : 0x40e00000u,0xbf88000f,
                0xbea4047e,0xbea6047e,0x7e24050b,0x7da41612,
                // Sample the directly indexed SRV after the fixed clamp
                // sampler s[16:19] reuses its already captured key s18.
                0xf40c060b,0x24000000,0xf4080406,0xfa000000,0xbf8cc07f,
                0xf0800208,0x0086060d,0xbea63a26,0xbf89fff5,
                link==Case::NestedWrongRestore ? 0xbefe0422u : 0xbefe0424u,
                0xbf8c3f70,0xbefe0422,0xbefe0420,0x87fe287e});
            // CMPX_EQ_F16 preserves every corner needed for v13.
            // CMPX_EQ_U32 also observes the unproven high half.
            if (halfFlat) ps[setup+3]=link==Case::FlatHalfWhole ? 0x7da41e80u : 0x7db41e80u;
            if (UsesFlatMaskJoin(link) || UsesFlatSdwa(link)) ps[setup+3]=0x7da41e80u;
            if (UsesFlatCarry(link)) ps[setup+3]=0x7da42280u;
            if (link==Case::FlatSaveExec || link==Case::FlatHalfSave) {
                // The VCMP itself is flat, but need not agree between
                // primitives. SAVEEXEC consumes it before v13 exists.
                ps[setup+2]=halfFlat ? 0x7d941e80u : 0x7d841880u;
                ps[setup+3]=0xbea0246a;
            } else if (extendedHalf) {
                // The predicate can use s[20:21]. Writing s[22:23]
                // destroys the heap address required by the later SMEM.
                // OP_SEL[1] independently selects the varying v15.hi.
                const UINT mask=link==Case::FlatHalfHeapClobber ? 22u : 20u;
                ps[setup+2]=(link==Case::FlatHalfHigh ? 0xd4ca1000u : 0xd4ca0000u)|mask;
                ps[setup+3]=0x00021e80;
                ps.insert(ps.begin()+setup+4,0xbea02400u|mask);
            }
            if (voteNsa) {
                // Define U after VCMP + AND_SAVEEXEC. Only a complete
                // outer quad can supply all corners for the inner NSA
                // sample. V remains available from before both splits.
                ps[setup]=mov(16,257);
                ps[setup+2]=0x7c0218f2;
                ps[setup+3]=0xbea0246a;
                ++ps[setup+4];
                ++ps[setup+9];
                ps[setup+19]|=2;
                --ps[setup+22];
                ps.insert(ps.begin()+setup+21,16u);
            }
            if (shared) {
                // Both EXECZ edges skip to the same s32 restore. The
                // y > 1 test excludes row zero, whose v13 still feeds
                // row one's derivative. Moving its definition after
                // this test leaves the inactive corner undefined.
                const bool ready=link==Case::SharedQuadGradient;
                ps[setup+4]+=2;
                ps.insert(ps.begin()+setup+(ready ? 6 : 5),
                          {0x7c2206f2,ready ? 0xbf880014u : 0xbf880015u});
                if (ready) {
                    // Exercise coalesced writes on a large program.
                    // The chain restores the exact UV bits, including
                    // the inactive row needed by the next gradient.
                    constexpr UINT count=5120;
                    ps[setup+4]+=count+2;
                    ps[setup+7]+=count+2;
                    ps.insert(ps.begin()+setup+8,{0x4a1a1aff,0u-count});
                    ps.insert(ps.begin()+setup+8,count,0x4a1a1a81);
                }
            }
            if (link>=Case::CrossPartition && link<=Case::CrossPartitionVaryingHigh) {
                // An SCC edge skips the entire waterfall to a sibling.
                // Its second entry into the shared alpha assignment
                // crosses the VCC edge taken by the sampling arm. Only
                // the high DWORD of v[22:23] is nonzero. A varying high
                // word needs a WQM ballot. Entry into the loop is invalid.
                const auto first=setup+2;
                const UINT size=UINT(ps.size()-4-first);
                ps.insert(ps.end()-4,{mov(22,128),mov(23,link==Case::CrossPartitionVaryingHigh ? 259 : 129),
                    0xd4e5001a,0x00010116,0x87ea1a7e,0xbf870002,0xbf820002,mov(6,128),mov(7,242)});
                const UINT skip=link==Case::CrossPartitionEntry ? 11u : size+7;
                ps.insert(ps.begin()+first,{mov(7,128),0xbf068080,0xbf840000u|skip});
            }
            if (UsesSharedTail(link)) {
                // Give both scalar arms their own EXEC saves, EXECZ
                // bypasses and waterfall. Share the three restores and
                // wait. The second arm must prove its own s36 even when
                // the scalar condition always takes the first arm.
                const auto first=setup+2;
                std::vector<UINT> arm(ps.begin()+first,ps.end()-8);
                const UINT size=static_cast<UINT>(arm.size());
                arm[2]+=size+1; // outer EXECZ
                arm[7]+=size+1; // inner EXECZ
                if (link==Case::NestedSharedWrongMask) ps[first+8]=0xbeaa047e;
                arm.push_back(0xbf820000u|size);
                ps.insert(ps.begin()+first,arm.begin(),arm.end());
                ps.insert(ps.begin()+first,{0xbf068080,0xbf840000u|(size+1)});
            }
            if (UsesLiveGradient(link)) {
                // Exclude row 7, expand s40 to whole quads and retain
                // the original WQM parent. Row 6 still needs its helper.
                // Only P0 preserves the full quad when v13 is defined.
                ps.insert(ps.begin()+2,{0xbeaa047e,0x7c2202ff,0x40e00000,0x8aa87e28,
                    0xbf840000,0xbeac0a28,0x87fe2c2a});
                ps[6]|=static_cast<UINT>(ps.size()-7);
                ps.insert(ps.end(),{0xbefe0428,0xf8001890,0u,0xbf810000});
            }
        } else if (UsesDynamicPixelSampler(link)) {
            // Masking the supplied index makes the selector a computed
            // SGPR, no longer a root word. Issue the descriptor only in
            // the selected arm. Both draws must observe their own slot.
            // Reuse a dead EXEC copy for MOVK. Only the intact second
            // copy may restore the parent after the EXECZ merge.
            ps={0xbe8f030a,0xbe890380,0xbe8c030b,0xbe8d0380,0xf40c0004,0xfa000000,
                mov(0,255),0x3fa00000,mov(1,240),0xbf8cc07f,
                mov(4,128),mov(5,128),mov(6,128),mov(7,128),
                0xbe96047e,0xbe94047e,0x7da40880,0xbf880009,0xb0160003,0x870f160f,0x8f0e840f,
                0xf4080406,0x1c000000,
                link==Case::DynamicSamplerPending ? 0xbf8cc17fu : 0xbf8cc07fu,
                0xf09c0f08,0x00800400,0xbf8c3f70,
                link==Case::DynamicSamplerStaleMask ? 0xbefe0416u : 0xbefe0414u,
                0xffffffff,0xffffffff,0xbf810000};
        } else if (UsesTexelVote(link)) {
            // G at integer (5,0) is one. The load overwrites its X input
            // and reads Y through NSA. Convert the pixel center to a
            // valid row. Every elected texel is green, even for WQM.
            ps.insert(ps.begin(),{0xbea8047e,0xbefe0a7e,mov(12,256)});
            const bool quad=link==Case::QuadTexel || link==Case::QuadTexelVarying;
            ps.insert(ps.end()-3,{mov(13,133),quad || link==Case::TexelVarying ? 0x7e1e0f0cu : mov(15,128)});
            if (link==Case::QuadTexel) ps.insert(ps.end()-3,{mov(15,250),0xff0c000f});
            if (link==Case::TexelPackedMip) ps.insert(ps.end()-3,{0xf0041208,0x40000d0d});
            else ps.insert(ps.end()-3,{0xf000120a,0x00000d0d,0x0000000f});
            // Only broadcast Y guarantees a complete quad at CMPX.
            // FI cannot read the fresh v22 from a nonparticipating lane.
            if (quad) ps.insert(ps.end()-3,{0xbf8c3f70,mov(7,128),0xbe9a047e,0x7c221a80,
                0xbf880003,mov(22,269),mov(7,250),0xff0cb116,0xbefe041a,0x87fe287e});
            else ps.insert(ps.end()-3,{0xbf8c3f70,0x7e30050d,mov(7,24),0x87fe287e});
        } else if (UsesStaticSampler(link)) {
            if (link==Case::SpillImage || link==Case::SpillWrongWord || link==Case::SpillMissingLane) {
                // Save s0:s1 in v9 lanes 34:35, overwrite both and restore
                // before sampling. A different component or an unwritten
                // lane cannot reconstruct the original eight-word image.
                const UINT pick=link==Case::SpillMissingLane ? 36u : link==Case::SpillWrongWord ? 35u : 34u;
                ps.insert(ps.begin()+13,{0xd7610009,0x00014400,0xd7610009,0x00014601,
                    0xbe800380,0xbe810380,0xd7600000,265u|((128u+pick)<<9),0xd7600001,0x00014709});
            }
            // Dynamic sampler drives RGB. Static clamp at U=1.25 reads
            // green on both halves, so wrapping it would clear alpha.
            ps.insert(ps.end()-3,{0xb0140092,0xbe9503ff,0x100000,0xbe9603ff,0x04000000,
                0xbe970380,0xf0800208,0x00a00800,0xbf8c3f70,mov(7,264)});
            if (link==Case::SplitLod || link==Case::SplitLodPartialUV) {
                // The scalar arm overwrites V on rows 1..7. The retained
                // V=.5 at row zero gives row one a positive unclamped LOD
                // on the 8x8 texture. Other quads have zero gradients.
                // A fresh NSA word has no such definition at the split.
                const UINT v=link==Case::SplitLod ? 1u : 13u;
                ps.insert(ps.begin(),{0xbea8047e,0xbefe0a7e,mov(12,257)});
                ps.insert(ps.end()-3,{mov(8,128),0xbe98047e,0x7c2218f2,0xbf880007,
                    0xbf068080,0xbf840005,mov(v,128),0xf180020a,0x00a00800,v,0xbf8c3f70,
                    0xbefe0418,mov(7,264),0x87fe287e});
            } else if (UsesSelectedLod(link)) {
                // GET_LOD of constant UV clamps to zero. The first row
                // must retain the previous G=1 in v8. Only the static
                // sampler and pre-CMPX coordinates may run on all corners.
                ps.insert(ps.begin(),{0xbea8047e,0xbefe0a7e,mov(12,257)});
                ps.insert(ps.end()-3,{0xbe98047e,0x7c2218f2,0xbf880005,mov(13,257),
                    0xf180010a,link==Case::SelectedLodHeap ? 0x00800800u : 0x00a00800u,
                    link==Case::SelectedLodPartialUV ? 13u : 1u,0xbf8c3f70,
                    0xbefe0418,mov(7,264),0x87fe287e});
            } else if (link==Case::BiasVote || link==Case::BiasVarying) {
                // Use the second packed result (green) as a whole-wave
                // branch. With varying bias, vote on the sampled green
                // instead of assuming that all lanes sampled one mip.
                ps.insert(ps.begin(),{0xbea8047e,0xbefe0a7e,mov(12,256)});
                // The NSA U operand aliases the first result. Snapshot
                // both UV words and the independent bias before issue.
                ps.insert(ps.end()-3,{mov(13,link==Case::BiasVote ? 128 : 268),
                    mov(16,256),mov(15,257),0xf094030a,0x00a0100d,0x00000f10,0xbf8c3f70,
                    0x7d8422f2,0xbf870001,mov(7,128),0x87fe287e});
            }
        } else if (link==Case::ScalarMask32 || link==Case::ScalarMask64 || link==Case::MissingElseWord ||
            link==Case::OverwrittenSave || link==Case::EscapedMask || link==Case::WaveScc) {
            // The scalar diamond defines v21 on both arms. SCC selects
            // EXEC on the right draw, then XOR selects only the left draw.
            // SAVEEXEC overwrites its own source. Its saved mask must
            // survive both the compound predicate and the EXECZ bypass.
            const bool wide=link!=Case::ScalarMask32;
            ps.insert(ps.begin(),0xbe940309); // s20 = root[0]
            ps.insert(ps.end()-3,{mov(5,128),0xbf068014,0xbf840002,mov(21,242),0xbf820001,
                link==Case::MissingElseWord ? 0xbf800000u : mov(21,128),
                wide ? 0x8580807eu : 0x8500807eu,0x7d842af2,
                wide ? 0x87806a00u : 0x87006a00u,wide ? 0x8980c100u : 0x8900c100u,
                wide ? 0xbe802400u : 0xbe803c00u,0xbf880006,0x7d840880,
                0xd4c20002,0x00020880,wide ? 0x8782026au : 0x8702026au,
                0xd5010005,0x0009e480,wide ? 0xbefe0400u : 0xbefe0300u});
            if (link==Case::OverwrittenSave) ps[ps.size()-7]=0x8780026a;
            if (link==Case::EscapedMask) ps.insert(ps.end()-3,{0xd5010005,0x0009e480});
            if (link==Case::WaveScc) ps.insert(ps.end()-3,{0xbf840001,mov(4,128)});
        } else if (link==Case::UniformVoteSample32 || link==Case::PartialSample32 ||
            link==Case::LoopUniformVoteSample32 || link==Case::LoopPartialVoteSample32 ||
            link==Case::NumericMaskCopy32) {
            // The agreeing CMPX retains every corner. A uniform
            // V_CMP_EQ VCC,0,0 then votes inside that arm, UV is defined
            // there, and the implicit-gradient sample runs inside the
            // scalar VCC arm. The partial case selects with varying
            // position.y and votes on that same varying word, so no
            // corner outside the arm can supply v13/v14. The loop forms
            // repeat the same UV definitions and sample under a scalar
            // latch; the partial loop form must remain rejected.
            const bool partial=link==Case::PartialSample32 ||
                link==Case::LoopPartialVoteSample32;
            const bool loop=link==Case::LoopUniformVoteSample32 ||
                link==Case::LoopPartialVoteSample32;
            const bool movCopy=link==Case::NumericMaskCopy32;
            ps.insert(ps.begin(),{0xbea8047e,0xbefe0a7e});
            if (partial) ps.insert(ps.begin()+2,mov(12,257));
            if (loop) {
                // The scalar loop encloses the whole selection. Its
                // latch is outside the scalar arm, so the sample sees
                // one outer trip rather than a selected inner loop.
                ps.insert(ps.end()-3,{mov(19,128),mov(4,128),mov(5,128),0xbe94047e,
                    partial ? 0x7c2218f2u : 0x7da40880u,0xbf880008,
                    0xd402006a,partial ? 0x0001010cu : 0x00010080u,
                    mov(13,256),mov(14,257),0xbf860002,
                    0xf0800f08,0x0080040du,0xbf8c3f70,0xbefe0414,
                    0x4a262681,0x7e300513,0xbf068218,0xbf84ffee});
            } else if (movCopy) {
                // A numeric B64 move inside the arm copies s42:s43 to
                // s62:s63 without creating a predicate. The copied
                // pair dies at the join like every temporary word.
                ps.insert(ps.end()-3,{mov(4,128),mov(5,128),0xbeaa03ff,0x3f800000,
                    0xbeab03ff,0x3f800000,0xbe94047e,0x7da40880,0xbf880009,
                    0xd402006a,0x00010080,0xbebe042a,
                    mov(13,256),mov(14,257),0xbf860002,
                    0xf0800f08,0x0080040du,0xbf8c3f70,0xbefe0414,0x87fe287e});
            } else {
                ps.insert(ps.end()-3,{mov(4,128),mov(5,128),0xbe94047e,
                    partial ? 0x7c2218f2u : 0x7da40880u,0xbf880008,
                    0xd402006a,partial ? 0x0001010cu : 0x00010080u,
                    mov(13,256),mov(14,257),0xbf860002,
                    0xf0800f08,0x0080040du,0xbf8c3f70,0xbefe0414,0x87fe287e});
            }
        } else if (UsesSplitGradient(link)) {
            // Comparing v4=0 to zero retains all corners. In that case
            // the agreeing SCC edge can define both v13 and v14. The
            // varying y > 1 selection leaves row zero without either.
            const bool fresh=link!=Case::SplitGradient;
            const bool partial=link==Case::SplitPartialUV || link==Case::NestedSplitPartial;
            const bool inner=link==Case::NestedSplitGradient || link==Case::NestedSplitPartial;
            ps.insert(ps.begin(),{0xbea8047e,0xbefe0a7e});
            if (partial) ps.insert(ps.begin()+2,mov(12,257));
            ps.insert(ps.end()-3,{mov(4,128),mov(5,128),0xbe94047e,partial ? 0x7c2218f2u : 0x7da40880u,
                inner ? 0xbf88000du : 0xbf880009u});
            // A second agreeing CMPX cannot repair a partial outer quad.
            if (inner) ps.insert(ps.end()-3,{0xbe96047e,0x7da40880,0xbf880009});
            ps.insert(ps.end()-3,{0xbf068180,0xbf840002,mov(1,128),0xbf820005,
                mov(fresh ? 13 : 0,256),mov(fresh ? 14 : 1,257),
                0xf0800f08,fresh ? 0x0080040du : 0x00800400u,0xbf8c3f70});
            if (inner) ps.insert(ps.end()-3,0xbefe0416);
            ps.insert(ps.end()-3,{0xbefe0414,0x87fe287e});
        } else if (link==Case::MaskedImage || link==Case::PendingImage) {
            // The selected draw reads G from texel (6,0) and gathers
            // G at A16 (1.25,.5) with clamp. Both must contribute.
            // Preserve the four sampler SGPRs at s16 when saving EXEC.
            ps.insert(ps.end()-3,{mov(5,128),mov(12,134),mov(13,128),mov(10,255),0x38003d00,
                0xbe94047e,0x7da40880,0xbf88000a,
                0xf40c0004,0xfa000000,0xbf8cc07f,0xf0001208,0x0000090c,
                0xf11c0208,0x40800e0a,
                link==Case::PendingImage ? 0xbf8c3f71u : 0xbf8c3f70u,
                0x7d8412f2,0x020a1c80,0xbefe0414});
        } else if (UsesMaskRead(link)) {
            // Root[0] is one on the left and zero on the right. The
            // selected red channel must be zero and one respectively.
            // Replacing the root predicate with (sampled R == 0)
            // reverses both outputs. Missing predicates still fail.
            const bool compact=link==Case::UniformVccRead;
            const bool expand=link==Case::ExpandedMaskRead;
            ps.insert(ps.begin(),0xbe940309);
            ps.insert(ps.end()-3,mov(16,20));
            if (link!=Case::MissingMaskRead)
                ps.insert(ps.end()-3,{compact ? 0xd4c2006au : 0xd4c20016u,0x00022080});
            if (link==Case::VaryingMaskRead) ps.insert(ps.end()-3,{0xd4c20016,0x00020880});
            if (expand) ps.insert(ps.end()-3,{0xbea8047e,0xbefe0a7e});
            if (compact) ps.insert(ps.end()-3,{mov(18,242),0x02242480}); // v18 aliases src1
            else ps.insert(ps.end()-3,{0xd5010012,link==Case::VaryingMaskValue ? 0x0059e504u : 0x0059e480u});
            if (link==Case::OppositeRead || link==Case::OppositeNarrowed ||
                link==Case::OppositeEscaped || link==Case::OppositeVaryingFma) {
                // Overwrite v18 with sampled green only on the left.
                // The right arm reads its original v18 through an aliased
                // subtraction. Clearing red first makes the read observable.
                const bool narrow=link==Case::OppositeNarrowed;
                ps.insert(ps.end()-3,{mov(19,260),mov(4,128),0xbe9a047e,0x7da42680,
                    narrow ? 0xbf880002u : 0xbf880001u,mov(18,261)});
                // The second CMPX removes green pixels. ANDN2 then brings
                // them back and READFIRSTLANE broadcasts green as red.
                if (narrow) ps.insert(ps.end()-3,0x7da40a80);
                // FMAAK aliases its multiplicand. A sampled v19 in
                // place of v18 is not a proven uniform source.
                ps.insert(ps.end()-3,{0x8afe7e1a,0xbf880006,mov(20,128),0x08242912,
                    link==Case::OppositeVaryingFma ? 0x5a2426f2u : 0x5a2424f2u,0u,
                    0x7e300512,mov(4,24),0xbefe041a});
                // v18 is initialized before the split and both arms
                // leave one in it. Consume the post-restore election.
                if (link==Case::OppositeEscaped) ps.insert(ps.end()-3,{0x7e300512,mov(7,24)});
            } else ps.insert(ps.end()-3,{0x7e300512,mov(4,24)});
            if (expand) ps.insert(ps.end()-3,0x87fe287e);
        } else if (link==Case::RepeatCarry32 || link==Case::RepeatOverwrite32 ||
                   link==Case::RepeatMissingExit32) {
            // Unfold two trips under EXECZ with a pending sampler in
            // s24:27. Both the iteration count and the sampler must
            // reach the export. A write to s27 also aliases that load.
            ps.insert(ps.end()-3,{mov(18,128),0xf4080606,0x1c000000,
                0xbe9e037e,0x7da42480,0xbf880006,0xbe940380,
                link==Case::RepeatOverwrite32 ? 0xbe9b0380u : 0xbf800000u,
                0x4a242481,0x81148114,0xbf068214,0xbf84fffb,0xbefe031e,
                link==Case::RepeatMissingExit32 ? 0xbf800000u : 0xbf8cc07fu,
                0xf0800f08,0x00c00400,0xbf8c3f70,0x7d842482,0x02080880,0x020a0a80});
        } else if (link>=Case::SelectedDrainPending64 && link<=Case::SelectedDrainPendingExit64) {
            // Carry a sampler load in s32:35 across the draining loop.
            // Its last word cannot be recycled and LGKM(1) cannot make
            // the sampler ready. The color also checks all three trips.
            ps.insert(ps.end()-3,{mov(18,128),0xf4080806,0x1c000000,
                0xbe98047e,0xbe9a047e,0xbe960380,0xbf820003,
                0x87fe181c,0x81168116,
                link==Case::SelectedDrainPendingOverwrite64 ? 0xbea30380u : 0xbf800000u,
                mov(18,22),0xbf0b1683,0x8594807e,0xbe9c2414,0x8a987e18,0xbf85fff7,
                0xbefe041a,link==Case::SelectedDrainPendingExit64 ? 0xbf8cc17fu : 0xbf8cc07fu,
                0xf0800f08,0x01000400,0xbf8c3f70,0x7d842483,0x02080880,0x020a0a80});
        } else if (UsesLoopCarry(link)) {
            // Keep an unrelated sampler pending in s24:27. Clear one
            // bit of 41 per trip. The feedback sample needs a VM wait
            // before overwriting v4:7 and another before color export.
            ps.insert(ps.end()-3,{mov(18,128),mov(4,128),mov(5,128),
                0xf4080606,0x1c000000,0xbe9e037e,0x7da42480,0xbf88000d,
                0xbe9403a9,0xbf068080,0xbf840009,
                link==Case::LoopCarryMissingWait32 ? 0xbf8c3f71u : 0xbf8c3f70u,
                0xbe970314,0xbe951314,0x8f161581,0x89141614,
                0xf09c0f08,0x00800400,0xbf061617,0xbf84fff7,
                link==Case::LoopCarryMissingExit32 ? 0xbf800000u : 0xbf8c3f70u,
                0xbefe031e,0xbf8cc07f});
        } else if (link==Case::CrossLoop || link==Case::CrossLoopEntry) {
            // The two SCC bypasses cross before the sampling loop. The
            // first bypass must not enter after the loop's VM wait.
            // The join still needs a wait for the final sample.
            ps.insert(ps.end()-3,{mov(19,128),mov(4,128),mov(5,128),mov(6,128),mov(7,128),
                0xbf068080,link==Case::CrossLoopEntry ? 0xbf840003u : 0xbf84000au,
                0xbf068080,0xbf840009,0xbf8c3f70,0x4a262681,0x7d822682,0x87ea6a7e,
                0xf0800f08,0x00800400,0xbf86fff9,0xbf820001,mov(4,128),0xbf8c3f70});
        } else if (link==Case::LoopHeaderWait || link==Case::LoopMissingHeaderWait ||
                   link==Case::LoopMissingExitWait) {
            // The independent v19 increment may run before the header
            // wait. The previous sample still has to retire before the
            // next issue to v4:7, and the exit owes a separate wait.
            ps.insert(ps.end()-3,{mov(19,128),0x4a262681,
                link==Case::LoopMissingHeaderWait ? 0xbf8c3f71u : 0xbf8c3f70u,
                0x7d822682,0x87ea6a7e,0xf0800f08,0x00800400,0xbf86fff9,
                link==Case::LoopMissingExitWait ? 0xbf800000u : 0xbf8c3f70u});
        } else if (link==Case::LoopReload || link==Case::LoopStaleBinding) {
            // The guarded arm reuses s24:27 of a dead image for its
            // sampler. The next trip must reload before use, not read
            // the original image merely because it existed on entry.
            const bool stale=link==Case::LoopStaleBinding;
            ps.insert(ps.begin(),0xbe940309);
            ps.insert(ps.end()-3,{mov(16,20),mov(18,128),mov(20,128),
                0xf40c0604,0xfa000000,0xbf8cc07f,0xd4c20016,0x00022080,0x8a96167e,
                0xbeea0416,0xbf860011,
                stale ? 0xf0800f08u : 0xbf800000u,stale ? 0x00861c00u : 0xbf800000u,0xbf8c3f70,
                0xf4080606,0x1c000000,0xbf8cc07f,0xf0800f08,0x00c00400,0xbf8c3f70,
                mov(19,128),0x4a282881,0x4a2626ff,1,0x7d822682,0x87ea6a7e,0xbf800000,0xbf86fff9,
                0x4a242481,0x7d822481,0x87ea6a7e,0xbf86ffe9,
                0xd5690010,0x00022086,0x7d842910,0x02080880,0x020a0a80});
        } else if (link==Case::PixelBindingLane64 || link==Case::PixelBindingMismatch64) {
            // Park the root word, the scaled offset, then the four SMEM
            // components. Reuse every SGPR before reloading. A duplicated
            // component cannot supply the missing third descriptor word.
            ps.insert(ps.begin()+13,{0xd7610015,0x00010010,0xd7610015,0x00010211,
                0xd7610015,0x00010412,0xd7610015,0x00010613,
                0xbe900380,0xbe910380,0xbe920380,0xbe930380,
                0xd7600010,0x00010115,0xd7600011,0x00010315,
                0xd7600012,link==Case::PixelBindingMismatch64 ? 0x00010315u : 0x00010515u,
                0xd7600013,0x00010715});
            ps.insert(ps.begin()+7,{0xd7610015,0x00015c0e,0xbe8e0380,0xd760000e,0x00015d15});
            ps.insert(ps.begin(),{0xd7610015,0x00015e0a,0xbe8a0380,0xd760000a,0x00015f15});
        } else if (link!=Case::RootSampler && link!=Case::MisalignedSampler) {
            // Root word zero chooses between six increments (2 x 3)
            // and the bypass. A wrong count zeros both color channels.
            // The sampled variant needs a new election on re-entry.
            // Clamp gives G=1.0 on the executing draw. Its raw DWORD
            // exceeds two, so the second increment ends each inner
            // loop. Using red (zero) here would reset it indefinitely.
            const bool wide=link!=Case::Loop32;
            const UINT intersect=wide ? 0x87ea6a7eu : 0x876a6a7eu;
            ps.insert(ps.begin(),0xbe940309); // s20 = root[0], outside the sampler in s16:19
            ps.insert(ps.end()-3,{mov(16,20),mov(18,128),mov(20,128),
                0xd4c20000,0x00022080,wide ? 0x8a80007eu : 0x8a00007eu,
                wide ? 0xbeea0400u : 0xbeea0300u,0xbf86000e,
                // Read the loop counter through s24 on every trip. A
                // varying latch loses that proof on the second visit.
                mov(19,128),0x4a282881,0x7e300513,mov(19,24),0x4a2626ff,1,0x7d822682,intersect,
                link==Case::VaryingLatch ? mov(19,261) : 0xbf800000u,
                link==Case::BadBackEdge ? 0xbf86fffbu : 0xbf86fff7u,
                0x4a242481,0x7d822481,intersect,0xbf86fff2,
                0xd5690010,link==Case::VaryingLatch ? 0x00022084u : 0x00022086u,
                0x7d842910,0x02080880,0x020a0a80});
        }
    }
    const bool max64=link==Case::ImageMax64 || link==Case::MissingAtomic64Flag || link==Case::MissingAtomic64Sfi;
    const bool surface=link==Case::ImageCounter || max64;
    const bool nullCounter=link==Case::NullCounter || link==Case::NullCounterLate || link==Case::NullCounterMask;
    const bool splitCounter=link==Case::SelectedCounter || link==Case::QuadSelectedCounter;
    const bool coveredCounter=link==Case::CoveredCounter || link==Case::OverwrittenCoverageCounter;
    const bool counter=!vertex && (surface || splitCounter || coveredCounter || nullCounter ||
                                  link==Case::PixelCounter || link==Case::WrongCounterRoot ||
                                  link==Case::QuadCounter);
    if (!vertex && (link==Case::PositionOnly || counter)) {
        // Reconstruct the same gradient from the pixel center alone.
        // The VS or MS still exports parameters the PS does not consume.
        ps={0x0e0800ff,0x3e000000,0x0e0a02ff,0x3e000000,
            0x060808ff,0xbe800000,0xd5078004,0x208f4,
            mov(6,128),mov(7,242),0xffffffff,0xffffffff,0xbf810000};
        // GLC returns the original pair. Encode low/64 and high/8 in BA
        // to distinguish the winner without a half-step UNORM tie.
        if (max64) {
            ps.resize(8);
            ps.insert(ps.end(),{0xbf8c3f70,0x7e0c0d08,0x7e0e0d09,
                0x0e0c0cff,0x3c800000,0x0e0e0eff,0x3e000000,
                0xffffffff,0xffffffff,0xbf810000});
        }
        // Count only actual rasterized pixels. Explicit WQM must not be
        // translated as a covered write, even when this triangle is full.
        if (surface) ps.insert(ps.begin(),{0xbe890380,0xf40c0004,0xfa000000,0xbf8cc07f,
            mov(8,129),mov(9,130),mov(10,128),mov(11,128),
            max64 ? 0xf05c3308u : 0xf0441108u,0x0000080a});
        else if (coveredCounter) {
            // The varying comparison selects every pixel center (0 < y).
            // Only the original s16:17 mask excludes WQM helpers. Both
            // empty edges restore the outer EXEC before the color export.
            ps.insert(ps.begin(),{0xbe890380,0xf4080004,0xfa000000,0xbf8cc07f,
                                  0xbe90047e,0xbefe0a7e,
                                  link==Case::OverwrittenCoverageCounter ? 0xbe90047eu : 0xbf800000u,
                                  mov(8,129)});
            ps.insert(ps.end()-3,{0xbe8c047e,0x7c220a80,0xbf880004,0xbe8a2410,0xbf880002,
                                  0xe0c80000,0x80000800,0xbefe040c,0x87fe107e});
        }
        else if (splitCounter) {
            // Each covered pixel reaches just one increment. WQM
            // cannot prove either partition excludes helper pixels.
            ps.insert(ps.begin(),{0xbe890380,0xf4080004,0xfa000000,0xbf8cc07f,
                                  link==Case::QuadSelectedCounter ? 0xbefe0a7eu : 0xbf800000u,
                                  mov(8,129)});
            ps.insert(ps.end()-3,{0xbe8c047e,0x7c2208ff,0x3e800000,0xbf880002,
                                  0xe0c80000,0x80000800,0x8afe7e0c,0xbf880002,
                                  0xe0c80000,0x80000800,0xbefe040c});
        }
        else if (counter) ps.insert(ps.begin(),{0xbe890380,0xf4080004,0xfa000000,0xbf8cc07f,
            link==Case::QuadCounter ? 0xbefe0a7eu : 0xbf800000u,
            mov(8,129),0xe0c80000,0x80000800});
    }
    if (pixelPartition) {
        // v5 is interpolated Y. Top rows fetch slot 13, bottom rows
        // fetch the draw's root-selected slot. Even a draw with a single
        // scissor therefore needs distinct descriptor keys per wave.
        ps[0]=0xbefc030a; // primitive mask after the two user data words
        // In Wave32 the restore and remaining masks can be adjacent.
        // Clobbering either word or draining the wrong width is invalid.
        const bool single=link>=Case::PixelPartition32 && link<=Case::PixelPartitionWrongRestore32;
        ps.insert(ps.begin(),{single ? 0xbe98037eu : 0xbe98047eu,single ? 0xbefe097eu : 0xbefe0a7eu});
        ps.insert(ps.end()-3,{0xbe860309,0xbe870380,0x7c020af0,
            mov(16,8),0x022020ff,(vertexTypedSlots[1]-1)*32,mov(17,128),
            single ? 0xbe8c037eu : 0xbe8c047eu,single ? 0xbe8d037eu : 0xbe8e047eu,0x7e080510,
            link==Case::PixelWrongKey ? 0x7da42204u : 0x7da42004u,
            0xf4080003,0x08000020,0xbf8cc07f,0xe0002000,0x80001211,
            single ? (link==Case::PixelPartitionWrongWidth ? 0xbe8d3a0du : 0xbe8d470du) : 0xbe8e3a0eu,
            0xbf89fff7,single ? (link==Case::PixelPartitionWrongRestore32 ? 0xbefe030du : 0xbefe030cu) :
                (link==Case::PixelWrongRestore ? 0xbefe040eu : 0xbefe040cu),
            0xbf8c3f70,0x7e0c0d12,0x0e0c0cff,0x3e000000,single ? 0x877e187eu : 0x87fe187eu});
        if (link==Case::PixelPartition || link==Case::PixelSparseInput) {
            // Park alpha in v26 lane 47 before WQM. The restored scalar
            // can feed every invocation, but v26 itself has no other lanes.
            ps.insert(ps.begin(),{0xbe9403ff,0x3f800000,0xd761001a,0x00015e14,
                                  0xbe940380,0xd7600014,0x00015f1a});
            ps.insert(ps.end()-3,mov(7,link==Case::PixelSparseInput ? 282 : 20));
        }
    }
    const bool dualSource=link==Case::DualSource;
    if (sparse || dualSource) ps.insert(ps.end()-1,{0xffffffff,0xffffffff});
    auto& words = vertex ? vs : ps;
    if (!beforeExport.empty()) words.insert(words.end()-3,beforeExport.begin(),beforeExport.end());
    if (vertex && islandBlock) {
        const auto island=words.size();
        words[islandBlock+10]|=UINT(island-islandBlock-11);
        words[islandBlock+15]|=UINT(island+1-islandBlock-16);
        const auto dest=islandBlock+(link==Case::HeapIslandLiteral ? 9 : 4);
        words.push_back(0xbf820000u|uint16_t(dest-island-1));
        words.push_back(mov(19,256));
        words.push_back(0xbf820000u|uint16_t(islandBlock+17-island-3));
        words.push_back(0xbf810000);
    }
    const auto executableSize=words.size();
    if (!vertex && (link==Case::ColdPredicated || link==Case::ColdPredicatedWrong))
        words.insert(words.end(),{0x7c020af0,link==Case::ColdPredicated ? 0xbe8a246au : 0xbe8c246au,
            0xbf88fff9,0xbf82fff7,0xbf810000});
    if (!vertex && ((link>=Case::RepeatTopTest && link<=Case::RepeatBadRestore) ||
                    link==Case::RepeatGuard || link==Case::RepeatGuardEscape))
        words.insert(words.end(),{mov(18,275),0xbf82fff8,0xbf810000});
    if (vertex && vertexTablePc) {
        words[vertexTablePc+2]=UINT((words.size()+2-(vertexTablePc+1))*4);
        words.insert(words.end(),{0xbf810000,3u,5u,7u,2u,0xbf810000});
    }
    words.insert(words.end(),trailer.begin(),trailer.end());
    std::vector<uint32_t> raw((16+code)/4 + words.size() +
                              (typedHeap || pixelPartition || samplerGroup ? 15 : cbv || structured || rootSrv || counter ? 10 :
                               sample ? (UsesStaticSampler(link) ? 35 : nested ? 30 : 25) : 0));
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=static_cast<uint32_t>(raw.size()*4-16);
    auto* p = raw.data()+4;
    p[0]=6;
    for (int i=2; i<26; ++i) p[i]=0xdeadbeef;
    const size_t slot = vertex ? 10 : 12;
    p[slot]=record; p[slot+1]=0;
    auto* r = p+record/4;
    r[0]=code; r[2]=static_cast<uint32_t>(words.size()*4); r[20]=12;
    auto* io = r+21;
    if (vertex && row) {
        io[0x188/4]=1;
        io[0xc8/4]=6u | (row<<8);
        if (multiple) {
            io[0x188/4] = 2;
            const uint8_t entries[]{6,row,1,row,0,0, 6,0,4,0,0,0};
            std::memcpy(io+0xc8/4, entries, sizeof(entries));
        }
    }
    if (!vertex) {
        if (link==Case::Loop32 || link==Case::ScalarMask32 || UsesLoopCarry(link) || reduce32 || selectedDrain ||
            (link>=Case::CountMask32 && link<=Case::VoteDrainMask32) ||
            link==Case::FirstQuad32 || link==Case::FirstCovered32 || link==Case::FirstGuard32 ||
            link==Case::FirstGuardWrong32 || link==Case::FirstParent32 ||
            link==Case::PixelPrefix32 || link==Case::PixelPrefixMask32 || link==Case::ScalarTable32 ||
            link==Case::SelectedVoteAlias32 || link==Case::SelectedVoteClobber32 ||
            link==Case::InlineScalar32 || link==Case::OppositeScalar32) r[5]|=32;
        if (sample) r[5]|=(nested ? 13u : 12u)<<16; // optional resource heap in s12
        if (link==Case::PositionOnly || counter || nested || UsesSelectedLod(link) ||
            link==Case::SplitPartialUV || link==Case::NestedSplitPartial || link==Case::PartialSample32 ||
            link==Case::LoopPartialVoteSample32 ||
            link==Case::BiasVote || link==Case::BiasVarying ||
            UsesTexelVote(link)) {
            if (counter) r[5]|=10u<<16;
            io[0x134/4]=0x300;
            if (UsesFlatGradient(link)) {
                io[0x124/4]=2;
                const uint8_t entries[]{6,0,1,5,0,0,4,1, 6,row,1,2,0,0,1,1};
                std::memcpy(io+0x24/4,entries,sizeof(entries));
            }
        } else if (row) {
            r[5]|=8u<<16; // PS primitive mask starts immediately after user data.
            io[0x124/4]=1;
            io[0x24/4]=0x30006u | (row<<8);
            io[0x134/4]=2;
            if (multiple) {
                io[0x124/4] = 2;
                uint8_t entries[]{6,0,1,5,0,0,4,0, 6,row,1,2,0,0,1,0};
                if (link == Case::WrongRows) entries[1] = 1;
                if (link == Case::DuplicateRow) entries[1] = row;
                if (link == Case::DuplicateAttribute) entries[3] = 2;
                if (link == Case::MaskedChannel) entries[2] = 2;
                if (position) { entries[7]=1; io[0x134/4]=0x302; }
                if (reenter) io[0x134/4]=0x302;
                std::memcpy(io+0x24/4, entries, sizeof(entries));
            }
        }
        io[0x13c/4] = 15;
        io[0x148/4] = 2;
        auto* patches = io+0x14c/4;
        for (int i=1; i<8; ++i) patches[i*101]=UINT_MAX;
        patches[0]=static_cast<UINT>(executableSize)-(corrupt ? 1u : 3u);
        patches[91]=0xf800180f;
        patches[92]=(row || sample) ? 0x07060504 : green ? 0x04050405 : 0x04050504;
        if (nullCounter) {
            // Both early and late depth UAV-only shaders increment the
            // counter without touching color. A mask export needs data.
            io[0x138/4]=link==Case::NullCounterLate ? 0x200 : link==Case::NullCounterMask ? 0x1510 : 0x1410;
            io[0x13c/4]=0;
            patches[91]=0xf8001890;
            patches[92]=0;
        }
        if (kill || reenter || UsesLiveGradient(link)) {
            // Both layouts put EXP_NULL before the final live export.
            if (!liveBranch && !liveExit) patches[0]-=reenter ? 5u : 4u;
            io[0x138/4]=0x50;
            if (kill32) r[5]|=32;
        }
        if (sparse || dualSource) {
            // The same dense patches can feed sparse RTVs 0/2 or both
            // blend sources for a single RTV. Source 1 is blue with A=0.
            io[0x13c/4]=dualSource ? 0xff : 0xf0f;
            patches[0]-=2;
            patches[91]=0xf800000f;
            patches[101]=patches[0]+(link==Case::OverlappingPatch ? 1 : 2);
            patches[192]=0xf800181f;
            patches[193]=dualSource ? 0x05040505 : 0x07060706;
        }
    }
    std::memcpy(p+code/4,words.data(),words.size()*4);
    if (row && (link==Case::Multiple || link==Case::PixelPosition)) {
        // The same two short VS outputs pack together with a linear PS.
        // A flat first input forces TEXCOORD1 into a separate register.
        // Exercise both pairings and then reuse the original linear pair.
        constexpr char names[]="SV_Position\0TEXCOORD";
        constexpr UINT first=8+3*32, length=first+((sizeof(names)+3)&~3u);
        UINT chunk[2+length/4]{
            vertex ? 0x3147534fu : 0x31475349u,length,3,8,
            0,first,0,1,3,2,15,0,
            0,first+12,0,0,3,0,1,0,
            0,first+12,1,0,3,row,1,0
        };
        std::memcpy(chunk+2+first/4,names,sizeof(names));
        return AttachComputePsv(PackNativeShader(raw,vertex ? 1 : 0),chunk);
    }
    const auto withFeatures=[&](const auto& psv, UINT flags) {
        auto blob=AttachComputePsv(PackNativeShader(raw,vertex ? 1 : 0),psv);
        if (blob.empty() || !flags) return blob;
        const UINT feature[]{0x30494653,8,flags,0};
        const UINT offset=static_cast<UINT>(blob.size())+4;
        blob.insert(blob.begin()+40,4,0);
        blob.resize(offset+sizeof(feature));
        const UINT directory[]{offset+UINT(sizeof(feature)),3,44,offset-UINT(sizeof(psv)),offset};
        std::memcpy(blob.data()+24,directory,sizeof(directory));
        std::memcpy(blob.data()+offset,feature,sizeof(feature));
        return blob;
    };
    if (samplerGroup) {
        r[5]=12u<<16;
        r[10]=code+r[2]; r[12]=r[10]+40; r[14]=2; r[15]=1;
        const UINT binding[]{3,0,1,3,8, 6,0,1,0,11, 0x300,0,3,4,0x808};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,1,0,0,0,0,0,0,
                         1,24,3,1,3,3,2,0};
        return withFeatures(psv,0x04000000u);
    }
    if (typedHeap || pixelPartition) {
        // Only b7 is reflected. An implicit heap has no table, and t255
        // must be added and populated entirely by the desktop bridge.
        r[5]=10u<<16;
        // This binding layout replaces the ordinary user-data count.
        // Publish the actual EXEC width together with that final count.
        if (link>=Case::PixelPartition32 && link<=Case::PixelPartitionWrongRestore32) r[5]|=32;
        r[10]=code+r[2]; r[12]=r[10]+40; r[14]=2; r[15]=1;
        const UINT binding[]{0,0,1,7,8, 5,0,1,0,9, 2,0,7,0,0x804};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,UINT(vertex),0,0,0,0,0,0,
                         1,24,2,0,7,7,13,0};
        return withFeatures(psv,link==Case::HeapMissingFeature ? 0u : 0x02000000u);
    }
    if (sample && UsesStaticSampler(link)) {
        r[10]=code+r[2]; r[12]=r[10]+80; r[14]=4; r[15]=3;
        const UINT binding[]{3,0,1,3,8, 0,0,2,7,0x109, 6,0,1,0,11, 4,0,0,3,0,
                             2,0,7,0,0x10904, 0x300,0,3,4,0x808, 0x401,0,3,0,4};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,136,52,0,0,0,0,0,UINT32_MAX,0,0,0,0,0,0,0,
                         3,24,2,0,7,7,13,0,3,1,3,3,2,0,1,1,3,3,14,0};
        auto blob=withFeatures(psv,0x04000000u);
        if (blob.empty()) return {};
        const uint8_t priv[]{0xdc,0xe2,2,0,8,0,0,1,0,0,0,0,0,0,0x33,0x13,1,24,24,32,0x43,0,0,0};
        const UINT offset=UINT(blob.size())+4;
        blob.insert(blob.begin()+44,4,0);
        blob.resize(offset+8+sizeof(priv));
        UINT directory[]{UINT(blob.size()),4,48,0,0,offset};
        std::memcpy(directory+3,blob.data()+36,8);
        directory[3]+=4;
        directory[4]+=4;
        std::memcpy(blob.data()+24,directory,sizeof(directory));
        const UINT header[]{0x56495250,sizeof(priv)};
        std::memcpy(blob.data()+offset,header,8);
        std::memcpy(blob.data()+offset+8,priv,sizeof(priv));
        return blob;
    }
    if (sample) {
        r[10]=code+r[2]; r[14]=nested ? 4 : 3; r[12]=r[10]+20*r[14]; r[15]=2;
        const UINT binding[]{3,0,1,3,8, 0,0,2,7,0x109, 6,0,1,0,11, 5,0,1,0,12};
        const UINT used[]{2,0,7,0,0x10904, 0x300,0,3,4,0x808};
        std::memcpy(p+r[10]/4,binding,20*r[14]);
        std::memcpy(p+r[12]/4,used,sizeof(used));
        const UINT psv[]{0x30565350,112,52,0,0,0,0,0,UINT32_MAX,0,0,0,0,0,0,0,
                         2,24,2,0,7,7,13,0,3,1,3,3,2,0};
        return withFeatures(psv,link==Case::DynamicSamplerMissingFeature ? 0u :
                               nested ? 0x06000000u : 0x04000000u);
    }
    if (rootSrv) {
        // The layout reserves two address words. The used resource
        // describes the four assembled words, reflected as RAW t3,space1.
        r[10]=code+r[2]; r[12]=r[10]+20; r[14]=r[15]=1;
        const UINT binding[]{1,0,2,3,8, 0x100,0,3,link==Case::RootSrvBadStride ? 4u : 1u,0x804};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,1,0,0,0,0,0,0,
                         1,24,4,1,3,3,11,0};
        return AttachComputePsv(PackNativeShader(raw,1),psv);
    }
    if (counter) {
        r[10]=code+r[2]; r[12]=r[10]+20; r[14]=r[15]=1;
        const UINT binding[]{3,0,1,3,8, 0x303,0,3,4,surface ? 0x808u : 0x804u};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,0,0,0,0,0,0,0,
                         1,24,6,1,3,3,surface ? 2u : 10u,UINT(max64 && link!=Case::MissingAtomic64Flag)};
        return withFeatures(psv,max64 && link!=Case::MissingAtomic64Sfi ? 0x00408000u : 0u);
    }
    if (cbv || structured) {
        r[10]=code+r[2]; r[12]=r[10]+20; r[14]=r[15]=1;
        const UINT step=structured ? (link==Case::InvalidStride ? 2u : link==Case::FixedScalarRaw ? 16u : 4u) : 0u;
        const UINT binding[]{3,0,1,3,8, structured ? 0x300u : 0x302u,0,3,step,0x804};
        std::memcpy(p+r[10]/4,binding,sizeof(binding));
        const UINT psv[]{0x30565350,88,52,0,0,0,0,0,UINT32_MAX,1,0,0,0,0,0,0,
                         1,24,structured ? 5u : 2u,1,3,3,structured ? 12u : 13u,0};
        return AttachComputePsv(PackNativeShader(raw,1),psv);
    }
    return PackNativeShader(raw, vertex ? 1 : 0);
}

// Exercise the wrapped PSO and command-list ABI as well as driver DXIL.
// A blue clear survives if the registry loses the plan and drops the draw.
inline bool RecordGuestTriangle(ID3D12Device* guest, ID3D12Device* desktop, ID3D12PipelineState* pso,
                                  ID3D12RootSignature* root, ID3D12Resource* input, ID3D12Resource* output,
                                  ID3D12Resource* shortRoot=nullptr, bool mesh=false, bool typedHeap=false,
                                  bool counter=false, UINT polygonIa=0, bool expectGpuFault=false,
                                  bool dynamicSampler=false, bool fixedScalarRaw=false)
{
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D12DescriptorHeap> views,samplers,targets;
    const auto makeHeap=[&](auto type,UINT count,auto& heap) {
        const D3D12_DESCRIPTOR_HEAP_DESC desc{type,count,type==D3D12_DESCRIPTOR_HEAP_TYPE_RTV ?
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE : D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        return SUCCEEDED(guest->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)));
    };
    if (!makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,targets)) return false;
    using Start=UINT64(STDMETHODCALLTYPE*)(void*);
    const auto* table=*reinterpret_cast<const FARPROC* const*>(targets.Get());
    const auto cpu=std::bit_cast<Start>(table[9]),gpu=std::bit_cast<Start>(table[10]);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv{cpu(targets.Get())};
    guest->CreateRenderTargetView(output,nullptr,rtv);
    ComPtr<ID3D12CommandSignature> signature;
    ComPtr<ID3D12Resource> arguments, extentTexture;
    const bool rootSrv=shortRoot!=nullptr;
    const bool buffer=!rootSrv && input && input->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_BUFFER;
    if (typedHeap && !buffer) return false;
    if (polygonIa || (input && !rootSrv && !counter && !buffer)) {
        D3D12_INDIRECT_ARGUMENT_DESC draw{};
        draw.Type=D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        const D3D12_DRAW_ARGUMENTS args{polygonIa==19 ? 4u : 3u,1,0,0};
        const D3D12_COMMAND_SIGNATURE_DESC sig{sizeof(args),1,&draw};
        if (FAILED(guest->CreateCommandSignature(&sig,nullptr,IID_PPV_ARGS(&signature))) ||
            FAILED(CreateSeededUploadBuffer(desktop,&args,sizeof(args),arguments))) return false;
    }
    if (buffer || counter) {
        if (!makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1024,views)) return false;
        if (typedHeap) {
            const auto step=guest->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format=DXGI_FORMAT_R32_UINT;
            srv.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Buffer.NumElements=8;
            for (UINT slot:vertexTypedSlots) {
                guest->CreateShaderResourceView(input,&srv,{cpu(views.Get())+slot*step});
                srv.Buffer.FirstElement+=srv.Buffer.NumElements;
            }
            // GetDimensions reads the selected mip's extent, not its texels.
            const auto props=HeapProps(D3D12_HEAP_TYPE_DEFAULT);
            const auto texture=Texture2DDesc(6,4,DXGI_FORMAT_R32_UINT,2);
            if (FAILED(desktop->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&texture,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,nullptr,
                    IID_PPV_ARGS(&extentTexture)))) return false;
            srv={};
            srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Format=texture.Format;
            srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels=1;
            for (UINT slot:vertexTypedSlots) {
                srv.Texture2D.MostDetailedMip=slot==vertexTypedSlots[0] ? 1u : 0u;
                guest->CreateShaderResourceView(extentTexture.Get(),&srv,{cpu(views.Get())+(slot+1)*step});
            }
        }
    } else if (input && !rootSrv) {
        if (!makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1024,views) ||
            !makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,4,samplers)) return false;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels=1;
        guest->CreateShaderResourceView(input,&srv,{cpu(views.Get())});
        D3D12_CPU_DESCRIPTOR_HANDLE handle{cpu(samplers.Get())};
        for (auto mode:{D3D12_TEXTURE_ADDRESS_MODE_CLAMP,D3D12_TEXTURE_ADDRESS_MODE_WRAP}) {
            D3D12_SAMPLER_DESC desc{};
            desc.Filter=D3D12_FILTER_MIN_MAG_MIP_POINT;
            desc.AddressU=desc.AddressV=desc.AddressW=mode;
            desc.ComparisonFunc=D3D12_COMPARISON_FUNC_NEVER;
            desc.MaxAnisotropy=1;
            guest->CreateSampler(&desc,handle);
            handle.ptr+=guest->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        }
    }
    using Create=HRESULT(STDMETHODCALLTYPE*)(void*,const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*,ID3D12PipelineState*,REFIID,void**);
    const auto create=std::bit_cast<Create>((*reinterpret_cast<const FARPROC* const*>(guest))[0x248/8]);
    const ScarlettCommandListDesc desc{D3D12_COMMAND_LIST_TYPE_DIRECT,6,1,0};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC direct{};
    if (FAILED(guest->CreateCommandQueue(&direct,IID_PPV_ARGS(&queue))) ||
        FAILED(desktop->CreateCommandAllocator(desc.type,IID_PPV_ARGS(&allocator))) ||
        FAILED(desktop->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)))) return false;
    const UINT firstAttempt=polygonIa==19 || ((buffer || counter) && !typedHeap) ? 1u : input ? 0u : 2u;
    for (UINT attempt=firstAttempt;attempt<3;++attempt) {
        // Computed sampler validity is established by the PS on the GPU.
        // Keep the missing-root-word Close test and submit an unwritten
        // selector separately on a queue whose signal must fail.
        if (dynamicSampler && attempt==1) continue;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (FAILED(allocator->Reset()) ||
            FAILED(create(guest,&desc,allocator.Get(),nullptr,IID_PPV_ARGS(&list)))) return false;
        ID3D12DescriptorHeap* heaps[]{views.Get(),samplers.Get()};
        // Scarlett places query commands before the heap/root methods.
        // Calling the desktop SetDescriptorHeaps slot would issue BeginQueryX.
        const auto* slots=*reinterpret_cast<const FARPROC* const*>(list.Get());
        using Heaps=void(STDMETHODCALLTYPE*)(void*,UINT,ID3D12DescriptorHeap* const*);
        using Root=void(STDMETHODCALLTYPE*)(void*,const void*);
        using Address=void(STDMETHODCALLTYPE*)(void*,UINT,UINT64);
        using Targets=void(STDMETHODCALLTYPE*)(void*,UINT,const D3D12_CPU_DESCRIPTOR_HANDLE*,
                                               BOOL,const D3D12_CPU_DESCRIPTOR_HANDLE*);
        using Word=void(STDMETHODCALLTYPE*)(void*,UINT,UINT,UINT);
        using Words=void(STDMETHODCALLTYPE*)(void*,UINT,UINT,const void*,UINT);
        using Indirect=void(STDMETHODCALLTYPE*)(void*,void*,UINT,void*,UINT64,void*,UINT64);
        if (counter) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
            uav.Format=attempt==1 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32_UINT;
            uav.Buffer.NumElements=1;
            if (!buffer) {
                uav={};
                uav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
                uav.Format=input->GetDesc().Format;
            }
            // For a texture, the first attempt uses an uninitialized slot.
            if (buffer || attempt==2)
                guest->CreateUnorderedAccessView(input,nullptr,&uav,{cpu(views.Get())});
        } else if (buffer && !typedHeap) {
            // Keep the byte range constant. The incompatible stride must
            // fail Close even though it converts to the same RAW view.
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (fixedScalarRaw) {
                srv.Format=DXGI_FORMAT_R32_TYPELESS;
                srv.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;
                srv.Buffer.NumElements=attempt==1 ? 3u : 8u; // Reject a truncated last word.
            } else {
                srv.Buffer.StructureByteStride=attempt==1 ? 8u : 4u;
                srv.Buffer.NumElements=32u/srv.Buffer.StructureByteStride;
            }
            guest->CreateShaderResourceView(input,&srv,{cpu(views.Get())});
        }
        if (views && (!typedHeap || attempt))
            std::bit_cast<Heaps>(slots[0x100/8])(list.Get(),buffer || counter ? 1u : 2u,heaps);
        list->SetPipelineState(pso);
        std::bit_cast<Root>(slots[0x110/8])(list.Get(),root);
        if (views && !typedHeap) std::bit_cast<Address>(slots[0x120/8])(list.Get(),0,gpu(views.Get()));
        if (rootSrv && attempt) {
            // The guest binds only its original SRV. Both VAs start 16
            // bytes into a buffer. Only the final attempt has 16 bytes
            // remaining, sufficient for the fixed SMEM read at +12.
            const auto address=(attempt==1 ? shortRoot : input)->GetGPUVirtualAddress();
            if (!address) return false;
            std::bit_cast<Address>(slots[0x160/8])(list.Get(),0,address+16);
        }
        std::bit_cast<Targets>(slots[0x190/8])(list.Get(),1,&rtv,TRUE,nullptr);
        if (!mesh) list->IASetPrimitiveTopology(polygonIa ? static_cast<D3D_PRIMITIVE_TOPOLOGY>(polygonIa) :
                                                           D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT vp{0,0,8,8,0,1};
        list->RSSetViewports(1,&vp);
        if (typedHeap) {
            // Reject a missing heap or an unwritten root offset. On the
            // valid list change both the slot and the first vertex between
            // draws. No guest descriptor table or metadata SRV is bound.
            for (UINT i=0;i<(attempt==2 ? 2u : 1u);++i) {
                const D3D12_RECT half{LONG(i*4),0,LONG(i*4+4),8};
                list->RSSetScissorRects(1,&half);
                if (attempt!=1) std::bit_cast<Word>(slots[0x130/8])(list.Get(),0,(vertexTypedSlots[i]-1)*32,0);
                list->DrawInstanced(3,1,i*3,0);
            }
        } else if (polygonIa && (polygonIa==17 || attempt==1)) {
            // RECT must cover the left half directly and the right half
            // via ExecuteIndirect. A QUAD indirect call must fail Close
            // until the GPU converter can emit indexed quad geometry.
            const D3D12_RECT left{0,0,4,8},right{4,0,8,8};
            if (polygonIa==17) {
                list->RSSetScissorRects(1,&left);
                list->DrawInstanced(3,1,0,0);
            }
            list->RSSetScissorRects(1,&right);
            std::bit_cast<Indirect>(slots[0x1E8/8])(list.Get(),signature.Get(),1,arguments.Get(),0,nullptr,0);
        } else if (!input || buffer || rootSrv || counter) {
            // All vertex paths produce the same interpolated gradient.
            const D3D12_RECT full{0,0,8,8};
            list->RSSetScissorRects(1,&full);
            if (mesh) {
                using DispatchMesh=void(STDMETHODCALLTYPE*)(void*,UINT,UINT,UINT);
                std::bit_cast<DispatchMesh>(slots[0x408/8])(list.Get(),1,1,1);
            } else {
                list->DrawInstanced(0,1,0,0);
                list->DrawInstanced(3,0,0,0);
                list->DrawInstanced(polygonIa==19 ? 4 : 3,1,0,0);
            }
        } else for (UINT i=0;i<(attempt==2 ? 2u : 1u);++i) {
            const D3D12_RECT half{LONG(i*4),0,LONG(i*4+4),8};
            const UINT args[]{1-i,attempt==1 || (dynamicSampler && expectGpuFault && i) ? 3u : i};
            list->RSSetScissorRects(1,&half);
            // A hole in the root block and an unwritten sampler both fail Close.
            if (!attempt) std::bit_cast<Word>(slots[0x130/8])(list.Get(),1,i,1);
            else std::bit_cast<Words>(slots[0x140/8])(list.Get(),1,2,args,0);
            if (i || attempt==1)
                std::bit_cast<Indirect>(slots[0x1E8/8])(list.Get(),signature.Get(),1,arguments.Get(),0,nullptr,0);
            else list->DrawInstanced(3,1,0,0);
        }
        const auto hr=list->Close();
        if (attempt<2 && hr==E_NOTIMPL) continue;
        if (attempt!=2 || FAILED(hr)) {
            std::fprintf(stderr,"FAIL: guest graphics attempt %u Close=0x%08lx\n",attempt,hr);
            return false;
        }
        ID3D12CommandList* submitted[]{list.Get()};
        queue->ExecuteCommandLists(1,submitted);
        using Signal=HRESULT(STDMETHODCALLTYPE*)(void*,ID3D12Fence*,UINT64);
        const auto signal=std::bit_cast<Signal>((*reinterpret_cast<const FARPROC* const*>(queue.Get()))[0x80/8]);
        if (expectGpuFault) {
            // Use this draw's isolated queue. The fault must be visible
            // after retirement and must prevent publication of its signal.
            const auto deadline=GetTickCount64()+3000;
            HRESULT status=S_OK;
            while (SUCCEEDED(status) && !fence->GetCompletedValue() && GetTickCount64()<deadline) {
                Sleep(1);
                status=signal(queue.Get(),fence.Get(),1);
            }
            return status==DXGI_ERROR_UNSUPPORTED && !fence->GetCompletedValue() &&
                   SUCCEEDED(desktop->GetDeviceRemovedReason());
        }
        HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!done) return false;
        const bool ok=SUCCEEDED(signal(queue.Get(),fence.Get(),1)) &&
            SUCCEEDED(fence->SetEventOnCompletion(1,done)) && WaitForSingleObject(done,10000)==WAIT_OBJECT_0 &&
            fence->GetCompletedValue()==1 && SUCCEEDED(desktop->GetDeviceRemovedReason());
        CloseHandle(done);
        return ok;
    }
    return false;
}

inline bool CheckNativeColor(ID3D12PipelineState* pipeline, ID3D12RootSignature* root, UINT expected,
                             NativeLinkCase link=NativeLinkCase::Single, void* guest=nullptr, bool mesh=false,
                             UINT polygonIa=0, bool expectGpuFault=false)
{
    const bool sparse=link==NativeLinkCase::SparseTargets;
    const bool sample=UsesPixelSampler(link);
    const bool structured=link==NativeLinkCase::IndexedStructured || link==NativeLinkCase::VccOffset ||
                          link==NativeLinkCase::FixedScalarRaw ||
                          link==NativeLinkCase::PendingRelative || link==NativeLinkCase::ScalarOffset;
    const bool typedHeap=link==NativeLinkCase::TypedHeap || UsesPixelPartition(link);
    const bool rootSrv=UsesVertexRootSrv(link);
    const bool max64=link==NativeLinkCase::ImageMax64;
    const bool image=link==NativeLinkCase::ImageCounter || max64;
    const bool nullCounter=link==NativeLinkCase::NullCounter || link==NativeLinkCase::NullCounterLate;
    const bool counter=nullCounter || link==NativeLinkCase::PixelCounter || link==NativeLinkCase::SelectedCounter ||
                       link==NativeLinkCase::CoveredCounter || image;
    const bool guestDraw=mesh || polygonIa || sample || structured || typedHeap || rootSrv || counter ||
                         (guest && link==NativeLinkCase::Multiple);
    using Microsoft::WRL::ComPtr;
    ID3D12Pageable* unwrapped = nullptr;
    if (!scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(pipeline, unwrapped) || !unwrapped)
        return false;
    auto* pso = static_cast<ID3D12PipelineState*>(unwrapped);
    ComPtr<ID3D12Device> device;
    if (FAILED(pso->GetDevice(IID_PPV_ARGS(&device)))) return false;
    CommandQueueFixture queue;
    if (FAILED(queue.Initialize(device.Get())) || FAILED(queue.BeginRecording(pso))) return false;
    constexpr UINT size = 8, pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const auto props = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto texture = Texture2DDesc(size,size,DXGI_FORMAT_R8G8B8A8_UNORM,1,1,
                                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,sparse ? 3u : sample ? 2u : 1u};
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> color, second, readback, shortRoot;
    const D3D12_CLEAR_VALUE clear{texture.Format, {0,0,1,1}};
    if (FAILED(device->CreateDescriptorHeap(&heapDesc,IID_PPV_ARGS(&heap))) ||
        FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&texture,
            D3D12_RESOURCE_STATE_RENDER_TARGET,&clear,IID_PPV_ARGS(&color))) ||
        FAILED(CreateCommittedBuffer(device.Get(),D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST,pitch*(size*(sparse ? 2u : 1u)+UINT(counter)),readback))) return false;
    const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color.Get(),nullptr,rtv);
    auto* list = queue.List();
    list->ClearRenderTargetView(rtv,clear.Color,0,nullptr);
    if (!guestDraw) list->SetGraphicsRootSignature(root);
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    ComPtr<ID3D12Resource> constants;
    if (sample) {
        // Red left half, green right half. At U=1.25 wrapping reads
        // red and clamping reads green, without a second PSO.
        if (FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&texture,
                D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&second)))) return false;
        const D3D12_CPU_DESCRIPTOR_HANDLE target{
            rtv.ptr+device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
        device->CreateRenderTargetView(second.Get(),nullptr,target);
        const FLOAT red[]{1,0,0,1},green[]{0,1,0,1};
        const D3D12_RECT right{size/2,0,size,size};
        list->ClearRenderTargetView(target,red,0,nullptr);
        list->ClearRenderTargetView(target,green,1,&right);
        auto ready=TransitionBarrier(second.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1,&ready);
    }
    if (structured) {
        const UINT data[]{expectGpuFault ? 3u : 2u,UINT_MAX,0,
                          link==NativeLinkCase::FixedScalarRaw ? 0x3f800000u : 1u,
                          0x10000,UINT_MAX,UINT_MAX,UINT_MAX};
        if (FAILED(CreateSeededUploadBuffer(device.Get(),data,sizeof(data),second))) return false;
    }
    if (typedHeap) {
        // StartVertexLocation advances IA fetch, not non-indexed SV_VertexID.
        // Bias 2 and 5 give red 0 and .75, away from UNORM rounding ties.
        const UINT data[]{2,0,0,1,0x10000,0,0,0, 5,0,0,0,0,0,1,0x10000};
        if (FAILED(CreateSeededUploadBuffer(device.Get(),data,sizeof(data),second))) return false;
    }
    if (rootSrv) {
        // Use guest allocations so VA resolution sees the exact logical
        // byte lengths. Poison the prefix to catch a dropped root offset.
        const UINT data[]{UINT_MAX,UINT_MAX,UINT_MAX,UINT_MAX, 0,1,0x10000,0x3f800000};
        auto* title=static_cast<ID3D12Device*>(guest);
        if (FAILED(CreateSeededUploadBuffer(title,data,sizeof(data),second)) ||
            FAILED(CreateSeededUploadBuffer(title,data,sizeof(data)-sizeof(UINT),shortRoot))) return false;
    }
    constexpr UINT seed=37;
    const auto counterFormat=max64 ? DXGI_FORMAT_R32G32_UINT : DXGI_FORMAT_R32_UINT;
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{0,{counterFormat,1,1,1,pitch}};
    if (image) {
        // The new low word is smaller. A pair of independent 32-bit maxima
        // would incorrectly preserve the seed instead of replacing both words.
        const UINT initial[pitch/4]{seed,1};
        const auto desc=Texture2DDesc(1,1,counterFormat,1,1,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&desc,
                D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&second))) ||
            FAILED(CreateSeededUploadBuffer(device.Get(),initial,sizeof(initial),constants))) return false;
        D3D12_TEXTURE_COPY_LOCATION from{constants.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint=footprint;
        D3D12_TEXTURE_COPY_LOCATION to{second.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        const auto ready=TransitionBarrier(second.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1,&ready);
    } else if (counter) {
        if (FAILED(CreateCommittedBuffer(device.Get(),D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_COMMON,
                sizeof(UINT),second,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) ||
            FAILED(CreateSeededUploadBuffer(device.Get(),&seed,sizeof(seed),constants))) return false;
        list->CopyBufferRegion(second.Get(),0,constants.Get(),0,sizeof(seed));
    }
    if (guestDraw) {
        auto ready=TransitionBarrier(color.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1,&ready);
        if (!guest || FAILED(queue.SubmitAndWait()) ||
            !RecordGuestTriangle(static_cast<ID3D12Device*>(guest),device.Get(),pipeline,root,
                                   second.Get(),color.Get(),shortRoot.Get(),mesh,typedHeap,counter,polygonIa,
                                   expectGpuFault,UsesDynamicPixelSampler(link),link==NativeLinkCase::FixedScalarRaw) ||
            FAILED(queue.BeginRecording())) return false;
        list=queue.List();
    }
    if (link==NativeLinkCase::IndexedCbv) {
        const float values[64]{0,0,0,2, -1,1,0,1, 3,1,0,1, -1,-3,0,1};
        const D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,
                                               D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        if (FAILED(CreateSeededUploadBuffer(device.Get(),values,sizeof(values),constants)) ||
            FAILED(device->CreateDescriptorHeap(&views,IID_PPV_ARGS(&viewHeap)))) return false;
        const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{constants->GetGPUVirtualAddress(),sizeof(values)};
        device->CreateConstantBufferView(&cbv,viewHeap->GetCPUDescriptorHandleForHeapStart());
        list->SetDescriptorHeaps(1,viewHeap.GetAddressOf());
        list->SetGraphicsRootDescriptorTable(0,viewHeap->GetGPUDescriptorHandleForHeapStart());
    }
    if (sparse) {
        if (FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&texture,
                D3D12_RESOURCE_STATE_RENDER_TARGET,&clear,IID_PPV_ARGS(&second)))) return false;
        const auto stride=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_RENDER_TARGET_VIEW_DESC nullView{texture.Format,D3D12_RTV_DIMENSION_TEXTURE2D};
        device->CreateRenderTargetView(nullptr,&nullView,{rtv.ptr+stride});
        const D3D12_CPU_DESCRIPTOR_HANDLE target{rtv.ptr+2*stride};
        device->CreateRenderTargetView(second.Get(),nullptr,target);
        list->ClearRenderTargetView(target,clear.Color,0,nullptr);
    }
    if (!guestDraw) list->OMSetRenderTargets(sparse ? 3 : 1,&rtv,TRUE,nullptr);
    const D3D12_VIEWPORT viewport{0,0,size,size,0,1};
    const D3D12_RECT rect{0,0,size,size};
    list->RSSetViewports(1,&viewport);
    list->RSSetScissorRects(1,&rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (!guestDraw) list->DrawInstanced(3,1,0,0);
    auto barrier = TransitionBarrier(color.Get(),guestDraw ? D3D12_RESOURCE_STATE_COMMON :
                                      D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1,&barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint.Footprint = {texture.Format,size,size,1,pitch};
    D3D12_TEXTURE_COPY_LOCATION src{color.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    if (image) {
        barrier=TransitionBarrier(second.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1,&barrier);
        dst.PlacedFootprint=footprint;
        dst.PlacedFootprint.Offset=pitch*size;
        src.pResource=second.Get();
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    } else if (counter) RecordCopyCommonBufferToReadback(list,readback.Get(),pitch*size,second.Get(),0,sizeof(UINT));
    if (sparse) {
        barrier=TransitionBarrier(second.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1,&barrier);
        src.pResource=second.Get();
        dst.PlacedFootprint.Offset=pitch*size;
        list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    }
    if (FAILED(queue.SubmitAndWait())) return false;
    void* pixels = nullptr;
    if (FAILED(readback->Map(0,nullptr,&pixels))) return false;
    bool ok = true;
    if (counter) {
        const auto* count=static_cast<const UINT*>(pixels)+pitch*size/sizeof(UINT);
        ok=max64 ? count[0]==1 && count[1]==2 : count[0]==seed+size*size;
        if (!ok) std::fprintf(stderr,"FAIL: pixel UAV case %u low=%u high=%u\n",UINT(link),count[0],max64 ? count[1] : 0);
        else if (!max64) std::puts(image ? "PASS: PS image atomic, 64 increments and missing UAV rejection" :
                    "PASS: guest PS typed UAV atomic, 64 increments and incompatible format rejection");
    }
    UINT winners=0;
    std::array<UINT,size/2> prefixQuads{};
    for (UINT y=0; y<size; ++y) for (UINT x=0; x<size; ++x) {
        // The oversized triangle covers all pixels. Quantize each channel
        // separately, matching the UNORM render target.
        const auto unit = [](int value) { return std::clamp((value*255+8)/16,0,255); };
        const bool split=link==NativeLinkCase::LiveSplit32 || link==NativeLinkCase::LiveSplit64;
        const bool reenter=split || link==NativeLinkCase::LiveIf || link==NativeLinkCase::LiveElse ||
                           link==NativeLinkCase::LiveCross || link==NativeLinkCase::LiveCoverage ||
                           link==NativeLinkCase::LiveTopTest || link==NativeLinkCase::LiveMaskNot ||
                           link==NativeLinkCase::LiveChild || link==NativeLinkCase::LiveSharedExit ||
                           link==NativeLinkCase::LivePrivateExit || link==NativeLinkCase::LivePrivateBypass ||
                           link==NativeLinkCase::LiveTailSkip || link==NativeLinkCase::LiveTailTake ||
                           link==NativeLinkCase::ReenterQuad32 || link==NativeLinkCase::ReenterQuad64 ||
                           link==NativeLinkCase::LiveBallot32 ||
                           link==NativeLinkCase::DppQuad || link==NativeLinkCase::DppLiveVote ||
                           link==NativeLinkCase::LiveSpill || link==NativeLinkCase::LiveQuadVarying ||
                           link==NativeLinkCase::DynamicLaneLive || link==NativeLinkCase::CrossArmFree32 ||
                           link==NativeLinkCase::CrossArmLoop32;
        const UINT blue=UsesPixelPartition(link) ? unit(y>=4 && x<4 ? 4 : 10) :
                        link==NativeLinkCase::LiveSharedExit || link==NativeLinkCase::LivePrivateExit ||
                        link==NativeLinkCase::LiveTailTake ||
                        link==NativeLinkCase::AlternateExit || link==NativeLinkCase::SentinelLoad ||
                        link==NativeLinkCase::AlternateEarly || link==NativeLinkCase::AlternateBypass ||
                        link==NativeLinkCase::AlternateAfterExit ||
                        link==NativeLinkCase::SentinelMoves || link==NativeLinkCase::SentinelNumericLoad ||
                        link==NativeLinkCase::InterleavedSecond ? 255 :
                        link==NativeLinkCase::OuterLoopCounter && x>=4 ? unit(6) :
                        (link==NativeLinkCase::CountMask32 || link==NativeLinkCase::CountEmptyQuad32) && x>=4 ? 255 :
                        (link==NativeLinkCase::ElectExec32 || link==NativeLinkCase::ElectRaster32 ||
                         link==NativeLinkCase::ElectSaved32) && x>=4 ? 255 :
                        (link==NativeLinkCase::VoteSplitThen32 || link==NativeLinkCase::VoteSplitElse32) &&
                            x>=4 ? 255 :
                        (link==NativeLinkCase::VoteCount32 || link==NativeLinkCase::VoteCountLane32) &&
                            x>=4 ? unit(4) :
                        (link==NativeLinkCase::VoteDrainSplit32 || link==NativeLinkCase::VoteDrainGuard32) &&
                            x>=4 && y>=4 ? unit(6) :
                        (link==NativeLinkCase::LivePrivateBypass || link==NativeLinkCase::LiveTailSkip) ? 0 :
                        (link==NativeLinkCase::ReleasedMask ||
                         (link==NativeLinkCase::LiveChild && x==2)) && y>=4 ? 255 :
                        link==NativeLinkCase::SurvivorLiteral || link==NativeLinkCase::SurvivorAdd || (link==NativeLinkCase::LiveMaskNot && y>=4) ? 255 :
                        link==NativeLinkCase::LiveTopTest ? unit(4) :
                        (link==NativeLinkCase::ColdPredicated || link==NativeLinkCase::LiveCoverage) ?
                            (y>=4 ? 255 : 0) :
                        link==NativeLinkCase::RepeatExit64 && x>=4 ? unit(8) :
                        link==NativeLinkCase::RepeatTwoExits ? (x>=4 ? 255 : y>=4 ? unit(4) : 0) :
                        link==NativeLinkCase::InlineAncestor && x>=4 && y>=4 ? 255 :
                        (link==NativeLinkCase::RepeatTopTest || link==NativeLinkCase::RepeatGuard) ?
                            (x>=4 ? 255 : unit(4)) :
                        (link==NativeLinkCase::ArmDrain || link==NativeLinkCase::SelectedDrain32) && x>=4 ? unit(4) :
                        link==NativeLinkCase::SelectedBitDrain64 && x>=4 ? unit(6) :
                        link==NativeLinkCase::SelectedBitZero64 && x>=4 ? unit(4) :
                        link==NativeLinkCase::InlineScalar32 || link==NativeLinkCase::InlineScalar64 ||
                        link==NativeLinkCase::OppositeScalar32 || link==NativeLinkCase::OppositeScalar64 ||
                        link==NativeLinkCase::SelectedVoteAlias32 ||
                        ((link==NativeLinkCase::SelectedDrainPair64 ||
                          link==NativeLinkCase::SelectedDrainRestoreFirst64) && x<4) ? unit(6) :
                        link==NativeLinkCase::ScalarTable32 || link==NativeLinkCase::ScalarTable64 ? unit(4) :
                        link==NativeLinkCase::ReduceMin32 && x>=4 ? unit(3) :
                        link==NativeLinkCase::ReduceMax32 && x>=4 ? unit(6) :
                        link==NativeLinkCase::ReduceBound32 && x>=4 ? unit(9) :
                        (link==NativeLinkCase::ReduceOr32 || link==NativeLinkCase::ReduceBranch32 ||
                         link==NativeLinkCase::ReduceBranchWqm) && x>=4 ? unit(9) :
                        (link==NativeLinkCase::FirstQuad32 || link==NativeLinkCase::FirstCovered32 ||
                         link==NativeLinkCase::FirstGuard32) && x>=4 ? 255 :
                        link==NativeLinkCase::FirstParent32 || link==NativeLinkCase::FirstParent64 ? 255 :
                        ((split && y>=4) || link==NativeLinkCase::LiveElse || link==NativeLinkCase::LiveCross) ? 255 :
                        reenter && x==2 ? unit(6) :
                        link==NativeLinkCase::QuadRows && x>=4 ? unit(2*y+1) :
                        (link==NativeLinkCase::QuadSum ||
                         (link==NativeLinkCase::QuadArmFetch && x>=3)) ? unit(2*(y&~1u)+1) :
                        (link==NativeLinkCase::Quad || link==NativeLinkCase::QuadArm ||
                         link==NativeLinkCase::QuadArmMasked) && x>=4 ? unit(2*(y&~1u)+1) :
                        // Red = saturate((4*x-6)/16). The first column
                        // above 1/4 is x=3; SDWA reads this lane directly.
                        (link==NativeLinkCase::LoopInterpolation ||
                         (link==NativeLinkCase::MaskedInterpolation && 4*int(x)-6>4)) ? unit(2*y+1) :
                        (link==NativeLinkCase::SelectedCompare || link==NativeLinkCase::SelectedMux ||
                         link==NativeLinkCase::InlineCompare ||
                         link==NativeLinkCase::SplitDefinition) &&
                            4*int(x)-6>4 ? 255 :
                        (link==NativeLinkCase::VoteKeep || link==NativeLinkCase::VoteVarying) && y>=4 ? 255 : 0;
        const UINT red=typedHeap ? unit(x<4 ? 0 : 12) : unit(4*x-6);
        const auto actual = static_cast<const UINT*>(pixels)[y*pitch/4+x];
        UINT gradient = 0xff000000u | (blue<<16) | (unit(2*y+1)<<8) | red;
        if (link==NativeLinkCase::PixelQuadPrefix64) {
            const UINT corner=(x&1u)|((y&1u)<<1);
            gradient=(gradient&0xff00ffffu)|(((corner+1u)&3u)<<17);
        }
        if (link==NativeLinkCase::PixelPrefix32) {
            // Raster quad order is device-specific. Every complete 2x2
            // quad must nevertheless contain four distinct lane IDs in
            // 0..31, even in the upper half of a wider hardware wave.
            const UINT encoded=(actual>>16)&255;
            auto& seen=prefixQuads[x/2];
            if (!(x&1) && !(y&1)) seen=0;
            const UINT bit=encoded>=2 && encoded<=64 && !(encoded&1) ? 1u<<(encoded/2-1) : 0;
            if (!bit || (seen&bit)) {
                if (ok) std::fprintf(stderr,"pixel (%u,%u) invalid prefix byte %u, quad lanes %08X\n",
                                     x,y,encoded,seen);
                ok=false;
            }
            seen|=bit;
        }
        if (link==NativeLinkCase::QuadCoverage) {
            // The diagonal is the bottom-right edge and is excluded.
            const bool helper=(x^1u)+y>=size-1;
            gradient=x+y>=size-1 ? 0xffff0000u : helper ? 0xffff00ffu : 0xff0000ffu;
        }
        if (max64) {
            const bool first=(actual>>16)==0x2093;
            winners+=UINT(first);
            gradient=(gradient&65535u)|(first ? 0x20930000u : 0x40040000u);
        }
        const bool secondKill=link==NativeLinkCase::SecondDiscard32 || link==NativeLinkCase::SecondDiscard64 ||
                              link==NativeLinkCase::VoteRemove;
        const bool killed=link==NativeLinkCase::KillSibling ? (x>=2 || y<4) :
                          secondKill ? (x>=3 || y>=4) :
                          (link==NativeLinkCase::Discard32 || link==NativeLinkCase::Discard64 ||
                           link==NativeLinkCase::SurvivorLiteral || link==NativeLinkCase::SurvivorAdd ||
                           link==NativeLinkCase::VoteKeep || link==NativeLinkCase::VoteVarying ||
                           link==NativeLinkCase::DppLiveVarying || reenter) && x>=3;
        const bool selectedRows=y<7 && (y>0 || link==NativeLinkCase::NestedUniformOuter ||
                                        link==NativeLinkCase::NestedVoteNsa);
        const auto extraBlue=(UsesFlatGradient(link) || (UsesDualSampler(link) ? y<4 :
                               UsesNestedTexture(link) && selectedRows)) ? 0xff0000u : 0u;
        const bool clearAlpha=(link==NativeLinkCase::SelectedLod && y>0) ||
                              (link==NativeLinkCase::SplitLod && y!=1);
        const auto sampleMask=clearAlpha ? 0x00ffffffu : UINT_MAX;
        const auto want = structured && expectGpuFault ? 0xffff0000u :
                          link==NativeLinkCase::VaryingMaskRead ? (x<4 ? 0xff00ffffu : 0xff000000u) :
                          link==NativeLinkCase::OppositeNarrowed && x<4 ? 0xff00ffffu :
                          UsesLiveGradient(link) && y==7 ? 0xffff0000u :
                          sample ? (extraBlue | (x<4 ? 0xff00ff00u : expectGpuFault ? 0xffff0000u : 0xff0000ffu)) & sampleMask :
                          killed || nullCounter ? 0xffff0000u : expected ? expected : gradient;
        // Prefix blue was checked against the quad above. All other
        // channels use the ordinary interpolation oracle.
        const UINT channels=link==NativeLinkCase::PixelPrefix32 ? 0xff00ffffu : UINT_MAX;
        const bool matches=((actual^want)&channels)==0;
        if (ok && !matches) std::fprintf(stderr,"pixel (%u,%u) expected %08X got %08X\n",x,y,want,actual);
        ok &= matches;
        if (sparse) ok &= static_cast<const UINT*>(pixels)[(y+size)*pitch/4+x]==0xff00ff00u;
    }
    const D3D12_RANGE none{};
    readback->Unmap(0,&none);
    if (max64) {
        if (winners!=1) return false;
        if (ok) std::puts("PASS: PS 64-bit image UMAX, both result words and one winning GLC pair");
    }
    if (ok && link==NativeLinkCase::RootSampler)
        std::puts("PASS: Scarlett Draw and ExecuteIndirect, root constant hole and unwritten sampler rejection, 32 clamp and 32 wrap pixels");
    return ok;
}

// Reuse the caller's stream layout, but never retain or change its bytecode.
inline bool CheckNativeVaryings(void* device, auto create, ID3D12RootSignature* root,
                                std::array<unsigned char,0x2B0> bytes, auto createRoot, auto serialize)
{
    using Case = NativeLinkCase;
    const auto base=bytes;
    // On an older adapter the same guest shader must fail PSO creation.
    Microsoft::WRL::ComPtr<ID3D12Device> adapter;
    if (FAILED(root->GetDevice(IID_PPV_ARGS(&adapter)))) return false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS9 typed{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 integer{};
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
    const bool atomic64=SUCCEEDED(adapter->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9,&typed,sizeof(typed))) &&
        typed.AtomicInt64OnTypedResourceSupported &&
        SUCCEEDED(adapter->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1,&integer,sizeof(integer))) &&
        integer.Int64ShaderOps &&
        SUCCEEDED(adapter->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,&model,sizeof(model))) &&
        model.HighestShaderModel>=D3D_SHADER_MODEL_6_6;
    const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(),bytes.data()};
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_CBV,1,3,1,0};
    D3D12_ROOT_PARAMETER table{};
    table.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable={1,&range};
    table.ShaderVisibility=D3D12_SHADER_VISIBILITY_VERTEX;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version=D3D_ROOT_SIGNATURE_VERSION_1_0;
    desc.Desc_1_0={1,&table};
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> withCbv;
    if (FAILED(serialize(&desc,blob.GetAddressOf(),nullptr)) ||
        FAILED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&withCbv))))
        return false;
    D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,3,1,0};
    table.DescriptorTable={1,&srv};
    Microsoft::WRL::ComPtr<ID3D12RootSignature> withSrv;
    if (FAILED(serialize(&desc,blob.ReleaseAndGetAddressOf(),nullptr)) ||
        FAILED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&withSrv))))
        return false;
    // Reuse identical shader bytes with three roots to exercise register
    // and space validation independently of the stage translation cache.
    D3D12_DESCRIPTOR_RANGE uav{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,3,1,0};
    table.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> withCounter, wrongCounter;
    for (bool valid:{false,true}) {
        table.DescriptorTable={1,valid ? &uav : &srv};
        auto& out=valid ? withCounter : wrongCounter;
        if (FAILED(serialize(&desc,blob.ReleaseAndGetAddressOf(),nullptr)) ||
            FAILED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&out))))
            return false;
    }
    table.ShaderVisibility=D3D12_SHADER_VISIBILITY_VERTEX;
    table.ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> raw, wrongSpace, wrongRegister;
    const auto rootSrv=[&](UINT reg,UINT space,auto& result) {
        table.Descriptor={reg,space};
        return SUCCEEDED(serialize(&desc,blob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),
                                    IID_PPV_ARGS(result.GetAddressOf())));
    };
    if (!rootSrv(3,1,raw) || !rootSrv(3,2,wrongSpace) || !rootSrv(4,1,wrongRegister))
        return false;
    // Identical b7 root word and guest shader. Only the direct-indexing
    // flag and a possible collision with the host metadata SRV differ.
    D3D12_ROOT_PARAMETER directParams[2]{};
    directParams[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    directParams[0].Constants={7,0,1};
    directParams[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_VERTEX;
    directParams[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
    directParams[1].Descriptor={translated_shader_cache::kSlotStridesRegister,
                                translated_shader_cache::kNativeRootBoundSpace};
    Microsoft::WRL::ComPtr<ID3D12RootSignature> direct, missingFlag, metadataConflict;
    const auto heapRoot=[&](UINT count,D3D12_ROOT_SIGNATURE_FLAGS flags,auto& result) {
        desc.Desc_1_0={count,directParams,0,nullptr,flags};
        return SUCCEEDED(serialize(&desc,blob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),
                                    IID_PPV_ARGS(result.GetAddressOf())));
    };
    constexpr auto indexed=D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    if (!heapRoot(1,indexed,direct) || !heapRoot(1,D3D12_ROOT_SIGNATURE_FLAG_NONE,missingFlag) ||
        !heapRoot(2,indexed,metadataConflict)) return false;
    // The pixel partition reads b7 too. Keep the vertex-only root to
    // exercise stage visibility with exactly the same shader bytes.
    Microsoft::WRL::ComPtr<ID3D12RootSignature> sharedDirect;
    directParams[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
    if (!heapRoot(1,indexed,sharedDirect)) return false;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].DescriptorTable={1,&srv};
    params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants={7,0,2};
    desc.Desc_1_0={2,params,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
    Microsoft::WRL::ComPtr<ID3D12RootSignature> withSampler;
    if (FAILED(serialize(&desc,blob.ReleaseAndGetAddressOf(),nullptr)) ||
        FAILED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&withSampler))))
        return false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> withBothHeaps;
    desc.Desc_1_0.Flags|=indexed;
    if (FAILED(serialize(&desc,blob.ReleaseAndGetAddressOf(),nullptr)) ||
        FAILED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&withBothHeaps))))
        return false;
    D3D12_STATIC_SAMPLER_DESC fixed{};
    fixed.AddressU=fixed.AddressV=fixed.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    fixed.MaxAnisotropy=1;
    fixed.ComparisonFunc=D3D12_COMPARISON_FUNC_NEVER;
    fixed.MaxLOD=1.f;
    fixed.ShaderRegister=3;
    fixed.RegisterSpace=1;
    fixed.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    desc.Desc_1_0={2,params,1,&fixed,D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
    Microsoft::WRL::ComPtr<ID3D12RootSignature> staticRoot, badAddress, badVisibility;
    for (auto* target:{std::addressof(staticRoot),std::addressof(badAddress),std::addressof(badVisibility)}) {
        fixed.AddressU=target==std::addressof(badAddress) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        fixed.ShaderVisibility=target==std::addressof(badVisibility) ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
        if (FAILED(serialize(&desc,blob.ReleaseAndGetAddressOf(),nullptr)) ||
            FAILED(createRoot(device,0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(target->GetAddressOf()))))
            return false;
    }
    bool allPassed=true;
    for (Case link : {Case::Multiple, Case::MissingExport, Case::DuplicateExport,
                      Case::StaticAndHeap, Case::StaticWrongAddress, Case::StaticWrongVisibility,
                      Case::SpillImage, Case::SpillWrongWord, Case::SpillMissingLane, Case::BiasVote, Case::BiasVarying,
                      Case::TexelVote, Case::TexelVarying, Case::TexelPackedMip,
                      Case::UnknownParameter, Case::WrongRows, Case::DuplicateRow,
                      Case::DuplicateAttribute, Case::MaskedChannel, Case::MismatchedPair,
                      Case::ReplacedBarycentric, Case::PixelPosition, Case::InvalidFlatSource,
                      Case::SparseTargets, Case::OverlappingPatch, Case::Quad, Case::MissingQuadWait,
                      Case::QuadArm, Case::QuadArmBypass, Case::QuadArmMissingWait,
                      Case::QuadArmFetch, Case::QuadArmMasked, Case::QuadArmLate,
                      Case::QuadSum, Case::QuadOneAxis, Case::QuadTexel, Case::QuadTexelVarying,
                      Case::Discard32, Case::Discard64, Case::InvalidEmptyPath, Case::IndexedCbv,
                      Case::MissingCbvWait, Case::RootSampler, Case::MisalignedSampler,
                      Case::DynamicSampler, Case::DynamicSamplerPending, Case::DynamicSamplerMissingFeature,
                      Case::DynamicSamplerStaleMask,
                      Case::ScalarBits, Case::ScalarBallot, Case::ScalarMissingCarry, Case::NestedScc, Case::NestedStale, Case::StaticScc, Case::StaleScc, Case::EndlessScc, Case::LiteralSccTarget,
                      Case::Loop32, Case::Loop64, Case::VaryingLatch, Case::BadBackEdge,
                      Case::LoopReload, Case::LoopStaleBinding, Case::UniformMaskRead, Case::UniformVccRead,
                      Case::LoopHeaderWait, Case::LoopMissingHeaderWait, Case::LoopMissingExitWait,
                      Case::CrossLoop, Case::CrossLoopEntry,
                      Case::LoopCarry32, Case::LoopCarryMissingWait32, Case::LoopCarryMissingExit32,
                      Case::RepeatCarry32, Case::RepeatOverwrite32, Case::RepeatMissingExit32,
                      Case::VaryingMaskRead, Case::VaryingMaskValue, Case::MissingMaskRead, Case::ExpandedMaskRead,
                      Case::OppositeRead, Case::OppositeNarrowed, Case::OppositeEscaped, Case::OppositeVaryingFma,
                      Case::MaskedImage, Case::PendingImage, Case::SplitGradient, Case::SplitChangedUV, Case::SplitPartialUV,
                      Case::SelectedLod, Case::SelectedLodPartialUV, Case::SelectedLodHeap,
                      Case::SplitLod, Case::SplitLodPartialUV,
                      Case::NestedSplitGradient, Case::NestedSplitPartial,
                      Case::KillSibling, Case::KillWrongSubset, Case::KillWrongCoverage,
                      Case::RepeatExit64, Case::RepeatStaleHigh64, Case::RepeatMissingValue64, Case::RepeatWrongMask64,
                      Case::RepeatTwoExits, Case::RepeatWrongUpdate, Case::RepeatWrongLatch,
                      Case::RepeatOverwriteVcc, Case::InlineAncestor, Case::InlineAncestorClobber, Case::InlineAncestorMissing,
                      Case::RepeatTopTest, Case::RepeatBadUpdate, Case::RepeatBadRestore,
                      Case::ArmDrain, Case::ArmDrainNoLimit, Case::ArmDrainClobber, Case::ArmDrainMissingZero,
                      Case::RepeatGuard, Case::RepeatGuardEscape,
                      Case::SelectedDrain32, Case::SelectedDrainClobber32,
                      Case::SelectedBitDrain64, Case::SelectedBitZero64,
                      Case::SelectedBitPair64, Case::SelectedBitWrong64,
                      Case::SelectedVoteAlias32, Case::SelectedVoteClobber32, Case::SelectedVoteHalf64,
                      Case::SelectedDrainPair64, Case::SelectedDrainHalf64, Case::SelectedDrainReversed64,
                      Case::SelectedDrainRestoreFirst64, Case::SelectedDrainLostRestore64,
                      Case::SelectedDrainPending64, Case::SelectedDrainPendingOverwrite64,
                      Case::SelectedDrainPendingExit64,
                      Case::InlineScalar32, Case::InlineScalar64,
                      Case::InlineScalarEndless64, Case::InlineScalarOverwrite64,
                      Case::OppositeScalar32, Case::OppositeScalar64,
                      Case::OppositeScalarClobber, Case::OppositeScalarUnknown,
                      Case::ScalarTable32, Case::ScalarTable64, Case::ScalarTableWrap, Case::ScalarTableClobber,
                      Case::LiveTopTest, Case::LiveTopEnd,
                      Case::LiveMaskNot, Case::LiveMaskClobber, Case::SurvivorLiteral,
                      Case::SurvivorStale, Case::SurvivorAdd, Case::SelectedMux, Case::SelectedMuxMissing,
                      Case::ReleasedMask, Case::ReleasedMaskStale, Case::LiveChild, Case::LiveChildStale,
                      Case::LiveSharedExit, Case::LivePrivateExit, Case::LivePrivateBypass, Case::LivePrivateUndefined,
                      Case::LiveTailSkip, Case::LiveTailTake, Case::LiveTailMissing,
                      Case::AlternateExit, Case::AlternateContinue, Case::AlternateUndefined,
                      Case::AlternateEarly, Case::AlternateLate, Case::AlternateMissing,
                      Case::AlternateAfterExit, Case::AlternateAfterMissing,
                      Case::AlternateBypass, Case::AlternateLoaded, Case::AlternateEscape,
                      Case::OuterLoopCounter, Case::OuterLoopStalled, Case::OuterLoopWrongRestore,
                      Case::CountMask32, Case::CountEmptyQuad32, Case::CountOutside32, Case::CountEscaped32,
                      Case::ElectExec32, Case::ElectClobber32, Case::ElectUndefined32, Case::ElectBranch32,
                      Case::ElectRaster32, Case::ElectSaved32, Case::ElectWordEscape32, Case::ElectVoteEscape32,
                      Case::VoteSplitThen32, Case::VoteSplitElse32, Case::VoteSplitStale32, Case::VoteSplitWrongRestore32,
                      Case::VoteCount32, Case::VoteCountLane32, Case::VoteCountRange32, Case::VoteCountStalled32,
                      Case::VoteDrainSplit32, Case::VoteDrainGuard32, Case::VoteDrainClobber32,
                      Case::VoteDrainSkip32, Case::VoteDrainMask32,
                      Case::SentinelLoad, Case::SentinelBypass, Case::SentinelBadBypass, Case::SentinelEscape,
                      Case::SentinelMoves, Case::SentinelStaleVote, Case::SentinelNumericLoad,
                      Case::SentinelNumericBypass, Case::SentinelNumericFall,
                      Case::InterleavedFirst, Case::InterleavedSecond, Case::InterleavedUndefined,
                      Case::ColdPredicated, Case::ColdPredicatedWrong, Case::LiveCoverage,
                      Case::LiveCoverageBypass, Case::LiveCoverageUnknown, Case::LiveCoverageEscape,
                      Case::LiveCarryClobber,
                      Case::IndexedStructured, Case::PendingRelative, Case::ScalarOffset, Case::FixedScalarRaw,
                      Case::VaryingFirstLane, Case::VaryingBufferIndex, Case::InvalidStride,
                      Case::VaryingFirstVote,
                      Case::VccOffset, Case::VccOffsetNoWait, Case::VccOffsetPredicate, Case::PixelVccWord, Case::PixelVccStale,
                      Case::PixelVccBallot,
                      Case::RelativeHole, Case::RelativeUnproven, Case::RelativeWrongMask, Case::RelativeWideMask,
                      Case::SelectedVccWord, Case::EscapedVccWord,
                      Case::TypedHeap, Case::HeapMissingFlag, Case::HeapMissingFeature, Case::HeapMetadataConflict,
                      Case::HeapPendingDescriptor, Case::HeapPendingBias, Case::HeapVaryingBias,
                      Case::HeapVaryingBackEdge, Case::HeapIncompleteJoin, Case::HeapWrongPartitionKey,
                      Case::HeapWrongScalarRestore, Case::HeapWrongContinueMask,
                      Case::HeapWrongRemaining, Case::HeapWrongEarlyExit,
                      Case::HeapClobberedRemaining, Case::HeapSplitLiteral, Case::HeapLostJumpMask, Case::HeapIslandLiteral,
                      Case::HeapWrongBranchRestore, Case::HeapClobberedBranchSave, Case::HeapOverwrittenBranchRestore,
                      Case::HeapMissingSibling, Case::HeapVaryingSibling, Case::HeapEscapedSibling,
                      Case::HeapTailMissingWait, Case::HeapTailMissingWord, Case::HeapTailWrongSave,
                      Case::HeapExtentNoWait, Case::HeapExtentBits, Case::HeapExtentLastClass,
                      Case::VertexSamplerGroup, Case::VertexSamplerWord, Case::VertexSamplerCompare,
                      Case::VertexSamplerSaved, Case::VertexSampleNeighbor, Case::VertexSampleOverlap,
                      Case::VertexSampleVaryingLod, Case::VertexSampleVaryingMix,
                      Case::VertexSampleVaryingMad, Case::VertexSamplePending,
                      Case::RootSrvStatic, Case::RootSrvOffen, Case::RootSrvWrongSpace,
                      Case::RootSrvWrongRegister, Case::RootSrvBadStride, Case::RootSrvMissingScalarWait,
                      Case::RootSrvMissingVectorWait, Case::MovedParameter, Case::ClobberedParameter,
                      Case::WrongParameter, Case::NumericParameter, Case::LaneParameter,
                      Case::ScalarMask32, Case::ScalarMask64, Case::MissingElseWord,
                      Case::OverwrittenSave, Case::EscapedMask, Case::WaveScc,
                      Case::SecondDiscard32, Case::SecondDiscard64, Case::BadDiscardTarget,
                      Case::LostSurvivors, Case::VoteKeep, Case::VoteRemove, Case::VoteVarying,
                      Case::VoteOutside, Case::ArmInterpolation, Case::SplitInterpolation,
                      Case::MaskedInterpolation, Case::EscapedParameter,
                      Case::LoopInterpolation, Case::LoopOverwrittenBary,
                      Case::ReenterQuad32, Case::ReenterQuad64, Case::DppQuad, Case::DppPartialBank, Case::QuadRows, Case::UnprovenHelpers,
                      Case::LiveBallot32,
                      Case::DppLiveVote, Case::DppLiveVarying, Case::LiveSpill, Case::LiveSpillWrongLane,
                     Case::DynamicLaneLive, Case::CrossArmFree32, Case::CrossArmLoop32,
                      Case::ReduceMin32, Case::ReduceMax32, Case::ReduceOr32, Case::ReduceBranch32,
                      Case::ReduceBound32, Case::ReduceBoundWide, Case::ReduceBoundClobber,
                      Case::ReduceBranchWqm, Case::ReduceBranchEscape, Case::ReduceWrongNeutral,
                      Case::ReduceMissingLanes, Case::ReduceWrongRestore, Case::ReduceEscapedVector, Case::ReduceEscapedScalar,
                      Case::FirstQuad32, Case::FirstCovered32, Case::FirstGuard32, Case::FirstGuardWrong32,
                      Case::FirstParent32, Case::FirstParent64, Case::FirstBadModifier,
                      Case::PixelPrefix32, Case::PixelPrefixMask32, Case::PixelPrefix64,
                      Case::PixelQuadPrefix64, Case::PixelQuadEscape64,
                      Case::PixelReloadMask64, Case::PixelReloadStale64,
                      Case::PixelArmLane64, Case::PixelArmEscape64, Case::PixelReleasedLane64,
                      Case::PixelBindingLane64, Case::PixelBindingMismatch64,
                      Case::LiveSplit32, Case::LiveSplit64, Case::LiveChangedVote, Case::LiveMissingWord, Case::LiveStaleParent,
                      Case::LiveIf, Case::LiveElse, Case::LiveCross, Case::LiveBadNull, Case::LiveBadMask, Case::LiveEscapesArm,
                      Case::PixelCounter, Case::WrongCounterRoot, Case::QuadCounter,
                      Case::SelectedCounter, Case::QuadSelectedCounter, Case::CoveredCounter, Case::OverwrittenCoverageCounter,
                      Case::NullCounter, Case::NullCounterLate, Case::NullCounterMask,
                      Case::ImageCounter, Case::ImageMax64, Case::MissingAtomic64Flag, Case::MissingAtomic64Sfi,
                      Case::SdwaVote, Case::SdwaVarying, Case::QuadCoverage, Case::QuadCoverageClobbered,
                      Case::QuadBeforeCoverage, Case::LiveQuadVarying, Case::PixelPartition,
                      Case::PixelWrongKey, Case::PixelWrongRestore, Case::PixelPartition32,
                      Case::PixelPartitionWrongWidth, Case::PixelPartitionWrongRestore32, Case::PixelSparseInput,
                      Case::PixelWrongVisibility, Case::SelectedCompare,
                      Case::SelectedOverwrite, Case::InlineCompare, Case::InlineClobber, Case::InlineMaskClobber,
                      Case::SplitDefinition, Case::MissingFirst, Case::MissingSecond,
                      Case::CoverageDiamond, Case::CoverageMismatch,
                      Case::NestedTexture, Case::NestedWrongRestore,
                      Case::NestedUniformOuter, Case::NestedOuterOverwrite,
                      Case::SharedQuadGradient, Case::SharedPartialGradient,
                      Case::NestedDimensions, Case::NestedDimensionsPending,
                      Case::NestedDimensionsKey, Case::NestedDimensionsBits,
                      Case::NestedVoteNsa, Case::NestedVaryingNsa,
                      Case::CrossPartition, Case::CrossPartitionEntry, Case::CrossPartitionVaryingHigh,
                      Case::NestedMissingGradient, Case::NestedFlat, Case::NestedFlatOverwrite, Case::NestedFlatJoin,
                      Case::FlatSelector, Case::FlatSelectorClobbered, Case::FlatSaveExec,
                      Case::FlatHalf, Case::FlatHalfClobbered, Case::FlatHalfWhole, Case::FlatHalfSave,
                      Case::FlatHalfVop3, Case::FlatHalfHigh, Case::FlatHalfHeapClobber,
                      Case::FlatMaskJoin, Case::FlatMaskVarying, Case::FlatMaskBypass, Case::FlatMaskOverwrite,
                      Case::FlatSdwa, Case::FlatSdwaLeft, Case::FlatSdwaRight, Case::FlatSdwaPartial,
                      Case::FlatCarry, Case::FlatCarryLive, Case::FlatCarryHigh, Case::FlatCarryClobber,
                      Case::FlatCarryUv, Case::FlatCarryBypass,
                      Case::NestedLiveFlat, Case::NestedLiveVarying,
                      Case::NestedSharedTail, Case::NestedSharedWrongMask,
                      Case::DualSampler, Case::DualSamplerEarly, Case::DualResourceFirst,
                      Case::DualResourceLate, Case::DualReusedKey, Case::DualClobberedSampler,
                      Case::DualUnaligned, Case::DualWrongRestore, Case::PositionOnly,
                      Case::UniformVoteSample32, Case::PartialSample32, Case::LoopUniformVoteSample32,
                      Case::LoopPartialVoteSample32, Case::NumericMaskCopy32, Case::Multiple}) {
        bytes=base;
        auto* selectedRoot=(link==Case::IndexedCbv || link==Case::MissingCbvWait) ? withCbv.Get() : root;
        const bool sample=UsesPixelSampler(link);
        if (sample) selectedRoot=UsesNestedTexture(link) ? withBothHeaps.Get() : withSampler.Get();
        if (link==Case::NullCounter || link==Case::NullCounterLate || link==Case::NullCounterMask ||
            link==Case::SelectedCounter || link==Case::QuadSelectedCounter ||
            link==Case::CoveredCounter || link==Case::OverwrittenCoverageCounter ||
            link==Case::PixelCounter || link==Case::QuadCounter || link==Case::ImageCounter ||
            link==Case::ImageMax64 || link==Case::MissingAtomic64Flag || link==Case::MissingAtomic64Sfi)
            selectedRoot=withCounter.Get();
        if (link==Case::WrongCounterRoot) selectedRoot=wrongCounter.Get();
        if (UsesStaticSampler(link))
            selectedRoot=link==Case::StaticWrongAddress ? badAddress.Get() :
                         link==Case::StaticWrongVisibility ? badVisibility.Get() : staticRoot.Get();
        if (UsesVertexBufferTable(link)) selectedRoot=withSrv.Get();
        if (UsesVertexTypedHeap(link))
            selectedRoot=link==Case::HeapMissingFlag ? missingFlag.Get() :
                         link==Case::HeapMetadataConflict ? metadataConflict.Get() : direct.Get();
        if (UsesPixelPartition(link) && link!=Case::PixelWrongVisibility) selectedRoot=sharedDirect.Get();
        if (UsesVertexRootSrv(link))
            selectedRoot=link==Case::RootSrvWrongSpace ? wrongSpace.Get() :
                         link==Case::RootSrvWrongRegister ? wrongRegister.Get() : raw.Get();
        std::memcpy(bytes.data()+8,&selectedRoot,sizeof(selectedRoot));
        const bool sparse=link==Case::SparseTargets || link==Case::OverlappingPatch;
        if (sparse) {
            const UINT count=3;
            const DXGI_FORMAT formats[]{DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM};
            std::memcpy(bytes.data()+0x288,formats,sizeof(formats));
            std::memcpy(bytes.data()+0x2a4,&count,sizeof(count));
        }
        const uint8_t row=sample && !UsesFlatGradient(link) ? 0 :
            (link==Case::Multiple || link==Case::PixelPosition) ? 1 : 31;
        const auto vs = NativeGraphicsShader(true,false,false,row,link);
        const auto ps = NativeGraphicsShader(false,false,false,row,link);
        const D3D12_SHADER_BYTECODE vertex{vs.data(),vs.size()}, pixel{ps.data(),ps.size()};
        std::memcpy(bytes.data()+0x18,&vertex,sizeof(vertex));
        std::memcpy(bytes.data()+0x30,&pixel,sizeof(pixel));
        const auto original = bytes;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        const auto hr = create(device,&stream,IID_PPV_ARGS(&pipeline));
        const bool valid = link==Case::Multiple || link==Case::PixelPosition || link==Case::PositionOnly ||
                           link==Case::SparseTargets || link==Case::Quad || link==Case::QuadRows || link==Case::MovedParameter ||
                           link==Case::LaneParameter ||
                           link==Case::QuadArm || link==Case::QuadArmBypass ||
                           link==Case::QuadArmFetch || link==Case::QuadArmMasked || link==Case::QuadSum ||
                           link==Case::QuadTexel ||
                           link==Case::SdwaVote || link==Case::QuadCoverage ||
                           link==Case::Discard32 || link==Case::Discard64 || link==Case::IndexedCbv ||
                           link==Case::RootSampler || link==Case::VertexSamplerGroup ||
                           link==Case::VertexSampleNeighbor || link==Case::DynamicSampler ||
                           link==Case::StaticAndHeap || link==Case::BiasVote || link==Case::TexelVote || link==Case::SpillImage || link==Case::IndexedStructured ||
                           link==Case::VccOffset || link==Case::PendingRelative || link==Case::ScalarOffset ||
                           link==Case::FixedScalarRaw ||
                           link==Case::PixelVccWord || link==Case::SelectedVccWord ||
                           link==Case::TypedHeap || link==Case::PixelCounter || link==Case::ImageCounter ||
                           link==Case::SelectedCounter || link==Case::CoveredCounter ||
                           link==Case::NullCounter || link==Case::NullCounterLate ||
                           (link==Case::ImageMax64 && atomic64) ||
                           link==Case::RootSrvStatic || link==Case::RootSrvOffen ||
                           link==Case::ScalarMask32 || link==Case::ScalarMask64 ||
                           link==Case::SecondDiscard32 || link==Case::SecondDiscard64 || link==Case::KillSibling ||
                           link==Case::VoteKeep || link==Case::VoteRemove || link==Case::ArmInterpolation ||
                           link==Case::MaskedInterpolation || link==Case::LoopInterpolation ||
                           link==Case::ReenterQuad32 || link==Case::ReenterQuad64 || link==Case::DppQuad ||
                           link==Case::VoteVarying ||
                           ((link==Case::VaryingLatch || link==Case::LiveQuadVarying ||
                             link==Case::VaryingMaskRead || link==Case::VaryingMaskValue ||
                             link==Case::OppositeEscaped || link==Case::TexelVarying ||
                             link==Case::LiveBallot32 || link==Case::BiasVarying ||
                             link==Case::CrossPartitionVaryingHigh || link==Case::DppLiveVarying) &&
                            native_shader::SupportsPixelHelperWaves(adapter.Get())) ||
                           link==Case::DppLiveVote || link==Case::LiveSpill || link==Case::DynamicLaneLive ||
                           link==Case::CrossArmFree32 || link==Case::CrossArmLoop32 ||
                           link==Case::ReduceMin32 || link==Case::ReduceMax32 || link==Case::ReduceOr32 ||
                           link==Case::ReduceBound32 ||
                           link==Case::ReduceBranch32 ||
                           (link==Case::ReduceBranchWqm && native_shader::SupportsPixelHelperWaves(adapter.Get())) ||
                           link==Case::FirstQuad32 || link==Case::FirstCovered32 || link==Case::FirstGuard32 ||
                           link==Case::FirstParent32 ||
                           link==Case::PixelReloadMask64 || link==Case::PixelArmLane64 ||
                           link==Case::PixelReleasedLane64 || link==Case::PixelBindingLane64 ||
                           ((link==Case::FirstParent64 || link==Case::PixelPrefix32 ||
                             link==Case::PixelQuadPrefix64) &&
                            native_shader::SupportsPixelHelperWaves(adapter.Get())) ||
                           link==Case::PixelPartition || link==Case::PixelPartition32 ||
                           link==Case::LiveSplit32 || link==Case::LiveSplit64 ||
                           link==Case::LiveIf || link==Case::LiveElse || link==Case::LiveCross ||
                           link==Case::ScalarBits || link==Case::NestedScc ||
                           link==Case::StaticScc || link==Case::RepeatExit64 || link==Case::RepeatTwoExits ||
                           link==Case::InlineAncestor || link==Case::RepeatTopTest || link==Case::ArmDrain ||
                           link==Case::RepeatGuard || link==Case::ColdPredicated || link==Case::LiveCoverage ||
                           link==Case::SelectedDrain32 || link==Case::LiveTopTest ||
                           link==Case::SelectedBitDrain64 || link==Case::SelectedBitZero64 ||
                           link==Case::SelectedVoteAlias32 || link==Case::SelectedDrainPair64 ||
                           link==Case::SelectedDrainRestoreFirst64 || link==Case::SelectedDrainPending64 ||
                           link==Case::InlineScalar32 || link==Case::InlineScalar64 ||
                           link==Case::OppositeScalar32 || link==Case::OppositeScalar64 ||
                           link==Case::ScalarTable32 || link==Case::ScalarTable64 ||
                           link==Case::LiveMaskNot || link==Case::SurvivorLiteral || link==Case::SurvivorAdd || link==Case::SelectedMux ||
                           link==Case::ReleasedMask || link==Case::LiveChild ||
                           link==Case::LiveSharedExit || link==Case::LivePrivateExit || link==Case::LivePrivateBypass ||
                           link==Case::LiveTailSkip || link==Case::LiveTailTake ||
                           link==Case::AlternateExit || link==Case::AlternateContinue ||
                           link==Case::AlternateEarly || link==Case::AlternateLate ||
                           link==Case::AlternateAfterExit ||
                           link==Case::AlternateBypass || link==Case::AlternateLoaded ||
                           link==Case::OuterLoopCounter ||
                           link==Case::CountMask32 || link==Case::ElectExec32 ||
                           link==Case::VoteSplitThen32 || link==Case::VoteSplitElse32 ||
                           link==Case::VoteCount32 || link==Case::VoteCountLane32 ||
                           link==Case::VoteDrainSplit32 || link==Case::VoteDrainGuard32 ||
                           ((link==Case::CountEmptyQuad32 || link==Case::ElectRaster32 ||
                             link==Case::ElectSaved32) && native_shader::SupportsPixelHelperWaves(adapter.Get())) ||
                           link==Case::SentinelLoad || link==Case::SentinelBypass ||
                           link==Case::SentinelMoves || link==Case::SentinelNumericLoad ||
                           link==Case::SentinelNumericBypass ||
                           link==Case::InterleavedFirst || link==Case::InterleavedSecond ||
                           link==Case::DualSampler || link==Case::DualSamplerEarly ||
                           link==Case::DualResourceFirst || link==Case::DualResourceLate || link==Case::DualReusedKey ||
                           link==Case::SelectedCompare || link==Case::InlineCompare || link==Case::SplitDefinition ||
                           link==Case::CoverageDiamond ||
                           link==Case::NestedTexture || link==Case::NestedFlat || link==Case::NestedLiveFlat ||
                           link==Case::FlatSelector || link==Case::FlatSaveExec || link==Case::FlatHalf ||
                           link==Case::FlatHalfSave || link==Case::FlatHalfVop3 ||
                           link==Case::FlatMaskJoin || link==Case::FlatSdwa ||
                           link==Case::FlatCarry || link==Case::FlatCarryLive ||
                           link==Case::SharedQuadGradient || link==Case::CrossPartition ||
                           link==Case::NestedDimensions || link==Case::NestedVoteNsa ||
                           link==Case::NestedSharedTail || link==Case::NestedUniformOuter || link==Case::Loop32 ||
                           link==Case::Loop64 || link==Case::LoopReload || link==Case::LoopHeaderWait ||
                           link==Case::CrossLoop ||
                           link==Case::LoopCarry32 || link==Case::RepeatCarry32 ||
                           link==Case::UniformMaskRead ||
                           link==Case::UniformVccRead || link==Case::OppositeRead ||
                           link==Case::OppositeNarrowed || link==Case::OppositeVaryingFma ||
                           link==Case::MaskedImage || link==Case::SplitGradient ||
                           link==Case::SplitChangedUV || link==Case::NestedSplitGradient ||
                           link==Case::SelectedLod || link==Case::SplitLod ||
                           link==Case::UniformVoteSample32 || link==Case::LoopUniformVoteSample32 ||
                           link==Case::NumericMaskCopy32;
        if (bytes != original || (valid ?
            FAILED(hr) || !pipeline || !CheckNativeColor(pipeline.Get(),selectedRoot,0,link,device) ||
            ((link==Case::DynamicSampler || link==Case::IndexedStructured || link==Case::VccOffset ||
              link==Case::PendingRelative || link==Case::ScalarOffset) &&
             !CheckNativeColor(pipeline.Get(),selectedRoot,0,link,device,false,0,true)) :
            hr != DXGI_ERROR_UNSUPPORTED || pipeline)) {
            std::fprintf(stderr,"FAIL: multi-row linkage case %u hr=0x%08lX\n",unsigned(link),hr);
            allPassed=false;
        }
    }
    if (!allPassed) return false;
    std::puts("PASS: PS computed sampler, selected SMEM, Draw and ExecuteIndirect, missing wait/SFI and unwritten slot fault");
    std::puts("PASS: vertex root SRV fixed SMEM and bounded OFFEN, short VA, missing binding, register, space, stride and wait rejection");
    std::puts("PASS: dynamic typed heap VS, two slots per draw, EXEC partitions, SCC loops with 2 and 5 trips, crossing branches, 64 gradient pixels, root flag, SFI0, metadata, wait, incomplete join, wrong key and varying back edge rejection");
    std::puts("PASS: sparse VS/PS rows, indexed CBV and structured SRV, uniform READFIRSTLANE, SDWA scaling, P0 and center interpolation, position, quad, wave32/64 loops, masked image, discard and MRT readback");
    return true;
}

} // namespace pc_compat::test_fixtures
