#pragma once

#include "native_graphics_flow.h"
#include "native_graphics_wave.h"

#include <array>
#include <bitset>
#include <map>

namespace pc_compat::native_shader {

// Prove progress independently of scheduling. An unsigned induction
// variable, incremented exactly once per trip, reaches even a changing
// limit if that limit has a proven small upper bound. The scalar compare
// must survive to CBRANCH_SCC0. The normal decoder checks every operand,
// descriptor and wait, and PixelFlow meets loop-carried definitions.
inline bool PixelExecution::SelectedCounter(Emitter& e,size_t edge) const
{
    if (e.waveSize!=32 || beforeSelect!=Scope::Covered || armPartition!=UINT_MAX ||
        armSaveEnd || e.state.spills || e.pixelPaths.size()!=flow.arms.size()) return false;
    for (const auto& arm:flow.arms) if (!arm.selected) return false;
    for (UINT i=0;i<256;++i) if (e.state.PendingVector(i)) return false;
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
            if (compared || (op>>16==0xbf06 ? !consumed :
                a>=106 || !increment[a] || !boundedOperand(b))) return false;
            compared=true;
            continue;
        }
        if (compared) return false;
        if (op>>26==0x3d) {
            const UINT kind=(op>>18)&255, dst=(op>>6)&127;
            if (kind!=2 && kind!=3 && (kind<8 || kind>12)) return false;
            const UINT width=1u<<(kind>=8 ? kind-8 : kind);
            if (dst+width>106) return false;
            for (UINT i=dst;i<dst+width;++i) {
                if (!CanSave(e,i) || Mask(e,i)!=Scope::Unknown) return false;
                written.set(i);
                increment.reset(i);
                bounded.reset(i);
                cleared.reset(i);
                first[i]=oneHot[i]=0;
            }
            continue;
        }
        const UINT dst=(op>>16)&127, kind=op>>23;
        const bool ff1=(op&0xff80ff00u)==0xbe801300u;
        if (dst>=106 || (!ff1 && kind!=0x100 && kind!=0x102 && kind!=0x107 && kind!=0x109 &&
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

// Within a full-EXEC Wave32 interval, each bit denotes one lane of
// CNDMASK's input. Unsigned min, max and OR are all idempotent, so a
// repeated contribution carries no extra weight. The caller owns the
// reaching scalar mask, the input VGPR and the EXEC save/restore.
struct PixelReduction {
    UINT source=0, predicate=0, dest=0, kind=0;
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
        for (UINT lane=0;lane<32;++lane) input[lane]=1u<<lane;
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
        if ((!dpp && a<256) || (binary && b<256)) return false;
        const auto left=values.find(dpp ? ext&255 : a-256);
        const auto right=binary ? values.find(b-256) : values.end();
        if (left==values.end() || (binary && right==values.end())) return false;
        UINT lo=0, hi=0;
        if (cross && (ext>>27 || !InlineBits((ext>>9)&511,lo) ||
                     !InlineBits((ext>>18)&511,hi))) return false;

        // Snapshot both sources before publishing any destination lane.
        // A masked write retains a real earlier definition of that lane.
        const auto previous=values.find(dst);
        Lanes result;
        for (UINT lane=0;lane<32;++lane) {
            UINT pick=lane;
            bool write=true, zero=false;
            if (cross) {
                const UINT selectors=(lane&8) ? hi : lo;
                pick=((lane^16)&16)|((selectors>>(4*(lane&7)))&15);
            } else if (dpp && a==250) {
                if (!Row(ext,lane,pick,write,zero)) return false;
            } else if (dpp) {
                // Fetch-inactive has no effect in a full-EXEC section.
                pick=(lane&24)|((ext>>(8+3*(lane&7)))&7);
            }
            if (!write) {
                if (previous==values.end()) return false;
                result[lane]=previous->second[lane];
                continue;
            }
            // Bound-control zero contributes no bits to OR or MAX.
            // It cannot stand in for the all-ones identity of MIN.
            if (zero && allOnes) return false;
            result[lane]=zero ? 0u : left->second[pick];
            if (binary) result[lane]|=right->second[lane];
        }
        values.insert_or_assign(dst,result);
        written.set(dst);
        if (binary) kind=tag;
        return true;
    }

    bool Read(UINT op, UINT ext)
    {
        UINT lane=0;
        if (finished || !kind || op>>8!=0xd76000 || (op&255)>=106 ||
            ext>>18 || (ext&511)<256 || !InlineBits((ext>>9)&511,lane) || lane>=32)
            return false;
        const auto it=values.find(ext&255);
        if (it==values.end() || it->second[lane]!=UINT_MAX) return false;
        dest=op&255;
        finished=true;
        return true;
    }

private:
    using Lanes=std::array<UINT,32>;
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
        if (ctrl<=0xff) pick=(lane&28)|((ctrl>>(2*(lane&3)))&3);
        else if (n && ctrl>=0x101 && ctrl<=0x12f) {
            if (ctrl<0x110) inside=pos+n<16;
            else if (ctrl<0x120) inside=pos>=n;
            pick=(lane&16)|((ctrl<0x110 ? pos+n : pos-n)&15);
        } else if (ctrl==0x140 || ctrl==0x141) pick=lane^(ctrl==0x140 ? 15u : 7u);
        else if ((ctrl&0x1f0)==0x150) pick=(lane&16)|n;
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
// 32 and issue the reduction on every participating invocation. WQM
// includes helpers, which QuadRead can see and WaveActive cannot. Fold
// each quad before the wave op, then broadcast back from non-helpers.
enum class PixelCollective { Minimum, Maximum, BitOr, First };

inline void EmitPixelCollective(PixelExecution::Emitter& e,PixelCollective kind,bool quad,
                                UINT source,UINT dest,const std::string& predicate)
{
    const bool minimum=kind==PixelCollective::Minimum,maximum=kind==PixelCollective::Maximum;
    const bool first=kind==PixelCollective::First;
    const std::string identity=minimum ? "0xffffffffu" : "0u";
    const std::string operation=minimum ? "WaveActiveMin" : maximum ? "WaveActiveMax" : "WaveActiveBitOr";
    const auto fold=[&](const std::string& value) {
        for (const auto axis:{"X","Y"}) {
            const auto other="QuadReadAcross"+std::string(axis)+"("+value+")";
            e.body+=value+"="+(!minimum && !maximum ? value+"|"+other :
                (minimum ? "min(" : "max(")+value+","+other+")")+";\n";
        }
    };
    e.body+="{uint contribution="+predicate+"?"+e.V(source)+":"+identity+";\n";
    if (first) {
        // Keep the lane number and the word together. A quad with no
        // active pixels contributes no candidate. Each covered corner
        // represents the same candidate when voting for the whole wave.
        e.body+="uint candidate=active?WaveGetLaneIndex():0xffffffffu;\n";
        if (quad) for (const auto axis:{"X","Y"}) {
            e.body+="{uint2 peer=QuadReadAcross"+std::string(axis)+"(uint2(candidate,contribution));"
                    "if(peer.x<candidate){candidate=peer.x;contribution=peer.y;}}\n";
        }
    } else if (quad) fold("contribution");
    e.body+="uint part=WaveGetLaneIndex()>>5u;uint total="+identity+";\n"
            "[unroll]for(uint i=0u;i<4u;i++){if(i*32u<WaveGetLaneCount()){";
    if (first)
        e.body+="uint winner=WaveActiveMin(part==i?candidate:0xffffffffu);"
                "uint chunk=WaveActiveBitOr(part==i&&candidate==winner?contribution:0u);";
    else e.body+="uint chunk="+operation+"(part==i?contribution:"+identity+");";
    e.body+="if(part==i)total=chunk;}}\n";
    if (quad) {
        e.body+="total=IsHelperLane()?"+identity+":total;\n";
        fold("total");
    }
    e.body+="if(active)"+e.S(dest)+"=total;}\n";
}

// SelectedBranch only admits a scalar condition proven uniform on the
// selected EXEC. Within such an arm WaveActive sees all the contributors
// of each participating guest wave. QuadRead cannot see a helper on a
// different edge, so keep WQM collectives in converged code.
inline bool PixelCollectiveRegion(const PixelExecution::Emitter& e,const PixelExecution& ps,bool quad)
{
    if (!ps.flow.Open()) return true;
    if (quad || !ps.flow.Selected() || !ps.flow.loops.empty() || ps.repeat ||
        ps.armSaveEnd || ps.armPartition!=UINT_MAX || e.pc>ps.join ||
        e.pixelPaths.size()!=ps.flow.arms.size()) return false;
    // READFIRSTLANE can vote on a smaller EXEC inside a uniform arm.
    // Walk the actual saved predicates back to the outer EXECZ. Each
    // child must restore its own parent before the parent can rejoin.
    // A full-EXEC reduction still rejects nesting in LowerPixelReduction.
    size_t outer=ps.join;
    for (auto it=ps.parents.rbegin();it!=ps.parents.rend();++it) {
        if (it->sharedRestore || it->join<=outer || it->mask>=106 ||
            !it->predicates[it->mask] || ps.Mask(e,it->mask)!=PixelExecution::Scope::Selected)
            return false;
        outer=it->join;
    }
    for (const auto& arm:ps.flow.arms)
        if (!arm.selected || e.pc>arm.end || arm.end>outer) return false;
    return true;
}

inline bool PixelFirstLane(PixelExecution::Emitter& e,PixelExecution& ps,UINT op,UINT src,UINT dst)
{
    using Scope=PixelExecution::Scope;
    const bool quad=ps.beforeSelect==Scope::Quad || ps.beforeSelect==Scope::LiveQuad;
    if (e.waveSize!=32 || ps.drain || !PixelCollectiveRegion(e,ps,quad) ||
        (!quad && ps.beforeSelect!=Scope::Covered && ps.beforeSelect!=Scope::Surviving) ||
        !ps.CanSave(e,dst) || !ps.TemporaryWord(e,dst)) return false;
    const auto end=ps.flow.Selected() ? (std::min)(ps.join,ps.flow.arms.back().end) : ps.join;
    if (op>>26==0x35 && ((op&0xff00) || e.pc>=end || e.Next()!=src)) return false;
    EmitPixelCollective(e,PixelCollective::First,quad,src-256,dst,"active");
    e.state.s[dst]=compute_detail::rdna::Data;
    e.pixelParentPredicates.reset(dst);
    ps.selectedPredicates.reset(dst);
    ps.uniformEnd=e.pc;
    return e.valid;
}

// Interpret the full-EXEC interval in lane space. Only a proven complete
// reduction can escape via READLANE. The old EXEC remains the guard of
// the surrounding selected region, including the EXECZ bypass.
inline bool LowerPixelReduction(PixelExecution::Emitter& e,PixelExecution& ps,UINT save,
                                const std::array<UINT,256>& partial)
{
    using Scope=PixelExecution::Scope;
    const bool quad=ps.beforeSelect==Scope::Quad || ps.beforeSelect==Scope::LiveQuad;
    if (e.waveSize!=32 || !e.masked || ps.scope!=Scope::Selected || !ps.join ||
        ps.drain || !ps.parents.empty() || !PixelCollectiveRegion(e,ps,quad) ||
        (!quad && ps.beforeSelect!=Scope::Covered && ps.beforeSelect!=Scope::Surviving) ||
        !ps.CanSave(e,save) || !ps.TemporaryWord(e,save)) return false;
    const auto start=e.pc;
    e.DefinePredicate(save);
    ps.selectedPredicates.set(save);
    e.body+=e.Mask(save)+"=active;scc=true;\n";
    e.state.scc=e.state.uniformScc=ps.localCompare=true;
    e.state.knownScc=1;
    UINT gate=save;
    PixelReduction r;
    bool read=false;
    // Static SCC loops replay each trip through the ordinary decoder.
    // Their latch must stay outside this straight-line region.
    auto end=ps.repeat ? (std::min)(ps.join,ps.repeat->edge) : ps.join;
    // The matching restore must execute on this same scalar edge.
    if (ps.flow.Selected()) end=(std::min)(end,ps.flow.arms.back().end);
    while (e.pc<end && e.pc<e.code.size()/4) {
        const UINT op=e.Next();
        if (op==(0xbefe0300u|save)) {
            if (!read) return false;
            for (const auto target:ps.flow.destinations)
                if (target>=start && target<e.pc) return false;
            ps.uniformEnd=e.pc;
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
        if (op>>23==0x10e && r.written.none()) {
            const UINT dst=(op>>16)&127,a=op&255,b=(op>>8)&255;
            if ((a!=gate && b!=gate) || dst==save || !e.IsPredicate(a) || !e.IsPredicate(b) ||
                !ps.CanSave(e,dst) || !ps.TemporaryWord(e,dst)) return false;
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
            if (!r.Read(op,arg) || r.dest==save || !ps.CanSave(e,r.dest) ||
                !ps.TemporaryWord(e,r.dest)) return false;
            const auto kind=r.kind==19 ? PixelCollective::Minimum : r.kind==20 ?
                PixelCollective::Maximum : PixelCollective::BitOr;
            EmitPixelCollective(e,kind,quad,r.source,r.dest,e.Mask(r.predicate));
            e.state.s[r.dest]=compute_detail::rdna::Data;
            ps.selectedPredicates.reset(r.dest);
            e.pixelParentPredicates.reset(r.dest);
            // The intermediate values vary across lanes. Invalidate
            // old parent facts too, since EXEC was temporarily full.
            for (UINT i=0;i<256;++i) if (r.written[i]) {
                if (partial[i] || e.state.PendingVector(i) || ps.outstanding[i] ||
                    e.state.HasSpill(i)) return false;
                e.DefineVector(i,false);
                e.state.v.reset(i);
                e.quadSources.reset(i);
                ps.selectedUniform.reset(i);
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

} // namespace pc_compat::native_shader
