#pragma once

#include "native_graphics_fixture.h"
#include "../../translated/native_program.h"
#include "../../translated/native_graphics_wave.h"

namespace pc_compat::test_fixtures {

enum class PackedCase { Gradient, Clipped, WidthMismatch, ReadPadding, BadClipMask, SwappedClipRow,
                        BadMode, OtherHalfOp, LiveMode, ConditionalMode,
                        Coverage, MissingKill, NullColor, NullDepth,
                        Complement, MissingComplement, EscapedScalar, DirectArm, BadRestore,
                        LocalMask, CrossedJoin, InnerRestore, ProducerClip, ProducerClipNegative,
                        NestedKill, NestedBypass, BadNestedRestore, BadNestedExit,
                        DelayedVote, DelayedInverseVote, ReplacedVote, SavedVote, SavedVoteOverwrite, SavedVoteBypass,
                        SurvivingVote, SurvivingEmpty, SurvivingOutside,
                        ConditionalKill, LostCoverage, LiveParent, StaleParent,
                        KillAgain, KillBypass, KillWrongSave, KillWrongExit,
                        SharedTail, SharedForward, SharedUndefined, SharedLiteral,
                        RestoreFirst, RestoreSecond, RestoreMissing,
                        QuadVote, QuadRemove, QuadVarying, QuadClobber, NarrowBypass, DifferentBypass,
                        NarrowComplement, PartialComplement,
                        SelectedSkip, SelectedRun, SelectedMissing, SelectedVarying,
                        MaskCopy, MaskCopyZero, MaskCopyOdd, MaskCopyEscape,
                        SccSkip, SccRun, SccMissing, SccEscaped,
                        SelectWord32, SelectWord64, SelectWordMissing, SelectWordSave, SelectWordEscape,
                        SelectLaneVarying, SelectLaneEscape,
                        DiamondFirst, DiamondSecond, DiamondMissing, DiamondNullMask, DiamondColor,
                        ScalarPair, ScalarPairOdd, ScalarPairMissing,
                        InnerFirst, InnerSecond, InnerStale, InnerCrossed,
                        Remainder, RemainderMissing, CrossingTaken, CrossingFallthrough, CrossingMissing,
                        DeepSelection, DeepMissing, DeepStale, DirectSave, DirectSaveMissing,
                        VoteSave, VoteOutside, ScheduledBypass, ScheduledWrong,
                        InnerNarrow, InnerNarrowMissing, VoteCmp, VoteCmpOutside,
                        VotePartition, VotePartitionStale, SelectedMode, EscapedMode, ResetMode,
                        ParentVote, ParentVarying, InlineVote, EscapedInlineVote,
                        UniformPack, VaryingPack, GuardLoad, GuardBypass, GuardUnknown, GuardEscape,
                        GuardShared, GuardFallthrough, GuardMissing,
                        GuardLane, GuardLaneBypass, GuardLaneEscape, GuardLaneVarying,
                        ColdTaken, ColdBypass, ColdSecondEntry, ColdLiteral,
                        ArmPartition, ArmPartitionStale, ArmParent, ArmWrongParent,
                        RotatedLoop, RotatedLiteral, LoopHeader, LoopSwizzle, LoopMissingWait, LoopWrongSave, LoopSecondEntry,
                        SharedElseFirst, SharedElseSecond, SharedElseMissing,
                        PixelSpill, PixelSpillMissing, PixelSpillClobbered, ModeAgree, ModeDisagree,
                        RetiredCoverage, RetiredRestore, RetiredNullMask, ReacquireCoverage, ReacquireMove,
                        ReacquirePartial, ReacquireWrong, RetiredArm, RetiredArmBypass, RetiredArmWrong,
                        RetiredArmClobber, RetiredArmMask, RetiredInline, RetiredInlineWrong,
                        RetiredInlineClobber, RetiredLocal, RetiredLocalSave, RetiredLocalBypass,
                        RetiredLocalWrong, RetiredLocalClobber, RetiredLocalEscape,
                        ArmSharedExit, ArmSharedWrong, LiveLoop, LiveLoopSplit,
                        LiveLoopLocal, LiveLoopVote, LiveLoopWrongSave, LiveHalf, LiveHalfVarying, LiveHalfKeep,
                        InlineNarrow, InlineNarrowArm, InlineNarrowGuard, InlineNarrowClobber,
                        InlineNarrowWrongSave, InlineNarrowMissing,
                        DrainLoop, DrainWrongMask, DrainEscape, DrainStalled, RepeatStalled,
                        NestedDrain, NestedDrainBypass, NestedDrainClobber, NestedDrainParent, NestedDrainEscape,
                        CountedDrain, CountedFirstExit, CountedStalled, CountedBound, CountedEscape,
                        CountedVote, CountedSkipIncrement,
                        ExitFirst, ExitSecond, ExitLatch, ExitUndefined, ExitLiteral,
                        TailEnter, TailSkip, TailSibling, TailUndefined,
                        TailWaitFirst, TailWaitSecond, TailWaitMissing, TailWaitBypass,
                        InverseVoteTaken, InverseVoteFallthrough, InverseVoteLocal,
                        CounterFirst32, CounterStalled32, CounterClobbered32, CounterUnbounded32,
                        NestedFirst32, NestedFirstAlias32, NestedFirstWqm32, DrainBits32, DrainBitsWrong32,
                        DrainLimit32, DrainStrict32,
                        VoteLoop32, VoteLoopStall32, VoteLoopAlias32, SnapshotGt32, SnapshotMin32, SnapshotMax32,
                        SnapshotBits32, SnapshotZero32, SnapshotClobber32, SnapshotRestore32,
                        GuardedLimit32, MissingGuard32, ClobberedLimit32,
                        BallotNz32, BallotZ32, BallotEmpty32, BallotOutside32,
                        FirstBit32, StaleFirstBit32,
                        CoveredBallot32, CoveredElse32, CoveredElseGap32,
                        CmpArm32, CmpArmEscape32, CmpArmWrong32, CmpArm64, CmpArmParent64, CmpArmOuter64,
                        SpillExec64, SpillWrongHalf64, PartitionWait, PartitionBadExit,
                        DiamondVoteFirst, DiamondVoteSecond, DiamondVoteVarying, DiamondVoteOther,
                        FirstBit64, FirstBitAlias64, FirstBitReplaced64, FirstBitWrongWidth64,
                        BallotNz64, BallotZ64, BallotEmpty64, BallotOutside64,
                        NestedFirst64, NestedFirstHighAlias64,
                        ReducePair64, ReduceHalf64, ReduceTransient64, ReduceSaveAlias64,
                        MixedCull, NegativeCull, CullAsClip, SplitParam, OverlapParam, SplitTypeMismatch };

// One PARAM carries a half3 and a half1. The third component ends a
// dword early, so the following element starts in dword two. The same
// signature is used by the PS, with a different hardware slot number.
inline std::vector<uint8_t> PackedVaryingShader(bool vertex,PackedCase mode)
{
    constexpr UINT record=112, code=4096;
    const bool cull=mode==PackedCase::MixedCull || mode==PackedCase::NegativeCull ||
                    mode==PackedCase::CullAsClip;
    const bool split=mode==PackedCase::SplitParam || mode==PackedCase::OverlapParam ||
                     mode==PackedCase::SplitTypeMismatch;
    std::vector<UINT> vs{
        0x34020081,0x36020282,0x36000082,0x7e020d01,0x7e000d00,
        0xd54b0008,257u|(244u<<9)|(243u<<18),0xd54b0009,256u|(245u<<9)|(242u<<18),
        0x7e140280,0x7e1602f2, // Z=0, W=1
        // Both 0.0 and 2.0 have the same upper 16 bits in f32 as in
        // f16. Keep X in the high half, shift Y to the low half.
        0x2c180090,0x7e1a02ff,0x3c000000,
        // X has both signs. A cull plane must keep the entire triangle,
        // whereas a clip plane here would remove half the visible area.
        mode==PackedCase::MixedCull ? 0x7e1c0308u :
        mode==PackedCase::Clipped || mode==PackedCase::ProducerClipNegative ||
        mode==PackedCase::NegativeCull ? 0x7e1c02f3u : 0x7e1c02f2u,
        0xf80000cf,0x0b0a0908,0xf80008d1,14, // POS1 controls clipping
        0xf8000227,0x000c0d01,0xf8000211,11, // PARAM1 stays positive
        0xf8000231,10, // same width as the clip parameter, different semantic
        0xbf810000
    };
    if (vertex && mode>=PackedCase::ExitFirst && mode<=PackedCase::ExitLiteral) {
        // Two different breaks on the second trip, or the normal exit
        // on the third. Only the correct destination sets positive clip
        // distance. Every path must supply v15, even a dead alternative.
        const bool first=mode==PackedCase::ExitFirst, second=mode==PackedCase::ExitSecond;
        const auto clip=[](bool visible){return visible ? 0x7e1e02f2u : 0x7e1e02f3u;};
        const auto at=std::find(vs.begin(),vs.end(),0x7e1c02f2u);
        if (at==vs.end()) return {};
        *at=0x7e1c030f;
        vs.insert(at,{0xbe940383,first ? 0xbf068214u : 0xbf068414u,0xbf850007,
                      second ? 0xbf068214u : 0xbf068414u,
                      mode==PackedCase::ExitLiteral ? 0xbf850008u : 0xbf850007u,
                      0x8114c114,0xbf068014,0xbf84fff9,clip(!first && !second),0xbf820004,
                      mode==PackedCase::ExitUndefined ? 0xbf800000u : clip(first),0xbf820002,
                      0x7e1e02ff,second ? 0x3f800000u : 0xbf800000u});
    }
    if (vertex && mode>=PackedCase::TailEnter && mode<=PackedCase::TailUndefined) {
        // Both siblings save EXEC and converge at the same restore.
        // The nested vote alone reaches v14=v15. Its input is private
        // to that edge; a definition in the sibling cannot replace it.
        const bool sibling=mode==PackedCase::TailSibling, skip=mode==PackedCase::TailSkip;
        const bool missing=mode==PackedCase::TailUndefined;
        const auto at=std::find(vs.begin(),vs.end(),0x7e1c02f2u);
        if (at==vs.end()) return {};
        *at=0x7e1c02f3;
        vs.insert(at+1,{sibling ? 0xbf068180u : 0xbf068080u,0xbf840008,
                        0xbe8a047e,0x7da416f2,0xbf88000b,
                        missing ? 0xbf800000u : skip ? 0x7e1e02f3u : 0x7e1e02f2u,
                        skip ? 0xbf068180u : 0xbf068080u,0xbf850007,
                        skip ? 0x7e1c02f2u : 0x7e1c02f3u,0xbf820006,
                        0xbe8a047e,0x7da416f2,0xbf880003,
                        missing ? 0x7e1e02f2u : sibling ? 0x7e1c02f2u : 0x7e1c02f3u,
                        0xbf820001,0x7e1c030f,0xbefe040a});
    }
    if (vertex && mode>=PackedCase::TailWaitFirst && mode<=PackedCase::TailWaitBypass) {
        // Each active arm issues an SMEM pair. A single LGKM wait at
        // the common block permits reusing s20:21 as a predicate after
        // restore. Moving the first load above EXECZ leaves a real
        // bypass with an outstanding write, even with the common wait.
        const bool second=mode==PackedCase::TailWaitSecond;
        const bool missing=mode==PackedCase::TailWaitMissing;
        const bool bypass=mode==PackedCase::TailWaitBypass;
        const auto at=std::find(vs.begin(),vs.end(),0x7e1c02f2u);
        if (at==vs.end()) return {};
        *at=0x7e1c02f3;
        const auto getPc=at+1-vs.begin();
        vs.insert(at+1,{0xbe881f00,0x8008ff08,0u,0x82098009,
                        second ? 0xbf068180u : 0xbf068080u,0xbf840006,
                        0xbe8a047e,0x7da416f2,0xbf88000a,0xf4040504,0xfa000000,0xbf820005,
                        0xbe8a047e,0x7da416f2,0xbf880004,0xf4040504,0xfa000008,
                        missing ? 0xbf8c3f70u : 0xbf8cc07fu,
                        missing ? 0x7e1c02f2u : 0x7e1c0214u,0xbefe040a,0x8994c17e});
        if (bypass) {
            vs[getPc+6]=0xf4040504;
            vs[getPc+7]=0xfa000000;
            vs[getPc+8]=0xbe8a047e;
            vs[getPc+9]=0x7da416f2;
            vs[getPc+10]=0xbf880008;
        }
        vs.insert(vs.end(),{0xbf810000,4u});
        vs[getPc+2]=static_cast<UINT>((vs.size()-getPc-1)*4);
        vs.insert(vs.end(),{second ? 0xbf800000u : 0x3f800000u,0u,
                            second ? 0x3f800000u : 0xbf800000u,0u,0xbf810000});
    }
    if (vertex && mode>=PackedCase::InverseVoteTaken && mode<=PackedCase::InverseVoteLocal) {
        // Write v15 in the parent EXEC. VCCNZ in the complementary
        // child must see that exact word. A first-child constant cannot
        // stand in for the varying parent value on the bypass.
        const bool local=mode==PackedCase::InverseVoteLocal;
        const bool taken=mode==PackedCase::InverseVoteTaken;
        const auto at=std::find(vs.begin(),vs.end(),0x7e1c02f2u);
        if (at==vs.end()) return {};
        *at=taken ? 0x7e1c02f2u : 0x7e1c02f3u;
        vs.insert(at+1,{0xbe8a047e,0x7da416f2,0xbf88000c,
                        local ? 0x7e1e0300u : taken ? 0x7e1e02f2u : 0x7e1e0280u,
                        0xbe8c047e,0x7da41680,0xbf880001,local ? 0x7e1e02f2u : 0xbf800000u,
                        0x8afe7e0c,0xbf880004,0x7d841ef2,0x87ea6a7e,0xbf870001,
                        taken ? 0x7e1c02f3u : 0x7e1c02f2u,0xbefe040c,0xbefe040a});
    }
    const UINT x=mode==PackedCase::ReadPadding ? 0x145u : 0x105u, y=0x85;
    std::vector<UINT> ps{
        0xbefc0308,
        0xd7420004,x|(256u<<9),0xd7420005,y|(256u<<9),
        // P2 reads P1 through src2. Reuse the accumulator for X, then
        // write Y into its high half without corrupting X.
        0xd75a0004,x|(257u<<9)|(260u<<18),
        0xd75a4004,y|(257u<<9)|(261u<<18),
        0xd58b0805,260,0x7e081704, // widen high/low halves separately
        0x060808ff,0xbe800000,0xd5078004,0x208f4,0x7e0a4105,
        // Interpolate the constant zero component with an explicit
        // accumulator 1 + 3/4096. Truncation gives 0x3c00, nearest-even
        // gives 0x3c01. A wrong half or a leaked MODE turns blue on.
        0x7e0c0280,0xd7420007,5u|(256u<<9),0x060e0eff,0x3f801800,
        0xba800881,mode==PackedCase::BadMode ? 1u : 3u,
        mode==PackedCase::OtherHalfOp ? 0x7e101507u : 0xbf800000u,
        0xd75a0006,5u|(257u<<9)|(263u<<18),
        // Exercise the one-word SOPP reset after the SOPK RTZ update.
        mode==PackedCase::LiveMode ? 0xbfa40000u : 0xba800881u,
        mode==PackedCase::LiveMode ? 0xbf800000u : 0u,0xd75a4006,5u|(257u<<9)|(263u<<18),
        0x7d840cff,0x3c013c00,0xd5010006,242u|(128u<<9)|(106u<<18),
        0x7e0e02f2,0xffffffff,0xffffffff,0xbf810000
    };
    if (!vertex && (mode==PackedCase::ModeAgree || mode==PackedCase::ModeDisagree)) {
        // Both scalar edges must select RTZ before the first VINTRP P2.
        // A reset on one predecessor makes the rounded result ambiguous.
        const auto at=std::find(ps.begin(),ps.end(),0xba800881u);
        if (at==ps.end()) return {};
        ps.insert(at,{0xbf068080,0xbf850003,0xba800881,
                      mode==PackedCase::ModeAgree ? 3u : 0u,0xbf820002});
    }
    if (!vertex && (mode==PackedCase::SelectedMode || mode==PackedCase::EscapedMode ||
                    mode==PackedCase::ResetMode)) {
        // All visible red values exceed -1. Inside the selected arm P2
        // must round to 0x3c01. Outside it the EXECZ bypass still carries
        // RTZ unless S_ROUND_MODE explicitly resets both incoming modes.
        const auto p2=std::find(ps.begin(),ps.end(),0xd75a4006u);
        if (p2==ps.end() || p2-ps.begin()<2) return {};
        const bool local=mode==PackedCase::SelectedMode;
        const auto at=ps.insert(p2-2,{0xbe8a047e,0x7c2208ff,0xbf800000,
                                     local ? 0xbf880004u : 0xbf880002u});
        const auto restore=ps.insert(at+(local ? 8 : 6),0xbefe040au);
        if (mode==PackedCase::ResetMode) ps.insert(restore+1,0xbfa40000u);
    }
    const bool coverage=mode==PackedCase::Coverage || mode==PackedCase::MissingKill ||
                        mode==PackedCase::NullColor || mode==PackedCase::NullDepth;
    const bool quad=mode==PackedCase::QuadVote || mode==PackedCase::QuadRemove ||
                    mode==PackedCase::QuadVarying || mode==PackedCase::QuadClobber;
    const bool simple=mode==PackedCase::ConditionalKill || mode==PackedCase::LostCoverage || quad;
    const bool nested=simple || mode==PackedCase::NestedKill || mode==PackedCase::NestedBypass ||
                      mode==PackedCase::BadNestedRestore || mode==PackedCase::BadNestedExit;
    const bool savedVote=mode>=PackedCase::SavedVote && mode<=PackedCase::SavedVoteBypass;
    const bool survivingVote=mode>=PackedCase::SurvivingVote && mode<=PackedCase::SurvivingOutside;
    const bool vote=mode==PackedCase::DelayedVote || mode==PackedCase::DelayedInverseVote ||
                    mode==PackedCase::ReplacedVote || savedVote || survivingVote;
    const bool again=mode>=PackedCase::KillAgain && mode<=PackedCase::KillWrongExit;
    const bool parent=mode==PackedCase::LiveParent || mode==PackedCase::StaleParent;
    const bool deep=mode==PackedCase::DeepSelection || mode==PackedCase::DeepMissing ||
                    mode==PackedCase::DeepStale;
    const bool retired=mode==PackedCase::RetiredCoverage || mode==PackedCase::RetiredRestore ||
                       mode==PackedCase::RetiredNullMask;
    const bool reacquire=mode>=PackedCase::ReacquireCoverage && mode<=PackedCase::ReacquireWrong;
    const bool retiredArm=mode>=PackedCase::RetiredArm && mode<=PackedCase::RetiredLocalEscape;
    const bool liveLoop=mode>=PackedCase::LiveLoop && mode<=PackedCase::LiveLoopWrongSave;
    const bool liveHalf=mode>=PackedCase::LiveHalf && mode<=PackedCase::LiveHalfKeep;
    const bool live=mode==PackedCase::LiveMode || coverage || nested || vote || parent || again || deep ||
                    retired || reacquire || retiredArm || liveLoop || liveHalf;
    const bool diamond=mode>=PackedCase::DiamondFirst && mode<=PackedCase::DiamondColor;
    if (!vertex && diamond) {
        // Kill red > .25, then select the surviving columns. The empty
        // wave exits between the two arms. Both arms have to define s2
        // independently before the selected pixels add it to red.
        const bool first=mode==PackedCase::DiamondFirst;
        ps.insert(ps.end()-3,{
            0xbe8a047e,0xbe8c047e,0x7c2208ff,0x3e800000,0x8a8a7e0a,0xbf840009,0x87fe0a0c,
            0xbe8e047e,0x7c2208ff,0xbf800000,0xbf88000b,0xbf068080,
            first ? 0xbf840007u : 0xbf850007u,first ? 0xbe820380u : 0xbe8203f2u,0xbf820006,
            0x87fe0a7e,mode==PackedCase::DiamondNullMask ? 0xbefe040cu : 0xbefe040au,
            mode==PackedCase::DiamondColor ? 0xf800180fu : 0xf8001890u,0u,0xbf810000,
            mode==PackedCase::DiamondMissing ? 0xbf800000u : first ? 0xbe8203f2u : 0xbe820380u,
            0x06080802,0xbefe040e});
    }
    if (!vertex && mode>=PackedCase::RestoreFirst && mode<=PackedCase::RestoreMissing) {
        // Both EXECZ exits jump to a single physical MOV EXEC. Only the
        // chosen scalar arm restores red. A different save in the other
        // arm must fail even when this invocation takes the first arm.
        const bool second=mode==PackedCase::RestoreSecond;
        ps.insert(ps.end()-3,{0x7e180304,0x7e080280,second ? 0xbf068180u : 0xbf068080u,0xbf840006,
                              0xbe8a047e,0x7c2218ff,0xbf800000,0xbf880007,
                              second ? 0x7e080280u : 0x7e08030cu,0xbf820005,
                              mode==PackedCase::RestoreMissing ? 0xbe8c047eu : 0xbe8a047eu,
                              0x7c2218ff,0xbf800000,0xbf880001,
                              second ? 0x7e08030cu : 0x7e080280u,0xbefe040a});
    }
    if (!vertex && mode>=PackedCase::SharedTail && mode<=PackedCase::SharedLiteral) {
        // Three exits share the final read of v13. The middle pair also
        // shares the v12 -> v13 transfer, reached from either direction.
        // Each copy must prove its own source is available. A branch to
        // the second word of a V_MOV literal is never a legal tail.
        ps.insert(ps.end()-3,{
            0xbf068080,0xbf84000e,0xbf068180,0xbf840003,
            0x7e1a0304,0xbf82000b,0xbf800000,
            mode==PackedCase::SharedForward ? 0xbf068080u : 0xbf068180u,0xbf840004,
            0x7e180304,mode==PackedCase::SharedLiteral ? 0x7e1a02ffu : 0xbf800000u,
            0x7e1a030c,0xbf820004,
            mode==PackedCase::SharedUndefined ? 0xbf800000u : 0x7e180304u,
            0xbf82fffc,0xbf800000,0x7e1a0304,0x7e08030d});
    }
    if (!vertex && (mode==PackedCase::CrossingTaken || mode==PackedCase::CrossingFallthrough ||
                    mode==PackedCase::CrossingMissing)) {
        // The first jump enters the second branch's fallthrough. Either
        // edge defines v13 before the final read. A missing assignment on
        // the taken edge is invalid even if the first pixel bypasses it.
        ps.insert(ps.end()-3,{
            mode==PackedCase::CrossingFallthrough ? 0xbf068180u : 0xbf068080u,0xbf840004,
            mode==PackedCase::CrossingMissing ? 0xbf800000u : 0x7e1a0304u,
            0xbf068180,0xbf840002,0x7e080280,0x7e1a0304,0x7e08030d});
    }
    if (!vertex && (mode==PackedCase::ParentVote || mode==PackedCase::ParentVarying)) {
        // Preserve the all-true s18 predicate through a nested CMPX
        // partition and its complement. The varying red comparison
        // tests red == 0. No selected lane (red > 1/4) matches, so VCCZ
        // must skip the clear after the inner restore.
        ps.insert(ps.end()-3,{0xd4020012,mode==PackedCase::ParentVote ? 0x00010080u : 0x00020880u,
                              0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000c,
                              0xbe8c047e,0x7c2208ff,0x3f000000,0xbf880001,0x7e180304,
                              0x8afe7e0c,0xbf880001,0x7e180304,0xbefe040c,
                              0x87ea127e,mode==PackedCase::ParentVarying ? 0xbf860001u : 0xbf870001u,
                              0x7e080280,0xbefe040a});
    }
    if (!vertex && (mode==PackedCase::ArmSharedExit || mode==PackedCase::ArmSharedWrong)) {
        // The scalar arm ends one instruction after the common EXECZ
        // restore. Its nested s14 save is undefined on the first bypass.
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000d,
                              0x7e080280,0x7d840ef2,0x87ea6a7e,0xbf860009,
                              0xbe8c246a,0xbf880006,0x7c0218ff,0xbf800000,
                              0xbe8e246a,0xbf880002,0x7e08030c,0xbf800000,
                              mode==PackedCase::ArmSharedExit ? 0xbefe040cu : 0xbefe040eu,
                              0xbefe040a});
    }
    const bool cmpParent=mode==PackedCase::CmpArmParent64 || mode==PackedCase::CmpArmOuter64;
    if (!vertex && (mode==PackedCase::ArmParent || mode==PackedCase::ArmWrongParent || cmpParent)) {
        // The VCC arm outlives both inner partitions. Their common
        // EXECZ bypass must restore s12, never the outermost s10.
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000d,
                              0x7e080280,0x7d840ef2,0x87ea6a7e,0xbf860009,
                              0xbe8c246a,0xbf880006});
        // A final CMPX can fall directly into the same parent MOV,
        // without a complementary ANDN2 or local restore of s14.
        if (cmpParent) ps.insert(ps.end()-3,{0xbe8e047e,0x7e08030c,0x7c2218ff,
                                              0x3f000000,0xbf800000,0x7e08030c});
        else ps.insert(ps.end()-3,{0x7c0218ff,0x3f000000,0xbe8e246a,0x7e08030c,0x8afe7e0e,0x7e08030c});
        const bool validParent=mode==PackedCase::ArmParent || mode==PackedCase::CmpArmParent64;
        ps.insert(ps.end()-3,{validParent ? 0xbefe040cu : 0xbefe040au,0xbefe040a});
    }
    if (!vertex && (mode==PackedCase::PartitionWait || mode==PackedCase::PartitionBadExit)) {
        // Only the complementary arm uses EXECZ. A scheduler NOP and
        // WAITCNT can intervene, but its bypass must reach the inner save.
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000e,
                              0x7e080280,0x7d840ef2,0x87ea6a7e,0xbf86000a,
                              0x7c0218ff,0x3f000000,0xbe8c246a,0xbf800000,0xbf8cc07f,
                              0x7e08030c,0x8afe7e0c,mode==PackedCase::PartitionWait ? 0xbf880001u : 0xbf880002u,
                              0x7e08030c,0xbefe040c,0xbefe040a});
    }
    if (!vertex && (mode==PackedCase::ArmPartition || mode==PackedCase::ArmPartitionStale)) {
        // A scalar arm contains two predicated ALU partitions, neither
        // with EXECZ. Both must restore the copied red before the vote
        // rejoins. The outer parent cannot replace the inner save.
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000b,
                              0x7e080280,0x7d840ef2,0x87ea6a7e,0xbf860007,
                              0x7c0218ff,0x3f000000,0xbe8c246a,0x7e08030c,0x8afe7e0c,
                              0x7e08030c,mode==PackedCase::ArmPartition ? 0xbefe040cu : 0xbefe040au,
                              0xbefe040a});
    }
    if (!vertex && (mode==PackedCase::VoteSave || mode==PackedCase::VoteOutside)) {
        // A uniform vote enters a nested AND_SAVEEXEC. Branching to
        // the restore itself would read s12 without a reaching save.
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf880008,
                              0x7e080280,0x7d840ef2,0x87ea6a7e,
                              mode==PackedCase::VoteSave ? 0xbf860004u : 0xbf860003u,
                              0xbe8c246a,0xbf880001,0x7e08030c,0xbefe040c,0xbefe040a});
    }
    if (!vertex && (mode==PackedCase::VotePartition || mode==PackedCase::VotePartitionStale)) {
        // The vote selects every column with red > .25. Split these
        // columns at .5 and restore red on both sides. The two EXECZ
        // exits share the s12 parent restore, never the outer s10.
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000f,
                              0x7e080280,0x7d840ef2,0x87ea6a7e,0xbf86000b,
                              0xbe8c246a,0xbf880008,0xbe8e047e,0x7c2218ff,0x3f000000,
                              0xbf880001,0x7e08030c,0x8afe7e0e,0xbf880001,0x7e08030c,
                              mode==PackedCase::VotePartitionStale ? 0xbefe040au : 0xbefe040cu,
                              0xbefe040a});
    }
    if (!vertex && (mode==PackedCase::VoteCmp || mode==PackedCase::VoteCmpOutside)) {
        // An independent wait separates MOV EXEC from a literal CMPX.
        // Both the save and restore must stay inside the uniform arm.
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000c,
                              0x7e080280,0x7d840ef2,0x87ea6a7e,
                              mode==PackedCase::VoteCmp ? 0xbf860008u : 0xbf860007u,
                              0xbe8c047e,0xbf8c3f70,0x7c2218ff,0xbf800000,0xbf880002,
                              0x7e08030c,0xbf800000,0xbefe040c,0xbefe040a});
    }
    if (!vertex && (mode==PackedCase::ScheduledBypass || mode==PackedCase::ScheduledWrong)) {
        // A scalar literal aliases the restore encoding. The EXECZ
        // following it must target the real restore and the ADD must
        // see the s2 definition scheduled ahead of the branch.
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000c,
                              0x7c0208ff,0x3f000000,0xbe8c246a,0x7e180304,0x8afe7e0c,
                              0xbe8403ff,0xbefe040c,0xbe820380,0xbf880001,0x06180802,
                              mode==PackedCase::ScheduledWrong ? 0xbefe040eu : 0xbefe040cu,
                              0x7e08030c,0xbefe040a});
    }
    if (!vertex && (mode==PackedCase::InnerNarrow || mode==PackedCase::InnerNarrowMissing)) {
        // The second AND_SAVEEXEC narrows an already complementary
        // subset to empty. Its masked write cannot define v12.
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000a,
                              0x7c0208ff,0x3f000000,0xbe8c246a,0x7e180304,0x8afe7e0c,
                              mode==PackedCase::InnerNarrow ? 0x7e180304u : 0xbf800000u,
                              0xbe8e246a,0x7e180304,0xbefe040c,0x7e08030c,0xbefe040a});
    }
    if (!vertex && (mode==PackedCase::DirectSave || mode==PackedCase::DirectSaveMissing)) {
        // AND_SAVEEXEC has no first-arm bypass. EXECZ skips only
        // the opposite arm, which must also define the local v12.
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0xbf880009,
                              0x7c0208ff,0x3f000000,0xbe8c246a,0x7e180304,0x8afe7e0c,
                              0xbf880001,mode==PackedCase::DirectSave ? 0x7e180304u : 0xbf800000u,
                              0xbefe040c,0x7e08030c,0xbefe040a});
    }
    if (!vertex && deep) {
        // Save live columns after the kill. Each inner EXECZ targets
        // its own opposite arm. Only the deepest split has no branch.
        // All twelve levels must prove v12 before the outer read.
        std::vector<UINT> codeWords{0xbe8e047e,0x7c2208ff,0xbf800000,0xbf880000};
        std::array<size_t,11> splits{};
        for (UINT i=0;i<=splits.size();++i) {
            codeWords.insert(codeWords.end(),{0xbe90047eu+(i<<17),0x7c2208ff,
                                             i ? 0xbf800000u : 0x3e000000u});
            if (i<splits.size()) {
                splits[i]=codeWords.size();
                codeWords.push_back(0xbf880000);
            }
        }
        codeWords.push_back(mode==PackedCase::DeepMissing ? 0xbf800000u : 0x7e180304u);
        for (int i=int(splits.size());i>=0;--i) {
            if (i<int(splits.size())) codeWords[splits[i]]|=UINT(codeWords.size()-splits[i]-1);
            const UINT mask=16+2*i;
            codeWords.insert(codeWords.end(),{0x8afe7e00u|mask,0x7e180304,
                0xbefe0400u|(mode==PackedCase::DeepStale && i==3 ? mask-2 : mask)});
        }
        codeWords.push_back(0x7e08030c);
        codeWords[3]|=UINT(codeWords.size()-4);
        codeWords.push_back(0xbefe040e);
        ps.insert(ps.end()-3,codeWords.begin(),codeWords.end());
    }
    if (!vertex && again) {
        // The first kill removes columns. Only the taken scalar arm
        // removes rows with green > .5. Both paths reach the same null
        // export and the taken arm must intersect its own EXEC save.
        ps.insert(ps.end()-3,{0xbf068080,mode==PackedCase::KillBypass ? 0xbf850006u : 0xbf840006u,
                              0x7c020af0,0xbe8e246a,0x8a8a7e0a,
                              mode==PackedCase::KillWrongExit ? 0xbf840006u : 0xbf840005u,
                              0xbf800000,mode==PackedCase::KillWrongSave ? 0x87fe0a0cu : 0x87fe0a0eu});
    }
    if (!vertex && parent) {
        // A nested test selects no remaining pixels after the red kill.
        // Restoring s[14:15] must bring back the three live columns.
        // After a second kill that same save would revive discarded rows.
        ps.insert(ps.end()-3,{0xbe8e047e});
        if (mode==PackedCase::StaleParent) {
            ps.insert(ps.end()-3,{0x7c220aff,0x3f000000,0x8a8a7e0a,0xbf840007,0x87fe0a0a,
                                  0x7c2208ff,0x3e800000,0xbefe040e});
        } else {
            // The same empty selection without EXECZ runs reciprocal
            // and multiply. Losing predication would make red one.
            ps.insert(ps.end()-3,{0x7c2208ff,0x3e800000,0xbf880001,0x7e080280,0xbefe040e,
                                  0xbe8e047e,0x7c2208ff,0x3e800000,0x7e185504,0x0e08090c,0xbefe040e});
        }
    }
    if (!vertex && survivingVote) {
        // Only the surviving columns (0, 1/8 and 1/4) may vote. The
        // first lane must see its partner's bit when testing > 1/16.
        // Voting before the kill would also see red > 1/4. Inverting
        // VCC without masking it again invalidates both arguments.
        const bool empty=mode==PackedCase::SurvivingEmpty;
        ps.insert(ps.end()-3,{0x7c0208ff,empty ? 0x3e800000u : 0x3d800000u,
                              mode==PackedCase::SurvivingOutside ? 0x89ea6ac1u : 0xbf800000u,
                              empty ? 0xbf860001u : 0xbf870001u,0x7e0e0280});
    } else if (!vertex && savedVote) {
        // Only the reaching, EXEC-qualified predicate can supply a
        // delayed VCC vote. OR and a scalar bypass both lose that proof.
        ps.insert(ps.end()-3,{0xbf068080,0x8580807e});
        if (mode==PackedCase::SavedVoteBypass) ps.insert(ps.end()-3,{0xbf068080,0xbf850001});
        ps.insert(ps.end()-3,{0x8780007e,0xbf8c3f70,
                              mode==PackedCase::SavedVoteOverwrite ? 0x88800000u : 0x7e180304u,
                              0xbeea0400,0xbf870001,0x7e080280});
    } else if (!vertex && vote) {
        // Both EXEC & EXEC and EXEC & ~0 vote true on a live wave.
        // A wait and an independent vector MOV preserve that proof.
        // A fresh OR into VCC does not inherit it.
        const bool inverse=mode==PackedCase::DelayedInverseVote;
        ps.insert(ps.end()-3,{0xbf068080,inverse ? 0x85807e80u : 0x8580807eu,
                              inverse ? 0x8aea007eu : 0x87ea007eu,
                              0xbf8c3f70,mode==PackedCase::ReplacedVote ? 0x88ea0000u : 0x7e180304u,
                              0xbf820000,0xbf870001,0x7e080280});
    }
    if (!vertex && nested) {
        // Save coverage before WQM. A scalar bypass must preserve every
        // sample. Its other arm narrows twice, then removes red > .25.
        ps.insert(ps.begin(),{0xbe8a047e,0xbefe0a7e});
        if (simple) {
            // The bypass has no s[14:15]. A conditional kill must
            // update the original coverage mask in s[10:11].
            ps.insert(ps.end()-3,{0xbf068080,0xbf840009,0xbe8c047e,0x7c2208ff,0x3e800000,
                                  mode==PackedCase::LostCoverage ? 0x8a8e7e0au : 0x8a8a7e0au,
                                  quad ? 0xbf840017u : 0xbf840008u,
                                  0xbe840a0a,0x87fe047e,0xbe840a0a,0x87fe040c,0x87fe0a7e});
            if (quad) {
                // Select all remaining quads. A uniform v12 decides if
                // all live columns survive or all are removed. The same
                // vote on the interpolated red cannot use lane-local VCC.
                ps.insert(ps.end()-4,{mode==PackedCase::QuadVarying ? 0x7e180304u : 0x7e180281u,
                                      0xbe8e047e,0x7c2208ff,0xbf800000,
                                      // The MOV is before EXECZ. s3 is free, but
                                      // s11 would destroy the survivor mask.
                                      mode==PackedCase::QuadClobber ? 0xbe8b0381u : 0xbe830381u,0xbf880007,
                                      mode==PackedCase::QuadRemove ? 0x7d841880u : 0x7d841803u,
                                      0x87ea6a7e,0xbf870004,0x8a8a7e0a,0xbf840008,
                                      0xbe820a0a,0x87fe027e,0xbe820a0a,0x87fe020e});
            }
        } else ps.insert(ps.end()-3,{mode==PackedCase::NestedBypass ? 0xbf068180u : 0xbf068080u,
                              0xbf840010,0xbe8c047e,0x7c2208ff,0x3e800000,0xbf88000a,
                              0xbe820380,0xbf068002,0x8580807e,0xbe802400,0x8a8a7e0a,
                              mode==PackedCase::BadNestedExit ? 0xbf84000bu : 0xbf84000au,
                              0xbe840a0a,0x87fe047e,0xbe840a0a,
                              mode==PackedCase::BadNestedRestore ? 0x87fe0402u : 0x87fe0400u,
                              0xbe800a0a,0x87fe000c,0x87fe0a7e});
        ps.insert(ps.end(),{0xbefe040a,0xf8001890,0u,0xbf810000});
    }
    const bool narrow=mode==PackedCase::NarrowBypass || mode==PackedCase::DifferentBypass;
    if (!vertex && (mode==PackedCase::LocalMask || mode==PackedCase::CrossedJoin ||
                    mode==PackedCase::InnerRestore || narrow)) {
        // Red > .25 includes five columns, but a second CMPX requiring
        // red > 1 removes all of them. Writing zero would break the
        // gradient if the narrower predicate were ignored.
        ps.insert(ps.end()-3,{0x7e180304,0xbf068080,
                              mode==PackedCase::CrossedJoin ? 0xbf840008u : narrow ? 0xbf84000au : 0xbf840009u,
                              0xbe8a047e,0x7c2208ff,0x3e800000,narrow ? 0xbf880005u : 0xbf880004u,
                              0xbe8c047e,0x7c2208ff,0x3f800000});
        if (narrow) ps.insert(ps.end()-3,mode==PackedCase::DifferentBypass ? 0xbf880002u : 0xbf880001u);
        ps.insert(ps.end()-3,{0x7e180280,
                              mode==PackedCase::InnerRestore ? 0xbefe040cu : 0xbefe040au,0x7e08030c});
    }
    if (!vertex && (mode==PackedCase::InlineVote || mode==PackedCase::EscapedInlineVote)) {
        // The direct sibling compares 1.0 > red, so its CNDMASK must
        // select red. VCC is local to that sibling, never to the join.
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0x7e180304,
                              0x8afe7e0a,0x7c0808f2,0xd501000c,128u|(260u<<9)|(106u<<18),
                              0xbefe040a,0x7e08030c});
        if (mode==PackedCase::EscapedInlineVote)
            ps.insert(ps.end()-3,{0xd5010004,128u|(260u<<9)|(106u<<18)});
    }
    if (!vertex && (mode==PackedCase::DirectArm || mode==PackedCase::BadRestore)) {
        // A literal looking exactly like the restore must not terminate
        // the short, branch-free ALU sequence. Another saved pair cannot
        // substitute for the one used to construct the opposite mask.
        ps.insert(ps.end()-3,{0xbe8a047e,0xbe8c047e,0x7c2208ff,0x3e800000,0x7e180304,
                              0x8afe7e0a,0x7e2202ff,0xbefe040a,0x06180880,
                              mode==PackedCase::BadRestore ? 0xbefe040cu : 0xbefe040au,0x7e08030c});
    }
    if (!vertex && (mode==PackedCase::Complement || mode==PackedCase::MissingComplement ||
                    mode==PackedCase::EscapedScalar)) {
        // Both partitions must define v12. Only the second partition
        // sees s2, and EXECZ can bypass its scalar initialization.
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0x7e180304,
                              0x8afe7e0a,0xbf880003,0xbe8203ff,0u,
                              mode==PackedCase::MissingComplement ? 0xbf800000u : 0x06180802u,
                              0xbefe040a,mode==PackedCase::EscapedScalar ? 0x06081802u : 0x7e08030cu});
    }
    if (!vertex && (mode==PackedCase::NarrowComplement || mode==PackedCase::PartialComplement)) {
        // The second partition is narrowed to empty. A write after
        // AND_SAVEEXEC cannot supply the missing definition of v12.
        // MOV NULL must consume the branch-shaped literal as data.
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0x7e180304,
                              0x8afe7e0a,0xbf880008,0xbefd03ff,0xbf82ffff,
                              mode==PackedCase::PartialComplement ? 0xbf800000u : 0x7e180304u,
                              0x7c0208ff,0x3f800000,0xbe82246a,0xbf880001,0x7e180304,
                              0xbefe040a,0x7e08030c});
    }
    if (!vertex && mode>=PackedCase::SelectedSkip && mode<=PackedCase::SelectedVarying) {
        // Only the selected columns consume s2. The VCC vote on a
        // uniform one chooses which definition reaches the ADD. A
        // varying comparison cannot be reduced by a lane-local branch.
        const bool run=mode==PackedCase::SelectedRun;
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf880006,
                              mode==PackedCase::SelectedMissing ? 0xbf800000u : run ? 0xbe8203f2u : 0xbe820380u,
                              mode==PackedCase::SelectedVarying ? 0x7c020880u : 0x7d840ef2u,
                              0x87ea6a7e,run ? 0xbf860001u : 0xbf870001u,
                              run ? 0xbe820380u : 0xbe8203f2u,0x06081802,0xbefe040a});
    }
    if (!vertex && mode>=PackedCase::MaskCopy && mode<=PackedCase::MaskCopyEscape) {
        // Copy a live Wave64 mask or an empty mask into s[2:3].
        // Clear the original VCC before using the copy. Neither an
        // unaligned pair nor a read after the EXECZ join is valid.
        const bool zero=mode==PackedCase::MaskCopyZero;
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0xbf880006,
                              0x7d840ef2,zero ? 0xbe820480u :
                              mode==PackedCase::MaskCopyOdd ? 0xbe83046au : 0xbe82046au,
                              0x7d840e80,0x87ea027e,zero ? 0xbf860001u : 0xbf870001u,
                              0x7e0e0280,0xbefe040a});
        if (mode==PackedCase::MaskCopyEscape) ps.insert(ps.end()-3,0x87ea027eu);
    }
    if (!vertex && mode>=PackedCase::PixelSpill && mode<=PackedCase::PixelSpillClobbered) {
        // ASHR of a negative word replicates its sign. ANDN2 clears
        // those bits and XOR reconstructs the exact bits of 1.0.
        // Preserve 1.0 in lane 34 while s2 and lane 35 become zero.
        // A stale SGPR alias or host wave32 shuffle changes the alpha.
        ps.insert(ps.end()-3,{0xbe8203c1,0x91029f02,0x8a0202c1,0x8902f202,0xd761000c,0x00014402,
                              0xbe820380,0xd761000c,0x00014602,
                              mode==PackedCase::PixelSpillClobbered ? 0x7e180280u : 0xbf800000u,
                              0xd7600002, mode==PackedCase::PixelSpillMissing ? 0x0001490cu : 0x0001450cu,
                              0x7e0e0202});
    }
    if (!vertex && mode>=PackedCase::SccSkip && mode<=PackedCase::SccEscaped) {
        // Only the selected columns see the comparison. An inherited
        // or overwritten zero restores red on either side of the split.
        // The EXECZ bypass provides neither a temporary nor its SCC.
        const bool run=mode==PackedCase::SccRun;
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf880005,
                              mode==PackedCase::SccMissing ? 0xbf800000u : run ? 0xbe8203f2u : 0xbe820380u,
                              0xbf068080,run ? 0xbf840001u : 0xbf850001u,
                              run ? 0xbe820380u : 0xbe8203f2u,0x06081802,0xbefe040a});
        if (mode==PackedCase::SccEscaped) ps.insert(ps.end()-3,{0xbf850001,0x7e080280});
    }
    if (!vertex && ((mode>=PackedCase::NestedFirst32 && mode<=PackedCase::NestedFirstWqm32) ||
                    mode==PackedCase::NestedFirst64 || mode==PackedCase::NestedFirstHighAlias64)) {
        // The child reads a nonzero red channel. Its READFIRSTLANE
        // result must never overwrite the saved EXEC needed by MOV.
        const bool wide=mode>=PackedCase::NestedFirst64;
        ps.insert(ps.end()-3,{wide ? 0xbe8a047eu : 0xbe8a037eu,0x7c2208ff,0x3e800000,0xbf88000b,
            0xbf068080,0xbf840009,wide ? 0xbe8c047eu : 0xbe8c037eu,0x7c2208ff,0x3f000000,0xbf880004,
            mode==PackedCase::NestedFirstHighAlias64 ? 0x7e1a0504u :
            mode==PackedCase::NestedFirstAlias32 ? 0x7e180504u : 0x7e060504u,
            0xbf068003,0xbf840001,0x7e080280,wide ? 0xbefe040cu : 0xbefe030cu,wide ? 0xbefe040au : 0xbefe030au});
        if (mode==PackedCase::NestedFirstWqm32) {
            // The scalar arm excludes some corners. A quad read here
            // would cross the branch and select an absent contributor.
            ps.insert(ps.begin(),{0xbe90037e,0xbefe097e});
            ps.insert(ps.end()-3,0x877e107e);
        }
    }
    if (!vertex && ((mode>=PackedCase::BallotNz32 && mode<=PackedCase::BallotOutside32) ||
                    (mode>=PackedCase::BallotNz64 && mode<=PackedCase::BallotOutside64))) {
        // The first column is below 1/8, but its quad partner is
        // above. VCCNZ skips the destructive write for both; VCCZ
        // falls through and restores both. No column exceeds one.
        // Inverting VCC without intersecting EXEC loses the proof that
        // a ballot of the selected subset contains every set bit.
        const bool wide=mode>=PackedCase::BallotNz64;
        const bool restore=mode==PackedCase::BallotZ32 || mode==PackedCase::BallotZ64;
        const bool empty=mode==PackedCase::BallotEmpty32 || mode==PackedCase::BallotEmpty64;
        const bool outside=mode==PackedCase::BallotOutside32 || mode==PackedCase::BallotOutside64;
        ps.insert(ps.begin(),{wide ? 0xbe90047eu : 0xbe90037eu,wide ? 0xbefe0a7eu : 0xbefe097eu});
        ps.insert(ps.end()-3,{0x7e180304,wide ? 0xbe8a047eu : 0xbe8a037eu,0x7c220880,0xbf880007,
            0x7c0208ff,empty ? 0x3f800000u : 0x3e000000u,
            outside ? (wide ? 0x89ea6ac1u : 0x896a6ac1u) : 0xbf800000u,
            restore ? 0x7e080280u : 0xbf800000u,
            restore || empty ? 0xbf860001u : 0xbf870001u,
            restore ? 0x7e08030cu : 0x7e080280u,0xbf800000,
            wide ? 0xbefe040au : 0xbefe030au,wide ? 0x87fe107eu : 0x877e107eu});
    }
    if (!vertex && mode>=PackedCase::ReducePair64 && mode<=PackedCase::ReduceSaveAlias64) {
        // Lane 32 broadcasts the high half through s4 before lane 0
        // exports the complete OR to s21. Reusing the low half twice,
        // escaping s4 or aliasing the saved EXEC pair cannot prove it.
        std::vector<UINT> body{
            0xbe8225c1,0x8784020a,0xd5010008,0x00120e80, // v8 = gate ? alpha : 0
            0x381010e9,0xde54c108,0x381010e9,0x93601208,0x381010e9,0x00092408,
            0x381010fa,0xff094008,0xd7780009,0x02010108,0x38101109,
            0xd7600004,mode==PackedCase::ReduceHalf64 ? 0x00010108u : 0x00014108u,
            0x38101004,mode==PackedCase::ReduceSaveAlias64 ? 0xd7600003u : 0xd7600015u,
            0x00010108,0xbefe0402,mode==PackedCase::ReduceTransient64 ? 0x7e0e0204u : 0x7e0e0215u};
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0xbf880000u|UINT(body.size())});
        ps.insert(ps.end()-3,body.begin(),body.end());
        ps.insert(ps.end()-3,0xbefe040a);
    }
    if (!vertex && (mode==PackedCase::SpillExec64 || mode==PackedCase::SpillWrongHalf64)) {
        // Preserve both halves of a Wave64 predicate in separate lanes.
        // Restoring the low word twice must not create a valid pair.
        ps.insert(ps.begin(),{0xbe90047e,0xbefe0a7e});
        ps.insert(ps.end()-3,{0xbe82047e,0xd761000c,0x00010002,0x7e1a0280,0xd761000c,
            mode==PackedCase::SpillWrongHalf64 ? 0x00010202u : 0x00010203u,
            0xd7600008,0x0001010c,0xd7600009,0x0001030c,0xd5010004,0x00220880,0x87fe107e});
    }
    if (!vertex && mode>=PackedCase::FirstBit64 && mode<=PackedCase::FirstBitWrongWidth64) {
        // In WQM the first lane must carry alpha even when FF1 writes
        // the low word of its own mask. A fresh pair cannot carry the
        // old high-word index, and counting a single half is invalid.
        const bool alias=mode==PackedCase::FirstBitAlias64;
        ps.insert(ps.begin(),{0xbe90047e,0xbefe0a7e});
        ps.insert(ps.end()-3,{0x87827e7e,alias ? 0xbe821402u : 0xbe831402u,
            mode==PackedCase::FirstBitReplaced64 ? 0x87827e7eu : 0xbf800000u,
            0xd7600005,alias ? 0x00000507u : 0x00000707u,0x7e0e0205,
            0x87827e7e,mode==PackedCase::FirstBitWrongWidth64 ? 0xbe860f02u : 0xbe861002u,
            0xbf850001,0x7e080280,0x87fe107e});
    }
    if (!vertex && (mode==PackedCase::FirstBit32 || mode==PackedCase::StaleFirstBit32)) {
        // Fetch alpha through the first set bit of the WQM mask.
        // A clobbered lane index no longer identifies an active source.
        // BCNT must skip the clear on every nonempty wave.
        ps.insert(ps.begin(),{0xbe90037e,0xbefe097e});
        ps.insert(ps.end()-3,{0x87027e7e,0xbe831302,
            mode==PackedCase::StaleFirstBit32 ? 0xbe830380u : 0xbf800000u,
            0xd7600005,0x00000707,0x7e0e0205,0xbe860f02,0xbf850001,0x7e080280,
            0xbe870380,0xbe871d91,0xbe871b91,0x3a0e0e07,0x877e107e});
    }
    if (!vertex && mode>=PackedCase::CoveredBallot32 && mode<=PackedCase::CoveredElseGap32) {
        // In covered EXEC the vote includes the bright neighbour of
        // column zero. A lane-local test would erase that dark column.
        // The nested variant puts the restore in the aligned ELSE.
        if (mode==PackedCase::CoveredBallot32)
            ps.insert(ps.end()-3,{0xbe8a037e,0x7c220880,0xbf880004,
                                  0x7c0208ff,0x3e000000,0xbf870001,0x7e080280,0xbefe030a});
        else
            ps.insert(ps.end()-3,{0x7e180304,0xbe8a037e,0x7c220880,0xbf88000a,
                                  0xbf068080,0xbf840008,0x7c0208ff,0x3e000000,
                                  0xbf870003,0x7e080280,0xbf820002,
                                  mode==PackedCase::CoveredElseGap32 ? 0x7e080280u : 0xbf800000u,
                                  0x7e08030c,0xbf800000,0xbefe030a});
    }
    if (!vertex && mode>=PackedCase::DiamondVoteFirst && mode<=PackedCase::DiamondVoteOther) {
        // A Wave64 scalar vote selects one definition of v12 for all
        // participating lanes. Different constants on the two paths
        // are legal. A varying write on either path needs a real vote
        // at the join. Every selected red is strictly positive.
        const bool second=mode==PackedCase::DiamondVoteSecond;
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000b,
                              second ? 0x7e1a0280u : 0x7e1a0281u,
                              0x7d841a81,0x87ea6a7e,0xbf860002,
                              mode==PackedCase::DiamondVoteVarying ? 0x7e180304u : 0x7e180281u,
                              0xbf820001,
                              mode==PackedCase::DiamondVoteOther ? 0x7e180304u : 0x7e180280u,
                              mode==PackedCase::DiamondVoteVarying ? 0x7c021880u :
                              second ? 0x7d841880u : 0x7d841881u,
                              0x87ea6a7e,0xbf870001,0x7e080280,0xbefe040a});
    }
    if (!vertex && mode>=PackedCase::CmpArm32 && mode<=PackedCase::CmpArm64) {
        // A literal CMPX inside the scalar arm has no EXECZ. In Wave32
        // the final copy must reach both halves after restoring s12.
        // In Wave64 the opposite half adds red exactly once. A value
        // written only by the first partition cannot escape the MOV.
        const bool wide=mode==PackedCase::CmpArm64, escape=mode==PackedCase::CmpArmEscape32;
        ps.insert(ps.begin(),{wide ? 0xbe90047eu : 0xbe90037eu,wide ? 0xbefe0a7eu : 0xbefe097eu});
        ps.insert(ps.end()-3,{0x7e180304,wide ? 0xbe8a047eu : 0xbe8a037eu,0x7c2208ff,0x3e800000,
            0xbf88000c,0xbf068080,0xbf84000a,0x7e080280,wide ? 0xbe8c047eu : 0xbe8c037eu,
            0x7c2218ff,0x3f000000,0xbf800000,escape ? 0x7e1a030cu : 0x7e08030cu,
            wide ? 0x8afe7e0cu : 0xbf800000u,wide ? 0x06081904u : 0xbf8cc07fu,
            wide ? 0xbefe040cu : mode==PackedCase::CmpArmWrong32 ? 0xbefe030au : 0xbefe030cu,
            wide ? 0xbf800000u : escape ? 0x7e08030du : 0x7e08030cu,
            wide ? 0xbefe040au : 0xbefe030au,wide ? 0x87fe107eu : 0x877e107eu});
    }
    if (!vertex && (mode==PackedCase::DrainLimit32 || mode==PackedCase::DrainStrict32)) {
        // At the second increment the inclusive bound selects EXEC
        // and OR carries it to the exit. A strict bound cannot prove
        // termination for all unsigned inputs.
        ps.insert(ps.end()-3,{0xbe8a037e,0xbe8c037e,0xbe940380,0x7e1a0280,
                              0xbf068114,0x8501807e,0xbe8e3c01,0x8a0a7e0a,0xbf84000b,
                              0x877e0a0e,0x81148114,0x061a1af0,0xbe820381,0xb7820001,
                              mode==PackedCase::DrainStrict32 ? 0xbf0a14c1u : 0xbf0b1402u,
                              0x8501807e,0x88008001,0xbe8e3c00,0x8a0a7e0a,0xbf85fff5,
                              0xbefe030c,0x7e0e030d});
    }
    if (!vertex && (mode==PackedCase::DrainBits32 || mode==PackedCase::DrainBitsWrong32)) {
        // A shifted red word is aligned, and becomes an ordinary DWORD
        // after ADD. Count the three set bits in 41 by repeatedly
        // clearing the lowest one. An unrelated shift is not progress.
        ps.insert(ps.end()-3,{0xbe8a037e,0x7c2208ff,0x3e800000,0xbf880011,
            0xbe8203a9,0xbe830380,0x7e0c0504,0x8f068406,0x80078106,0xbf098107,0xbf84000a,
            0xbe841302,0x87049f04,mode==PackedCase::DrainBits32 ? 0x8f050481u : 0x8f050381u,
            0x81038103,0x89020502,0xbf068002,0xbf84fff9,0xbf068303,0xbf850001,0x7e080280,0xbefe030a});
    }
    if (!vertex && mode>=PackedCase::VoteLoop32 && mode<=PackedCase::SnapshotMax32) {
        // Carry s2 through a VGPR and the selected first lane. Stop on
        // the first lane matching three or when the counter exceeds two.
        // A stalled step, moving target or UINT_MAX bound must fail.
        // MIN clamps the first selected red word to two. Its high
        // nibble is three, so exactly three trips are still required.
        const bool clamped=mode==PackedCase::SnapshotMin32;
        const bool voteLoop=mode<=PackedCase::VoteLoopAlias32;
        ps.insert(ps.end()-3,{0xbe8a037e,0x7c2208ff,0x3e800000,0xbf88000e,
            0xbe820380,0x7e200283,clamped ? 0x7e0a0504u : 0x7e060504u,
            clamped ? 0xbf068005u : 0xbf068003u,0xbf850009,
            0x7e1c0202,0x7e06050e,mode==PackedCase::VoteLoopStall32 ? 0x81028003u : 0x81028103u,
            // A scheduled CMPK consumes the counter without writing it.
            mode==PackedCase::VoteLoopAlias32 ? 0x7e200202u : clamped ? 0x83868205u :
                mode==PackedCase::SnapshotGt32 ? 0xb20201ffu : 0xbf800000u,
            voteLoop ? 0x7d842002u : mode==PackedCase::SnapshotMax32 ? 0xbf08c102u :
                clamped ? 0xbf080602u : 0xbf088202u,
            voteLoop ? 0xbf86fffau : 0xbf84fffau,0xbf068302,0xbf850001,0x7e080280,0xbefe030a});
    }
    if (!vertex && mode>=PackedCase::SnapshotBits32 && mode<=PackedCase::SnapshotRestore32) {
        // Copy the old bit set through a selected VGPR and read it back
        // past a save of EXEC. Each child must restore s12 and leave the
        // one-hot bit alive. Zero visits bit 31 twice; 41 takes three trips.
        const bool zero=mode==PackedCase::SnapshotZero32;
        ps.insert(ps.end()-3,{0xbe8a037e,0x7c2208ff,0x3e800000,0xbf88001f,
            zero ? 0xbe820380u : 0xbe8203a9u,0xbe830380,
            0x7e0c0504,0x8f068406,0x80078106,0xbf098107,0x856a807e,0xbf860017,
            0x7e1c0202,0xbe8c037e,0x7e1a050e,0xbe84130d,0x87049f04,0x8f050481,
            // A guarded arithmetic chain can reuse the spent bit index,
            // but clobbering the one-hot bit itself loses termination.
            0x7c220880,0xbf880004,0x81848004,0x9a848104,
            mode==PackedCase::SnapshotClobber32 ? 0xbe850704u : 0xbe840704u,0x7e180280,
            // Only the first partition has an EXECZ. Its sibling must
            // still restore the child's own save before the scalar latch.
            0x8a7e7e0c,0xbf800000,0x7e180281,
            mode==PackedCase::SnapshotRestore32 ? 0xbefe030au : 0xbefe030cu,
            0x81038103,0x8902050d,0xbf06050d,0xbf84ffec,
            zero ? 0xbf068203u : 0xbf068303u,0xbf850001,0x7e080280,0xbefe030a});
    }
    if (!vertex && mode>=PackedCase::CounterFirst32 && mode<=PackedCase::CounterUnbounded32) {
        // Every selected red value is in (.25,1). Its top nibble is 3
        // regardless of how the rasterizer orders the lanes. Read the
        // first one and count to that dynamic limit inside an SCC arm.
        // The red channel survives only after exactly three increments.
        ps.insert(ps.end()-3,{0xbe8a037e,0x7c2208ff,0x3e800000,0xbf88000e,
            0x7e060504,0xbe820380,0xbf068003,0xbf85000a,
            mode==PackedCase::CounterStalled32 ? 0x81028002u : 0x81028102u,
            mode==PackedCase::CounterClobbered32 ? 0x81028002u : 0xbf800000u,
            mode==PackedCase::CounterUnbounded32 ? 0x90048003u : 0x90049c03u,
            // MIN can clamp an unknown operand. MAX requires bounds
            // on both inputs, so the unbounded negative keeps one raw.
            mode==PackedCase::CounterUnbounded32 ? 0xbf800000u : 0x83848a04u,
            0x84848204,0xbf090402,0xbf84fff9,0xbf068302,0xbf850001,0x7e080280,0xbefe030a});
    }
    if (!vertex && mode>=PackedCase::GuardedLimit32 && mode<=PackedCase::ClobberedLimit32) {
        // The upper nibble of selected red is three. Exclude zero and
        // one before counting from one to an invariant DWORD. Restore
        // red only after the third count, with no wraparound permitted.
        ps.insert(ps.end()-3,{0xbe8a037e,0x7c2208ff,0x3e800000,0xbf880014,
            0x7e060504,0x7e180304,0x7e080280,0xbf068003,0xbf85000f,
            0x90049c03,0xbf068004,0xbf85000c,
            mode==PackedCase::MissingGuard32 ? 0xbf068204u : 0xbf068104u,0xbf85000a,
            0xbe820381,0xbf068202,
            mode==PackedCase::ClobberedLimit32 ? 0x85048081u : 0x85088081u,
            0x81028102,0xbf060402,0xbf84fffb,
            0xbf068302,0xbf840001,0x7e08030c,0xbf800000,0xbefe030a});
    }
    if (!vertex && mode>=PackedCase::SelectWord32 && mode<=PackedCase::SelectLaneEscape) {
        // CMPK_EQ of -1 against 0xffff differs for U32 and I32.
        // Pick -1 from the old destination on opposite SCC edges.
        // v13 = s3 & s4 is uniform only on the selected columns. A
        // varying ADD to v14 preserves it, one to v13 invalidates it.
        // Read back into s4 before ADD wraps to zero. ADDC consumes its carry
        // and yields zero. Choosing the wrong word adds 1.0 to red instead.
        const bool word32=mode==PackedCase::SelectWord32;
        // A varying source has no fixed first pixel across adapters.
        // Every selected red is positive. A zero read would add 1.0.
        const bool varying=mode==PackedCase::SelectLaneVarying;
        // A varying but fully initialized parent can now elect a real
        // first lane. Leave v13 undefined on the bypass in the escape case.
        ps.insert(ps.end()-3,{0x7e180304,mode==PackedCase::SelectLaneEscape ? 0xbf800000u : 0x7e1a0280u,
                              word32 ? 0xbe8a037eu : 0xbe8a047eu,
                              0x7c2208ff,0x3e800000,0xbf88000e,0xbe8303c1,
                              mode==PackedCase::SelectWordMissing ? 0xbf800000u :
                                  word32 ? 0xb483ffffu : 0xb183ffffu,
                              mode==PackedCase::SelectWordSave ? 0x850bf203u :
                                  word32 ? 0x850303f2u : 0x8503f203u,
                              0x7e1a0203,0xbe840303,
                              0x361a1a04,
                              varying ? 0x061a0880u : 0x061c0880u,
                              0xbefd0380,0xbf8c3f70,0xbf800000,
                              0x7e08050d,varying ? 0xbf068004u : 0x80048104u,
                              varying ? 0x850380f2u : 0x8203c104u,0x06081803,
                              word32 ? 0xbefe030au : 0xbefe040au});
        if (mode==PackedCase::SelectWordEscape) ps.insert(ps.end()-3,{0x06080803});
        if (mode==PackedCase::SelectLaneEscape) ps.insert(ps.end()-3,{0x7e08050d});
    }
    if (!vertex && (mode==PackedCase::Remainder || mode==PackedCase::RemainderMissing)) {
        // Three disjoint red ranges share a single restore. Every
        // range must write v12 before it becomes a valid export input.
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3f000000,0x7e180304,0x8afe7e0a,0xbf880008,
                              0xbe8c047e,0xbf8c3f70,0x7c2208ff,0x3e800000,
                              mode==PackedCase::Remainder ? 0x7e180304u : 0xbf800000u,
                              0x8afe7e0c,0xbf880001,0x7e180304,0xbefe040a,0x7e08030c});
    }
    if (!vertex && mode>=PackedCase::InnerFirst && mode<=PackedCase::InnerCrossed) {
        // s12 owns the middle restore. The two partitions of s14
        // return directly to it. Only the right columns were cleared,
        // and exactly one partition must copy their red back to v12.
        const bool first=mode==PackedCase::InnerFirst;
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,0xbf88000e,
                              0x7e180280,0x7d840ef2,0xbe8c246a,0xbf880008,
                              0xbe8e047e,0x7c2208ff,first ? 0u : 0x3f800000u,0xbf880001,
                              first ? 0x7e180304u : 0x7e080280u,
                              mode==PackedCase::InnerStale ? 0x8afe7e0cu : 0x8afe7e0eu,
                              mode==PackedCase::InnerCrossed ? 0xbf880003u : 0xbf880001u,
                              first ? 0x7e080280u : 0x7e180304u,0xbefe040c,0x7e08030c,0xbefe040a});
    }
    if (!vertex && mode>=PackedCase::ScalarPair && mode<=PackedCase::ScalarPairMissing) {
        // The low words are both zero. Only the high word distinguishes
        // s[2:3] from zero. Both SCC1 branches must preserve the gradient.
        // The odd-pair case has both source words written but misaligned.
        ps.insert(ps.end()-3,{0xbe820380,mode==PackedCase::ScalarPairMissing ? 0xbf800000u : 0xbe830381u,
                              0xbe840380,0xbe850381,
                              mode==PackedCase::ScalarPairOdd ? 0xbf138003u : 0xbf138002u,
                              0xbf850001,0x7e080280,0xbf120402,0xbf850001,0x7e0a0280});
    }
    if (!vertex && mode>=PackedCase::DrainLoop && mode<=PackedCase::NestedDrainEscape) {
        const auto start=ps.size()-3;
        // One set of columns exits on entry and keeps red. The rest
        // write zero on trip one and restore red on trip two. The last
        // trip's scalar counter cannot escape as a per-lane value.
        ps.insert(ps.end()-3,{0xbe8a047e,0xbe8c047e,0xbe940380,
                              0x7c0208ff,0x3e800000,0xd501000c,0x01aa0880,
                              0xbe8e246a,0x8a8a7e0a,0xbf840012,
                              0x87fe0a0e,mode==PackedCase::DrainStalled ? 0x81148014u : 0x81148114u,
                              0x7e1a0214,0x7e1c0280,0x7d861a80,0xbe80246a,0xbf880003,
                              0xbf081482,0x850280c1,0x7e1c0202,0xbefe0400,
                              0x7d841cc1,0x8980c16a,0xd501000c,0x00020880,0xbe8e2400,
                              mode==PackedCase::DrainWrongMask ? 0x8a8c7e0cu : 0x8a8a7e0au,
                              0xbf85ffee,0xbefe040c,
                              mode==PackedCase::DrainEscape ? 0x7e080214u : 0x7e08030cu});
        if (mode>=PackedCase::NestedDrain) {
            // Both copies of the selected EXEC must survive a child
            // selection. Its own EXEC cannot substitute for either copy.
            ps.insert(ps.begin()+start+2,{0x7c0208ff,0x3e800000,0xbe80246a,0xbf880001,
                                         mode==PackedCase::NestedDrainClobber ? 0xbe8c047eu : 0x7e080304u,
                                         0xbefe0400});
            if (mode==PackedCase::NestedDrainParent) ps[ps.size()-5]=0xbefe0410;
            const auto delta=static_cast<UINT>(ps.size()-3-start);
            ps.insert(ps.begin()+start,{0xbe90047e,0x7c2208ff,
                                        mode==PackedCase::NestedDrainBypass ? 0x40000000u : 0x3e000000u,
                                        0xbf880000u|delta});
            ps.insert(ps.end()-3,0xbefe0410u);
            if (mode==PackedCase::NestedDrainEscape) ps.insert(ps.end()-3,0x7e08030cu);
        }
        // A second loop adds 0.5 to alpha twice within one EXECZ
        // selection. A constant false compare would never exit.
        ps.insert(ps.end()-3,{0xbe90047e,0x7c2208ff,0xbf800000,0xbf880007,
                              0xbe940380,0x7e1a0280,0x81148114,0x061a1af0,
                              mode==PackedCase::RepeatStalled ? 0xbf068180u : 0xbf068214u,
                              0xbf84fffc,0x7e0e030d,0xbefe0410});
    }
    if (!vertex && mode>=PackedCase::CountedDrain && mode<=PackedCase::CountedSkipIncrement) {
        // Only red > .25 enters the inner region. Its counter either
        // exits immediately or adds .25 to alpha four times. The outer
        // bypass cannot consume a VGPR defined by that counter.
        const bool early=mode==PackedCase::CountedFirstExit;
        const bool voted=mode==PackedCase::CountedVote || mode==PackedCase::CountedSkipIncrement;
        // The loop-invariant predicate suppresses an alpha overwrite on
        // each pass. Extending the jump past the increment loses progress.
        if (voted) ps.insert(ps.end()-3,{0xd4020012,0x00010080});
        const UINT extra=voted ? 3u : 0u;
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0xbf800000,0xbf880016u+extra,
                              0xbe8c047e,0x7c2208ff,0x3e800000,0xbf880011u+extra,
                              early ? 0x7e180284u : 0x7e180280u,0x7e1a0284,
                              early ? 0x7e0e02f2u : 0x7e0e0280u,0xbe8e047e,0xbe90047e,
                              0x7da41b0c,0x8a8e7e0e,0xbf840009u+extra,0x87fe0e10});
        if (voted) ps.insert(ps.end()-3,{0x87ea127e,
                           mode==PackedCase::CountedVote ? 0xbf870001u : 0xbf870002u,0x7e0e0280});
        ps.insert(ps.end()-3,{mode==PackedCase::CountedStalled ? 0x4a181880u : 0x4a181881u,
                              mode==PackedCase::CountedBound ? 0x061a1affu : 0x060e0effu,0x3e800000,
                              0xbe90047e,0x7da41b0c,0xbf800000,0x8a8e7e0e,
                              0xbf85fff7u-extra,0xbefe040c,0xbefe040a});
        if (mode==PackedCase::CountedEscape) ps.insert(ps.end()-3,0x7e08030cu);
    }
    if (!vertex && mode>=PackedCase::InlineNarrow && mode<=PackedCase::InlineNarrowMissing) {
        // Set alpha to zero for red > .25, then repair it under a
        // second CMPX. A child save cannot restore the parent, and v12
        // was never initialized for pixels outside the first selection.
        const bool guard=mode==PackedCase::InlineNarrowGuard || mode==PackedCase::InlineNarrowClobber;
        if (mode==PackedCase::InlineNarrowArm || guard)
            ps.insert(ps.end()-3,{0xbf068080,guard ? 0xbf84000cu : 0xbf850009u});
        ps.insert(ps.end()-3,0xbe8a047eu);
        // The inner vote skips a red overwrite. Even the skipped arm
        // must leave the outer restore intact before the first CMPX.
        if (guard) ps.insert(ps.end()-3,{0x87ea7e7e,0xbf870001,
            mode==PackedCase::InlineNarrowClobber ? 0xbe8a047eu : 0x7e080280u});
        ps.insert(ps.end()-3,{0x7c2208ff,0x3e800000,0x7e0e0280,
                              0xbe8c047e,0x7c2208ff,0xbf800000,0x080e0ef2,
                              mode==PackedCase::InlineNarrowWrongSave ? 0xbefe040cu : 0xbefe040au});
        if (mode==PackedCase::InlineNarrowMissing) {
            ps.insert(ps.end()-4,0x7e180304u);
            ps.insert(ps.end()-3,0x7e08030cu);
        }
    }
    if (!vertex && liveHalf) {
        // Red is an exact multiple of 1/8. All its low halves widen
        // to zero. Conversely, narrowing 1.0 preserves the varying
        // upper half. Consume the elected word's low half in that case.
        const bool keep=mode==PackedCase::LiveHalfKeep;
        ps.insert(ps.end()-3,{0xbe9403ff,0x00003c00,
                              keep ? 0x7e0814f2u : mode==PackedCase::LiveHalfVarying ? 0x7e181704u : 0x7e181614u,
                              keep ? 0x7e2a0504u : 0x7e2a050cu,keep ? 0x7e0e1615u : 0x7e0e0215u});
        if (mode==PackedCase::LiveHalfVarying) ps.insert(ps.end()-3,0x060e0ef2u);
    }
    if (!vertex && liveLoop && mode>=PackedCase::LiveLoopLocal) {
        // Every surviving column adds one three times inside a fresh
        // selection. The pre-kill coverage save must not close the arm.
        const bool voted=mode==PackedCase::LiveLoopVote;
        ps.insert(ps.end()-3,{0x7e180280,0xbe940383,0x8114c114,0xbe8e047e,
                              0x7c2208ff,0xbf800000,voted ? 0xbf880004u : 0xbf880001u});
        // Test VCC inside the local EXECZ interval on every iteration.
        // A per-lane test would skip the increment in the first column.
        if (voted) ps.insert(ps.end()-3,{0x7c0208ff,0x3d800000,0xbf860001});
        ps.insert(ps.end()-3,{0x061818f2,
                              mode==PackedCase::LiveLoopWrongSave ? 0xbefe040cu : 0xbefe040eu,
                              0xbf068014,voted ? 0xbf84fff4u : 0xbf84fff7u,0x7d8418ff,0x40400000,
                              0xd5010007,128u|(242u<<9)|(106u<<18)});
    } else if (!vertex && liveLoop) {
        // Three complete trips write alpha one on every surviving
        // pixel. A CMPX in place of the increment would change the
        // loop's EXEC and must invalidate the stable-domain proof.
        ps.insert(ps.end()-3,{0x7e180280,0xbe940383,0x8114c114,
                              mode==PackedCase::LiveLoopSplit ? 0x7da41880u : 0x061818f2u,
                              0xbf068014,0xbf84fffc,0x7d8418ff,0x40400000,
                              0xd5010007,128u|(242u<<9)|(106u<<18)});
    }
    if (!vertex && reacquire) {
        // Replace s[10:11] with a predicate and then save the exact
        // survivor EXEC back into the same pair. The child changes alpha
        // only on the selected columns. Its own save cannot supply the
        // full parent, nor can an unrelated pre-kill mask.
        ps.insert(ps.end()-3,{0x7c0208ff,0x3e000000,0x878a6a7e});
        if (mode==PackedCase::ReacquireMove)
            ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0x3e000000});
        else ps.insert(ps.end()-3,0xbe8a240au);
        ps.insert(ps.end()-3,{0xbf880003,0x7e0e0280,
                              mode==PackedCase::ReacquirePartial ? 0xbe8a047eu : 0xbf800000u,
                              0x080e0ef2,mode==PackedCase::ReacquireWrong ? 0xbefe040cu : 0xbefe040au});
    }
    if (!vertex && retiredArm && mode>=PackedCase::RetiredLocal) {
        // Retire s[10:11] first. Only the scalar arm saves the remaining
        // columns in s[14:15]. Its child reuses s10 to restore alpha to
        // one. The bypass must not reach the local MOV EXEC itself.
        const bool save=mode==PackedCase::RetiredLocalSave;
        ps.insert(ps.end()-3,{0xbe8b03f2,0xbf068080,
            mode==PackedCase::RetiredLocalBypass ? 0xbf85000au :
            mode==PackedCase::RetiredLocalEscape ? 0xbf840009u : 0xbf84000au,
            0x7e0e0280,save ? 0x7c0208ffu : 0xbe8e047eu,
            save ? 0xbf800000u : 0x7c2208ffu,save ? 0xbe8e246au : 0xbf800000u,
            0xbf880004,0xbf068080,0x850a80f2,0x7e0e020a,
            mode==PackedCase::RetiredLocalClobber ? 0xbe8f0380u : 0xbf800000u,
            mode==PackedCase::RetiredLocalWrong ? 0xbefe040cu : 0xbefe040eu});
    } else if (!vertex && retiredArm && mode>=PackedCase::RetiredInline) {
        // No scalar bypass. Two literal writes reuse both halves of
        // the dead coverage pair. Selected alpha must go from zero back
        // to one, while the other pixels retain their original value.
        ps.insert(ps.end()-3,{0x7c0208ff,0x3e000000,0xbe8e246a,
                              0xbe8a03ff,0u,0x7e0e020a,0xbe8b03ff,0x3f800000,0xd5030007,11u|(263u<<9),
                              mode==PackedCase::RetiredInlineClobber ? 0xbe8f0380u : 0xbf800000u,
                              mode==PackedCase::RetiredInlineWrong ? 0xbefe040au : 0xbefe040eu});
    } else if (!vertex && mode==PackedCase::RetiredArmMask) {
        // Reusing the survivor slot for a narrower copy is safe only
        // because both empty paths restore s14, never the new s10.
        ps.insert(ps.end()-3,{0x7c0208ff,0x3e000000,0xbe8e246a,0xbf880006,
                              0x7e0e0280,0xbe8a047e,0x7c2208ff,0xbf800000,
                              0xbf880001,0x080e0ef2,0xbefe040e});
    } else if (!vertex && retiredArm) {
        // The old survivor pair is reused on one child edge. Both
        // that arm and its bypass still restore the full live parent.
        // A later selection must prove its own independent restore.
        ps.insert(ps.end()-3,{0x7c0208ff,mode==PackedCase::RetiredArmBypass ? 0x40000000u : 0x3e000000u,
                              0xbe8e246a,0xbf880003,0xbe8b03f2,0x7e0e020b,
                              mode==PackedCase::RetiredArmClobber ? 0xbe8f0380u : 0xbf800000u,
                              mode==PackedCase::RetiredArmWrong ? 0xbefe040au : 0xbefe040eu,
                              0x7c0208ff,0xbf800000,0xbe90246a,0xbf880002,
                              0x7e0e0280,0x080e0ef2,0xbefe0410});
    }
    if (!vertex && retired) {
        // EXEC already owns coverage. Reuse s11 for alpha on this edge
        // only. Restoring the stale pair, or using the other live mask
        // instead of the SCC0 source in the null block, must fail.
        ps.insert(ps.end()-3,{0xbe8b03f2,0x7e0e020b});
        if (mode==PackedCase::RetiredRestore) ps.insert(ps.end()-3,0xbefe040au);
    }
    if (!vertex && !nested && (live || mode==PackedCase::ConditionalMode)) {
        const auto at=std::find(ps.begin(),ps.end(),0xba800881u);
        if (at==ps.end()) return {};
        if (live) {
            // Kill red > .25 before the RTZ/RNE pair. The null exit
            // consumes no half values and cannot rejoin this path.
            const auto delta=static_cast<UINT>(ps.end()-at)+1;
            ps.insert(at,{0xbe8a047e,0xbe8c047e,0x7c2208ff,0x3e800000,
                          0x8a8a7e0a,0xbf840000u|delta,0x87fe0a0c});
            ps.insert(ps.end(),{mode==PackedCase::RetiredNullMask ? 0xbefe040cu : 0xbefe040au,
                                0xf8001890,0u,0xbf810000});
            if (mode==PackedCase::LiveMode) ps.insert(ps.end()-3,0xbf8c3f70u);
        } else {
            // A real join has two reaching rounding modes.
            ps.insert(at,{0xbf068080,0xbf840002});
        }
    }
    if (!vertex && (mode==PackedCase::UniformPack || mode==PackedCase::VaryingPack)) {
        // Both halves must agree before the packed word can drive VCC.
        ps.insert(ps.end()-3,{0xbe940381,0xd711000c,
                              20u|((mode==PackedCase::UniformPack ? 128u : 260u)<<9),
                              0x7d841881,0xbf870001,0x7e080280});
    }
    if (!vertex && mode>=PackedCase::GuardLoad && mode<=PackedCase::GuardEscape) {
        // Only the loaded side defines s20. On the bypass v12==0
        // forces the OR vote regardless of SCC. If the guard is
        // missing or a temporary escapes, the join must fail closed.
        ps.insert(ps.end()-3,{0x7e1a0304,
                              mode==PackedCase::GuardUnknown ? 0x7e1802c1u : 0x7e180280u,
                              0xbf068080,mode==PackedCase::GuardLoad ? 0xbf840004u : 0xbf850004u,
                              0xbe940381,0x7e1802c1,0x7e080280,0xbf820001,
                              mode==PackedCase::GuardLoad ? 0xbf800000u : 0xbf8cc07fu,
                              0x7d8418c1,0x8980c16a,0xbf068014,0x8582807e,
                              0x88800002,0x87ea007e,0xbf870001,0x7e08030d});
        if (mode==PackedCase::GuardEscape) ps.insert(ps.end()-3,0xbf068014u);
    }
    if (!vertex && mode>=PackedCase::GuardLane && mode<=PackedCase::GuardLaneVarying) {
        // v14 is varying on the bypass. The zero in v12 forces the
        // vote for every possible lane value. Interpolated Y is positive
        // on every covered lane, so the winner need not have a fixed ID.
        ps.insert(ps.end()-3,{0x7e1a0304,0x7e1c0304,0x7e180280,0xbe940381,0xbf068080,
                              mode==PackedCase::GuardLaneBypass ? 0xbf850003u : 0xbf840003u,
                              mode==PackedCase::GuardLaneVarying ? 0x7e1c0305u : 0x7e1c0281u,
                              0x7e1802c1,0x7e080280,0x7d8418c1,0x7e28050e,
                              0x8980c16a,0xbf068014,0x8582807e,0x88800002,0x87ea007e,
                              0xbf870001,0x7e08030d});
        if (mode==PackedCase::GuardLaneEscape) ps.insert(ps.end()-3,0xbf068014u);
    }
    if (!vertex && mode>=PackedCase::GuardShared && mode<=PackedCase::GuardMissing) {
        // Only the loaded edge defines s20, and its first use occurs
        // after a vote. Both the bypass and the vote can reach ELSE.
        // A read of s20 in that block would lack a reaching definition.
        ps.insert(ps.end()-3,{0x7e1a0304,0x7e080280,0x7e180280,0xbf068080,
                              mode==PackedCase::GuardFallthrough ? 0xbf840002u : 0xbf850002u,
                              0xbe940381,0x7e1802c1,0x7d8418c1,0x8aea6a7e,
                              0xbf870004,0xbf068114,0xbf840001,0x7e08030d,0xbf820001,
                              mode==PackedCase::GuardMissing ? 0x7e080214u : 0x7e08030du});
    }
    if (!vertex && mode>=PackedCase::LoopHeader && mode<=PackedCase::LoopSecondEntry) {
        // Two rounds of two additions. Initial entry bypasses MOV EXEC.
        // Both the empty edge and the normal latch revisit that restore,
        // but only the scalar test can leave the loop for the next round.
        const bool swizzle=mode==PackedCase::LoopSwizzle || mode==PackedCase::LoopMissingWait;
        if (swizzle) {
            ps.insert(ps.begin(),{0xbe9e047e,0xbefe0a7e});
            ps.insert(ps.end()-3,0x7e1a02f0u);
        }
        ps.insert(ps.end()-3,{0x7e180280,0xbe940382,0xbe960380,
                              mode==PackedCase::LoopSecondEntry ? 0xbf850002u : 0xbf800000u,
                              0xbf820002,mode==PackedCase::LoopWrongSave ? 0xbefe040cu : 0xbefe040au,
                              0xbf800000,0xbf068014,swizzle ? 0xbf85000au : 0xbf850007u,0x8114c114});
        // The DS result supplies 0.5 on each trip. Using it before a
        // full LGKM wait must fail even on later trips with a prior v14.
        if (swizzle) ps.insert(ps.end()-3,{0xd8d48000,0x0e00000d,
                            mode==PackedCase::LoopMissingWait ? 0xbf800000u : 0xbf8cc07fu});
        ps.insert(ps.end()-3,{0xbe8a047e,0x7c2208ff,0xbf800000,swizzle ? 0xbf88fff4u : 0xbf88fff7u,
                              swizzle ? 0x0618190eu : 0x061818f0u,swizzle ? 0xbf82fff2u : 0xbf82fff5u,
                              0x81168116,0xbf068216,0xbf850002,0xbe940382,
                              swizzle ? 0xbf82ffefu : 0xbf82fff2u,
                              0x7d8418f4,0xd5010007,128u|(242u<<9)|(106u<<18)});
        if (swizzle) ps.insert(ps.end()-3,0x87fe1e7eu);
    }
    if (!vertex && (mode==PackedCase::RotatedLoop || mode==PackedCase::RotatedLiteral)) {
        // Three trips through the body, only two through the update.
        // Compare before export so an extra half cannot saturate to one.
        ps.insert(ps.end()-3,{0x7e180280,0xbe940380,0xbf820002,
                              0x061818ff,0x3f000000,0x81148214,0xbf068614,
                              mode==PackedCase::RotatedLiteral ? 0xbf84fffcu : 0xbf84fffbu,
                              0x7d8418f2,0xd5010007,128u|(242u<<9)|(106u<<18)});
    }
    if (!vertex && mode>=PackedCase::SharedElseFirst && mode<=PackedCase::SharedElseMissing) {
        // Two independent guards enter the same ELSE. The second can
        // replace v12, but it cannot define it for the first taken edge.
        const bool first=mode==PackedCase::SharedElseFirst;
        ps.insert(ps.end()-3,{mode==PackedCase::SharedElseMissing ? 0xbf800000u : 0x7e180304u,
                              first ? 0xbf068080u : 0xbf068180u,0xbf850005,
                              first ? 0x7e180305u : 0x7e180304u,0xbf068080,0xbf850002,
                              0x7e080305,0xbf820001,0x7e08030c});
    }
    const bool cold=mode>=PackedCase::ColdTaken && mode<=PackedCase::ColdLiteral;
    if (!vertex && cold) {
        // An out-of-line SCC arm after END returns to the same MOV
        // as the outer EXECZ edge. In the bypass case the hot arm
        // alone restores red. A literal mimics a return instruction.
        const bool bypass=mode==PackedCase::ColdBypass;
        ps.insert(ps.end()-3,{0x7e180304,0xbe8a047e,0x7c2208ff,0x3e800000,
                              bypass ? 0xbf880004u : 0xbf880003u,
                              mode==PackedCase::ColdSecondEntry ? 0xbf820008u : 0x7e080280u,
                              0xbf068080,bypass ? 0xbf840005u :
                              mode==PackedCase::ColdLiteral ? 0xbf850005u : 0xbf850004u,
                              0xbefe040a});
        if (bypass) ps.insert(ps.end()-4,0x7e08030cu);
        ps.insert(ps.end(),{0x7e1a02ff,0xbf82fff8,bypass ? 0x7e080280u : 0x7e08030cu,
                            0xbf82fff8,0xbf810000,0xbf9f0000});
    }
    if (split) {
        // PARAM3 owns X=0 and PARAM4 owns Y=1. Both also export the
        // wrong value into the other's column. Read X as blue and Y
        // as alpha, so either a missing or an overwritten lane fails.
        vs.erase(vs.end()-3,vs.end());
        vs.insert(vs.end(),{0xf800023f,0x0a0a0a0a,0xf800024f,0x0b0b0b0b,0xbf810000});
        ps.insert(ps.end()-3,{0xc81a1802,0xc81e1d02});
    }
    const auto& words=vertex ? vs : ps;
    const UINT bytes=static_cast<UINT>(words.size()*sizeof(UINT));
    std::vector<UINT> raw((16+code+bytes)/4);
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=code+bytes;
    auto* p=raw.data()+4;
    p[0]=6;
    std::fill(p+2,p+26,0xdeadbeefu);
    const UINT slot=vertex ? 10 : 12;
    p[slot]=record; p[slot+1]=0;
    auto* r=p+record/4;
    r[0]=code; r[2]=bytes; r[20]=12;
    auto* io=r+21;
    if (vertex) {
        const uint8_t entries[]{6,1,2,1,0,3, uint8_t(cull ? 8 : 7),3,1,0,0,0, 6,4,3,0,0,0};
        std::memcpy(io+0xc8/4,entries,sizeof(entries));
        io[0x188/4]=split ? 4 : 3;
        if (split) {
            const uint8_t second[]{6,4,4,0,0,0};
            std::memcpy(reinterpret_cast<uint8_t*>(io)+0xc8+sizeof(entries),second,sizeof(second));
        }
        io[0x1a0/4]=cull ? 0x400100 : mode==PackedCase::BadClipMask ? 0x400003 : 0x400001;
    } else {
        r[5]=8u<<16;
        if (mode==PackedCase::SelectWord32 ||
            (mode>=PackedCase::CounterFirst32 && mode<=PackedCase::CmpArmWrong32)) r[5]|=32;
        const uint8_t entry[]{6,1,3,5,0,2,0,0x1a};
        std::memcpy(io+0x24/4,entry,sizeof(entry));
        io[0x124/4]=1; io[0x134/4]=2; io[0x13c/4]=15; io[0x148/4]=2;
        if (split) {
            const uint8_t reads[]{6,4,1,6,0,0,4,1, 6,4,uint8_t(mode==PackedCase::OverlapParam ? 1 : 2),7,0,0,5,1};
            std::memcpy(io+0x2c/4,reads,sizeof(reads));
            io[0x124/4]=3;
        }
        auto* patch=io+0x14c/4;
        for (UINT i=1;i<8;++i) patch[101*i]=UINT_MAX;
        patch[0]=bytes/4-(mode==PackedCase::LiveMode ? 8 : live ? 7 : cold ? 9 : 3);
        if (live || diamond) io[0x138/4]=0x50;
        patch[91]=0xf800180f; patch[92]=0x07060504;
        if (coverage) {
            if (mode!=PackedCase::NullColor) io[0x13c/4]=0;
            if (mode==PackedCase::MissingKill) io[0x138/4]=0x10;
            if (mode==PackedCase::NullDepth) io[0x138/4]|=1;
            patch[91]=0xf8001890;
            patch[92]=0;
        }
    }
    std::memcpy(p+code/4,words.data(),bytes);
    constexpr char names[]="SV_Position\0TEXCOORD\0SV_ClipDistance\0SV_CullDistance";
    constexpr UINT first=8+6*32, length=first+((sizeof(names)+3)&~3u);
    const UINT width=!vertex && mode==PackedCase::WidthMismatch ? 3u : 1u;
    UINT chunk[2+length/4]{
        vertex ? 0x3147534fu : 0x31475349u,length,5,8,
        0,first,0,1,3,0,15,0,
        0,first+12,0,0,6,1,7,0,
        0,first+12,1,0,6,2,width,0,
        0,first+21,0,2,3,3,1,0,
        0,first+12,2,0,3,4,1,0,
        0,first+12,3,0,mode==PackedCase::SplitTypeMismatch ? 3u : 1u,4,2,0
    };
    if (split) chunk[2]=6;
    if (cull && (vertex || mode!=PackedCase::CullAsClip)) {
        chunk[4+3*8+1]=first+37;
        chunk[4+3*8+3]=3;
    }
    // Keep both physical row masks valid. Only cross-stage matching
    // can distinguish the interpolated clip value from TEXCOORD2.
    if (!vertex && mode==PackedCase::SwappedClipRow)
        std::swap(chunk[4+3*8+5],chunk[4+4*8+5]);
    // The PS declares only position and the packed rows. The producer's
    // POS1 still controls clipping even without a PS clip interpolator.
    if (!vertex && (mode==PackedCase::ProducerClip || mode==PackedCase::ProducerClipNegative ||
                    mode==PackedCase::NegativeCull))
        chunk[2]=3;
    std::memcpy(chunk+2+first/4,names,sizeof(names));
    return AttachComputePsv(PackNativeShader(raw,vertex ? 1 : 0),chunk);
}

// EXP_NULL writes no color. An occlusion query observes the surviving
// samples, unlike an unchanged render target which also passes a no-op.
inline bool CheckPackedCoverage(ID3D12Device* device,ID3D12PipelineState* pipeline,ID3D12RootSignature* root)
{
    using Microsoft::WRL::ComPtr;
    ID3D12Pageable* unwrapped=nullptr;
    CommandQueueFixture queue;
    if (!scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(pipeline,unwrapped) || !unwrapped ||
        FAILED(queue.Initialize(device)) ||
        FAILED(queue.BeginRecording(static_cast<ID3D12PipelineState*>(unwrapped)))) return false;
    const D3D12_QUERY_HEAP_DESC query{D3D12_QUERY_HEAP_TYPE_OCCLUSION,1};
    const D3D12_DESCRIPTOR_HEAP_DESC rtvs{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1};
    const auto props=HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto rt=Texture2DDesc(8,8,DXGI_FORMAT_R8G8B8A8_UNORM,1,1,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    ComPtr<ID3D12QueryHeap> queries;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> color, readback;
    if (FAILED(device->CreateQueryHeap(&query,IID_PPV_ARGS(&queries))) ||
        FAILED(device->CreateDescriptorHeap(&rtvs,IID_PPV_ARGS(&heap))) ||
        FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&rt,
            D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&color))) ||
        FAILED(CreateCommittedBuffer(device,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST,
                                     sizeof(UINT64),readback))) return false;
    const auto rtv=heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color.Get(),nullptr,rtv);
    auto* list=queue.List();
    list->SetGraphicsRootSignature(root);
    list->OMSetRenderTargets(1,&rtv,TRUE,nullptr);
    const D3D12_VIEWPORT viewport{0,0,8,8,0,1};
    const D3D12_RECT rect{0,0,8,8};
    list->RSSetViewports(1,&viewport);
    list->RSSetScissorRects(1,&rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->BeginQuery(queries.Get(),D3D12_QUERY_TYPE_OCCLUSION,0);
    list->DrawInstanced(3,1,0,0);
    list->EndQuery(queries.Get(),D3D12_QUERY_TYPE_OCCLUSION,0);
    list->ResolveQueryData(queries.Get(),D3D12_QUERY_TYPE_OCCLUSION,0,1,readback.Get(),0);
    void* mapped=nullptr;
    if (FAILED(queue.SubmitAndWait()) || FAILED(readback->Map(0,nullptr,&mapped))) return false;
    const UINT64 samples=*static_cast<const UINT64*>(mapped);
    const D3D12_RANGE none{};
    readback->Unmap(0,&none);
    return samples==3*8; // red <= .25 in exactly the three leftmost columns
}

inline bool CheckPackedVaryings(void* device,auto create,ID3D12RootSignature* root,
                                 std::array<unsigned char,0x2b0> bytes)
{
    // Two VM results arrive at the first selected loop header. A
    // partial wait retires only the older one, even before any replay.
    // Exercise the same write path used by V_MOV without creating a
    // descriptor table for this interpolation-only fixture.
    const auto canWrite=[](UINT remaining,UINT dst) {
        const UINT words[]{0x81028102,0xbf098202,0xbf84fffd};
        native_shader::Program program{};
        program.code={reinterpret_cast<const uint8_t*>(words),sizeof(words)};
        compute_detail::ImageProgram resources{};
        compute_detail::rdna::Emitter emitter{program,resources};
        emitter.graphicsStage=emitter.pixelShader=emitter.masked=true;
        emitter.waveSize=32;
        emitter.state.pendingBuffer[12]=2;
        emitter.state.pendingBuffer[13]=1;
        native_shader::PixelFlow flow;
        flow.latches.emplace(0,2);
        if (!flow.Begin(emitter,true,3)) return false;
        emitter.state.WaitCounters(0xbf8c3f70u|remaining);
        emitter.Put(dst,"0u");
        return emitter.valid;
    };
    if (!canWrite(1,12) || canWrite(1,13) || !canWrite(0,13) || !canWrite(1,14)) {
        std::fputs("FAIL: selected pixel loop preheader VM write ages\n",stderr);
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> desktop;
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 caps{};
    if (FAILED(root->GetDevice(IID_PPV_ARGS(&desktop))) ||
        FAILED(desktop->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3,&caps,sizeof(caps)))) return false;
    if (!caps.BarycentricsSupported) {
        std::puts("SKIP: packed interpolation requires SV_Barycentrics");
        return true;
    }
    using Case=PackedCase;
    bool allPassed=true;
    for (auto mode:{Case::Gradient,Case::PixelSpill,Case::PixelSpillMissing,Case::PixelSpillClobbered,
                   Case::ModeAgree,Case::ModeDisagree,Case::Clipped,Case::WidthMismatch,Case::ReadPadding,
                   Case::BadClipMask,Case::SwappedClipRow,Case::BadMode,Case::OtherHalfOp,
                   Case::LiveMode,Case::ConditionalMode,Case::Coverage,Case::MissingKill,
                   Case::NullColor,Case::NullDepth,Case::Complement,Case::MissingComplement,
                   Case::EscapedScalar,Case::DirectArm,Case::BadRestore,
                   Case::LocalMask,Case::CrossedJoin,Case::InnerRestore,Case::ProducerClip,Case::ProducerClipNegative,
                   Case::MixedCull,Case::NegativeCull,Case::CullAsClip,
                   Case::SplitParam,Case::OverlapParam,Case::SplitTypeMismatch,
                   Case::NestedKill,Case::NestedBypass,Case::BadNestedRestore,Case::BadNestedExit,
                   Case::DelayedVote,Case::DelayedInverseVote,Case::ReplacedVote,
                   Case::SurvivingVote,Case::SurvivingEmpty,Case::SurvivingOutside,
                   Case::SavedVote,Case::SavedVoteOverwrite,Case::SavedVoteBypass,
                   Case::ConditionalKill,Case::LostCoverage,Case::LiveParent,Case::StaleParent,
                   Case::KillAgain,Case::KillBypass,Case::KillWrongSave,Case::KillWrongExit,
                   Case::SharedTail,Case::SharedForward,Case::SharedUndefined,Case::SharedLiteral,
                   Case::RestoreFirst,Case::RestoreSecond,Case::RestoreMissing,
                   Case::QuadVote,Case::QuadRemove,Case::QuadVarying,Case::QuadClobber,Case::NarrowBypass,Case::DifferentBypass,
                   Case::NarrowComplement,Case::PartialComplement,Case::CrossingTaken,Case::CrossingFallthrough,Case::CrossingMissing,
                   Case::SelectedSkip,Case::SelectedRun,
                   Case::SelectedMissing,Case::SelectedVarying,
                   Case::MaskCopy,Case::MaskCopyZero,Case::MaskCopyOdd,Case::MaskCopyEscape,
                   Case::SccSkip,Case::SccRun,Case::SccMissing,Case::SccEscaped,
                   Case::SelectWord32,Case::SelectWord64,Case::SelectWordMissing,
                   Case::SelectWordSave,Case::SelectWordEscape,
                   Case::SelectLaneVarying,Case::SelectLaneEscape,
                   Case::DiamondFirst,Case::DiamondSecond,Case::DiamondMissing,Case::DiamondNullMask,Case::DiamondColor,
                   Case::ScalarPair,Case::ScalarPairOdd,Case::ScalarPairMissing,
                   Case::InnerFirst,Case::InnerSecond,Case::InnerStale,Case::InnerCrossed,
                   Case::Remainder,Case::RemainderMissing,Case::DeepSelection,Case::DeepMissing,Case::DeepStale,
                   Case::DirectSave,Case::DirectSaveMissing,Case::VoteSave,Case::VoteOutside,
                   Case::ScheduledBypass,Case::ScheduledWrong,Case::InnerNarrow,Case::InnerNarrowMissing,
                   Case::VoteCmp,Case::VoteCmpOutside,Case::VotePartition,Case::VotePartitionStale,
                   Case::SelectedMode,Case::EscapedMode,Case::ResetMode,Case::ParentVote,Case::ParentVarying,
                   Case::InlineVote,Case::EscapedInlineVote,
                   Case::UniformPack,Case::VaryingPack,Case::GuardLoad,Case::GuardBypass,Case::GuardUnknown,Case::GuardEscape,
                   Case::GuardShared,Case::GuardFallthrough,Case::GuardMissing,
                   Case::GuardLane,Case::GuardLaneBypass,Case::GuardLaneEscape,Case::GuardLaneVarying,
                   Case::ColdTaken,Case::ColdBypass,Case::ColdSecondEntry,Case::ColdLiteral,
                   Case::ArmPartition,Case::ArmPartitionStale,Case::ArmParent,Case::ArmWrongParent,
                   Case::RotatedLoop,Case::RotatedLiteral,Case::LoopHeader,Case::LoopSwizzle,
                   Case::LoopMissingWait,Case::LoopWrongSave,Case::LoopSecondEntry,
                   Case::SharedElseFirst,Case::SharedElseSecond,
                   Case::SharedElseMissing,Case::RetiredCoverage,Case::RetiredRestore,Case::RetiredNullMask,
                   Case::ReacquireCoverage,Case::ReacquireMove,Case::ReacquirePartial,Case::ReacquireWrong,
                   Case::RetiredArm,Case::RetiredArmBypass,Case::RetiredArmWrong,Case::RetiredArmClobber,
                   Case::RetiredArmMask,Case::RetiredInline,Case::RetiredInlineWrong,Case::RetiredInlineClobber,
                   Case::RetiredLocal,Case::RetiredLocalSave,Case::RetiredLocalBypass,
                   Case::RetiredLocalWrong,Case::RetiredLocalClobber,Case::RetiredLocalEscape,
                   Case::ArmSharedExit,Case::ArmSharedWrong,
                   Case::LiveLoop,Case::LiveLoopSplit,Case::LiveLoopLocal,Case::LiveLoopVote,Case::LiveLoopWrongSave,
                   Case::LiveHalf,Case::LiveHalfVarying,Case::LiveHalfKeep,
                   Case::InlineNarrow,Case::InlineNarrowArm,Case::InlineNarrowWrongSave,Case::InlineNarrowMissing,
                   Case::InlineNarrowGuard,Case::InlineNarrowClobber,
                   Case::ExitFirst,Case::ExitSecond,
                   Case::ExitLatch,Case::ExitUndefined,Case::ExitLiteral,
                   Case::DrainLoop,Case::DrainWrongMask,Case::DrainEscape,Case::DrainStalled,Case::RepeatStalled,
                   Case::NestedDrain,Case::NestedDrainBypass,Case::NestedDrainClobber,
                   Case::NestedDrainParent,Case::NestedDrainEscape,
                   Case::CountedDrain,Case::CountedFirstExit,Case::CountedStalled,Case::CountedBound,Case::CountedEscape,
                   Case::CountedVote,Case::CountedSkipIncrement,
                   Case::TailEnter,Case::TailSkip,Case::TailSibling,Case::TailUndefined,
                   Case::TailWaitFirst,Case::TailWaitSecond,Case::TailWaitMissing,Case::TailWaitBypass,
                   Case::InverseVoteTaken,Case::InverseVoteFallthrough,Case::InverseVoteLocal,
                   Case::CounterFirst32,Case::CounterStalled32,Case::CounterClobbered32,Case::CounterUnbounded32,
                   Case::NestedFirst32,Case::NestedFirstAlias32,Case::NestedFirstWqm32,Case::DrainBits32,Case::DrainBitsWrong32,
                   Case::DrainLimit32,Case::DrainStrict32,
                   Case::VoteLoop32,Case::VoteLoopStall32,Case::VoteLoopAlias32,Case::SnapshotGt32,Case::SnapshotMin32,Case::SnapshotMax32,
                   Case::SnapshotBits32,Case::SnapshotZero32,Case::SnapshotClobber32,Case::SnapshotRestore32,
                   Case::GuardedLimit32,Case::MissingGuard32,Case::ClobberedLimit32,
                   Case::BallotNz32,Case::BallotZ32,Case::BallotEmpty32,Case::BallotOutside32,
                   Case::BallotNz64,Case::BallotZ64,Case::BallotEmpty64,Case::BallotOutside64,
                   Case::NestedFirst64,Case::NestedFirstHighAlias64,
                   Case::ReducePair64,Case::ReduceHalf64,Case::ReduceTransient64,Case::ReduceSaveAlias64,
                   Case::FirstBit32,Case::StaleFirstBit32,
                   Case::FirstBit64,Case::FirstBitAlias64,Case::FirstBitReplaced64,Case::FirstBitWrongWidth64,
                   Case::CoveredBallot32,Case::CoveredElse32,Case::CoveredElseGap32,
                   Case::CmpArm32,Case::CmpArmEscape32,Case::CmpArmWrong32,Case::CmpArm64,
                   Case::CmpArmParent64,Case::CmpArmOuter64,
                   Case::SpillExec64,Case::SpillWrongHalf64,Case::PartitionWait,Case::PartitionBadExit,
                   Case::DiamondVoteFirst,Case::DiamondVoteSecond,
                   Case::DiamondVoteVarying,Case::DiamondVoteOther}) {
        const auto vs=PackedVaryingShader(true,mode), ps=PackedVaryingShader(false,mode);
        if (vs.empty() || ps.empty()) return false;
        const D3D12_SHADER_BYTECODE vertex{vs.data(),vs.size()}, pixel{ps.data(),ps.size()};
        std::memcpy(bytes.data()+0x18,&vertex,sizeof(vertex));
        std::memcpy(bytes.data()+0x30,&pixel,sizeof(pixel));
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(),bytes.data()};
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr=create(device,&stream,IID_PPV_ARGS(&pipeline));
        const bool kill=mode==Case::LiveMode || mode==Case::LiveParent || mode==Case::NestedKill ||
                        mode==Case::KillAgain || mode==Case::KillBypass ||
                        mode==Case::DiamondFirst || mode==Case::DiamondSecond || mode==Case::DeepSelection ||
                        mode==Case::ConditionalKill || mode==Case::QuadVote ||
                        mode==Case::DelayedVote || mode==Case::DelayedInverseVote || mode==Case::SavedVote ||
                        mode==Case::SurvivingVote || mode==Case::SurvivingEmpty ||
                        mode==Case::ReacquireCoverage || mode==Case::ReacquireMove ||
                        mode==Case::RetiredArm || mode==Case::RetiredArmBypass || mode==Case::RetiredArmMask ||
                        mode==Case::RetiredLocal || mode==Case::RetiredLocalSave || mode==Case::RetiredLocalBypass ||
                        mode==Case::RetiredInline || mode==Case::RetiredCoverage ||
                        mode==Case::LiveLoop || mode==Case::LiveLoopLocal || mode==Case::LiveLoopVote ||
                        mode==Case::LiveHalf ||
                        ((mode==Case::LiveHalfVarying || mode==Case::LiveHalfKeep) &&
                         native_shader::SupportsPixelHelperWaves(desktop.Get()));
        const bool valid=mode==Case::Gradient || mode==Case::PixelSpill || mode==Case::ModeAgree ||
                         mode==Case::ExitFirst || mode==Case::ExitSecond || mode==Case::ExitLatch ||
                         mode==Case::InverseVoteTaken || mode==Case::InverseVoteFallthrough ||
                         mode==Case::TailWaitFirst || mode==Case::TailWaitSecond ||
                         mode==Case::InlineNarrow || mode==Case::InlineNarrowArm ||
                         mode==Case::InlineNarrowGuard || mode==Case::ArmSharedExit ||
                         mode==Case::NestedDrain || mode==Case::NestedDrainBypass ||
                         mode==Case::CountedDrain || mode==Case::CountedFirstExit || mode==Case::CountedVote ||
                         mode==Case::DrainLoop || mode==Case::DrainLimit32 || mode==Case::TailEnter ||
                         mode==Case::TailSkip || mode==Case::TailSibling ||
                         mode==Case::Clipped || mode==Case::InlineVote || kill ||
                         mode==Case::SharedElseFirst || mode==Case::SharedElseSecond ||
                         mode==Case::UniformPack || mode==Case::GuardLoad || mode==Case::GuardBypass ||
                         mode==Case::GuardLane || mode==Case::GuardLaneBypass ||
                         mode==Case::GuardShared || mode==Case::GuardFallthrough ||
                         mode==Case::ColdTaken || mode==Case::ColdBypass || mode==Case::ArmPartition || mode==Case::ArmParent ||
                         mode==Case::LoopHeader || mode==Case::LoopSwizzle || mode==Case::RotatedLoop ||
                         mode==Case::SelectedMode || mode==Case::ResetMode || mode==Case::ParentVote ||
                         mode==Case::Coverage || mode==Case::Complement || mode==Case::DirectArm ||
                         mode==Case::LocalMask || mode==Case::ProducerClip || mode==Case::ProducerClipNegative ||
                         mode==Case::MixedCull || mode==Case::NegativeCull ||
                         mode==Case::SplitParam ||
                         mode==Case::NestedBypass || mode==Case::SharedTail || mode==Case::SharedForward ||
                         mode==Case::RestoreFirst || mode==Case::RestoreSecond ||
                         mode==Case::QuadRemove || mode==Case::NarrowBypass || mode==Case::NarrowComplement ||
                         mode==Case::CrossingTaken || mode==Case::CrossingFallthrough ||
                         mode==Case::SelectedSkip || mode==Case::SelectedRun || mode==Case::ScalarPair ||
                         mode==Case::MaskCopy || mode==Case::MaskCopyZero ||
                         mode==Case::SccSkip || mode==Case::SccRun ||
                         mode==Case::SelectWord32 || mode==Case::SelectWord64 || mode==Case::CounterFirst32 ||
                         mode==Case::NestedFirst32 || mode==Case::PartitionWait || mode==Case::DrainBits32 ||
                         mode==Case::NestedFirst64 || mode==Case::ReducePair64 || mode==Case::SelectLaneVarying ||
                         mode==Case::SelectedVarying || mode==Case::ParentVarying ||
                         mode==Case::DiamondVoteVarying || mode==Case::DiamondVoteOther ||
                         mode==Case::DiamondVoteFirst || mode==Case::DiamondVoteSecond ||
                         mode==Case::CoveredBallot32 || mode==Case::CoveredElse32 || mode==Case::SpillExec64 ||
                         ((mode==Case::NestedFirstWqm32 || mode==Case::BallotNz32 || mode==Case::FirstBit32 ||
                           mode==Case::BallotNz64 || mode==Case::BallotZ64 || mode==Case::BallotEmpty64 ||
                           mode==Case::QuadVarying || mode==Case::GuardLaneVarying ||
                           mode==Case::FirstBit64 || mode==Case::FirstBitAlias64 ||
                           mode==Case::BallotZ32 || mode==Case::BallotEmpty32) &&
                          native_shader::SupportsPixelHelperWaves(desktop.Get())) ||
                         mode==Case::VoteLoop32 || mode==Case::SnapshotGt32 || mode==Case::SnapshotMin32 ||
                         mode==Case::SnapshotBits32 || mode==Case::SnapshotZero32 ||
                         mode==Case::GuardedLimit32 ||
                         mode==Case::CmpArm32 || mode==Case::CmpArm64 || mode==Case::CmpArmParent64 ||
                         mode==Case::InnerFirst || mode==Case::InnerSecond || mode==Case::Remainder ||
                         mode==Case::DirectSave || mode==Case::VoteSave || mode==Case::ScheduledBypass ||
                         mode==Case::InnerNarrow || mode==Case::VoteCmp || mode==Case::VotePartition;
        if (valid ? (FAILED(hr) || !pipeline || !(mode==Case::Coverage ?
                     CheckPackedCoverage(desktop.Get(),pipeline.Get(),root) :
                     CheckNativeColor(pipeline.Get(),root,mode==Case::Clipped || mode==Case::ProducerClipNegative ||
                         mode==Case::NegativeCull ||
                         mode==Case::QuadRemove || mode==Case::QuadVarying ?
                         0xffff0000u : 0u,
                         mode==Case::KillAgain ? NativeLinkCase::SecondDiscard64 :
                         kill ? NativeLinkCase::Discard64 : NativeLinkCase::Single))) :
                    (hr!=DXGI_ERROR_UNSUPPORTED || pipeline)) {
            std::fprintf(stderr,"FAIL: packed signature case %u hr=0x%08lX\n",UINT(mode),hr);
            allPassed=false;
        }
    }
    if (!allPassed) return false;
    std::puts("PASS: packed half interpolation, RTZ/RNE, 8x8 gradient, 24 live EXP_NULL samples, independent POS1 clip and invalid signatures");
    return true;
}

} // namespace pc_compat::test_fixtures
