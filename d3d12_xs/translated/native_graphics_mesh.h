#pragma once

#include "native_graphics_io.h"
#include "native_mesh_counts.h"

namespace pc_compat::native_shader {

// NGG exports one vertex and one primitive per participating group lane.
// The record describes capacity. GS_ALLOC_REQ supplies the number of
// valid entries. An unknown allocation cannot use capacity as a substitute.
struct MeshExports {
    UINT lanes=0, maxVertices=0, maxPrimitives=0, vertices=0, primitives=0;
    bool indices=false, distance=false;
    UINT localWords=0, firstLaneWords=0;
    bool localWrites=false;
    UINT exchangeWords=0;
    std::vector<UINT> exchangeSources;
    std::string exchangeReads;

    bool Prepare(compute_detail::rdna::Emitter& e, Bytes psv)
    {
        using compute_detail::ReadPod;
        const auto io=e.program.io;
        std::array<uint16_t,4> limits{};
        UINT lds=0;
        if (!ReadPod(io,0x448,limits) ||
            !ReadPod(e.program.payload,e.program.record+76,lds) || lds%4 || lds>28672) return false;
        lanes=limits[0];
        maxVertices=limits[1];
        maxPrimitives=limits[2];
        const UINT topology=limits[3]>>8;
        if (!lanes || lanes>128 || !maxVertices || maxVertices>256 ||
            !maxPrimitives || maxPrimitives>256 || topology!=2) return false;
        if (!psv.empty()) {
            UINT size=0, bounds=0;
            std::array<UINT,3> groupSize{};
            if (!ReadPod(psv,0,size) || size<48 || !ReadPod(psv,16,bounds) ||
                (bounds&65535)!=maxVertices || (bounds>>16)!=maxPrimitives ||
                !ReadPod(psv,40,groupSize) || groupSize!=std::array<UINT,3>{lanes,1,1}) return false;
        }
        e.threads=lanes;
        e.localWords=localWords=lds/4;
        return true;
    }

    // Track the provenance of a logical group lane, and of the two
    // counts packed into M0. An SGPR overwrite invalidates proofs that
    // depended on its previous contents, even when the number is reused.
    using Emitter=compute_detail::rdna::Emitter;
    enum Tag { None, Wave, Low, Local, Lane, Selected, Shifted, Counts, Complement, Cull,
               Masked, Positive, FirstWord, RejectMask, RejectFlag, LanePlus, VaryingWord, ScaledLane };
    struct Fact {
        Tag tag=None;
        UINT v=UINT_MAX,p=UINT_MAX,mask=UINT_MAX;
        // Masked carries may-set bits and must-set bits. Positive
        // instead carries an inclusive numeric upper bound and min=1.
        UINT upper=UINT_MAX, required=0;
        MeshCountLimits limits{};
    };
    std::array<Fact,256> vg{};
    std::array<Fact,128> sg{};
    Fact allocation;
    MeshCountLimits sccLimits;
    MeshGroupValues group;
    bool merged=true, uniform=true, allocated=false, broadcast=false, nullPos=false, nullPrim=false;
    bool position=false, checkExports=false;
    UINT written=0;
    size_t clipPc=0;
    UINT clipWords=0;

    // Only EXEC intersections can be suspended for a group rendezvous.
    // Scalar paths and loop iterations may differ between guest waves.
    template<class Flow> static bool ExchangeScope(const Flow& flow)
    {
        if (!flow.Selected() || !flow.loops.empty() || flow.partition) return false;
        for (const auto& arm:flow.arms)
            if (arm.forward || (arm.branch!=Flow::Branch::Exec &&
                                arm.branch!=Flow::Branch::Subset)) return false;
        return true;
    }

    template<class Flow> bool CanExchange(const Emitter& e,const Flow& flow) const
    {
        if ((e.waveSize!=32 && e.waveSize!=64) || primitiveEnd) return false;
        if (!flow.Full()) {
            if (!e.masked || !ExchangeScope(flow) || flow.deferredBarrier ||
                flow.narrowing || flow.restore || flow.alternate) return false;
            // A parked scalar in this scope has a local HLSL declaration.
            for (const auto& save:flow.parked) if (save.depth) return false;
        } else if (e.masked || e.guarded || flow.Open()) return false;
        return true;
    }

    // An inactive child still has to execute its parent's MOV to EXEC.
    // Record the number of entered guards per invocation as the braces
    // close. Every path assigns the depth, including an empty outer wave.
    // The innermost mask remains in active throughout the rendezvous.
    bool nestedExchange=false;
    size_t meshNextWords=0;
    bool usesVote=false, usesReductionLoop=false;
    template<class Park> void SuspendExchange(Emitter& e,size_t depth,Park park)
    {
        if (depth<=1) {
            if (depth) e.body+="}\n";
            return;
        }
        nestedExchange=true;
        e.body+="meshDepth="+std::to_string(depth)+"u;\n";
        while (depth) {
            e.body+="}else{meshDepth="+std::to_string(--depth)+"u;}\n";
            park(depth);
        }
    }

    void SuspendExchange(Emitter& e,size_t depth)
    {
        SuspendExchange(e,depth,[](size_t){});
    }

    static void ResumeExchange(Emitter& e,size_t depth)
    {
        for (size_t i=1;i<depth;++i)
            e.body+="if(meshDepth>="+std::to_string(i)+"u){\n";
        if (depth) e.body+="if(active){\n";
    }

    // Each site owns its words until shader retirement. Slow readers in
    // one host wave cannot race a subsequent exchange in another.
    bool ReserveWaveWord(const Emitter& e,std::string& slot)
    {
        slot="firstWords["+e.Bits(firstLaneWords)+"+lane/"+e.Bits(e.waveSize)+"]";
        firstLaneWords+=(lanes+e.waveSize-1)/e.waveSize;
        return localWords+firstLaneWords+exchangeWords<=28672/4;
    }

    // An EXEC intersection proved that no lane outside this domain can
    // contribute to VCC. A varying predicate still needs the guest wave's
    // OR, including bits in another host wave. Suspend every open guard
    // so even waves that skipped the entire block reach both barriers.
    template<class Flow> bool Vote(Emitter& e,Flow& flow,UINT op)
    {
        const auto depth=flow.arms.size();
        if (!e.masked || !flow.Selected() || !e.IsPredicate(106) ||
            flow.masks[106].definition!=flow.exec.definition || e.waveSize!=64 ||
            primitiveEnd || flow.deferredBarrier || flow.narrowing || flow.restore ||
            flow.alternate || flow.partition) return false;
        for (const auto& save:flow.parked) if (save.depth) return false;
        for (const auto& arm:flow.arms)
            if (arm.sharedRestore || (arm.branch!=Flow::Branch::Exec &&
                arm.branch!=Flow::Branch::Subset && arm.branch!=Flow::Branch::Scalar)) return false;
        // Guest waves need not take the same number of trips. Move
        // only the group reduction to a converged preheader, and only
        // for an invariant SGPR intersected with this exact entry EXEC.
        // Latch checks writes on every path, including after the vote.
        std::string predicate="mask[106]";
        if (!flow.loops.empty()) {
            const auto& loop=flow.loops.front();
            if (flow.loops.size()!=1 || loop.advance || loop.exits || !loop.candidate ||
                loop.depth!=depth || loop.domain!=flow.exec || e.pc+1+(op&65535)>loop.edge)
                return false;
            const auto& vote=*loop.candidate;
            if (flow.hoistedVote && flow.hoistedVote->header==loop.header) {
                if (*flow.hoistedVote!=vote) return false;
                flow.meshVote=true;
                return true;
            }
            predicate=(vote.invert ? "!" : "")+e.Mask(vote.source);
            flow.hoistedVote=vote;
        }
        const auto start=e.body.size();
        std::string slot;
        if (!ReserveWaveWord(e,slot)) return false;
        SuspendExchange(e,depth,[&](size_t index){flow.SuspendForward(e,index);});
        e.body+="if((lane&63u)==0u)"+slot+"=0u;\nGroupMemoryBarrierWithGroupSync();\n";
        if (depth>1) e.body+="if(meshDepth=="+std::to_string(depth)+"u)";
        e.body+="if(active)if("+predicate+")InterlockedOr("+slot+",1u);\n"
                "GroupMemoryBarrierWithGroupSync();\nmeshAny="+slot+"!=0u;\n";
        // The innermost guard may be a scalar edge. EXEC alone would
        // erroneously resume lanes that bypassed that edge.
        if (depth==1) ResumeExchange(e,depth);
        else for (size_t i=1;i<=depth;++i)
            e.body+="if(meshDepth>="+std::to_string(i)+"u){\n";
        if (!flow.loops.empty()) {
            auto& loop=flow.loops.front();
            std::rotate(e.body.begin()+loop.body,e.body.begin()+start,e.body.end());
            loop.body+=e.body.size()-start;
        }
        usesVote=flow.meshVote=true;
        return true;
    }

    // Run the loop on the entire group. Remember which enclosing guards
    // each lane actually entered, including inactive lanes in scalar arms.
    // The fixed-point pass can discard this prefix along with the loop.
    template<class Flow> bool EnterReductionLoop(Emitter& e,Flow& flow)
    {
        auto& loop=flow.loops.front();
        if (flow.loops.size()!=1 || !loop.advance || loop.retired || loop.exits ||
            loop.depth!=flow.arms.size() || loop.domain!=flow.exec ||
            !loop.rendezvous.empty() || flow.hoistedVote || !loop.depth) return false;
        for (const auto& arm:flow.arms)
            if (arm.tail || arm.displaced || arm.branch==Flow::Branch::Predicated ||
                (arm.forward && (arm.branch!=Flow::Branch::Scalar || !arm.forward->fallthrough ||
                 arm.forward->pending.empty() || arm.forward->pending.begin()->first<=loop.edge)))
                return false;
        constexpr std::string_view start="[loop]do{\n";
        if (e.body.compare(loop.body,start.size(),start)!=0) return false;
        const auto prefix=e.body.substr(loop.body+start.size());
        e.body.resize(loop.body);
        for (size_t i=loop.depth;i;--i) {
            e.body+="meshLoopDepth=max(meshLoopDepth,"+std::to_string(i)+"u);}\n";
            // Both the fallthrough and the skipped block still own
            // their pending PC here, before the parent closes. A retry
            // discards this assignment, so keep the source name intact
            // until Latch actually commits the converged loop.
            const auto& arm=flow.arms[i-1];
            if (i>1 && arm.forward && !arm.suspended)
                e.body+=flow.MeshNext(i-1)+"="+arm.forward->name+";\n";
        }
        meshNextWords=flow.meshNextWords;
        e.body+="meshRun=meshLoopDepth=="+std::to_string(loop.depth)+"u&&active;\n"
                "[loop]do{\nif(meshRun){\n"+prefix;
        usesReductionLoop=true;
        loop.rendezvous="firstWords["+e.Bits(firstLaneWords++)+"]";
        return true;
    }

    // Symbolically evaluate the guest's whole-wave section, including
    // cross-row permutations and SGPR broadcasts between the two halves.
    // Only a READLANE depending on all 64 inputs can become a group atomic.
    template<class Flow,class Reduction> bool Reduce(Emitter& e,Flow& flow,UINT save,Reduction& r)
    {
        const auto depth=flow.arms.size();
        const bool loop=!flow.loops.empty();
        if (e.waveSize!=64 || lanes%64 || save>=106 || (save&1) || primitiveEnd ||
            flow.narrowing || flow.restore || flow.alternate || flow.partition || flow.deferredBarrier ||
            !flow.parked.empty() || e.state.pendingScalar[save] || e.state.pendingScalar[save+1] ||
            (loop ? !flow.Selected() : !CanExchange(e,flow))) return false;
        const auto domain=flow.exec;
        const auto start=e.pc;
        auto end=e.code.size()/4;
        if (depth) end=(std::min)(end,flow.arms.back().end);
        if (loop) end=(std::min)(end,flow.loops.front().edge);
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
                    e.state.PendingVector(r.source) || e.state.HasSpill(r.source)) return false;
            } else if (op>>8==0xd76000) {
                const UINT dst=op&255;
                if (!r.Read(op,arg) || (dst&~1u)==save || e.state.pendingScalar[dst]) return false;
            } else if (!r.Step(op,arg)) return false;
            if (op>>8!=0xd76000) {
                const UINT dst=op>>26==0x35 ? op&255 : (op>>17)&255;
                if (e.state.PendingVector(dst) || e.state.HasSpill(dst)) return false;
            }
        }
        if (r.dest>=106) return false;
        for (const auto& [header,edge]:flow.latches)
            if ((header>=start && header<e.pc) || (edge>=start && edge<e.pc)) return false;
        // Scratch VGPRs have per-lane values, not the final scalar result.
        // Invalidate them even in the bypass of a suspended EXEC region.
        for (UINT i=0;i<256;++i) if (r.written[i]) {
            flow.Invalidate(i,1,false);
            for (auto& def:flow.definitions) def.words.reset(i);
            e.DefineVector(i,false);
            e.state.v.reset(i);
            group.Vector(i,true);
            vg[i]={};
        }
        const UINT dst=r.dest;
        flow.Invalidate(dst,1,true);
        if (domain!=flow.exec) return false;
        flow.masks[dst&~1u]={};
        zeroOutside.reset(dst&~1u);
        group.Scalar(dst,true);
        if (dst==3) merged=false;
        const auto clobber=[&](Fact& x) {
            if (x.v==dst || x.p==dst || x.mask==dst || x.limits.Uses(dst)) x={};
        };
        for (auto& x:sg) clobber(x);
        for (auto& x:vg) clobber(x);
        clobber(allocation);
        sg[dst]={};
        sccLimits={};
        e.state.s[dst]=compute_detail::rdna::Data;
        e.state.wordWhen[dst]=e.state.wholeMask[dst]=0;
        if (loop) {
            if (!EnterReductionLoop(e,flow)) return false;
            e.body+="}\n";
        } else SuspendExchange(e,depth);
        std::string slot;
        if (!ReserveWaveWord(e,slot)) return false;
        const std::string atomic=r.kind==19 ? "InterlockedMin" :
                                 r.kind==20 ? "InterlockedMax" : "InterlockedOr";
        const auto run=loop ? "meshRun" : "active";
        e.body+="if((lane&63u)==0u)"+slot+(r.kind==19 ? "=~0u;\n" : "=0u;\n")+
                "GroupMemoryBarrierWithGroupSync();\nif("+run+")"+atomic+
                "("+slot+","+e.V(r.source)+");\nGroupMemoryBarrierWithGroupSync();\n";
        if (loop) e.body+="if(meshRun){\n";
        else ResumeExchange(e,depth);
        e.body+=e.S(dst)+"="+slot+";\n";
        return e.valid;
    }

    // DS_SWIZZLE reads the VGPR of another guest invocation, not LDS.
    // In a mesh group SV_GroupIndex supplies the guest lane even when a
    // wave spans two host waves. Snapshot a run of independent exchanges
    // together, sharing a row across different selectors of one source.
    template<class Flow> bool Swizzle(Emitter& e,UINT op,const Flow& flow)
    {
        const UINT arg=e.Next(), src=arg&255, dst=arg>>24;
        if (!e.valid || (arg&0xffff00) || e.state.PendingVector(dst) ||
            !CanExchange(e,flow)) return false;
        if (e.Read(256+src,0).empty() || !e.valid) return false;
        const auto it=std::find(exchangeSources.begin(),exchangeSources.end(),src);
        const UINT row=static_cast<UINT>(it-exchangeSources.begin());
        if (it==exchangeSources.end()) exchangeSources.push_back(src);
        exchangeWords=(std::max)(exchangeWords,(row+1)*lanes);
        if (exchangeWords+localWords+firstLaneWords>28672/4) return false;
        const auto pick=(op&0x8000) ?
            "(lane&~3u)|(("+e.Bits(op&255)+">>((lane&3u)*2u))&3u)" :
            "((lane&"+e.Bits((op&31)|~31u)+")|"+e.Bits((op>>5)&31)+")^"+e.Bits((op>>10)&31);
        // Missing lanes of a partial group and lanes outside EXEC supply
        // zero per the ISA. Clamp the actual index before the HLSL select.
        const auto read="meshExchange["+e.Bits(row*lanes)+"+";
        exchangeReads+="{uint k="+pick+";"+e.V(dst)+"="+
            (lanes%32 ? "k<"+e.Bits(lanes)+"?"+read+"min(k,"+e.Bits(lanes-1)+")]:0u" :
                        read+"k]")+";}\n";
        e.DefineVector(dst,e.state.packed[src]);
        e.state.IssueLocal(dst,1);
        UINT next=0;
        if ((flow.Full() || e.pc<flow.arms.back().end) &&
            compute_detail::ReadPod(e.code,e.pc*4,next) && next>>16==0xd8d4) return true;
        SuspendExchange(e,flow.arms.size());
        for (UINT i=0;i<exchangeSources.size();++i)
            e.body+="meshExchange["+e.Bits(i*lanes)+"+lane]="+
                    (e.masked ? "active?"+e.V(exchangeSources[i])+":0u" : e.V(exchangeSources[i]))+";\n";
        e.body+="GroupMemoryBarrierWithGroupSync();\n";
        if (e.masked) e.body+="if(active){\n";
        e.body+=exchangeReads;
        if (e.masked) e.body+="}\n";
        // Later runs may reuse the same rows only after all readers finish.
        e.body+="GroupMemoryBarrierWithGroupSync();\n";
        ResumeExchange(e,flow.arms.size());
        exchangeSources.clear();
        exchangeReads.clear();
        return e.valid;
    }

    // A guarded primitive producer and its consumer use different bounds:
    // a lane's VGPR count need not equal its wave's first-lane SGPR count.
    // Guard the straight-line index unpack and its EXP together. A missing
    // producer leaves meshPrimReady false for the existing group check.
    size_t primitiveEnd=0;
    template<class Flow> bool PrimitiveGuard(Emitter& e,Flow& flow,UINT op)
    {
        if (!primitiveEnd) {
            if (!checkExports || !nullPrim || allocation.tag!=Counts ||
                flow.arms.size()!=1 || flow.arms.back().branch!=Flow::Branch::Exec ||
                !flow.Prefix(flow.exec.lane,allocation.p) || flow.Filter()!=allocation.mask ||
                op>>16!=0xd548) return true;
            UINT arg=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4+4,arg)) return false;
            const UINT src=arg&511;
            if (src<256 || e.state.v[src-256]) return true;
            for (const auto& def:flow.guardedExports) {
                if (!flow.Prefix(def.domain.lane,def.domain.count) || !def.words[src-256]) continue;
                if (!e.masked || e.state.conditional.any()) return false;
                primitiveEnd=flow.arms.back().end;
                e.state.conditional.set(src-256);
                e.body+="if(meshGuard"+std::to_string(def.domain.definition)+"){\n";
                break;
            }
            if (!primitiveEnd) return false;
        }
        if (e.pc+2==primitiveEnd) return op==0xf8000941;
        if (e.pc+2>primitiveEnd) return false;
        // Only bit extraction, masking, compare, predicate OR and select.
        // The normal decoders still validate every operand and wait. A
        // temporary skipped by this guard must not survive the EXEC join.
        if ((op>>16)==0xd548 || (op>>16)==0xd501)
            flow.arms.back().incoming.v.reset(op&255);
        else if (op>>25==0x1b)
            flow.arms.back().incoming.v.reset((op>>17)&255);
        else if (op>>17!=0x3ec3 && op>>16!=0xd4c3 && op>>23!=0x111) return false;
        return true;
    }

    // A Boolean held by the selected lanes is a complete guest mask
    // only if all unrepresented bits are known clear. A compare clears
    // inactive bits. A complement against all ones loses that property.
    std::bitset<128> zeroOutside;
    size_t maskDomain=0;
    bool countable=false;
    template<class Flow> bool Observe(Emitter& e,Flow& flow)
    {
        using compute_detail::ReadPod;
        UINT op=0,arg=0;
        if (!ReadPod(e.code,e.pc*4,op)) return false;
        if ((op&0xfffe8000u)==0xbf860000u && flow.masks[106].kind==Flow::Kind::Confined &&
            !Vote(e,flow,op)) return false;
        meshNextWords=flow.meshNextWords;
        if (!PrimitiveGuard(e,flow,op)) return false;
        const bool selected=e.waveSize==64 && ExchangeScope(flow);
        if (!selected || maskDomain!=flow.exec.definition) zeroOutside.reset();
        maskDomain=flow.exec.definition;
        const auto confined=[&](UINT reg) {
            return reg==126 || reg==128 || (reg<=106 && zeroOutside[reg] && e.IsPredicate(reg));
        };
        // Read the source provenance before a scalar destination aliases it.
        countable=selected && (op&0xff80ff00)==0xbe801000 && confined(op&255);
        // An incoming value remains valid through a split only if neither
        // path writes it. Never publish one arm's definition at the join.
        // Packing within the proven singleton is local to that same arm.
        const bool whole=flow.Full() && !flow.Open();
        group.whole=whole;
        if (whole) group.divergent=false;
        else sccLimits={};
        const bool straight=flow.Full() && flow.loops.empty() && flow.arms.size()==1 &&
            !flow.arms.front().forward && (flow.arms.front().branch==Flow::Branch::Scalar ||
                                           flow.arms.front().branch==Flow::Branch::Else);
        group.EnterScalarEdge(straight ? flow.arms.front().end : 0);
        const auto scalar=[&](UINT dst,Fact value=Fact{}) {
            zeroOutside.reset(dst&~1u);
            if (!whole && value.tag!=None) {
                const bool pack=value.tag==Shifted || value.tag==Counts;
                if (!pack || flow.arms.size()!=1 || flow.arms.front().branch!=Flow::Branch::Exec)
                    value={};
            }
            if (dst==3) merged=false;
            const auto invalidate=[&](Fact& x) {
                if (x.v==dst || x.p==dst || x.mask==dst || x.limits.Uses(dst)) x={};
            };
            for (auto& x:sg) invalidate(x);
            for (auto& x:vg) invalidate(x);
            invalidate(allocation);
            invalidate(value);
            if (sccLimits.Uses(dst)) sccLimits={};
            sg[dst]=value;
        };
        const UINT family=op>>26, dst=(op>>16)&127, a=op&255, b=(op>>8)&255;
        if (op>>30==2) {
            const UINT tag=op>>23,head=op>>16;
            group.ScalarOp(op,(op&0xff80ffff)==0x9380ff03 && merged);
            if (tag!=0x160 && tag!=0x10a && tag!=0x10b &&
                !(tag==0x17d && (b==3 || b==4)) && head!=0xbf80 && head!=0xbf8c)
                sccLimits={};
            // SOPK comparisons read the field named SDST and write SCC
            // only. On the non-rejecting edge an unsigned GT comparison
            // bounds a count even when the limit exceeds inline literals.
            if (whole && dst<106 && tag>=0x169 && tag<=0x16e) {
                const UINT limit=op&65535;
                if (tag==0x16b) sccLimits.limits[0]={dst,limit,false};
                if (tag==0x16c && limit) sccLimits.limits[0]={dst,limit-1,false};
                if ((tag==0x169 && !limit) || (tag==0x16d && limit==1) ||
                    (tag==0x16e && !limit)) sccLimits.limits[0]={dst,UINT_MAX,true};
            }
            if (whole && (head==0xbf06 || head==0xbf08 || head==0xbf0a)) {
                // For "x == 0" and "x > n", a false comparison proves
                // x is positive and x <= n respectively. Accept swapped
                // operands and constants materialized in an SGPR.
                UINT literal=0;
                if ((a==255 || b==255) && !ReadPod(e.code,e.pc*4+4,literal)) return false;
                const auto compare=[&](UINT word,UINT limit,bool greater) {
                    UINT bits=0;
                    if (word>=106 || !e.state.Constant(limit,literal,bits)) return;
                    if (greater) sccLimits.limits[0]={word,bits,false};
                    else if (!bits) sccLimits.limits[0]={word,UINT_MAX,true};
                    else if (bits==1 && sg[word].tag==RejectFlag) sccLimits=sg[word].limits;
                };
                if (head!=0xbf0a) compare(a,b,head==0xbf08);
                if (head!=0xbf08 && !sccLimits.Known()) compare(b,a,head==0xbf0a);
            }
        }
        if (op==0xbf8a0000 && flow.Full() && !flow.Open()) localWrites=false;
        if (family==0x36) {
            if (!ReadPod(e.code,e.pc*4+4,arg)) return false;
            const UINT kind=(op>>18)&255, dest=arg>>24;
            if (op>>16==0xd8d4) {
                group.Vector(dest,true);
                vg[dest]={};
            } else if (!localWords) return false;
            else if (kind>=54 && kind<=56) {
                const UINT width=kind==54 ? 1u : 2u;
                if (localWrites || e.state.PendingVector(arg&255) || dest+width>256) return false;
                group.Vector(dest,true,width);
                for (UINT i=dest;i<dest+width;++i) {
                    if (e.state.PendingVector(i)) return false;
                    vg[i]={};
                }
            } else if (kind>=13 && kind<=15) {
                // A subsequent cross-lane read needs a converged LDS
                // barrier even when one guest wave spans two host waves.
                localWrites=true;
            } else return false;
        } else if ((op&~0x000c0fffu)==0xdc308000) {
            if (!ReadPod(e.code,e.pc*4+4,arg)) return false;
            constexpr UINT widths[]{1,2,4,3};
            const UINT start=arg>>24, end=start+widths[(op>>18)&3];
            if (end>256) return false;
            group.Vector(start,true,end-start);
            for (UINT i=start;i<end;++i) vg[i]={};
        } else if (family==0x3d) {
            const UINT k=(op>>18)&255, start=(op>>6)&127;
            if (!ReadPod(e.code,e.pc*4+4,arg)) return false;
            const UINT base=(op&63)*2;
            bool varies=group.Varying(arg>>25);
            for (UINT i=0;i<(k<8 ? 2u : 4u);++i) varies|=group.Varying(base+i);
            group.Scalar(start,varies,1u<<(k&7));
            for (UINT i=0;i<(1u<<(k&7)) && start+i<128;++i) scalar(start+i);
        } else if (family==0x38 || family==0x3a || family==0x3c) {
            if (!ReadPod(e.code,e.pc*4+4,arg)) return false;
            const UINT start=(arg>>8)&255;
            const UINT base=((arg>>16)&31)*4,addr=arg&255,kind=(op>>18)&255;
            bool varies=family!=0x38 || (kind>3 && (kind<12 || kind>15)) ||
                        group.Varying(arg>>24) || ((op&0x3000) && group.vector[addr]) ||
                        ((op&0x3000)==0x3000 && (addr==255 || group.vector[addr+1]));
            for (UINT i=0;i<4;++i) varies|=group.Varying(base+i);
            constexpr UINT widths[]{1,2,4,3};
            const UINT width=varies ? 4u : kind<4 ? kind+1 : widths[kind&3];
            group.Vector(start,varies,width);
            for (UINT i=start;i<start+4 && i<256;++i) vg[i]={};
        } else if (op>>30==2 && (op>>23)>=0x163 && (op>>23)<=0x16e) {
            // Do not invalidate the source or its bounds as a write.
            return true;
        } else if (op>>30==2 && (op>>23)<0x17e) {
            const auto left=a<128 ? sg[a] : Fact{}, right=b<128 ? sg[b] : Fact{};
            Fact result;
            UINT literal=0;
            if ((a==255 || b==255) && op>>28!=11 &&
                !ReadPod(e.code,e.pc*4+4,literal)) return false;
            const auto imm=[&](UINT src,UINT& bits) {
                if (src==255) { bits=literal; return true; }
                return InlineBits(src,bits);
            };
            UINT bits=0;
            if ((op&0xff80ffff)==0x9380ff03 && merged) {
                if (!ReadPod(e.code,e.pc*4+4,arg) || arg!=0x40018) return false;
                result.tag=Wave;
                uniform=false;
            } else if ((op>>23)==0x10b && a==126 && b==128 && sccLimits.Known()) {
                result.tag=RejectMask;
                result.limits=sccLimits;
            } else if ((op>>23)==0x111 && left.tag==RejectMask && right.tag==RejectMask) {
                result.tag=RejectMask;
                result.limits=left.limits.Intersect(right.limits);
            } else if ((op>>23)==0x10e &&
                       ((left.tag==RejectFlag && imm(b,bits)) ||
                        (right.tag==RejectFlag && imm(a,bits))) && (bits&1)) {
                result=left.tag==RejectFlag ? left : right;
            } else if ((op>>23)==0x10e && (imm(b,bits) || imm(a,bits))) {
                result.tag=Masked;
                result.upper=bits;
            } else if ((op>>23)==0x127 && imm(b,bits)) {
                const UINT width=(bits>>16)&127;
                result.tag=Masked;
                result.upper=width>=32 ? UINT_MAX : (1u<<width)-1;
            } else if ((op>>23)==0x102 && b==129 && left.tag==Masked && left.upper<UINT_MAX) {
                result.tag=Positive;
                result.upper=left.upper+1;
            } else if ((op&0xff80ff00)==0xbe800300) result=left;
            else if ((op>>23)==0x11e && b==140 && left.tag==Selected)
                result={Shifted,UINT_MAX,left.v,left.mask};
            else if ((op>>23)==0x110) {
                const auto& v=left.tag==Selected ? left : right;
                const auto& p=left.tag==Shifted ? left : right;
                if (v.tag==Selected && p.tag==Shifted && v.mask==p.mask)
                    result={Counts,v.v,p.p,v.mask};
                else if (left.tag==Masked && imm(b,bits)) {
                    result=left;
                    result.upper|=bits;
                    result.required|=bits;
                }
            } else if ((op>>23)==0x113 && (a==193 || b==193))
                result={Complement,UINT_MAX,UINT_MAX,a==193 ? b : a};
            const UINT tag=op>>23;
            const bool bounded=selected && dst<=106 && !(dst&1) &&
                ((tag==0x10f && (confined(a) || confined(b))) ||
                 (tag==0x115 && confined(a)) ||
                 ((tag==0x10b || tag==0x111 || tag==0x113) && confined(a) && confined(b)) ||
                 (tag==0x17d && b==4 && confined(a)));
            scalar(dst,result);
            if (tag==0x11f || tag==0x10b || tag==0x10f || tag==0x111 || tag==0x113 ||
                tag==0x115 || (tag==0x17d && (b==4 || b==0x24 || b==0x25))) {
                if (dst==127) return false;
                scalar(dst+1);
            }
            if (bounded) zeroOutside.set(dst);
        } else if (!(op>>31) || family==0x35 || family==0x33) {
            // V_NOP has no destination. Its reserved VDST field must
            // not invalidate an unrelated live lane ID (often v0).
            if ((op&0xfe01fe00)==0x7e000000 || op>>16==0xd580) return true;
            const bool ext=family==0x35 || family==0x33;
            if (ext && !ReadPod(e.code,e.pc*4+4,arg)) return false;
            const UINT d=ext ? op&255 : (op>>17)&255;
            if ((op&0xfe01ff00)==0x7e000500) {
                if (d>=106) return false;
                const bool launch=a==5 && !e.state.v[5];
                if (!launch) uniform=false;
                group.Scalar(d,!launch && group.Varying(256+a,whole));
                scalar(d,(vg[a].tag==Selected || vg[a].tag==Positive || vg[a].tag==LanePlus ||
                          vg[a].tag==RejectFlag) ? vg[a] : Fact{});
                // READFIRSTLANE is an identity if every lane of its
                // guest wave agrees. Agreement across waves is a
                // separate condition checked for the export domain.
                if (whole && !launch && vg[a].tag==None)
                    vg[a]={(!group.vector[a] || e.state.uniform[a]) ? FirstWord : VaryingWord,d};
            } else if (op>>25==62 || (family==0x35 && (op>>16)<0xd500)) {
                // A comparison names the VGPR version at the compare,
                // not a lane ID reconstructed later inside the branch.
                const bool sdwa=!ext && (op&511)==249;
                // VOP3 carries SRC1 in its extension, not in the opcode.
                // Only an unmodified VGPR may identify the group lane or
                // its scaled copy. A scalar with the same low byte cannot.
                const bool vector=!sdwa && (!ext || (!(op&0xff00) && !(arg>>18) && (arg&0x20000)));
                const auto& source=vg[((ext ? arg : op)>>9)&255];
                flow.laneCompare=vector && source.tag==Lane;
                if (whole && vector && source.tag==ScaledLane) {
                    flow.shiftedLane=source.upper;
                    flow.laneShift=source.v;
                }
                if (whole && !ext && (op&511)>=256 && vg[a].tag==Lane) {
                    const auto& bound=vg[(op>>9)&255];
                    flow.firstLaneCompare=bound.tag==FirstWord;
                    flow.varyingBound=bound.tag==VaryingWord;
                    flow.vectorPrefix=bound.v;
                }
                uniform=false;
                if (sdwa && !ReadPod(e.code,e.pc*4+4,arg)) return false;
                // SDWA can redirect a predicate into an SGPR pair.
                // Invalidate facts for both words before reusing a bound.
                const UINT target=ext ? d : sdwa && (arg&0x8000) ? (arg>>8)&127 : 106;
                const UINT kind=ext ? (op>>16)&255 : (op>>17)&255;
                const bool varies=sdwa || (kind>=128 && (kind&32)) ||
                    group.Varying((ext ? arg : op)&511) ||
                    group.Varying(ext ? (arg>>9)&511 : 256+((op>>9)&255));
                if (kind&16) group.divergent|=varies;
                else {
                    group.Scalar(target,varies,e.waveSize==64 ? 2u : 1u);
                    if (target<128) scalar(target);
                    if (e.waveSize==64 && target<127) scalar(target+1);
                    if (selected && target<=106 && !(target&1)) zeroOutside.set(target);
                }
            } else if (op>>16==0xd760) {
                // A fixed READLANE restores one SGPR, even though its
                // encoding occupies the vector destination field. Do
                // not propagate any earlier mesh-count or lane proof.
                if (d>=106) return false;
                group.Scalar(d,true);
                scalar(d);
            } else if (op>>16==0xd761) {
                group.Vector(d,true);
                vg[d]={};
            } else if (op>>16==0xd582) {
                // A VOP3 READFIRSTLANE writes an SGPR, not VDST.
                if (d>=106) return false;
                uniform=false;
                group.Scalar(d,group.Varying(arg&511,whole));
                scalar(d);
            } else {
                const UINT kind=ext ? (op>>16)&1023 : 256+(op>>25);
                if (family!=0x33 && ((kind>=0x128 && kind<=0x12a) ||
                    kind==0x30f || kind==0x310 || kind==0x319)) {
                    const UINT target=ext ? (op>>8)&127 : 106;
                    group.Scalar(target,true,e.waveSize==64 ? 2u : 1u);
                    scalar(target);
                    if (e.waveSize==64 && target<127) scalar(target+1);
                }
                group.VectorOp(op,arg,d);
                const UINT x=arg&511,y=(arg>>9)&511,z=(arg>>18)&511;
                Fact result;
                UINT bits=0;
                if ((op&0xfe01fe00)==0x7e000200 && InlineBits(op&511,bits) && bits && bits<=64)
                    result={Positive,UINT_MAX,UINT_MAX,UINT_MAX,bits,bits};
                if (op>>16==0xd765 && x==193 && y==128)
                    result.tag=e.waveSize==32 ? Local : Low;
                if (op>>16==0xd766 && x==193 && y>=256 && vg[y-256].tag==Low)
                    result.tag=Local;
                // Lane zero in each guest wave has all local lane bits
                // clear, even in a partial last wave. Never apply this
                // to a branch's first active lane or to a host wave.
                if (whole && (result.tag==Local ||
                    (op>>25==0x1b && vg[(op>>9)&255].tag==Lane &&
                     InlineBits(op&511,bits) && bits<e.waveSize)))
                    group.sameFirst.set(d);
                if ((op&0xffffff00)==0xd7460000 && x<106 && sg[x].tag==Wave &&
                    y==(e.waveSize==64 ? 134u : 133u) && z>=256 && vg[z-256].tag==Local)
                    result.tag=Lane;
                // A copied group index plus a constant has a known value
                // at each logical wave's first invocation. Keep this
                // separate from Lane, which authorizes export prefixes.
                if ((op&0xfe01ff00)==0x7e000300 && vg[a].tag==Lane)
                    result={LanePlus,UINT_MAX,UINT_MAX,UINT_MAX,0};
                // Preserve both register identities. A subsequent SGPR
                // overwrite kills the shift before a prefix can use it.
                if (op>>25==0x16 && (op&511)<106 && vg[(op>>9)&255].tag==Lane)
                    result={ScaledLane,a,UINT_MAX,UINT_MAX,(op>>9)&255};
                if (op>>25==0x25 && (op&511)<255 && e.state.Constant(op&511,0,bits)) {
                    const auto& src=vg[(op>>9)&255];
                    if (src.tag==Lane || src.tag==LanePlus)
                        result={LanePlus,UINT_MAX,UINT_MAX,UINT_MAX,
                                bits+(src.tag==Lane ? 0u : src.upper)};
                }
                if ((op&0xffffff00)==0xd5010000 && !(arg>>27) && x<106 && y==129 && z<106)
                    result={Selected,x,UINT_MAX,z};
                if ((op&0xffffff00)==0xd5010000 && !(arg>>27) && x==128 && y==129 &&
                    z<106 && sg[z].tag==RejectMask) {
                    result.tag=RejectFlag;
                    result.limits=sg[z].limits;
                }
                if (!whole) result={};
                if (flow.NullPath() && (op&0xfe01ffff)==0x7e007081) result.tag=Cull;
                vg[d]=result;
            }
        }
        return true;
    }

    template<class Flow> bool Instruction(Emitter& e, UINT op, const Flow& flow)
    {
        if ((op&0xff80ff00)==0xbe801000) {
            // Count every set bit in a proven EXEC subset, including
            // those belonging to the other half of a logical Wave64.
            const UINT src=op&255, dst=(op>>16)&127;
            // Immediate operands describe the entire pair even under
            // partial EXEC. Reuse SALU sign extension, popcount and SCC
            // without allocating LDS or synchronizing inactive waves.
            if ((src>=128 && src<=208) || src==255) return e.Instruction(op);
            if (!countable || dst>=106 || e.state.pendingScalar[dst] ||
                !CanExchange(e,flow) || (src!=126 && !e.IsPredicate(src))) return false;
            const auto test=e.PredicateSource(src);
            std::string slot;
            if (!e.valid || !ReserveWaveWord(e,slot)) return false;
            SuspendExchange(e,flow.arms.size());
            e.body+="if((lane&"+e.Bits(e.waveSize-1)+")==0u)"+slot+"=0u;\n"
                    "GroupMemoryBarrierWithGroupSync();\n"
                    "if(active&&"+test+")InterlockedAdd("+slot+",1u);\n"
                    "GroupMemoryBarrierWithGroupSync();\n";
            ResumeExchange(e,flow.arms.size());
            e.body+=e.S(dst)+"="+slot+";scc="+e.S(dst)+"!=0u;\n";
            e.state.s[dst]=compute_detail::rdna::Data;
            e.state.scc=e.state.uniformScc=true;
            e.state.knownScc=-1;
            return true;
        }
        if ((op&0xfe01ff00)==0x7e000500 && e.state.v[op&255]) {
            const UINT src=op&255, dst=(op>>17)&255;
            if (dst>=106 || e.state.pendingScalar[dst] || !CanExchange(e,flow)) return false;
            const auto word=e.Read(256+src,0);
            std::string slot;
            if (!e.valid || !ReserveWaveWord(e,slot)) return false;
            const auto first="if((lane&"+e.Bits(e.waveSize-1)+")==0u)";
            if (e.masked) {
                // Elect the lowest active group index separately for
                // every guest wave. An empty wave never reads a value.
                // Both host halves must rendezvous before the elected
                // invocation publishes its word, and before any read.
                std::string index;
                if (!ReserveWaveWord(e,index)) return false;
                SuspendExchange(e,flow.arms.size());
                e.body+=first+index+"=~0u;\nGroupMemoryBarrierWithGroupSync();\n"
                        "if(active)InterlockedMin("+index+",lane);\n"
                        "GroupMemoryBarrierWithGroupSync();\n"
                        "if(lane=="+index+")"+slot+"="+word+";\n"
                        "GroupMemoryBarrierWithGroupSync();\n";
                ResumeExchange(e,flow.arms.size());
            } else {
                e.body+=first+slot+"="+word+";\nGroupMemoryBarrierWithGroupSync();\n";
            }
            e.body+=e.S(dst)+"="+slot+";\n";
            e.state.s[dst]=compute_detail::rdna::Data;
            return true;
        }
        if (op>>16==0xd8d4) return Swizzle(e,op,flow);
        if ((op>>26)==0x36) return e.LocalMemory(op) && e.valid;
        if (op==0xbf900009) {
            if (allocated || !e.state.hasM0) return false;
            if (e.state.m0) {
                if (!flow.Full() || e.guarded || (*e.state.m0&~0x7ff7ffu)) return false;
                vertices=*e.state.m0&2047;
                primitives=(*e.state.m0>>12)&2047;
                if (!vertices || vertices>maxVertices || vertices>lanes ||
                    !primitives || primitives>maxPrimitives || primitives>lanes) return false;
            } else if (!flow.Full() || e.guarded || !uniform) {
                if (!flow.First(flow.exec.lane) || sg[124].tag!=Counts) return false;
                allocation=sg[124];
                const auto& v=sg[allocation.v];
                const auto& p=sg[allocation.p];
                const auto& reject=sg[allocation.mask];
                if (!e.IsPredicate(allocation.mask)) return false;
                const auto upper=[&](UINT reg,const Fact& value) {
                    const UINT direct=value.tag==Positive ? value.upper : UINT_MAX;
                    const UINT checked=reject.tag==RejectMask ? reject.limits.Upper(reg) : UINT_MAX;
                    return (std::min)(direct,checked);
                };
                const UINT vMax=upper(allocation.v,v),pMax=upper(allocation.p,p);
                if (vMax>maxVertices || vMax>lanes || pMax>maxPrimitives || pMax>lanes)
                    return false;
                // Only group lane zero allocates. Its legal range says
                // nothing about a different guest wave's EXP guards.
                // Never defer a statically known missing tail to the GPU.
                // If wave zero requests a second wave's outputs but its
                // count plus the wave stride trips the guard, the second
                // wave cannot produce the necessary prefix.
                const auto missesTail=[&](const Fact& count,UINT limit) {
                    return count.tag==LanePlus && count.upper>e.waveSize &&
                           count.upper<=limit && count.upper+e.waveSize>limit;
                };
                if (missesTail(v,vMax) || missesTail(p,pMax)) return false;
                checkExports=(vMax>e.waveSize || pMax>e.waveSize) &&
                    (group.scalar[allocation.v] || group.scalar[allocation.p] ||
                     group.scalar[allocation.mask]);
                broadcast=true;
            } else {
                const auto& packed=sg[124];
                if (packed.tag!=Masked || (packed.upper&~0x7ff7ffu) ||
                    !(packed.required&2047) || !(packed.required>>12) ||
                    (packed.upper&2047)>maxVertices || (packed.upper&2047)>lanes ||
                    (packed.upper>>12)>maxPrimitives || (packed.upper>>12)>lanes) return false;
            }
            if (!broadcast && flow.Open()) return false;
            allocated=true;
            // One proven group lane writes both values together. Bit 31
            // lies outside the verified 11+11-bit request. Accept its
            // meaning only after validating the whole disabled export arm.
            if (checkExports)
                e.body+="if(active)meshInvalid=0u;\n";
            if (broadcast)
                e.body+="if(active)meshRequest=m0|("+e.Mask(allocation.mask)+"?0x80000000u:0u);\n";
            else e.body+="meshRequest=m0;\n";
            return true;
        }
        if ((op&0xff80ffff)==0x9380ff03 && sg[(op>>16)&127].tag==Wave) {
            const UINT dst=(op>>16)&127;
            if (dst>=106 || e.state.pendingScalar[dst] || e.Next()!=0x40018) return false;
            e.body+=e.S(dst)+"=lane/"+e.Bits(e.waveSize)+";scc="+e.S(dst)+"!=0u;\n";
            e.state.s[dst]=compute_detail::rdna::Data;
            e.state.scc=e.state.uniformScc=true;
            e.state.knownScc=-1;
            return e.valid;
        }
        if ((op&0xffffff00)==0xbefc0300 || (op>>23)==0x175 ||
            ((op&0xff80ffff)==0x9380ff03 && !merged))
            return e.Instruction(op) && e.valid;
        if ((op>>16)==0xd765 || (op>>16)==0xd766) {
            // A constant mask counts prior guest lanes, even when the
            // host wave width differs. Never read an implicit host ballot.
            UINT arg=0;
            return compute_detail::ReadPod(e.code,e.pc*4,arg) && (arg&511)==193 &&
                   e.Vector(op) && e.valid;
        }
        if ((op&0xfe01ffff)==0x7e000505 && !e.state.v[5]) {
            // V5 on entry carries the group's base through READFIRSTLANE.
            // It is not an ordinary per-lane input.
            const UINT dst=(op>>17)&255;
            if (dst>=106 || e.state.pendingScalar[dst]) return false;
            e.state.s[dst]=compute_detail::rdna::Data;
            e.body+=e.S(dst)+"=group.x*"+e.Bits(lanes)+";\n";
            return true;
        }
        return false;
    }

    template<class Flow> bool Export(Emitter& e,const GraphicsLinkage& link,UINT op,UINT extra,const Flow& flow)
    {
        if (!allocated || (op&0x400u)) return false;
        const UINT slot=(op>>4)&63, mask=op&15;
        if (flow.NullPath()) {
            // The out-of-range path allocates a placeholder and exports
            // a disabled position plus a culled primitive. Prove both
            // before normalizing that request to an empty meshlet.
            if (!broadcast || allocation.tag!=Counts || flow.NullMask()!=allocation.mask) return false;
            if (slot==12 && !mask && (op&0x800u) && !nullPos) {
                nullPos=true;
                return true;
            }
            if (slot!=20 || mask!=1 || !nullPos || nullPrim || vg[extra&255].tag!=Cull) return false;
            e.Read(256+(extra&255),0);
            if (!e.valid) return false;
            nullPrim=true;
            // The inverse predicate has its own lifetime after this
            // point. Later comparisons may reuse the original SGPR.
            for (UINT i=0;i<106;++i)
                if (sg[i].tag==Complement && sg[i].mask==allocation.mask) {
                    allocation.mask=i;
                    return true;
                }
            return false;
        }
        const bool prim=slot==20;
        if (broadcast) {
            if (!nullPrim || allocation.tag!=Counts ||
                flow.Filter()!=allocation.mask) return false;
            const UINT count=prim ? allocation.p : allocation.v;
            if (!flow.Prefix(flow.exec.lane,count)) {
                // An immediate compare covers an SGPR count only when
                // both values were proven to be the same exact number.
                const auto& bound=sg[count];
                if (bound.tag!=Positive || bound.required!=bound.upper || bound.upper>64 ||
                    !flow.Prefix(flow.exec.lane,128+bound.upper)) return false;
            }
        } else if (!flow.Full() || flow.Open() || e.guarded) return false;
        if (link.compactClip && (slot==13 ||
            (slot>=32 && (link.clipRows&(1u<<link.rowBySlot[slot-32]))))) {
            // Only EXPs can intervene. This preserves both EXEC and the
            // exact VGPR versions of every clip operand in either order.
            if (clipPc) {
                if (extra!=clipWords) return false;
                for (size_t pc=clipPc;pc+2<e.pc;pc+=2) {
                    UINT exp=0;
                    if (!compute_detail::ReadPod(e.code,pc*4,exp) || (exp&0xffffe000)!=0xf8000000)
                        return false;
                }
            }
            clipPc=e.pc;
            clipWords=extra;
        }
        // A vertex producer guarded by a vector comparison may have
        // fewer lanes than its scalar export. Its definition is local
        // to that exact producer's EXEC and must not escape this EXP.
        const auto saved=e.state.conditional;
        std::string guard;
        if (checkExports && !prim && e.masked) {
            for (const auto& def:flow.guardedExports) {
                if (!flow.Prefix(def.domain.lane,def.domain.count)) continue;
                bool used=false;
                for (UINT ch=0;ch<4;++ch) {
                    const UINT word=(extra>>(8*ch))&255;
                    if (!(mask&(1u<<ch)) || e.state.v[word] || !def.words[word]) continue;
                    used=true;
                    e.state.conditional.set(word);
                }
                if (!used) continue;
                if (!guard.empty()) guard+="&&";
                guard+="meshGuard"+std::to_string(def.domain.definition);
            }
        }
        if (!guard.empty()) e.body+="if("+guard+"){\n";
        const bool ok=WriteExport(e,link,slot,mask,extra);
        if (!guard.empty()) e.body+="}else if(active){meshAttrMissing=true;}\n";
        if (primitiveEnd) {
            if (!prim || e.pc!=primitiveEnd) return false;
            primitiveEnd=0;
            e.body+="}\n";
        }
        e.state.conditional=saved;
        return ok;
    }

    bool WriteExport(Emitter& e,const GraphicsLinkage& link,UINT slot,UINT mask,UINT extra)
    {
        if (slot==20) {
            if (indices || mask!=1) return false;
            indices=true;
            if (checkExports) e.body+="if(active)meshPrimReady=true;\n";
            e.body+="if(active)meshTriangle="+e.Read(256+(extra&255),0)+";\n";
            return e.valid;
        }
        if (slot!=12) return link.ExportParameters(e,slot,mask,extra,written,distance,true);
        if (mask!=15 || position) return false;
        position=true;
        if (checkExports) e.body+="if(active)meshPosReady=true;\n";
        e.body+="if(active)meshVertex.pos=asfloat(uint4(";
        for (UINT i=0;i<4;++i)
            e.body+=(i ? "," : "")+e.Read(256+((extra>>(8*i))&255),0);
        e.body+="));\n";
        return e.valid;
    }

    bool Finish(Emitter& e,const GraphicsLinkage& link)
    {
        // A bad lane cannot leave ahead of a group barrier. Keep its
        // failure private until all lanes have converged. Only read-only
        // work may run between the indexed read and this output gate.
        if (e.meshRelativeFaults && e.hasStore) return false;
        const bool exportCoverage=checkExports;
        checkExports|=e.meshRelativeFaults;
        if (primitiveEnd || !allocated || !position || !indices || written!=link.slots || e.guarded ||
            std::any_of(e.state.pendingLocal.begin(),e.state.pendingLocal.end(),[](auto age){return age!=0;}) ||
            !exchangeSources.empty() ||
            localWords+firstLaneWords+exchangeWords+UINT(broadcast)+UINT(checkExports)>28672/4 ||
            distance!=bool(link.clipMask) ||
            !e.targets.empty() || !e.loops.empty() || (broadcast && (!nullPrim || !nullPos))) return false;
        if (link.MeshBytes(maxVertices,maxPrimitives)>32768) {
            // The allocation checks above constrain both counts to the
            // workgroup. Only shrink unreachable capacity, never an
            // actual invocation or a live interpolator.
            maxVertices=(std::min)(maxVertices,vertices ? vertices : lanes);
            maxPrimitives=(std::min)(maxPrimitives,primitives ? primitives : lanes);
            if (link.MeshBytes(maxVertices,maxPrimitives)>32768) return false;
        }
        // Keep the snapshots private. The sole allocating group lane
        // broadcasts its request, and all threads call SetMeshOutputCounts
        // once, after reconvergence and before the first host export.
        e.body.insert(0,std::string("Vertex meshVertex;uint meshTriangle;")+
            (broadcast ? "\n" : "uint meshRequest;\n"));
        if (nestedExchange) e.body.insert(0,"uint meshDepth;\n");
        if (usesVote) e.body.insert(0,"bool meshAny;\n");
        if (usesReductionLoop) e.body.insert(0,
            "bool meshRun,meshMore;uint meshLoopDepth=0u,meshResumeDepth;\n");
        if (meshNextWords) e.body.insert(0,"uint meshNext["+std::to_string(meshNextWords)+"];\n");
        if (exportCoverage)
            e.body.insert(0,"bool meshPosReady=false,meshPrimReady=false,meshAttrMissing=false;\n");
        if (e.meshRelativeFaults) {
            e.body.insert(0,"uint meshBadWord=0u;\n");
            if (!exportCoverage) e.body+="if(lane==0u)meshInvalid=0u;\n";
        }
        if (broadcast || e.meshRelativeFaults) e.body+="GroupMemoryBarrierWithGroupSync();\n";
        e.body+="uint meshV=meshRequest&2047u,meshP=(meshRequest>>12)&2047u;\n";
        if (broadcast) e.body+="if(meshRequest>>31){meshV=0u;meshP=0u;}\n";
        if (e.meshRelativeFaults)
            e.body+="if(meshBadWord!=0u){uint old;InterlockedOr(meshInvalid,1u);"
                    "meshFaults.InterlockedCompareExchange(0u,0u,meshBadWord,old);}\n";
        if (exportCoverage) {
            // All vertex exports above have the same verified lane prefix
            // and filter as POS0. Evaluate the actual guest EXEC in each
            // wave. A larger prefix is harmless; an uncovered requested
            // lane faults the submission before any vertex is consumed.
            // No thread may leave the group ahead of this rendezvous.
            e.body+="if((lane<meshV&&(!meshPosReady||meshAttrMissing))||(lane<meshP&&!meshPrimReady)){"
                    "uint old;InterlockedOr(meshInvalid,1u);"
                    "meshFaults.InterlockedCompareExchange(0u,0u,0xf1000000u|lane,old);}\n";
        }
        if (checkExports)
            e.body+="GroupMemoryBarrierWithGroupSync();\n"
                    "if(meshInvalid!=0u){meshV=0u;meshP=0u;}\n";
        e.body+="SetMeshOutputCounts(meshV,meshP);\nif(lane<meshV){\n";
        link.PackOutputs(e.body,true);
        e.body+="result[lane]=meshVertex;}\n"
                "if(lane<meshP){uint3 tri=uint3(meshTriangle,meshTriangle>>10,meshTriangle>>20)&1023u;"
                "primitive[lane].culled=(meshTriangle>>31)!=0||any(tri>=meshV);"
                "corners[lane]=min(tri,meshV-1u);}\n";
        return true;
    }

    std::string Entry(const GraphicsLinkage& linkage,bool hasPayload=false) const
    {
        using std::to_string;
        std::string text=broadcast ? "groupshared uint meshRequest;\n" : "";
        if (checkExports)
            text+="groupshared uint meshInvalid;\nRWByteAddressBuffer meshFaults:register(u"+
                to_string(translated_shader_cache::kRegisterFaultUav)+",space"+
                to_string(translated_shader_cache::kNativeRootBoundSpace)+");\n";
        if (firstLaneWords) text+="groupshared uint firstWords["+to_string(firstLaneWords)+"];\n";
        if (exchangeWords) text+="groupshared uint meshExchange["+to_string(exchangeWords)+"];\n";
        if (localWords) text+="groupshared uint lds["+to_string(localWords)+"];\n";
        text+="struct Vertex{float4 pos:SV_Position;";
        for (UINT pending=linkage.rows;pending;pending&=pending-1)
            text+=linkage.Declaration(std::countr_zero(pending))+";";
        if (linkage.clipMask && !linkage.compactClip) text+=linkage.ClipDeclaration()+";";
        text+="};struct Primitive{bool culled:SV_CullPrimitive;};\n";
        text+="[outputtopology(\"triangle\")][numthreads("+to_string(lanes)+",1,1)]"
              "void main(uint3 group:SV_GroupID,uint lane:SV_GroupIndex,";
        if (hasPayload) text+="in payload Payload inputPayload,";
        text+="out vertices Vertex result["+to_string(maxVertices)+"],"
              "out indices uint3 corners["+to_string(maxPrimitives)+"],"
              "out primitives Primitive primitive["+to_string(maxPrimitives)+"])";
        return text;
    }
};

} // namespace pc_compat::native_shader
