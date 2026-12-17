#pragma once

#include "native_graphics_flow.h"
#include "native_graphics_wave.h"

#include <array>
#include <bitset>
#include <map>

namespace pc_compat::native_shader {

// Follow the identity of a loop-carried bit set through scalar copies
// and a uniform VGPR snapshot. The bit selected by FF1 is present in a
// nonzero input. XOR removes it, and comparing the old word with the
// one-hot bit tests exactly whether the new word is zero. For zero,
// FF1 returns -1 and the masked shift creates bit 31 for one extra trip.
static bool SelectedProgress(const compute_detail::rdna::Emitter& e,const PixelFlow& flow,size_t edge)
{
    enum class Value { Unknown, Input, Index, Bit, Cleared, Next, Bounded };
    struct Word { Value kind=Value::Unknown; UINT source=0; };
    std::array<Word,106> words{};
    for (UINT i=0;i<words.size();++i) words[i]={Value::Input,i};
    const auto read=[&](UINT i) { return i<words.size() ? words[i] : Word{}; };
    // Keep bounds tied to reaching definitions, including through a
    // selected VGPR snapshot. A guarded write kills the fact as usual.
    const auto bounded=[&](UINT src) {
        if (src<words.size()) {
            const auto word=read(src);
            if (word.kind==Value::Bounded) return true;
            if (word.kind!=Value::Input) return false;
            src=word.source;
            if (e.state.s[src]==compute_detail::rdna::Unsigned16) return true;
            if (e.state.s[src]==compute_detail::rdna::BoundedOffset)
                return e.state.literals[src]<=65535;
        } else if (src<128 || src>192) return false;
        UINT limit=0;
        return e.state.Constant(src,0,limit) && limit<=65535;
    };
    const auto bitOf=[](Word x,Word bit) {
        return x.kind==Value::Input && bit.kind==Value::Bit && x.source==bit.source;
    };
    // A Wave32 VCCZ equality loop visits every DWORD exactly once
    // before repeating. Its nonempty, restored EXEC must retain at
    // least one fixed target. Conservatively protect every target lane.
    UINT latch=0,compare=0;
    if (edge<=e.pc || !compute_detail::ReadPod(e.code,edge*4,latch) ||
        !compute_detail::ReadPod(e.code,(edge-1)*4,compare)) return false;
    const bool vote=latch>>16==0xbf86;
    const bool strict=!vote && compare>>16==0xbf08;
    const bool signedGe=latch>>16==0xbf84 && compare>>16==0xbf03;
    if (signedGe) {
        // After the first latch the counter loses its constant tag.
        // Recheck the dominating preheader on every pass. An incoming
        // branch or a later write can invalidate the initialization.
        if (!flow.Selected() || std::count(flow.destinations.begin(),flow.destinations.end(),e.pc)!=1)
            return false;
        bool boundedInitial=false;
        const UINT reg=compare&255;
        for (size_t pc=flow.arms.back().selectedStart;pc<e.pc;) {
            UINT w[5]{};
            const auto count=(std::min)(e.pc-pc,std::size(w));
            std::memcpy(w,e.code.data()+pc*4,count*4);
            const auto n=compute_detail::InstructionLength({w,count},0);
            if (!n || n>count) return false;
            if (std::find(flow.destinations.begin(),flow.destinations.end(),pc)!=flow.destinations.end())
                boundedInitial=false;
            compute_detail::ComputeSchedule::ScalarOperands({w,n},0,e.waveSize,
                [&](UINT dst,UINT width){if (dst<=reg && reg<dst+width) boundedInitial=false;},[](UINT){});
            UINT initial=0;
            if ((w[0]&0xffffff00u)==(0xbe800300u|(reg<<16)))
                boundedInitial=native_shader::InlineBits(w[0]&255,initial) && initial<=65535;
            pc+=n;
        }
        if (!boundedInitial) return false;
    }
    // The DWORD bit-set proof is independent of a Wave64 ballot.
    // A scalar obtained from a reduction or READFIRSTLANE need not
    // agree across two physical waves. Keep the VCCZ proof Wave32 only.
    if (e.waveSize==64 && (vote || compare>>16!=0xbf06)) return false;
    const UINT counter=compare&511,limit=(compare>>9)&255;
    if (vote && ((compare&0xfffe0000u)!=0x7d840000u || counter>=106)) return false;
    const auto aliases=[&](UINT dst,UINT width) {
        return vote && dst<=limit && limit<dst+width;
    };
    size_t guard=0, guardStart=0;
    UINT vector=UINT_MAX;
    Word copy;
    for (size_t pc=e.pc;pc<edge;) {
        UINT encoded[5]{};
        const auto count=(std::min)(edge-pc,std::size(encoded));
        std::memcpy(encoded,e.code.data()+pc*4,count*4);
        const auto n=compute_detail::InstructionLength({encoded,count},0);
        if (!n || n>count) return false;
        const UINT op=encoded[0], head=op>>16, family=op>>26, tag=op>>23;
        const bool unconditional=pc>=guard;
        pc+=n;
        // Use the scheduler's write ranges for explicit predicates,
        // carries and mask operations. Both words of a Wave64 result
        // kill earlier numeric facts, even in a bypassable child arm.
        const auto forgetWrites=[&] {
            compute_detail::ComputeSchedule::ScalarOperands({encoded,n},0,e.waveSize,
                [&](UINT dst,UINT width) {
                    for (UINT i=dst;i<dst+width && i<words.size();++i) words[i]={};
                },[](UINT){});
        };
        if (vote && pc==edge)
            return unconditional && n==1 && words[counter].kind==Value::Next &&
                   words[counter].source==counter;
        if (head==0xbf80 || head==0xbf8c) continue;
        if (tag==0x17f) {
            if (head!=0xbf82 && (head<0xbf84 || head>0xbf88)) return false;
            const size_t target=pc+static_cast<int16_t>(op);
            // Guarded writes can kill a reaching definition, never
            // establish one. Nested back edges must remain inside the
            // guarded interval and receive their own termination proof.
            if (target>edge || (target<pc && (unconditional || target<guardStart))) return false;
            if (unconditional) guardStart=pc;
            guard=(std::max)(guard,target);
            vector=UINT_MAX;
            continue;
        }
        if (family==0x3d) {
            const UINT dst=(op>>6)&127, width=1u<<((op>>18)&7);
            if (dst+width>words.size()) return false;
            std::fill_n(words.begin()+dst,width,Word{});
            continue;
        }
        if (family==0x33 || family==0x38 || family==0x3a || family==0x3c) {
            if (aliases(family==0x33 ? op&255 : (encoded[1]>>8)&255,
                        family==0x33 ? 2 : 5)) return false;
            vector=UINT_MAX;
            continue;
        }
        if (!(op>>31) || family==0x35) {
            const bool ext=family==0x35;
            const UINT kind=ext ? (op>>16)&1023 : op>>25==62 ? (op>>17)&255 :
                            op>>25==63 ? 384+((op>>9)&255) : 256+(op>>25);
            const UINT dst=ext ? op&255 : (op>>17)&255;
            // Lane reads write an SGPR, never the same-numbered VGPR.
            // SWAP has a second vector result and relative moves can
            // select a different destination, so neither proves a
            // fixed vote target from its encoded destination alone.
            if (vote && (kind==0x1e5 || compute_detail::RelativeVector(op))) return false;
            if (kind==0x182 || kind==0x360) {
                if (dst>=words.size()) return false;
                words[dst]=unconditional && !ext && kind==0x182 && vector<256 &&
                           (op&511)==256+vector ? copy : Word{};
            } else {
                if (kind>=256 && aliases(dst,2)) return false;
                forgetWrites();
            }
            // The ordinary VGPR and READFIRSTLANE decoders also check
            // EXEC, source validity and agreement on the selected set.
            vector=unconditional && !ext && kind==0x181 && (op&511)<106 ? dst : UINT_MAX;
            if (vector<256) copy=read(op&511);
            continue;
        }
        if (op>>30!=2) return false;
        const UINT a=op&255,b=(op>>8)&255,dst=(op>>16)&127;
        const Word left=read(a),right=read(b);
        if (tag==0x17e) {
            if (!unconditional || vote) continue;
            if (strict || signedGe) {
                // GT_U32 can only terminate if the upper endpoint is
                // below UINT_MAX. A dynamic, unbounded word cannot prove it.
                // GE_I32 starts nonnegative and reaches any 16-bit
                // upper endpoint before the signed addition can overflow.
                if (pc!=edge) continue;
                return a<106 && left.kind==Value::Next && left.source==a && bounded(b);
            }
            if (pc!=edge || head!=0xbf06 || (!bitOf(left,right) && !bitOf(right,left)))
                return false;
            return words[left.source].kind==Value::Cleared && words[left.source].source==left.source;
        }
        // SOPK comparisons consume their SGPR, only replacing SCC.
        // The closing SOPC or VOPC below must still define the latch.
        if (tag>=0x163 && tag<=0x16e) continue;
        // Saving EXEC does not invalidate a pending VGPR snapshot.
        // Restoring it or narrowing via SAVEEXEC changes the set of
        // lanes that READFIRSTLANE may observe. PixelExecution owns
        // the actual save/restore pairing, including the EXECZ bypass.
        if (e.waveSize==64 && ((tag==0x17d && (b==4 || b==0x24)) ||
            tag==0x10b || (tag>=0x10f && tag<=0x115 && (tag&1)))) {
            if (dst==126 || (tag==0x17d && b==0x24)) vector=UINT_MAX;
            forgetWrites();
            continue;
        }
        if (tag==0x17d) {
            if (b!=3 && b!=7 && b!=0x0b && b!=0x13 && b!=0x3c && b!=0x3d &&
                !((b==0x1b || b==0x1d) && dst<106) &&
                !(e.waveSize==32 && dst<106 &&
                  (b==0x0d || b==0x0f || b==0x11 || b==0x15 || b==0x17))) return false;
            if (b==0x3c || b==0x3d || dst==126) vector=UINT_MAX;
        } else if (tag!=0x100 && tag!=0x102 && tag!=0x103 && tag!=0x107 && tag!=0x109 && tag!=0x10a && tag!=0x10e &&
                   tag!=0x110 && tag!=0x112 && tag!=0x114 && tag!=0x11e &&
                   tag!=0x120 && tag!=0x126 && tag!=0x127 && tag!=0x135 && tag!=0x160 &&
                   tag!=0x16f && tag!=0x170) return false;
        if (dst>=words.size()) {
            if (dst==126) vector=UINT_MAX;
            continue;
        }
        // A guarded SUB, NOT or MUL_HI must kill its destination
        // without invalidating an independent loop-carried bit set.
        Word value;
        if (unconditional) {
            if ((tag==0x100 || tag==0x102) && b==129 && left.kind==Value::Input)
                value={Value::Next,left.source};
            else if ((tag==0x100 || tag==0x102) && a==129 && right.kind==Value::Input)
                value={Value::Next,right.source};
            else if (tag==0x17d && b==3) value=left;
            else if (tag==0x17d && b==0x13 && left.kind==Value::Input)
                value={Value::Index,left.source};
            else if (tag==0x10e && b==159 && left.kind==Value::Index) value=left;
            else if (tag==0x10e && a==159 && right.kind==Value::Index) value=right;
            else if (tag==0x11e && a==129 && right.kind==Value::Index) value={Value::Bit,right.source};
            else if (tag==0x112 && left.source==dst && (bitOf(left,right) || bitOf(right,left)))
                value={Value::Cleared,dst};
            else if (((tag==0x107 || tag==0x10e) && (bounded(a) || bounded(b))) ||
                     (tag==0x109 && bounded(a) && bounded(b)) ||
                     (tag==0x120 && b>=128 && b<=192 && (b&31)>=16))
                value={Value::Bounded,0};
        }
        words[dst]=value;
    }
    return false;
}

// Bound a loop-invariant limit in the dominating scalar arms. Right
// shifts give an upper bound. On the fallthrough of SCC1 a false
// CMP_EQ can exclude the minimum, and a false CMP_LT_U32 establishes
// an inclusive lower bound directly. Equality latches need the
// initial counter strictly below that range to avoid a full DWORD wrap.
inline bool SelectedLimit(PixelExecution::Emitter& e,const PixelFlow& flow,UINT counter,UINT limit,bool equal)
{
    if (counter>=106 || limit>=106 || counter==limit) return false;
    const auto proves=[&](size_t pc) {
        UINT initial=UINT_MAX, lower=0, upper=UINT_MAX;
        UINT onMiss=0;
        while (pc<e.pc) {
            UINT w[3]{};
            const auto count=(std::min)(e.pc-pc,std::size(w));
            std::memcpy(w,e.code.data()+pc*4,count*4);
            const auto n=compute_detail::InstructionLength({w,count},0);
            if (!n || n>count) return false;
            pc+=n;
            const UINT op=w[0], head=op>>16, tag=op>>23, dst=(op>>16)&127, a=op&255,b=(op>>8)&255;
            if (head==0xbf80 || head==0xbf8c) continue;
            if (head==0xbf85 && onMiss &&
                std::any_of(flow.arms.begin(),flow.arms.end(),[&](const auto& branch) {
                    return !branch.alternate && branch.selectedStart==pc;
                })) {
                lower=(std::max)(lower,onMiss);
                onMiss=0;
                continue;
            }
            if (!(op>>31) || op>>26==0x35) {
                const auto saved=e.pc;
                e.pc=pc-n+1;
                const auto any=[](UINT){return true;};
                const bool valid=GraphicsWaveFlow::UniformAlu(e,op,any,any);
                e.pc=saved;
                if (!valid) return false;
                continue;
            }
            if (op>>26==0x3d) {
                const UINT reg=(op>>6)&127, width=1u<<((op>>18)&7);
                if (reg<=limit && limit<reg+width) { lower=0; upper=UINT_MAX; onMiss=0; }
                if (reg<=counter && counter<reg+width) initial=UINT_MAX;
                continue;
            }
            UINT value=0;
            if (head==0xbf06 || head==0xbf0a) {
                onMiss=0;
                if (head==0xbf0a) {
                    if (a==limit && InlineBits(b,value)) onMiss=value;
                } else if (lower!=UINT_MAX &&
                    ((a==limit && InlineBits(b,value) && value==lower) ||
                     (b==limit && InlineBits(a,value) && value==lower))) onMiss=lower+1;
                continue;
            }
            if (tag==0x17d && b==3) {
                if (dst>=106) return false;
                if (dst==limit) { lower=0; upper=UINT_MAX; onMiss=0; }
                if (dst==counter && !InlineBits(a,initial)) initial=UINT_MAX;
                continue;
            }
            if (tag!=0x100 && tag!=0x102 && tag!=0x110 && tag!=0x120) return false;
            onMiss=0;
            if (dst==counter) initial=UINT_MAX;
            if (dst==limit) {
                lower=0;
                upper=tag==0x120 && InlineBits(b,value) ? UINT_MAX>>(value&31) : UINT_MAX;
            }
        }
        return upper<=65535 && lower<=upper && (!equal || initial<lower);
    };
    for (auto arm=flow.arms.rbegin();arm!=flow.arms.rend();++arm) {
        if (arm->alternate || arm->selectedStart>=e.pc) break;
        if (proves(arm->selectedStart)) return true;
    }
    return false;
}

// Prove progress independently of scheduling. An unsigned induction
// variable, incremented exactly once per trip, reaches even a changing
// limit if that limit has a proven small upper bound. The scalar compare
// must survive to CBRANCH_SCC0. The normal decoder checks every operand,
// descriptor and wait, and PixelFlow meets loop-carried definitions.
inline bool PixelExecution::SelectedCounter(Emitter& e,size_t edge) const
{
    const bool narrow=e.waveSize==32;
    if ((!narrow && e.waveSize!=64) || armPartition!=UINT_MAX ||
        armSaveEnd || e.pixelPaths.empty() ||
        e.pixelPaths.size()>flow.arms.size()) return false;
    // Only selected arms have a per-invocation path flag. A full-EXEC
    // scalar loop may enclose uniform guards around the whole EXECZ
    // interval. None may close before its local restore or interleave
    // with the selected suffix that owns the counter.
    const auto prefix=flow.arms.size()-e.pixelPaths.size();
    if (prefix && (flow.loops.size()<2 || flow.loops[flow.loops.size()-2].masked)) return false;
    for (size_t i=0;i<flow.arms.size();++i) {
        const auto& arm=flow.arms[i];
        if (arm.selected!=(i>=prefix) || (i<prefix && (arm.end<=join || arm.restored ||
            arm.otherRestored || arm.inheritedSave!=UINT_MAX))) return false;
    }
    bool unguardedVM=false;
    for (UINT i=0;i<256;++i) {
        if (e.state.pendingLocal[i]) return false;
        unguardedVM|=e.state.pendingBuffer[i] && !e.pixelLoopPending[i];
    }
    if (beforeSelect!=Scope::Covered && beforeSelect!=Scope::Quad &&
        beforeSelect!=Scope::Surviving && beforeSelect!=Scope::LiveQuad) return false;
    // A bit drain can issue image operations. Replayed VM words are
    // guarded against writes as well as reads until their actual wait.
    // Only the linear body below may carry other preheader VM results.
    if (!unguardedVM && SelectedProgress(e,flow,edge)) return true;
    UINT latch=0;
    if (!compute_detail::ReadPod(e.code,edge*4,latch) || latch>>16!=0xbf84) return false;
    std::bitset<106> written,increment,bounded,cleared;
    // Store source+1 for the index and one-hot bit of an unmodified
    // loop input. XOR with that very bit removes one set bit per pass.
    // For zero FF1 returns ~0u, so the masked shift sets bit 31 and
    // the next pass removes it. A zero exit is finite in either case.
    std::array<UINT,106> first{},oneHot{};
    const auto boundedOperand=[&](UINT src) {
        UINT value=0;
        return src<106 ? bounded[src] : InlineBits(src,value) && value<=65535;
    };
    bool compared=false;
    UINT invariant=UINT_MAX;
    for (size_t pc=e.pc;pc<edge;) {
        UINT words[2]{};
        const size_t count=(std::min)(edge-pc,size_t(2));
        std::memcpy(words,e.code.data()+pc*4,count*4);
        const auto n=compute_detail::InstructionLength({words,count},0);
        if (!n || n>count) return false;
        const UINT op=words[0],a=op&255,b=(op>>8)&255;
        pc+=n;
        if (op>>16==0xbf80 || op>>16==0xbf8c || op==0x7e000000) continue;
        if (!(op>>31) || op>>26==0x35) {
            // Only single-result VALU operations preserve all SGPRs,
            // EXEC and SCC. Use the ordinary operand walk to exclude
            // compares, carry outputs and cross-lane operations.
            const auto savedPc=e.pc;
            e.pc=pc-n+1;
            const auto any=[](UINT){return true;};
            const bool ok=GraphicsWaveFlow::UniformAlu(e,op,any,any);
            e.pc=savedPc;
            if (!ok) return false;
            continue;
        }
        if (op>>16==0xbf09 || op>>16==0xbf06) {
            const bool consumed=(a<106 && cleared[a] && b==128) ||
                                (b<106 && cleared[b] && a==128);
            const bool equal=op>>16==0xbf06;
            const bool counts=a<106 && increment[a];
            invariant=counts && b<106 && !written[b] && SelectedLimit(e,flow,a,b,equal) ? b : UINT_MAX;
            compared=(equal && consumed) || (counts && ((!equal && boundedOperand(b)) || invariant<106));
            continue;
        }
        if (op>>26==0x3d) {
            const UINT kind=(op>>18)&255, dst=(op>>6)&127;
            if (kind!=2 && kind!=3 && (kind<8 || kind>12)) return false;
            const UINT width=1u<<(kind>=8 ? kind-8 : kind);
            if (dst+width>106) return false;
            for (UINT i=dst;i<dst+width;++i) {
                // EXEC masks use aligned pairs on Wave64. Protect the
                // pair even if SMEM overwrites only its high DWORD.
                const UINT pair=narrow ? i : i&~1u;
                if (!CanSave(e,pair) || Mask(e,pair)!=Scope::Unknown ||
                    (compared && (cleared[i] || increment[i] || i==invariant)))
                    return false;
                written.set(i);
                increment.reset(i);
                bounded.reset(i);
                cleared.reset(i);
                first[i]=oneHot[i]=0;
            }
            continue;
        }
        const UINT dst=(op>>16)&127, kind=op>>23;
        // These numeric operations all write a single DWORD on both
        // wave widths. Mask pairs are confined to SelectedProgress.
        const bool ff1=(op&0xff80ff00u)==0xbe801300u;
        if (compared || dst>=106 || (!ff1 && kind!=0x100 && kind!=0x102 && kind!=0x107 && kind!=0x109 && kind!=0x10a &&
            kind!=0x10e && kind!=0x110 && kind!=0x112 && kind!=0x11e && kind!=0x120 &&
            kind!=0x16f)) return false;
        UINT shift=0;
        const UINT index=ff1 && a<106 && !written[a] ? a+1 :
            kind==0x10e && b==159 && a<106 ? first[a] :
            kind==0x10e && a==159 && b<106 ? first[b] : 0;
        cleared.set(dst,kind==0x112 && !written[dst] &&
            ((a==dst && b<106 && oneHot[b]==dst+1) || (b==dst && a<106 && oneHot[a]==dst+1)));
        oneHot[dst]=kind==0x11e && a==129 && b<106 ? first[b] : 0;
        first[dst]=index;
        increment.set(dst,!written[dst] && (kind==0x16f ? (op&65535)==1 :
            (kind==0x100 || kind==0x102) && ((a==dst && b==129) || (b==dst && a==129))));
        // Unsigned MIN needs one bounded input, MAX needs both.
        bounded.set(dst,kind==0x107 ? boundedOperand(a) || boundedOperand(b) :
                        kind==0x109 ? boundedOperand(a) && boundedOperand(b) :
                        kind==0x120 && InlineBits(b,shift) && (shift&31)>=16);
        written.set(dst);
    }
    return compared;
}

// Within a full-EXEC Wave32 or Wave64 interval, each bit denotes one lane of
// CNDMASK's input. Unsigned min, max and OR are all idempotent, so a
// repeated contribution carries no extra weight. The caller owns the
// reaching scalar mask, the input VGPR and the EXEC save/restore.
template<UINT Width>
struct LaneReduction {
    static_assert(Width==32 || Width==64);
    using Bits=std::conditional_t<Width==32,UINT,uint64_t>;
    UINT source=0, predicate=0, dest=UINT_MAX, kind=0;
    std::bitset<256> written;

    bool Seed(UINT op, UINT ext)
    {
        if (written.any()) return false;
        const bool extended=op>>8==0xd50100;
        if (extended ? (ext>>27)!=0 : op>>25!=1) return false;
        const UINT a=(extended ? ext : op)&511;
        const UINT b=extended ? (ext>>9)&511 : 256+((op>>9)&255);
        const UINT mask=extended ? ext>>18 : 106;
        if ((a!=128 && a!=193) || b<256 || mask>106) return false;
        source=b-256;
        predicate=mask;
        allOnes=a==193;
        const UINT dst=extended ? op&255 : (op>>17)&255;
        auto& input=values[dst];
        for (UINT lane=0;lane<Width;++lane) input[lane]=Bits{1}<<lane;
        written.set(dst);
        return true;
    }

    bool Step(UINT op, UINT ext)
    {
        if (finished || written.none()) return false;
        const bool cross=op>>8==0xd77800; // PERMLANEX16 without modifiers
        const bool extended=op>>24==0xd5;
        const UINT tag=extended ? (op>>16)&255 : op>>25;
        const bool move=tag==63 && !extended && ((op>>9)&255)==1;
        const bool binary=!move && !cross;
        if (binary && ((tag!=19 && tag!=20 && tag!=28) ||
            (kind && tag!=kind) || (tag==19)!=allOnes)) return false;
        if (extended && ((op&0xff00) || ext>>18)) return false;
        const UINT dst=extended || cross ? op&255 : (op>>17)&255;
        const UINT a=extended || cross ? ext&511 : op&511;
        const UINT b=extended ? (ext>>9)&511 : 256+((op>>9)&255);
        const bool dpp=!extended && !cross && (a==233 || a==234 || a==250);
        // A READLANE can move one half's aggregate through an SGPR
        // before the final operation unites both halves of a Wave64.
        const bool broadcast=Width==64 && binary && a==scalar && a<106;
        if ((!dpp && a<256 && !broadcast) || (binary && b<256)) return false;
        const auto left=values.find(dpp ? ext&255 : a-256);
        const auto right=binary ? values.find(b-256) : values.end();
        if ((!broadcast && left==values.end()) || (binary && right==values.end())) return false;
        UINT lo=0, hi=0;
        if (cross && (ext>>27 || !InlineBits((ext>>9)&511,lo) ||
                     !InlineBits((ext>>18)&511,hi))) return false;

        // Snapshot both sources before publishing any destination lane.
        // A masked write retains a real earlier definition of that lane.
        const auto previous=values.find(dst);
        Lanes result;
        for (UINT lane=0;lane<Width;++lane) {
            UINT pick=lane;
            bool write=true, zero=false;
            if (cross) {
                const UINT selectors=(lane&8) ? hi : lo;
                pick=((lane^16)&48)|((selectors>>(4*(lane&7)))&15);
            } else if (dpp && a==250) {
                if (!Row(ext,lane,pick,write,zero)) return false;
            } else if (dpp) {
                // Fetch-inactive has no effect in a full-EXEC section.
                pick=(lane&56)|((ext>>(8+3*(lane&7)))&7);
            }
            if (!write) {
                if (previous==values.end()) return false;
                result[lane]=previous->second[lane];
                continue;
            }
            // Bound-control zero contributes no bits to OR or MAX.
            // It cannot stand in for the all-ones identity of MIN.
            if (zero && allOnes) return false;
            result[lane]=broadcast ? bits : zero ? 0u : left->second[pick];
            if (binary) result[lane]|=right->second[lane];
        }
        values.insert_or_assign(dst,result);
        written.set(dst);
        if (binary) kind=tag;
        return true;
    }

    bool Read(UINT op, UINT ext, bool transient=false)
    {
        UINT lane=0;
        if (finished || !kind || op>>8!=0xd76000 || (op&255)>=106 ||
            ext>>18 || (ext&511)<256 || !InlineBits((ext>>9)&511,lane) || lane>=Width)
            return false;
        const auto it=values.find(ext&255);
        if (it==values.end()) return false;
        const UINT target=op&255;
        // Pixel lowering explicitly retires an intermediate READLANE.
        // Only the complete result may use a different destination.
        if (scalar!=UINT_MAX && scalar!=target &&
            (!transient || it->second[lane]!=~Bits{0})) return false;
        scalar=target;
        bits=it->second[lane];
        finished=bits==~Bits{0};
        if (finished) dest=target;
        return finished || Width==64;
    }

private:
    UINT scalar=UINT_MAX;
    Bits bits=0;
    using Lanes=std::array<Bits,Width>;
    std::map<UINT,Lanes> values;
    bool allOnes=false, finished=false;

    static bool Row(UINT ext, UINT lane, UINT& pick, bool& write, bool& zero)
    {
        // DPP16 permutes SRC0 only. Bit 17 is reserved, and no ABS or
        // NEG is valid for the integer reductions handled here.
        if (ext&0x00f20000u) return false;
        write=((ext>>(28+(lane>>4)))&1) && ((ext>>(24+((lane>>2)&3)))&1);
        const UINT ctrl=(ext>>8)&511, n=ctrl&15, pos=lane&15;
        bool inside=true;
        if (ctrl<=0xff) pick=(lane&60)|((ctrl>>(2*(lane&3)))&3);
        else if (n && ctrl>=0x101 && ctrl<=0x12f) {
            if (ctrl<0x110) inside=pos+n<16;
            else if (ctrl<0x120) inside=pos>=n;
            pick=(lane&48)|((ctrl<0x110 ? pos+n : pos-n)&15);
        } else if (ctrl==0x140 || ctrl==0x141) pick=lane^(ctrl==0x140 ? 15u : 7u);
        else if ((ctrl&0x1f0)==0x150) pick=(lane&48)|n;
        else if ((ctrl&0x1f0)==0x160) pick=lane^n;
        else return false;
        if (!inside) {
            zero=(ext&0x80000)!=0;
            write=write && zero;
        }
        return true;
    }
};

// Pixel shaders cannot request WaveSize. Partition wide host waves by
// the guest width and reduce on every participating invocation. WQM
// includes helpers, which QuadRead can see and WaveActive cannot. Fold
// each quad before the wave op, then broadcast back from non-helpers.
enum class PixelCollective { Minimum, Maximum, BitOr, First };

inline void EmitPixelCollective(PixelExecution::Emitter& e,PixelExecution& ps,PixelCollective kind,bool quad,
                                UINT source,UINT dest,const std::string& predicate)
{
    const bool minimum=kind==PixelCollective::Minimum,maximum=kind==PixelCollective::Maximum;
    const bool first=kind==PixelCollective::First;
    // A partial WQM quad inside an actual host branch cannot read its
    // missing corners. SM 6.7 includes the participating helper lanes
    // directly. This flag applies to the whole shader, so covered votes
    // in the same program must explicitly exclude rasterizer helpers.
    const bool foldQuad=quad && !ps.flow.Open();
    if (quad) ps.profile=(std::max)(ps.profile,foldQuad ? PixelProfile::Helpers : PixelProfile::HelperWaves);
    else ps.coveredCollective=true;
    const auto eligible=quad ? predicate : "rasterLane&&("+predicate+")";
    const std::string identity=minimum ? "0xffffffffu" : "0u";
    const std::string operation=minimum ? "WaveActiveMin" : maximum ? "WaveActiveMax" : "WaveActiveBitOr";
    const auto fold=[&](const std::string& value) {
        for (const auto axis:{"X","Y"}) {
            const auto other="QuadReadAcross"+std::string(axis)+"("+value+")";
            e.body+=value+"="+(!minimum && !maximum ? value+"|"+other :
                (minimum ? "min(" : "max(")+value+","+other+")")+";\n";
        }
    };
    e.body+="{uint contribution="+eligible+"?"+e.V(source)+":"+identity+";\n";
    if (first) {
        // Keep the lane number and the word together. A quad with no
        // active pixels contributes no candidate. Each covered corner
        // represents the same candidate when voting for the whole wave.
        e.body+="uint candidate="+eligible+"?WaveGetLaneIndex():0xffffffffu;\n";
        if (foldQuad) for (const auto axis:{"X","Y"}) {
            e.body+="{uint2 peer=QuadReadAcross"+std::string(axis)+"(uint2(candidate,contribution));"
                    "if(peer.x<candidate){candidate=peer.x;contribution=peer.y;}}\n";
        }
    } else if (foldQuad) fold("contribution");
    if (e.waveSize==64)
        e.body+="uint part=WaveGetLaneIndex()>>6u;uint total="+identity+";\n"
                "[unroll]for(uint i=0u;i<2u;i++){if(i*64u<WaveGetLaneCount()){";
    else
        e.body+="uint part=WaveGetLaneIndex()>>5u;uint total="+identity+";\n"
                "[unroll]for(uint i=0u;i<4u;i++){if(i*32u<WaveGetLaneCount()){";
    if (first)
        e.body+="uint winner=WaveActiveMin(part==i?candidate:0xffffffffu);"
                "uint chunk=WaveActiveBitOr(part==i&&candidate==winner?contribution:0u);";
    else e.body+="uint chunk="+operation+"(part==i?contribution:"+identity+");";
    e.body+="if(part==i)total=chunk;}}\n";
    if (foldQuad) {
        e.body+="total=IsHelperLane()?"+identity+":total;\n";
        fold("total");
    }
    // An EXECZ bypass owns no scalar result. On a full live edge,
    // however, a later helper may consume the same wave-wide SGPR.
    if (!first || ps.scope==PixelExecution::Scope::Selected) e.body+="if(active)";
    e.body+=e.S(dest)+"=total;}\n";
}

// SelectedBranch only admits a scalar condition proven uniform on the
// selected EXEC. Within such an arm WaveActive sees all the contributors
// of each participating guest wave. QuadRead cannot see a helper on a
// different edge. READFIRSTLANE and VCC ballots can include participating
// helpers directly in a selected WQM branch using SM 6.7.
inline bool PixelCollectiveRegion(const PixelExecution::Emitter& e,const PixelExecution& ps,bool quad,bool direct=false)
{
    if (!ps.flow.Open()) return true;
    if ((!direct && (quad || !ps.flow.loops.empty() || ps.repeat)) ||
        ps.armSaveEnd || ps.armPartition!=UINT_MAX || e.pc>ps.join ||
        e.pixelPaths.size()>ps.flow.arms.size()) return false;
    bool enclosingLoop=false;
    for (const auto& loop:ps.flow.loops) {
        if (!loop.selectedJoin) {
            // A scalar loop started outside EXECZ. All guest lanes take
            // its latch together. The local mask must be restored inside
            // this trip, before the latch and before any enclosing bypass.
            if (!direct || !loop.scalar || e.pc<=loop.start || e.pc>=loop.end)
                return false;
            enclosingLoop=true;
            continue;
        }
        if (enclosingLoop || (!loop.scalar && e.waveSize!=32)) return false;
        if (e.pc<=loop.end) continue;
        // SelectedBranch has already consumed VCCZ when it requests
        // the latch ballot. No subsequent instruction can use the loop.
        UINT latch=0;
        if (!direct || loop.scalar || !ps.selectedVote || &loop!=&ps.flow.loops.back() ||
            e.pc!=loop.end+1 || !compute_detail::ReadPod(e.code,loop.end*4,latch) ||
            (latch&0xffff8000u)!=0xbf868000u) return false;
    }
    // Direct wave operations can vote on a smaller EXEC inside a uniform arm.
    // Walk the actual saved predicates back to the outer EXECZ. Each
    // child must restore its own parent before the parent can rejoin.
    // A full-EXEC reduction still rejects nesting in LowerPixelReduction.
    size_t outer=ps.join;
    for (auto it=ps.parents.rbegin();it!=ps.parents.rend();++it) {
        // A complementary EXEC arm may finish at its parent's own
        // restore. Its ballot still observes only the current selection.
        // Require the exact shared join and a live saved predicate for
        // every skipped restore. Begin/Resume meet all bypasses there.
        const bool shared=it->sharedRestore && direct && it->join==outer && it->bypass;
        if ((!shared && (it->sharedRestore || it->join<=outer)) || it->mask>=106 ||
            !it->predicates[it->mask] || ps.Mask(e,it->mask)!=PixelExecution::Scope::Selected)
            return false;
        outer=it->join;
    }
    // A wave-uniform branch outside EXECZ needs no pixelPath flag.
    // Its local EXEC save must be live and restored before the bypass.
    // Only a suffix of selected arms can own path flags inside that save.
    const size_t enclosing=ps.flow.arms.size()-e.pixelPaths.size();
    if (enclosing || enclosingLoop) {
        UINT restore=0;
        const UINT saved=ps.localSave;
        if (!direct || (enclosingLoop ? outer>=ps.flow.loops.back().end : !ps.flow.loops.empty()) ||
            !ps.bypass || saved>=106 ||
            ps.Mask(e,saved)!=ps.beforeSelect || e.state.pendingScalar[saved] ||
            (e.waveSize==64 && ((saved&1) || e.state.pendingScalar[saved+1])) ||
            !compute_detail::ReadPod(e.code,outer*4,restore) ||
            restore!=((e.waveSize==64 ? 0xbefe0400u : 0xbefe0300u)|saved)) return false;
    }
    for (size_t i=0;i<ps.flow.arms.size();++i) {
        const auto& arm=ps.flow.arms[i];
        if (i<enclosing) {
            if (arm.selected || arm.restored || arm.end<=outer || arm.inheritedSave!=UINT_MAX)
                return false;
        } else if (!arm.selected || e.pc>arm.end || arm.end>outer) return false;
    }
    return enclosingLoop || !ps.flow.arms.empty();
}

inline bool PixelExecution::SelectedBallot(Emitter& e,std::string& condition)
{
    const bool quad=beforeSelect==Scope::Quad || beforeSelect==Scope::LiveQuad;
    if (!e.masked || scope!=Scope::Selected || drain ||
        (!quad && beforeSelect!=Scope::Covered && beforeSelect!=Scope::Surviving) ||
        !selectedPredicates[106] || !PixelCollectiveRegion(e,*this,quad,true)) return false;
    EmitBallot(e,quad,condition);
    return true;
}

inline void PixelExecution::EmitBallot(Emitter& e,bool quad,std::string& condition,const char* predicate)
{
    // Raster waves have no fixed mapping to a second host wave. Ballot
    // only participating lanes in this group. WaveActiveBallot zeros
    // bits above the host width, including the high half on Wave32.
    // Leave per-lane VCC intact for later CNDMASKs.
    // WQM includes helpers. A covered vote must exclude them even
    // when a separate WQM operation enables helpers for this shader.
    if (quad) profile=PixelProfile::HelperWaves;
    else coveredCollective=true;
    condition="vccAny"+std::to_string(++e.temp);
    const std::string vote=std::string(quad ? "active&&" : "rasterLane&&active&&")+predicate;
    if (e.waveSize==64)
        e.body+="bool "+condition+";{uint4 votes=WaveActiveBallot("+vote+");"
                "uint base=(WaveGetLaneIndex()>>5u)&~1u;"+condition+
                "=(votes[base]|votes[base+1u])!=0u;}\n";
    else
        e.body+="bool "+condition+"=WaveActiveBallot("+vote+")[WaveGetLaneIndex()>>5u]!=0u;\n";
}

inline bool PixelFirstLane(PixelExecution::Emitter& e,PixelExecution& ps,UINT op,UINT src,UINT dst)
{
    using Scope=PixelExecution::Scope;
    const bool selected=ps.scope==Scope::Selected;
    const auto scope=selected ? ps.beforeSelect : ps.scope;
    const bool quad=scope==Scope::Quad || scope==Scope::LiveQuad;
    const UINT pair=e.waveSize==64 ? dst&~1u : dst;
    const bool oddHalf=e.waveSize==64 && (dst&1) && dst<106;
    if (ps.drain || (!quad && scope!=Scope::Covered && scope!=Scope::Surviving) ||
        !ps.CanSave(e,pair,oddHalf)) return false;
    size_t end=e.code.size()/4;
    if (selected) {
        if (!ps.join || !PixelCollectiveRegion(e,ps,quad,true) || !ps.TemporaryWord(e,dst)) return false;
        end=ps.flow.Selected() ? (std::min)(ps.join,ps.flow.arms.back().end) : ps.join;
    } else {
        // Uniform scalar arms retain the parent EXEC. Unlike an EXECZ
        // bypass they publish an ordinary SGPR, merged at the arm exit.
        // In covered mode exclude helpers from the election, but let
        // them receive its result before a later switch to WQM.
        if (ps.join || !ps.parents.empty() || ps.flow.Selected() || ps.repeat ||
            ps.nullPath || ps.discarded || ps.testSurvivors || ps.expanded!=UINT_MAX ||
            pair==ps.survivors || (quad && !ps.quadInputs)) return false;
        if (!ps.flow.arms.empty()) end=ps.flow.arms.back().end;
        if (!ps.flow.loops.empty()) end=(std::min)(end,ps.flow.loops.back().end);
        if (!quad) ps.profile=PixelProfile::HelperWaves;
        ps.saved[pair]=Scope::Unknown;
        ps.liveParents.reset(pair);
        ps.flow.uniform.reset(pair);
        ps.flow.liveVotes.reset(pair);
    }
    if (op>>26==0x35 && ((op&0xff00) || e.pc>=end || e.Next()!=src)) return false;
    EmitPixelCollective(e,ps,PixelCollective::First,quad,src-256,dst,"active");
    e.state.s[dst]=selected && ps.selectedU16[src-256] ?
        compute_detail::rdna::Unsigned16 : compute_detail::rdna::Data;
    e.pixelParentPredicates.reset(pair);
    ps.selectedPredicates.reset(pair);
    ps.uniformEnd=e.pc;
    return e.valid;
}

// Track only dominating low-half definitions. Writes from a single
// branch can destroy agreement but cannot establish it for the join.
// The regular decoder still checks the high-half merge and both reads.
inline void PixelHalfStep(PixelExecution::Emitter& e,PixelExecution& ps,UINT op)
{
    auto& low=ps.quadLow;
    const UINT src=op&255;
    const bool narrow=(op&0xfe01ff00u)==0x7e001500u && !e.masked && !ps.flow.Open() &&
        ps.scope==PixelExecution::Scope::Quad && ps.WholeQuads() && e.state.v[src] &&
        !e.state.PendingVector(src) && (e.state.quadUniform[src] || e.state.uniform[src]);
    if (!narrow && low.none()) return;
    const auto at=e.pc-1;
    // VINTRP is decoded outside RegisterInstruction. Invalidate its
    // destination and discard all facts on any other gap or replay.
    while (low.any() && ps.quadLowEnd<at) {
        UINT word=0;
        if (!compute_detail::ReadPod(e.code,ps.quadLowEnd*4,word) || word>>26!=0x32) break;
        low.reset((word>>18)&255);
        ++ps.quadLowEnd;
    }
    if (ps.quadLowEnd!=at) low.reset();
    UINT words[5]{};
    const auto count=(std::min)(std::size(words),e.code.size()/4-at);
    std::memcpy(words,e.code.data()+at*4,count*4);
    const auto length=compute_detail::InstructionLength({words,count},0);
    if (!length || length>count || compute_detail::RelativeVector(op)) {
        low.reset();
        return;
    }
    ps.quadLowEnd=at+length;
    const UINT family=op>>26;
    const bool compare=op>>25==62 || (family==0x35 && ((op>>16)&1023)<256);
    if (op>>30==2 || family==0x3d || compare) {
        if (op>>16>=0xbf82 && op>>16<=0xbf89 && (op&0x8000)) low.reset();
        return; // SALU, SMEM and vector comparisons have no VGPR destination.
    }
    // Reuse the graphics single-result ALU decoder for write width.
    // A move to vN must not destroy a low-half fact on vN+1. Unknown
    // VALU may write a pair, VMEM up to four components plus status.
    const auto forget=[&](UINT dst,UINT width) {
        for (UINT i=0;i<width && dst+i<256;++i) low.reset(dst+i);
    };
    if (!(op>>31) || family==0x35 || family==0x33) {
        const UINT dst=op>>31 ? op&255 : (op>>17)&255;
        const auto any=[](UINT){return true;};
        const bool single=narrow || GraphicsWaveFlow::UniformAlu(e,op,any,any);
        forget(dst,single ? 1 : 2);
        if (narrow) low.set(dst);
    } else if (family==0x3c || family==0x38 || family==0x3a) forget((words[1]>>8)&255,5);
    else low.reset();
}

// Carry pixel mask provenance through scheduling gaps, independent of
// the VGPR being exchanged. A scalar overwrite, branch or EXEC transition
// ends the affected proof. The ordinary decoder checks every instruction.
inline std::optional<bool> PixelLaneStep(PixelExecution::Emitter& e,PixelExecution& ps,UINT op,
                                          const std::array<UINT,256>& partial)
{
    using Scope=PixelExecution::Scope;
    auto& facts=ps.lanes;
    const UINT head=op>>16,tag=op>>23,family=op>>26,dst=head&127,a=op&255,b=(op>>8)&255;
    const bool wide=e.waveSize==64;
    const bool first=(op&0xff80ff00)==(wide ? 0xbe801400u : 0xbe801300u);
    const bool countBits=(op&0xff80ff00)==(wide ? 0xbe801000u : 0xbe800f00u);
    // Sub-opcodes in b=(op>>8)&255 beyond FF1/BCNT1: FF0 17/18,
    // FLBIT 21/22/23 (not the signed I64 pair form 24) and BCNT0
    // 13/14, each in the single-word or pair form for this wave mode.
    const bool firstZero=(op&0xff80ff00)==(wide ? 0xbe801200u : 0xbe801100u);
    const bool countZero=(op&0xff80ff00)==(wide ? 0xbe800e00u : 0xbe800d00u);
    const bool flbit=wide ? (op&0xff80ff00)==0xbe801600u :
        (op&0xff80ff00)==0xbe801500u || (op&0xff80ff00)==0xbe801700u;
    const bool laneOp=first || countBits || firstZero || countZero || flbit;
    const bool intersect=tag==0x10eu+wide;
    // OR/XOR predicate definitions establish the same subset facts as
    // AND when they are consumed by a following lane operation.
    const bool defTag=tag==0x110u+wide || tag==0x112u+wide;
    if (!facts.end && !intersect && !defTag && !laneOp && head!=0xd760) return {};
    const bool selected=e.waveSize==32 && e.masked && ps.scope==Scope::Selected &&
        ps.join && !ps.drain && !ps.repeat;
    // Wave64 counterpart of selected for BCNT/FF/FLBIT/BCNT0 only.
    // Keep selected itself Wave32-only: the raster and READLANE
    // proofs below rely on that restriction.
    const bool selectedLane=e.masked && ps.scope==Scope::Selected && ps.join &&
        !ps.drain && !ps.repeat;
    // Under a selected repeat the ballot paths above stay disabled,
    // but a definition and its lane operation inside one trip still
    // share a fact interval. The trip header is a branch destination,
    // so the interval check below clears facts at every trip entry
    // and replay; the generic ballot path then records its write in
    // repeat->writes for invalidation at the restore.
    if (ps.discarded || (!selected && !selectedLane && !ps.repeat &&
        (ps.flow.Open() || ps.join || !ps.WholeQuads() ||
         (ps.scope!=Scope::Quad && ps.scope!=Scope::LiveQuad)))) {
        facts={};
        return {};
    }
    const auto at=e.pc-1;
    // VINTRP bypasses RegisterInstruction and only writes a VGPR.
    while (facts.end && facts.end<at) {
        UINT word=0;
        if (!compute_detail::ReadPod(e.code,facts.end*4,word) || word>>26!=0x32) break;
        ++facts.end;
    }
    if (facts.end!=at || (facts.end && std::find(ps.flow.destinations.begin(),
        ps.flow.destinations.end(),at)!=ps.flow.destinations.end())) facts={};
    UINT w[5]{};
    const auto count=(std::min)(std::size(w),e.code.size()/4-at);
    std::memcpy(w,e.code.data()+at*4,count*4);
    const auto length=compute_detail::InstructionLength({w,count},0);
    if (!length || length>count) return false;
    if (facts.end || laneOp || intersect || defTag) facts.end=at+length;
    const auto forget=[&](UINT reg) {
        if (reg<106) {
            facts.first.reset(reg);
            facts.firstCovered.reset(reg);
            facts.coveredWord.reset(reg);
            const UINT pair=wide ? reg&~1u : reg;
            facts.covered.reset(pair);
            facts.nonempty.reset(pair);
            facts.subset.reset(pair);
        }
    };
    const auto survivor=[&](UINT r) {
        return r<106 && r==ps.survivors && !ps.retiredSurvivors && ps.scope==Scope::LiveQuad &&
               ps.Mask(e,r)==Scope::Surviving;
    };
    const auto full=[&](UINT r) { return r==126 || survivor(r) || (r<106 && facts.nonempty[r]); };
    const auto subset=[&](UINT r) { return full(r) || (r<106 && facts.subset[r]); };
    const bool raster=selected && ps.beforeSelect==Scope::Quad && ps.survivors==UINT_MAX;
    if (!raster || e.state.s[106]!=compute_detail::rdna::Unknown || e.state.pendingScalar[106])
        facts.coveredVcc=false;
    // A guarded compare can be consumed only by intersecting it with
    // the very same raster subset. Helpers never inspect the VCC bit.
    // Keep the unrestricted VCC unknown even after this use.
    if (intersect && facts.coveredVcc && (a==106 || b==106)) {
        const UINT peer=a==106 ? b : a;
        if (peer>=106 || !facts.covered[peer] || !ps.selectedPredicates[peer] ||
            !e.IsPredicate(peer) || e.state.pendingScalar[peer] || !ps.CanSave(e,dst) ||
            !PixelCollectiveRegion(e,ps,true,true) || !ps.TemporaryWord(e,dst)) return false;
        forget(dst);
        facts.subset.set(dst);
        e.DefinePredicate(dst);
        ps.selectedPredicates.set(dst);
        ps.flow.liveVotes.reset(dst);
        const auto mask=e.Mask(dst);
        e.body+=mask+"="+e.Mask(peer)+";if("+mask+")"+mask+"=mask[106];\n"
                "scc=WaveActiveBallot("+mask+")[WaveGetLaneIndex()>>5u]!=0u;\n";
        ps.localCompare=e.state.scc=e.state.uniformScc=true;
        e.state.knownScc=-1;
        ps.uniformEnd=e.pc;
        return e.valid;
    }
    if ((intersect || tag==0x110u+wide || tag==0x112u+wide) && dst<106) {
        // A voted VCC already includes the current EXEC (see the
        // selectedVote assignment for VCMP/carry-out writes), so it
        // counts as a subset operand even though LaneFacts cannot
        // index register 106.
        const bool vccSubset=ps.selectedPredicates[106] && ps.selectedVote &&
            e.IsPredicate(106) && !e.state.pendingScalar[106] &&
            (!wide || !e.state.pendingScalar[107]);
        // Combining a selected predicate with EXEC keeps every bit
        // outside the selection clear, for each of these operations.
        const auto selectedOperand=[&](UINT r) {
            return r<106 && ps.selectedPredicates[r] && e.IsPredicate(r) &&
                !e.state.pendingScalar[r] && (!wide || !((r&1) || e.state.pendingScalar[r+1]));
        };
        const bool execPeer=(a==126 && selectedOperand(b)) || (b==126 && selectedOperand(a));
        const bool bounded=intersect ? subset(a) || subset(b) :
            ((subset(a) || (a==106 && vccSubset)) && (subset(b) || (b==106 && vccSubset))) || execPeer;
        // A live quad contains at least one survivor. Two arbitrary
        // nonempty subsets, in contrast, can be disjoint.
        const bool nonempty=intersect && ((a==126 && full(b)) || (b==126 && full(a)));
        const bool covered=raster && intersect && ((a==126 && ps.CoverageSource(e,b)) ||
                                                   (b==126 && ps.CoverageSource(e,a)));
        forget(dst);
        if (wide) forget(dst+1);
        facts.subset.set(dst,bounded);
        facts.nonempty.set(dst,nonempty);
        facts.covered.set(dst,covered);
        return {};
    }
    const auto writable=[&](UINT reg) {
        const UINT pair=wide ? reg&~1u : reg;
        return reg<106 && !e.state.pendingScalar[reg] && pair!=ps.survivors &&
               pair!=ps.localSave && pair!=ps.expanded;
    };
    const auto publish=[&](UINT reg) {
        const UINT pair=wide ? reg&~1u : reg;
        e.state.s[reg]=compute_detail::rdna::Data;
        if (ps.repeat) {
            ps.repeat->writes.set(reg);
            if (wide && reg+1<108) ps.repeat->writes.set(reg+1);
        }
        e.state.wordWhen[reg]=e.state.wholeMask[reg]=0;
        e.state.quadPredicates.reset(pair);
        e.pixelParentPredicates.reset(pair);
        ps.saved[pair]=Scope::Unknown;
        ps.liveParents.reset(pair);
        ps.flow.uniform.reset(pair);
        ps.flow.liveVotes.reset(pair);
    };
    if (laneOp) {
        const bool guarded=first && raster && a<106 && facts.covered[a] && !full(a);
        const bool ready=first ? full(a) || guarded : subset(a);
        forget(dst);
        // Selected ballot channel: every lane operation on Wave64,
        // plus the newly recognised operations on Wave32. Existing
        // Wave32 FF1/BCNT1 emission below is unchanged. Any failed
        // source, scope or destination condition returns {} so the
        // ordinary numeric path (or its existing rejection) applies.
        if (selectedLane && (wide || firstZero || countZero || flbit)) {
            bool sourceOk=a==126;
            if (a==106)
                sourceOk=!e.GraphicsVccWord(106) && e.IsPredicate(106) &&
                    ps.selectedPredicates[106] && ps.selectedVote &&
                    !e.state.pendingScalar[106] &&
                    (!wide || !e.state.pendingScalar[107]);
            else if (a<106)
                sourceOk=e.IsPredicate(a) && ps.selectedPredicates[a] && ready &&
                    !e.state.pendingScalar[a] &&
                    (!wide || !((a&1) || e.state.pendingScalar[a+1]));
            if (!sourceOk) return {};
            const bool quad=ps.beforeSelect==Scope::Quad || ps.beforeSelect==Scope::LiveQuad;
            if ((!quad && ps.beforeSelect!=Scope::Covered && ps.beforeSelect!=Scope::Surviving) ||
                !PixelCollectiveRegion(e,ps,quad,true) || dst>=106 ||
                (wide && (dst&1)) || !ps.CanSave(e,dst) || !ps.TemporaryWord(e,dst))
                return {};
            if (quad) ps.profile=PixelProfile::HelperWaves;
            else ps.coveredCollective=true;
            // Snapshot the ballot before writing S(dst), even when
            // dst aliases the source predicate. Only the single
            // numeric destination word is written.
            const auto vote=(quad ? "active&&" : "rasterLane&&active&&")+
                            (a==126 ? std::string("active") : e.Mask(a));
            if (wide) {
                e.body+="{uint4 votes=WaveActiveBallot("+vote+");"
                        "uint base=(WaveGetLaneIndex()>>5u)&~1u;"
                        "uint lo=votes[base],hi=votes[base+1u];";
                if (first)
                    e.body+="if(active)"+e.S(dst)+"=lo!=0u?uint(firstbitlow(lo)):(hi!=0u?32u+uint(firstbitlow(hi)):~0u);";
                else if (firstZero)
                    e.body+="if(active)"+e.S(dst)+"=(~lo)!=0u?uint(firstbitlow(~lo)):((~hi)!=0u?32u+uint(firstbitlow(~hi)):~0u);";
                else if (flbit)
                    e.body+="if(active)"+e.S(dst)+"=hi!=0u?31u-uint(firstbithigh(hi)):(lo!=0u?32u+(31u-uint(firstbithigh(lo))):~0u);";
                else if (countBits)
                    e.body+="if(active){"+e.S(dst)+"=countbits(lo)+countbits(hi);scc="+e.S(dst)+"!=0u;}else{scc=false;}";
                else
                    e.body+="if(active){"+e.S(dst)+"=64u-(countbits(lo)+countbits(hi));scc="+e.S(dst)+"!=0u;}else{scc=false;}";
                e.body+="}\n";
            } else {
                e.body+="{uint votes=WaveActiveBallot("+vote+")[WaveGetLaneIndex()>>5u];";
                if (firstZero)
                    e.body+="if(active)"+e.S(dst)+"=(~votes)!=0u?uint(firstbitlow(~votes)):~0u;}\n";
                else if (flbit)
                    e.body+="if(active)"+e.S(dst)+"=votes!=0u?31u-uint(firstbithigh(votes)):~0u;}\n";
                else
                    e.body+="if(active){"+e.S(dst)+"=32u-countbits(votes);scc="+e.S(dst)+"!=0u;}"
                            "else{scc=false;}}\n";
            }
            if (countBits || countZero) {
                ps.localCompare=e.state.scc=e.state.uniformScc=true;
                e.state.knownScc=-1;
            }
            if (first) facts.first.set(dst);
            publish(dst);
            ps.selectedPredicates.reset(dst);
            if (wide) ps.selectedPredicates.reset(dst+1);
            ps.uniformEnd=e.pc;
            return true;
        }
        if (firstZero || countZero || flbit) return {};
        if (a!=126 && !e.IsPredicate(a)) return {};
        if (!ready || !writable(dst) || (a<106 && (e.state.pendingScalar[a] ||
            (wide && e.state.pendingScalar[a+1])))) return false;
        if (selected) {
            // BCNT and FF1 observe all 32 predicate bits, not just this lane.
            // A proven subset of the current EXEC is zero everywhere
            // else. Require the same nested scope as a direct VCC vote.
            const bool quad=ps.beforeSelect==Scope::Quad || ps.beforeSelect==Scope::LiveQuad;
            if ((a!=126 && (a>=106 || !ps.selectedPredicates[a])) ||
                (!quad && ps.beforeSelect!=Scope::Covered && ps.beforeSelect!=Scope::Surviving) ||
                !PixelCollectiveRegion(e,ps,quad,true) || !ps.CanSave(e,dst) ||
                !ps.TemporaryWord(e,dst)) return false;
            if (quad) ps.profile=PixelProfile::HelperWaves;
            else ps.coveredCollective=true;
            // Read the mask before the numeric write, including BCNT sN,sN.
            // On a wide host each guest Wave32 owns one ballot DWORD.
            const auto vote=(quad ? "active&&" : "rasterLane&&active&&")+
                            (a==126 ? std::string("active") : e.Mask(a));
            e.body+="{uint votes=WaveActiveBallot("+vote+")[WaveGetLaneIndex()>>5u];";
            if (first) {
                // FF1 preserves SCC and returns UINT_MAX for a zero vote.
                e.body+="if(active)"+e.S(dst)+"=uint(firstbitlow(votes));}\n";
                (guarded ? facts.firstCovered : facts.first).set(dst);
            } else {
                e.body+="if(active){"+e.S(dst)+"=countbits(votes);scc="+e.S(dst)+"!=0u;}"
                        "else{scc=false;}}\n";
                ps.localCompare=e.state.scc=e.state.uniformScc=true;
                e.state.knownScc=-1;
            }
            publish(dst);
            ps.selectedPredicates.reset(dst);
            ps.uniformEnd=e.pc;
            return true;
        }
        // Like LARP's MaskData::Host, a computed index belongs to this
        // raster wave. A host narrower than the logical group has no
        // participating lanes in the missing DWORD. On wider hosts keep
        // both DWORDs of our own group together. Never expose the ballot
        // as a numeric register pair or use it for fixed lane addressing.
        ps.profile=PixelProfile::HelperWaves;
        const auto mask=a==126 ? std::string("active") : e.Mask(a);
        if (wide) {
            e.body+="{uint4 votes=WaveActiveBallot("+mask+");uint base=(WaveGetLaneIndex()>>5u)&~1u;"
                    "uint lo=votes[base],hi=votes[base+1u];"+e.S(dst)+
                    (first ? "=lo?uint(firstbitlow(lo)):(hi?32u+uint(firstbitlow(hi)):~0u);}\n" :
                             "=countbits(lo)+countbits(hi);}\n");
        } else {
            const auto ballot="WaveActiveBallot("+mask+")[WaveGetLaneIndex()>>5u]";
            e.body+=e.S(dst)+(first ? "=uint(firstbitlow("+ballot+"));\n" : "=countbits("+ballot+");\n");
        }
        if (first) facts.first.set(dst);
        else {
            e.body+="scc="+e.S(dst)+"!=0u;\n";
            ps.localCompare=e.state.scc=e.state.uniformScc=true;
            e.state.knownScc=-1;
        }
        publish(dst);
        return true;
    }
    if (head==0xd760) {
        const UINT lane=(w[1]>>9)&511,src=w[1]&511;
        const bool guarded=raster && lane<106 && facts.firstCovered[lane];
        const bool proven=lane<106 && facts.first[lane];
        forget(a);
        // Dynamic READLANE with an ordinary Data index in a whole-quad
        // interval, rather than an FF1 election: admit only with no
        // open selection, loop or parent, so the shared half-preserving
        // read below stays within its own guest wave.
        const bool general=!selected && lane<106 &&
            (ps.scope==Scope::Quad || ps.scope==Scope::LiveQuad) && ps.WholeQuads() &&
            !ps.join && ps.parents.empty() && ps.flow.loops.empty() && !ps.flow.Open() &&
            (e.waveSize==32 || wide) && !e.state.pendingScalar[lane] &&
            e.state.s[lane]==compute_detail::rdna::Data && !ps.temporaryScalars[lane];
        if (!proven && !guarded && !general) return {};
        if (length!=2 || (op&0xff00) || (w[1]>>18) || src<256 || partial[src-256] ||
            !e.state.v[src-256] || e.state.PendingVector(src-256) || ps.outstanding[src-256] ||
            !writable(a) || e.state.pendingScalar[lane] ||
            e.state.s[lane]!=compute_detail::rdna::Data) return false;
        ++e.pc;
        const auto bits=e.Bits(e.waveSize-1);
        if (selected) {
            const bool quad=ps.beforeSelect==Scope::Quad || ps.beforeSelect==Scope::LiveQuad;
            if (!PixelCollectiveRegion(e,ps,quad,true) || !ps.CanSave(e,a) ||
                !ps.TemporaryWord(e,a)) return false;
            // READLANE masks the index to five bits. An empty FF1 would
            // select lane 31, which need not have a defined source. Only
            // raster lanes in this selection can prove a nonempty vote.
            if (guarded) ps.coveredCollective=true;
            e.body+=guarded ? "if(active&&rasterLane)" : "if(active)";
            ps.selectedPredicates.reset(a);
            ps.uniformEnd=e.pc;
        } else if (!proven && !guarded) {
            ps.profile=PixelProfile::HelperWaves;
        }
        e.body+=e.S(a)+"=WaveReadLaneAt("+e.V(src-256)+",(WaveGetLaneIndex()&~"+bits+")|("+e.S(lane)+"&"+bits+"));\n";
        publish(a);
        if (guarded) {
            facts.coveredWord.set(a);
            e.state.s[a]=compute_detail::rdna::Unknown;
        }
        return true;
    }
    // Propagate the restricted domain through compact V_CMP_*_F32.
    // Let Vector validate the native comparison and its operands. Neither
    // the scalar nor the resulting VCC is defined on a helper-only wave.
    if (raster && (op>>21)==(0x7c000000u>>21) && (op&511)<106 && facts.coveredWord[a]) {
        const UINT rhs=(op>>9)&255;
        if (e.state.s[a]!=compute_detail::rdna::Unknown || e.state.pendingScalar[a] ||
            e.state.pendingScalar[106] || partial[rhs] || ps.outstanding[rhs] ||
            !PixelCollectiveRegion(e,ps,true,true)) return false;
        e.state.s[a]=compute_detail::rdna::Data;
        e.body+="if(active&&rasterLane){\n";
        const bool ok=e.Vector(op);
        e.body+="}\n";
        e.state.s[a]=compute_detail::rdna::Unknown;
        if (!ok || !e.IsPredicate(106) || e.exchange || e.firstActive || e.snapshots) return false;
        e.state.s[106]=compute_detail::rdna::Unknown;
        e.state.wordWhen[106]=0;
        ps.saved[106]=Scope::Unknown;
        ps.selectedPredicates.reset(106);
        ps.selectedVote=ps.flow.execVote=false;
        ps.flow.uniform.reset(106);
        ps.flow.liveVotes.reset(106);
        facts.coveredVcc=true;
        ps.uniformEnd=e.pc;
        return e.valid;
    }
    if (family==0x3d) {
        const UINT start=(op>>6)&127,width=1u<<((op>>18)&7);
        for (UINT i=0;i<width;++i) forget(start+i);
    } else if (!(op>>31) || family==0x35) {
        const bool ext=family==0x35;
        const UINT kind=ext ? head&1023 : op>>25==62 ? (op>>17)&255 :
                        op>>25==63 ? 384+((op>>9)&255) : 256+(op>>25);
        if ((kind<256 && (kind&16)) || (!ext && (op&511)==249)) facts={};
        else if (kind==0x182) forget(ext ? a : (op>>17)&255);
        else if (ext && (kind<256 || (kind>=0x128 && kind<=0x12a) ||
                          kind==0x30f || kind==0x310 || kind==0x319)) {
            const UINT reg=kind<256 ? a : b&127;
            forget(reg);
            if (wide) forget(reg+1);
        }
    } else if (family!=0x33 && family!=0x3c && family!=0x38 && family!=0x3a &&
               head!=0xbf80 && head!=0xbf8c) facts={};
    return {};
}

// A raster wave cannot promise all six bits of a guest Wave64 lane.
// LO(-1,x) + HI(-1,lo) does recover x + lane modulo 2^32. Track the
// bits that can differ when the quad is placed elsewhere in that wave.
// Every consumer must discard those bits before an edge or side effect.
inline bool PixelQuadPrefix(const PixelExecution::Emitter& e,PixelExecution& ps,UINT low)
{
    const size_t start=e.pc-1;
    size_t high=SIZE_MAX;
    std::array<UINT,256> unknown{};
    std::bitset<256> live;
    live.set(low);
    unknown[low]=UINT_MAX; // Neither half alone preserves the corner.
    for (size_t pc=start+2;pc<e.code.size()/4;) {
        UINT words[3]{};
        const auto count=(std::min)(e.code.size()/4-pc,std::size(words));
        std::memcpy(words,e.code.data()+pc*4,count*4);
        const auto n=compute_detail::InstructionLength({words,count},0);
        if (!n || n>count) return false;
        const UINT op=words[0],tag=op>>23,head=op>>16;
        const auto here=pc;
        pc+=n;
        // Only scalar arithmetic with no EXEC destination may intervene.
        if (head==0xbf80 || tag==0x17e || (tag>=0x163 && tag<=0x16e) ||
            (((op>>16)&127)<106 && (tag==0x160 || (tag>=0x100 && tag<=0x115) ||
                                     (tag==0x17d && ((op>>8)&255)==3)))) continue;
        const bool ext=op>>26==0x35;
        if ((op>>31) && !ext) return false;
        const UINT compact=op>>25;
        const UINT kind=ext ? head&1023 : compact==63 ? 384+((op>>9)&255) :
                        compact==62 ? (op>>17)&255 : 256+compact;
        const UINT dst=ext ? op&255 : (op>>17)&255;
        const UINT a=(ext ? words[1] : op)&511;
        const UINT b=ext ? (words[1]>>9)&511 : compact==63 ? 128 : 256+((op>>9)&255);
        const UINT c=ext ? (words[1]>>18)&511 : 128;
        // The ordinary decoder still validates all encodings, modifiers
        // and scoreboard dependencies. Never infer a simple read from
        // an SDWA/DPP extension or a relative source.
        if (a==233 || a==234 || a==249 || a==250) return false;
        if (kind==0x366) {
            if (high!=SIZE_MAX || dst!=low || a!=193 || b!=256+low ||
                (op&0xff00) || words[1]>>18) return false;
            high=here;
            unknown[dst]=~3u;
            continue;
        }
        const auto bits=[&](UINT src){return src<256 ? 0u : unknown[src-256];};
        const UINT left=bits(a),right=bits(b);
        if (high==SIZE_MAX && (dst==low || left || right || bits(c))) return false;
        UINT result=0;
        if (kind==0x181 && !ext) result=left;
        else if (kind==0x125 && !ext) {
            // A carry can propagate upwards, never downwards.
            const UINT changed=left|right;
            result=changed|(0u-changed);
        } else if ((kind==0x116 || kind==0x11b) && !ext) {
            UINT value=0;
            if (a==255) value=words[1];
            else if (!InlineBits(a,value)) return false;
            result=kind==0x116 ? right>>(value&31) : right&value;
        } else if (kind==0x148 && ext && !(op&0xff00) && !(words[1]>>27)) {
            UINT shift=0,width=0;
            if (!InlineBits(b,shift) || !InlineBits(c,width)) return false;
            result=(left>>(shift&31)) & ((1u<<(width&31))-1u);
        } else {
            // Only single-DWORD operations with explicit sources. CMP
            // writes a predicate, so it cannot retire a numbered VGPR.
            if (left || right || bits(c)) return false;
            if ((!ext || dst<106) && kind>=0xc0 && kind<=0xcf) continue;
            if (kind!=0x101 && kind!=0x103 && kind!=0x104 && kind!=0x105 && kind!=0x107 &&
                kind!=0x11a && kind!=0x11c && kind!=0x11d && kind!=0x14b &&
                !(kind>=0x185 && kind<=0x188)) return false;
        }
        unknown[dst]=result;
        live.set(dst,result!=0);
        if (live.none()) {
            if (high==SIZE_MAX || (ps.join && ps.join<pc)) return false;
            for (auto to:ps.flow.destinations) if (to>start && to<pc) return false;
            ps.prefixHigh=high;
            ps.usesQuadPrefix=true;
            return true;
        }
    }
    return false;
}

// A pixel predicate is one Boolean per invocation. Its guest DWORDs
// can be parked in arbitrary VGPR lanes, but a Wave64 restore needs
// both halves of the *same* mask, never two host ballots. Check every
// instruction separating the saves for a possible write to the pair.
inline bool SameParkedMask(const PixelExecution::Emitter& e, size_t start, size_t end, UINT pair)
{
    while (start<end) {
        UINT words[5]{};
        const auto count=(std::min)(end-start,std::size(words));
        std::memcpy(words,e.code.data()+start*4,count*4);
        const auto n=compute_detail::InstructionLength({words,count},0);
        if (!n || n>count) return false;
        start+=n;
        const UINT op=words[0],head=op>>16,family=op>>26;
        if (head==0xbf8c || head==0xbf80 || op>>23==0x17e ||
            family==0x32 || family==0x33 || family==0x3c || family==0x38 || family==0x3a) continue;
        if (family==0x3d) {
            const UINT base=(op>>6)&127,width=1u<<((op>>18)&7);
            if (base<pair+2 && base+width>pair) return false;
            continue;
        }
        if ((op>>31) && family!=0x35) return false;
        const bool ext=family==0x35;
        // SDWA can name an SGPR destination in its extension word.
        if (!ext && (op&511)==249) return false;
        const UINT kind=ext ? head&1023 : op>>25==62 ? (op>>17)&255 :
                        op>>25==63 ? 384+((op>>9)&255) : 256+(op>>25);
        if (kind<256 && (kind&16)) return false;
        if (kind==0x182 || kind==0x360 || (ext && kind<256)) {
            const UINT dst=ext ? op&255 : (op>>17)&255;
            if ((dst&~1u)==pair) return false;
        }
        if (ext && ((kind>=0x128 && kind<=0x12a) || kind==0x30f || kind==0x310 || kind==0x319) &&
            ((op>>8)&126)==pair) return false;
    }
    return start==end;
}

// Reserve one disjoint range for sparse pixel identities. The shared
// decoder owns static views below it and numeric snapshots above it.
inline const PixelExecution::ParkedWord* PixelLaneSlot(const PixelExecution::Emitter& e,
                                                       const PixelExecution& ps,UINT pos)
{
    using namespace compute_detail::rdna;
    if (!e.state.spills) return nullptr;
    const auto it=e.state.spills->find(pos);
    if (it==e.state.spills->end() || it->second<HeapBuffer) return nullptr;
    const UINT id=UINT(it->second-HeapBuffer);
    return id<ps.parkedWords.size() ? &ps.parkedWords[id] : nullptr;
}

inline std::optional<bool> ParkPixelMask(PixelExecution::Emitter& e,PixelExecution& ps,UINT op,
                                          const std::array<UINT,256>& partial)
{
    using namespace compute_detail::rdna;
    using Scope=PixelExecution::Scope;
    const bool write=op>>16==0xd761,wide=e.waveSize==64;
    UINT arg=0;
    if ((op&0xff00) || !compute_detail::ReadPod(e.code,e.pc*4,arg) || arg>>18) return false;
    const UINT src=arg&511,lane=(arg>>9)&511,dst=op&255;
    if (lane<128 || lane>=128+e.waveSize) return {};
    const UINT vg=write ? dst : src&255,reg=write ? src : dst,pair=wide ? reg&~1u : reg;
    if (reg>=106 || (!write && src<256)) return {};
    if (partial[vg] || e.state.PendingVector(vg) || e.state.pendingScalar[reg]) return false;
    const UINT key=vg*64+lane-128;
    if (write) {
        if (!e.IsPredicate(pair)) return {};
        if (vg<2 || (wide && e.state.pendingScalar[reg^1]) ||
            ps.parkedWords.size()>=DynamicSampler-HeapBuffer) return false;
        const auto role=ps.Mask(e,pair);
        const auto id=ps.parkedWords.size();
        ps.parkedWords.push_back({e.pc-1,reg,role,Predicate});
        e.body+="bool parkedMask"+std::to_string(id)+"="+e.Mask(pair);
        if (role==Scope::Covered) {
            // The original covered EXEC cannot pick up helper lanes
            // if the guest later restores the word inside WQM.
            ps.profile=(std::max)(ps.profile,PixelProfile::Helpers);
            e.body+="&&!IsHelperLane()";
        }
        e.body+=";\n";
        e.state.EditSpills()[key]=HeapBuffer+int(id);
        e.DefineVector(vg,false,true);
        ++e.pc;
        return e.valid;
    }
    const auto* value=PixelLaneSlot(e,ps,key);
    if (!value || value->identity!=Predicate) return {};
    // The saved EXEC role is not part of the scalar arm's State meet.
    // A sibling could have a different mask in the same SGPR pair.
    if (!ps.flow.arms.empty()) return false;
    if (!ps.CanSave(e,pair) || (wide && (value->source&1)!=(reg&1))) return false;
    ++e.pc;
    if (wide) {
        // Consume the adjacent pair atomically only when no control
        // edge can enter at its second read or bypass that read alone.
        if ((ps.join && ps.join<=e.pc) || e.pc+2>e.code.size()/4 ||
            std::find(ps.flow.destinations.begin(),ps.flow.destinations.end(),e.pc)!=ps.flow.destinations.end() ||
            e.Next()!=(0xd7600000u|(dst^1))) return false;
        const UINT arg2=e.Next(),vg2=arg2&255,lane2=(arg2>>9)&511;
        if (!e.valid || arg2>>18 || !(arg2&256) || lane2<128 || lane2>=192 ||
            partial[vg2] || e.state.PendingVector(vg2)) return false;
        const auto* other=PixelLaneSlot(e,ps,vg2*64+lane2-128);
        if (!other || other->identity!=Predicate || other->source!=(value->source^1) ||
            other->scope!=value->scope ||
            !SameParkedMask(e,(std::min)(value->pc,other->pc)+2,(std::max)(value->pc,other->pc),
                            value->source&~1u)) return false;
    }
    if (ps.join) {
        if (!ps.TemporaryWord(e,pair) || (wide && !ps.TemporaryWord(e,pair+1))) return false;
        ps.selectedPredicates.set(pair);
    }
    e.DefinePredicate(pair);
    ps.saved[pair]=!ps.join && value->scope==Scope::Covered ? Scope::Covered : Scope::Unknown;
    ps.liveParents.reset(pair);
    ps.flow.uniform.reset(pair);
    ps.flow.liveVotes.reset(pair);
    ps.selectedCopies.reset(pair);
    e.body+=e.Mask(pair)+"=parkedMask"+std::to_string(value-ps.parkedWords.data())+";\n";
    return e.valid;
}

// The root DWORD, its proven sampler stride, and a fixed or root-selected
// sampler component have immutable identities for a draw. None can be
// replaced by the current contents of the original SGPR. Keep dynamically
// computed heap offsets out: those need an actual captured selector.
inline std::optional<bool> ParkPixelBinding(PixelExecution::Emitter& e,PixelExecution& ps,
                                             UINT op,UINT arg)
{
    using namespace compute_detail::rdna;
    const bool write=op>>16==0xd761;
    const UINT src=arg&511,dst=op&255,lane=(arg>>9)&511;
    const UINT reg=write ? src : dst,vg=write ? dst : src&255;
    if (reg>=106 || (!write && src<256)) return {};
    // A parked word is indexed by a physical pixel lane. The SGPR form
    // of the lane operand is a runtime number, so it can neither form
    // that index nor prove which lane the access would hit.
    if (lane<128 || lane>=128+e.waveSize) return {};
    const UINT key=vg*64+lane-128;
    if (write) {
        const int tag=e.state.s[reg];
        const bool parameter=tag==PixelParameter;
        const bool heapTexture=tag>=HeapTexture && tag<HeapTextureTail+106;
        if (!parameter && !heapTexture && (tag<HeapSampler || tag>=DynamicSampler)) return {};
        if (ps.parkedWords.size()>=DynamicSampler-HeapBuffer) return false;
        e.RequireIdentity(reg,1);
        size_t issue=0;
        if (heapTexture) {
            // Snapshot the numeric word now. A later reuse of the
            // source SGPRs cannot change the parked component, and
            // the read side promotes only a complete tuple from one
            // SMEM issue back to a heap base.
            const bool tail=tag>=HeapTextureTail;
            const UINT base=(reg&~3u)-(tail ? 4u : 0u), part=reg-base;
            issue=e.state.descriptorDefined[base];
            if (e.state.pendingScalar[reg] || e.expandedWords || !issue ||
                issue>(UINT_MAX>>7) ||
                compute_detail::rdna::Emitter::HeapWord(base,part,true)!=tag ||
                !e.HeapImage(base)) return false;
            for (UINT i=0;i<8;++i)
                if (e.state.descriptorDefined[base+i]!=issue) return false;
            const auto id=ps.parkedWords.size();
            e.body+="uint parkedHeap"+std::to_string(id)+"="+
                (part && part<4 ? e.S(reg) : "heapOffset["+std::to_string(base/4)+"]")+";\n";
        }
        e.state.EditSpills()[key]=HeapBuffer+int(ps.parkedWords.size());
        ps.parkedWords.push_back({e.pc-1,reg,PixelExecution::Scope::Unknown,tag,issue});
        e.DefineVector(vg,false,true);
    } else {
        const auto* word=PixelLaneSlot(e,ps,key);
        if (!word) return {};
        const int tag=word->identity;
        if (tag==PixelParameter) {
            // The primitive mask token carries no guest numeric value.
            // Moving it through a lane round-trip preserves only the
            // interpolation parameter identity, never a scalar word.
            e.state.s[reg]=tag;
            e.state.descriptorDefined[reg]=e.pc+1;
            ++e.pc;
            return e.valid;
        }
        if (tag>=HeapTexture && tag<HeapTextureTail+106) {
            // Restore one component as a partial image. Only a
            // complete tuple from the same issue in this block may
            // publish heapOffset and the heap base tags, mirroring
            // the B64 move promotion in the shared scalar decoder.
            const UINT srcReg=word->source;
            const bool tail=tag>=HeapTextureTail;
            const UINT base=(srcReg&~3u)-(tail ? 4u : 0u), part=srcReg-base;
            if (reg<part ||
                compute_detail::rdna::Emitter::HeapWord(base,part,true)!=tag) return false;
            const UINT dstBase=reg-part;
            if ((dstBase&3) || dstBase+8>106 || e.state.pendingScalar[reg] ||
                word->pc<e.blockStart || !word->issue) return false;
            const UINT identity=(UINT(word->issue)<<7)|base;
            const auto id=UINT(word-ps.parkedWords.data());
            e.body+=e.S(reg)+"=parkedHeap"+std::to_string(id)+";\n";
            e.state.s[reg]=PartialImage-int(part);
            e.state.literals[reg]=identity;
            e.state.descriptorDefined[reg]=e.pc+1;
            bool complete=true;
            for (UINT i=0;i<8;++i)
                complete&=e.state.s[dstBase+i]==PartialImage-int(i) &&
                    e.state.literals[dstBase+i]==identity &&
                    e.state.descriptorDefined[dstBase+i]>e.blockStart &&
                    !e.state.pendingScalar[dstBase+i];
            if (complete) {
                e.body+="heapOffset["+std::to_string(dstBase/4)+"]="+e.S(dstBase)+";\n";
                for (UINT i=0;i<8;++i) {
                    e.state.s[dstBase+i]=compute_detail::rdna::Emitter::HeapWord(dstBase,i,true);
                    e.state.descriptorDefined[dstBase+i]=e.pc+1;
                }
            }
            ++e.pc;
            return e.valid;
        }
        if (tag<HeapSampler || tag>=DynamicSampler) return false;
        if (tag>=RootWord && tag<RootSampler) {
            const bool scaled=tag>=RootSamplerOffset;
            const UINT index=UINT(tag-(scaled ? RootSamplerOffset : RootWord));
            e.body+=e.S(reg)+"=root"+std::to_string(index/32)+"_"+std::to_string(index%32)+
                    (scaled ? "<<4u;\n" : ";\n");
        } else if (tag<RootWord && (tag-HeapSampler)%4==0) {
            // A later sampler join uses the selector stored at word 0.
            e.body+=e.S(reg)+"="+e.Bits(UINT(tag-HeapSampler)/4)+";\n";
        }
        // SampleImage validates all four component identities together.
        e.state.s[reg]=tag;
        e.state.descriptorDefined[reg]=e.pc+1;
    }
    ++e.pc;
    return e.valid;
}

// Interpret the full-EXEC interval in lane space. Only a proven complete
// reduction can escape via READLANE. The old EXEC remains the guard of
// the surrounding selected region, including the EXECZ bypass.
template<UINT Width>
inline bool LowerPixelReductionBody(PixelExecution::Emitter& e,PixelExecution& ps,UINT save,
                                    const std::array<UINT,256>& partial)
{
    using Scope=PixelExecution::Scope;
    const bool quad=ps.beforeSelect==Scope::Quad || ps.beforeSelect==Scope::LiveQuad;
    constexpr bool wide=Width==64;
    const auto temporaryMask=[&](UINT dst) {
        return ps.CanSave(e,dst) && ps.TemporaryWord(e,dst) &&
               (!wide || ps.TemporaryWord(e,dst+1));
    };
    // A closed full-EXEC reduction can use the same participating
    // helper set as a ballot. Inside a branch or loop this requires
    // SM 6.7, never a quad read from a non-participating corner.
    if (e.waveSize!=Width || !e.masked || ps.scope!=Scope::Selected || !ps.join ||
        ps.drain || !ps.parents.empty() || !PixelCollectiveRegion(e,ps,quad,true) ||
        (!quad && ps.beforeSelect!=Scope::Covered && ps.beforeSelect!=Scope::Surviving) ||
        !temporaryMask(save)) return false;
    const auto start=e.pc;
    e.DefinePredicate(save);
    ps.selectedPredicates.set(save);
    e.body+=e.Mask(save)+"=active;scc=true;\n";
    e.state.scc=e.state.uniformScc=ps.localCompare=true;
    e.state.knownScc=1;
    UINT gate=save;
    LaneReduction<Width> r;
    bool read=false;
    // Static SCC loops replay each trip through the ordinary decoder.
    // Their latch must stay outside this straight-line region.
    auto end=ps.repeat ? (std::min)(ps.join,ps.repeat->edge) : ps.join;
    // The matching restore must execute on this same scalar edge.
    if (ps.flow.Selected()) end=(std::min)(end,ps.flow.arms.back().end);
    if (!ps.flow.loops.empty()) end=(std::min)(end,ps.flow.loops.back().end);
    while (e.pc<end && e.pc<e.code.size()/4) {
        const UINT op=e.Next();
        if (op==((wide ? 0xbefe0400u : 0xbefe0300u)|save)) {
            if (!read) return false;
            for (const auto target:ps.flow.destinations)
                if (target>=start && target<e.pc) return false;
            ps.uniformEnd=e.pc;
            ps.boundEnd=e.pc;
            return e.valid;
        }
        if ((op>>16)==0xbf8c && r.written.none()) {
            ps.Wait(e,op);
            if (!e.Instruction(op)) return false;
            continue;
        }
        if (compute_detail::FallthroughSopp(op) || op==0x7e000000) {
            if (!e.Instruction(op)) return false;
            continue;
        }
        if (read) return false;
        if (op>>23==(wide ? 0x10fu : 0x10eu) && r.written.none()) {
            const UINT dst=(op>>16)&127,a=op&255,b=(op>>8)&255;
            if ((a!=gate && b!=gate) || dst==save || !e.IsPredicate(a) || !e.IsPredicate(b) ||
                !temporaryMask(dst)) return false;
            e.body+=e.Mask(dst)+"="+e.Mask(a)+"&&"+e.Mask(b)+";\n";
            e.DefinePredicate(dst);
            ps.selectedPredicates.set(dst);
            gate=dst;
            // A scalar consumer needs a separate wave-wide nonzero
            // test. Never substitute the saved SCC or one lane's bit.
            e.state.scc=e.state.uniformScc=false;
            e.state.knownScc=-1;
            continue;
        }
        UINT words[2]{op,0};
        const bool ext=e.pc<end && compute_detail::ReadPod(e.code,e.pc*4,words[1]);
        const auto len=compute_detail::InstructionLength({words,ext ? 2u : 1u},0);
        if (!len || len>1+size_t(ext)) return false;
        if (len==2) ++e.pc;
        const UINT arg=len==2 ? words[1] : 0;
        if (r.written.none()) {
            if (!r.Seed(op,arg) || r.predicate!=gate || !e.state.v[r.source] ||
                e.state.PendingVector(r.source) || ps.outstanding[r.source]) return false;
        } else if (op>>8==0xd76000) {
            const UINT target=op&255, pair=wide ? target&~1u : target;
            if (!r.Read(op,arg,true) || pair==save || !ps.CanSave(e,pair) ||
                !ps.TemporaryWord(e,target)) return false;
            ps.selectedPredicates.reset(pair);
            e.pixelParentPredicates.reset(pair);
            if (r.dest==UINT_MAX) {
                // Wave64 often broadcasts the high half through an SGPR.
                // Its only consumer can be the reduction itself. Never
                // expose a host half-wave total as that intermediate.
                e.state.s[target]=compute_detail::rdna::Unknown;
                continue;
            }
            const auto kind=r.kind==19 ? PixelCollective::Minimum : r.kind==20 ?
                PixelCollective::Maximum : PixelCollective::BitOr;
            EmitPixelCollective(e,ps,kind,quad,r.source,r.dest,e.Mask(r.predicate));
            // MAX_U32 and OR have zero as the inactive-lane identity.
            // MIN_U32 uses all ones and cannot supply the same bound
            // for an empty participating set.
            e.state.s[r.dest]=kind!=PixelCollective::Minimum && ps.selectedU16[r.source] ?
                compute_detail::rdna::Unsigned16 : compute_detail::rdna::Data;
            // The intermediate values vary across lanes. Invalidate
            // old parent facts too, since EXEC was temporarily full.
            for (UINT i=0;i<256;++i) if (r.written[i]) {
                if (partial[i] || e.state.PendingVector(i) || ps.outstanding[i] ||
                    e.state.HasSpill(i)) return false;
                e.DefineVector(i,false);
                e.state.v.reset(i);
                e.quadSources.reset(i);
                ps.selectedUniform.reset(i);
                ps.selectedU16.reset(i);
                ps.oppositeUniform.reset(i);
                ps.incoming.reset(i);
                ps.firstArm.reset(i);
                ps.survivorInputs.reset(i);
            }
            read=true;
        } else if (!r.Step(op,arg)) return false;
    }
    return false;
}

inline bool LowerPixelReduction(PixelExecution::Emitter& e,PixelExecution& ps,UINT save,
                                const std::array<UINT,256>& partial)
{
    return e.waveSize==64 ? LowerPixelReductionBody<64>(e,ps,save,partial) :
                            LowerPixelReductionBody<32>(e,ps,save,partial);
}

// Full-EXEC Wave64 vertex reduction. LaneReduction proves that the
// final READLANE depends on every lane; the host wave has the same
// width, so one wave operation replaces the whole interval.
inline bool LowerVertexReduction(GraphicsWaveFlow::Emitter& e,GraphicsWaveFlow& flow,UINT save,
                                 LaneReduction<64>& r)
{
    // The wave operation masks contributions by active, so a
    // uniformly narrowed EXEC is as admissible as a full one; an
    // open arm is checked against the restore position below.
    // A loop body may contain the reduction: the interval checks below
    // keep the sequence straight-line and clear of latch, arm-end and
    // partition boundaries, and the loop retry recomputes body state
    // from the joined header state on every pass.
    if (e.waveSize!=64 || save>=106 || (save&1) || e.state.pendingScalar[save] ||
        e.state.pendingScalar[save+1] ||
        !(flow.Full() || flow.exec.kind==GraphicsWaveFlow::Kind::Subset ||
          flow.exec.kind==GraphicsWaveFlow::Kind::Uniform) ||
        flow.partition || flow.narrowing || flow.restore ||
        flow.alternate || flow.deferredBarrier || !flow.parked.empty()) return false;
    const auto domain=flow.exec;
    const auto start=e.pc;
    const auto end=e.code.size()/4;
    flow.Invalidate(save,2,true);
    flow.masks[save]=domain;
    e.DefinePredicate(save);
    e.body+=e.Mask(save)+"=active;scc=true;\n";
    e.state.scc=e.state.uniformScc=true;
    e.state.knownScc=1;
    for (;;) {
        if (e.pc>=end || !e.valid) return false;
        const UINT op=e.Next();
        if (op==(0xbefe0400u|save)) break;
        if (compute_detail::FallthroughSopp(op) || op==0x7e000000 || op>>16==0xbf8c) {
            if (!e.Instruction(op)) return false;
            continue;
        }
        UINT words[2]{op,0};
        const bool ext=e.pc<end && compute_detail::ReadPod(e.code,e.pc*4,words[1]);
        const auto len=compute_detail::InstructionLength({words,ext ? 2u : 1u},0);
        if (!len || len>1+size_t(ext)) return false;
        const UINT arg=len==2 ? words[1] : 0;
        if (len==2) ++e.pc;
        if (r.written.none()) {
            if (!r.Seed(op,arg) || r.predicate!=save || !e.state.v[r.source] ||
                e.state.PendingVector(r.source)) return false;
        } else if (op>>8==0xd76000) {
            const UINT target=op&255;
            if (!r.Read(op,arg,true) || (target&~1u)==save ||
                e.state.pendingScalar[target]) return false;
            if (r.dest==UINT_MAX) e.state.s[target]=compute_detail::rdna::Unknown;
        } else if (!r.Step(op,arg)) return false;
        if (op>>8!=0xd76000) {
            const UINT dst=op>>26==0x35 ? op&255 : (op>>17)&255;
            if (e.state.PendingVector(dst) || e.state.HasSpill(dst)) return false;
        }
    }
    if (r.dest>=106 || e.state.pendingScalar[r.dest]) return false;
    for (const auto& arm:flow.arms)
        if (arm.end<e.pc) return false;
    for (const auto& [header,edge]:flow.latches)
        if ((header>=start && header<e.pc) || (edge>=start && edge<e.pc)) return false;
    for (const auto& [entry,edge]:flow.partitions)
        if ((entry>=start && entry<e.pc) || (edge>=start && edge<e.pc)) return false;
    for (UINT i=0;i<256;++i) if (r.written[i]) {
        flow.Invalidate(i,1,false);
        for (auto& def:flow.definitions) def.words.reset(i);
        e.DefineVector(i,false);
        e.state.v.reset(i);
    }
    const UINT dst=r.dest;
    flow.Invalidate(dst,1,true);
    if (domain!=flow.exec) return false;
    flow.masks[dst&~1u]={};
    e.state.s[dst]=compute_detail::rdna::Data;
    e.state.wordWhen[dst]=e.state.wholeMask[dst]=0;
    const bool minimum=r.kind==19;
    const std::string identity=minimum ? "0xffffffffu" : "0u";
    const std::string operation=minimum ? "WaveActiveMin" :
                               r.kind==20 ? "WaveActiveMax" : "WaveActiveBitOr";
    e.body+="{uint total="+operation+"(active?"+e.V(r.source)+":"+identity+
            ");if(active)"+e.S(dst)+"=total;}\n";
    return e.valid;
}

} // namespace pc_compat::native_shader
