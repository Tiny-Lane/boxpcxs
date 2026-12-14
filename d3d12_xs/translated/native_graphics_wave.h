#pragma once

#include "native_graphics_io.h"

namespace pc_compat::native_shader {

// A predicate computed from uniform words under full EXEC is either
// empty or contains every active lane. Its nonzero test is therefore a
// scalar on every host invocation, including the helper lanes of a quad.
// Varying comparisons still require a real guest-wave reduction.
struct PixelFlow {
    using Emitter=compute_detail::rdna::Emitter;
    using State=compute_detail::rdna::State;
    using Predicates=std::bitset<107>;
    struct Arm { size_t end; State incoming; Predicates conditions; bool alternate=false; };
    std::vector<Arm> arms;
    std::map<size_t,size_t> latches;
    Predicates uniform;
    // This proof belongs to the current VCC and EXEC definitions.
    // Independent ALU, SMEM and waits may separate AND from CBRANCH.
    bool execVote=false;
    struct Loop {
        size_t start, end, body;
        State entry;
        Predicates conditions;
    };
    std::vector<Loop> loops;
    UINT retries=0;

    bool Open() const { return !loops.empty() || !arms.empty(); }
    bool Contains(size_t target) const
    {
        return (arms.empty() || target<=arms.back().end) &&
               (loops.empty() || target<=loops.back().end);
    }

    bool Prepare(native_shader::Bytes code)
    {
        // Scan only instruction boundaries. An immediate may have the
        // exact bit pattern of a backwards VCC branch.
        std::vector<UINT> words(code.size()/4);
        if (code.size()%4 || words.empty()) return false;
        std::memcpy(words.data(),code.data(),code.size());
        for (size_t i=0;i<words.size();) {
            const size_t n=compute_detail::InstructionLength(words,i);
            if (!n || n>words.size()-i) return false;
            if ((words[i]&0xfffe8000u)==0xbf868000u) {
                const size_t back=65536u-(words[i]&65535);
                if (back>i+1 || !latches.emplace(i+1-back,i).second) return false;
            }
            i+=n;
        }
        return true;
    }

    bool Begin(Emitter& e)
    {
        while (!arms.empty() && e.pc>=arms.back().end) {
            if (e.pc!=arms.back().end || !Contains(e.pc)) return false;
            execVote=false;
            e.state.Merge(arms.back().incoming);
            // A definition on just the executed arm is unavailable to
            // a later pixel predicate, regardless of its EXEC mask.
            e.state.conditional.reset();
            uniform&=arms.back().conditions;
            arms.pop_back();
            e.body+="}\n";
        }
        const auto it=latches.find(e.pc);
        if (it==latches.end()) return Contains(e.pc);
        if (e.masked || !Contains(it->second+1) || loops.size()>=8) return false;
        e.state.zero.reset();
        e.state.packed.reset();
        e.state.s[106]=e.state.s[107]=compute_detail::rdna::Unknown;
        execVote=false;
        uniform.reset(106);
        loops.push_back({e.pc,it->second,e.body.size(),e.state,uniform});
        e.body+="[loop]do{\n";
        return true;
    }

    void Compare(const Emitter& e, UINT op, UINT kind, UINT dst)
    {
        if (dst>=uniform.size()) return;
        if (dst==106) execVote=false;
        uniform.reset(dst);
        if (kind>=256 || (kind>=128 && (kind&32))) return; // pair operands
        UINT arg=op;
        const bool extended=op>>26==0x35;
        if (extended && !compute_detail::ReadPod(e.code,e.pc*4,arg)) return;
        if (!extended && (arg&511)==249) { uniform.reset(); return; }
        const auto same=[&](UINT word){return word<256 || e.state.uniform[word-256];};
        uniform.set(dst,same(arg&511) && same(extended ? (arg>>9)&511 : 256+((arg>>9)&255)));
    }

    bool MaskOperation(Emitter& e, UINT op)
    {
        const UINT a=op&255, b=(op>>8)&255, dst=(op>>16)&127, kind=(op>>23)&127;
        // A bitwise combination of lane predicates need not be uniform.
        // Scalar consumers such as CBRANCH_VCCZ still require that proof.
        // Never reinterpret an arbitrary SGPR by host wave lane number.
        const auto mask=[&](UINT word){return word==126 || word==128 || word==193 || e.IsPredicate(word);};
        if (!mask(a) || !mask(b) || dst>106 || (!loops.empty() && dst!=106) ||
            e.state.pendingScalar[dst] || (e.waveSize==64 && e.state.pendingScalar[dst+1])) return false;
        if ((kind|1u)==11 && (!e.state.scc || !e.state.uniformScc || !loops.empty())) return false;
        const bool same=(a>=126 || uniform[a]) && (b>=126 || uniform[b]);
        if (!e.Instruction(op) || !e.IsPredicate(dst)) return false;
        uniform.set(dst,same);
        if (dst==106)
            execVote=same && (((kind|1u)==15 && (a==126 || b==126)) ||
                              ((kind|1u)==21 && a==126));
        return true;
    }

    bool MoveVcc(Emitter& e, UINT src)
    {
        if (e.masked || !e.IsPredicate(src) || !uniform[src] || e.state.pendingScalar[src] ||
            (e.waveSize==64 && e.state.pendingScalar[src+1])) return false;
        e.DefinePredicate(106);
        execVote=false;
        e.body+="mask[106]="+e.Mask(src)+";\n";
        uniform.set(106);
        return true;
    }

    bool Branch(Emitter& e, UINT op, bool live)
    {
        const UINT kind=op>>16;
        const bool nonzero=kind&1, scalar=kind==0xbf84 || kind==0xbf85;
        // After a kill, a uniform comparison is a whole-wave vote
        // only on nonempty EXEC, explicitly intersected with that EXEC.
        if (e.masked && (!live || (!scalar && kind!=0xbf82 &&
            (!execVote || (op&0x8000))))) return false;
        execVote=false;
        if (kind==0xbf82) {
            // A jump immediately before the false edge starts the else arm.
            // Lower it with the state at the original split, then merge it
            // with the completed true arm at its own forward destination.
            const size_t target=e.pc+(op&65535);
            if (arms.empty() || arms.back().alternate || arms.back().end!=e.pc ||
                target<=e.pc || target>=e.code.size()/4 || (op&0x8000) ||
                (arms.size()>1 && target>arms[arms.size()-2].end) ||
                (!loops.empty() && target>loops.back().end)) return false;
            auto& arm=arms.back();
            std::swap(arm.incoming,e.state);
            std::swap(arm.conditions,uniform);
            arm.end=target;
            arm.alternate=true;
            e.body+="}else{\n";
            return true;
        }
        if (scalar) {
            if (!loops.empty() || !e.state.scc || !e.state.uniformScc || (op&0x8000)) return false;
        } else if (!uniform[106] || !e.IsPredicate(106)) return false;
        if (!(op&0x8000)) {
            const auto target=e.pc+(op&65535);
            if (arms.size()>=8 || target>=e.code.size()/4 || !Contains(target)) return false;
            arms.push_back({target,e.state,uniform});
            if (scalar) e.body+=nonzero ? "if(!scc){\n" : "if(scc){\n";
            else e.body+=nonzero ? "if(!mask[106]){\n" : "if(mask[106]){\n";
            return true;
        }
        if (loops.empty() || e.pc-1!=loops.back().end ||
            (!arms.empty() && arms.back().end<e.pc) ||
            std::any_of(e.state.pendingBuffer.begin(),e.state.pendingBuffer.end(),
                        [](auto age){return age!=0;})) return false;
        auto& loop=loops.back();
        auto& entry=loop.entry;
        // SMEM can retire an earlier load or refresh a sampler. No
        // scalar identity relied on at entry may change on a later trip.
        if ((e.state.pendingScalar&~entry.pendingScalar).any()) return false;
        for (UINT i=0;i<106;++i)
            if (entry.s[i]!=compute_detail::rdna::Unknown && entry.s[i]!=e.state.s[i]) return false;
        // An accumulator can start uniform and become varying on the
        // first iteration. Re-lower with the intersection until every
        // assumption at the header also holds at the back edge.
        if ((entry.uniform&~e.state.uniform).any() || (loop.conditions&~uniform).any()) {
            if (++retries>32) return false;
            entry.uniform&=e.state.uniform;
            e.state=entry;
            uniform&=loop.conditions;
            e.pc=loop.start;
            e.body.resize(loop.body);
        } else e.body+=nonzero ? "}while(mask[106]);\n" : "}while(!mask[106]);\n";
        loops.pop_back();
        return true;
    }
};

// Pixel waves execute on a host that can partition guest lanes differently.
// Keep EXEC symbolic: a saved starting mask contains covered samples, WQM
// also contains their helper lanes. No wave-wide host ballot is needed.
struct PixelExecution {
    using Emitter=compute_detail::rdna::Emitter;
    PixelFlow flow;
    enum class Scope : uint8_t { Unknown, Covered, Quad, Selected, Surviving, LiveQuad };
    Scope scope=Scope::Covered, beforeSelect=Scope::Unknown;
    std::array<Scope,107> saved{};
    std::bitset<256> incoming, outstanding, firstArm;
    std::bitset<256> incomingPacked, incomingZero;
    std::bitset<106> temporaryScalars;
    UINT inlineRestore=0;
    std::array<uint8_t,256> age{};
    size_t join=0;
    std::unique_ptr<compute_detail::rdna::State> bypass;
    PixelFlow::Predicates selectedPredicates, liveParents;
    bool selectedVote=false;
    // A scalar nonzero test of surviving lanes is wave-wide. An empty
    // branch is equivalent to per-lane discard only if its entire path
    // is side-effect free and the other arm exports under that same mask.
    UINT survivors=UINT_MAX;
    UINT expanded=UINT_MAX;
    UINT localSave=UINT_MAX;
    bool quadInputs=false, coveredWrites=false, mixedLgkm=false;
    size_t emptyPath=0;
    bool nullPath=false, nullExport=false, discarded=false, testSurvivors=false;

    // The replacement for a wave-wide early out is valid only while
    // the same shrinking set of lanes reaches every visible export.
    bool Live() const
    {
        return (scope==Scope::Surviving || scope==Scope::LiveQuad) && !nullPath && emptyPath;
    }

    // The PS primitive mask follows the FSSM user-data SGPRs. VINTRP
    // consumes it via M0, sometimes after the scheduler moves it through
    // a temporary. It is not a numeric root constant or a descriptor.
    bool InitParameter(Emitter& e, UINT flags)
    {
        const UINT reg=flags>>16;
        if (reg>32 || e.state.s[reg]!=compute_detail::rdna::Unknown) return false;
        e.state.s[reg]=compute_detail::rdna::PixelParameter;
        return true;
    }

    bool LoadParameter(const Emitter& e, UINT src) const
    {
        return (!e.masked || Live()) && src<106 && !e.state.pendingScalar[src] &&
               e.state.s[src]==compute_detail::rdna::PixelParameter;
    }

    bool Begin(Emitter& e)
    {
        if ((join && e.pc>join) || (emptyPath && !nullPath && e.pc>=emptyPath)) return false;
        // Swizzle ages are local to an arm. An outstanding read cannot
        // escape through a join whose bypass never issued it.
        if (!flow.arms.empty() && e.pc==flow.arms.back().end &&
            (outstanding.any() || localSave!=UINT_MAX)) return false;
        if (survivors!=UINT_MAX && (Mask(e,survivors)!=Scope::Surviving || !e.masked)) return false;
        bool restoring=false;
        if (inlineRestore) {
            // A short opposite arm may omit EXECZ entirely. Match the
            // restore at an instruction boundary, never inside a literal.
            UINT op=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,op)) return false;
            restoring=op==inlineRestore;
            if (!restoring && (op>>31) && op>>26!=0x33 && op>>26!=0x35) return false;
        }
        if (restoring || (join && e.pc==join)) {
            // EXECZ may have bypassed every scalar descriptor write.
            // No such identity can escape the arm on its own.
            // EXEC & P and EXEC & ~P partition the saved lanes. A new
            // VGPR is defined at reconvergence only if both arms wrote it.
            const auto common=firstArm & e.state.v;
            const auto commonPacked=common & incomingPacked & e.state.packed;
            const auto commonZero=common & incomingZero & e.state.zero;
            if (!restoring) {
                e.state.Merge(*bypass);
                // A scalar comparison executed only for this EXECZ
                // region cannot define SCC on the skipped edge.
                if (localCompare) {
                    e.state.scc=e.state.uniformScc=false;
                    e.state.knownScc=-1;
                    localCompare=false;
                }
            }
            inlineRestore=0;
            e.state.v|=common;
            e.state.packed|=commonPacked;
            e.state.zero|=commonZero;
            incoming|=common;
            firstArm.reset();
            for (UINT i=0;i<temporaryScalars.size();++i) if (temporaryScalars[i]) {
                e.state.s[i]=compute_detail::rdna::Unknown;
                e.state.wordWhen[i]=0;
            }
            temporaryScalars.reset();
            e.state.conditional.reset();
            bypass.reset();
            join=0;
        }
        return (outstanding&e.state.v).none() && flow.Begin(e);
    }

    bool Select(Emitter& e, UINT op, bool save=false)
    {
        flow.execVote=false;
        if (outstanding.any() || discarded || !flow.loops.empty()) return false;
        if (scope==Scope::Selected) {
            // A second CMPX can only remove lanes. Keep the original
            // join and parent; no inner restore or arm-defined value
            // may escape. An opposite arm needs its full partition.
            if (save) return NestedKill(e,op);
            if (!join || firstArm.any() || survivors!=UINT_MAX) return false;
            flow.uniform.reset();
            selectedVote=false;
            return e.Vector(op) && e.valid && e.masked;
        }
        if ((survivors!=UINT_MAX && !Live()) ||
            (flow.Open() && (save ? localSave!=UINT_MAX ||
             (survivors!=UINT_MAX && scope!=Scope::LiveQuad) : localSave==UINT_MAX))) return false;
        flow.uniform.reset();
        // VGPRs written on the selected edge become available to that
        // edge only. Restore the intersection once the old EXEC returns.
        incoming=e.state.v;
        incomingPacked=e.state.packed;
        incomingZero=e.state.zero;
        beforeSelect=scope;
        scope=Scope::Selected;
        if (!save) return e.Vector(op) && e.valid && e.masked;
        // AND_SAVEEXEC may use the same SGPR pair as source and
        // destination. The shared emitter snapshots SRC0 first.
        const UINT dst=(op>>16)&127;
        if (dst>=106 || dst==survivors || e.state.pendingScalar[dst] ||
            (e.waveSize==64 && e.state.pendingScalar[dst+1]) ||
            !e.IsPredicate(op&255) || !e.Instruction(op) || !e.masked) return false;
        saved[dst]=beforeSelect;
        liveParents.set(dst,beforeSelect==Scope::Surviving || beforeSelect==Scope::LiveQuad);
        if (flow.Open()) localSave=dst;
        return e.valid;
    }

    Scope Mask(const Emitter& e, UINT src) const
    {
        if (src==126) return scope;
        return src<saved.size() && e.IsPredicate(src) ? saved[src] : Scope::Unknown;
    }

    bool TemporaryWord(const Emitter& e, UINT reg)
    {
        if (reg>=106 || e.state.pendingScalar[reg]) return false;
        const UINT pair=e.waveSize==64 ? reg&~1u : reg;
        // A descriptor load can already have reused a WQM temporary.
        // Only a still-intact predicate names a saved mask. Invalidate
        // stale tags before an unrelated predicate can reuse that pair.
        if (pair==localSave || pair==survivors || pair==expanded ||
            Mask(e,pair)!=Scope::Unknown) return false;
        saved[pair]=Scope::Unknown;
        flow.uniform.reset(pair);
        temporaryScalars.set(reg);
        return true;
    }

    void FinishSelection(Emitter& e, bool opposite=false)
    {
        e.state.v&=incoming;
        e.state.uniform&=incoming;
        // A subsequent image store uses these facts for its typed view.
        // The opposite arm starts with the parent's facts, then meets
        // the first arm's results when both partitions return.
        if (opposite) {
            std::swap(e.state.packed,incomingPacked);
            std::swap(e.state.zero,incomingZero);
        } else {
            e.state.packed&=incomingPacked;
            e.state.zero&=incomingZero;
        }
        // A skipped EXECZ arm does not define a predicate for sibling
        // lanes, even when both paths had a mask in the same SGPR pair.
        for (UINT i=0;i<selectedPredicates.size();++i) if (selectedPredicates[i]) {
            e.state.s[i]=compute_detail::rdna::Unknown;
            if (e.waveSize==64) e.state.s[i+1]=compute_detail::rdna::Unknown;
            flow.uniform.reset(i);
        }
        selectedPredicates.reset();
        selectedVote=false;
    }

    bool Move(Emitter& e, UINT op)
    {
        const UINT src=op&255, dst=(op>>16)&127;
        const auto contents=Mask(e,src);
        if (src==126 && scope==Scope::Selected && join && survivors==UINT_MAX && dst<106 &&
            (e.waveSize!=64 || (!(dst&1) && !e.state.pendingScalar[dst+1])) &&
            !e.state.pendingScalar[dst] && saved[dst]==Scope::Unknown) {
            // This narrowed mask is a local predicate, not a parent
            // that can widen EXEC. FinishSelection invalidates it.
            selectedPredicates.set(dst);
            flow.uniform.reset(dst);
            e.DefinePredicate(dst);
            e.body+=e.Mask(dst)+"=active;\n";
            return true;
        }
        if (join || contents==Scope::Unknown || contents==Scope::Selected ||
            (dst!=126 && (dst>=106 || (e.waveSize==64 && (dst&1))))) return false;
        // An EXEC save within a uniform branch must be paired entirely
        // within that same arm. Neither the save nor a new mask identity
        // may flow through a sibling arm or across a loop latch.
        // Nested EXEC can return to a saved live parent only until a
        // discard changes coverage. A matching scope alone is not enough.
        const bool fresh=dst==126 && src<liveParents.size() && liveParents[src] &&
                         scope==Scope::Selected && beforeSelect==contents && !nullPath;
        if (flow.Open() && (!flow.loops.empty() || (survivors!=UINT_MAX && !Live() && !fresh) ||
            (dst==126 ? (src!=localSave || scope!=Scope::Selected) :
             (src!=126 || localSave!=UINT_MAX || Mask(e,dst)!=Scope::Unknown)))) return false;
        const auto value=src==126 ? std::string("active") : e.Mask(src);
        if (dst==126) {
            flow.execVote=false;
            if (survivors!=UINT_MAX && ((src!=survivors && !fresh) || !emptyPath || testSurvivors))
                return false;
            if (scope==Scope::Selected) {
                if (beforeSelect!=contents || outstanding.any()) return false;
                FinishSelection(e);
                e.masked=contents==Scope::Surviving || contents==Scope::LiveQuad;
            }
            e.body+="active="+value+";\n";
            if (flow.Open()) {
                saved[src]=Scope::Unknown;
                e.state.s[src]=compute_detail::rdna::Unknown;
                if (e.waveSize==64) e.state.s[src+1]=compute_detail::rdna::Unknown;
                localSave=UINT_MAX;
            }
            scope=contents;
            if (scope==Scope::Covered) quadInputs=false;
        } else {
            if (dst==survivors || (survivors!=UINT_MAX && !Live()) ||
                e.state.pendingScalar[dst] || (e.waveSize==64 && e.state.pendingScalar[dst+1]))
                return false;
            e.DefinePredicate(dst);
            flow.uniform.reset(dst);
            saved[dst]=contents;
            liveParents.set(dst,src==126 && Live());
            if (flow.Open()) localSave=dst;
            e.body+=e.Mask(dst)+"="+value+";\n";
        }
        return true;
    }

    bool Intersect(Emitter& e, UINT op)
    {
        flow.execVote=false;
        const UINT src=op&255, other=(op>>8)&255;
        const auto a=Mask(e,src), b=Mask(e,other);
        if (join || a==Scope::Unknown || b==Scope::Unknown ||
            ((a==Scope::Selected || b==Scope::Selected) && expanded==UINT_MAX) ||
            !e.Instruction(op)) return false;
        if (expanded!=UINT_MAX) {
            // The selected lanes can be narrowed by WQM once more
            // before a second WQM restores the saved parent mask.
            if ((src==126 && other==expanded) || (other==126 && src==expanded)) {
                saved[expanded]=Scope::Unknown;
                expanded=UINT_MAX;
                return true;
            }
            if (localSave!=UINT_MAX) {
                if (src!=localSave && other!=localSave) return false;
                saved[localSave]=Scope::Unknown;
                saved[expanded]=Scope::Unknown;
                localSave=UINT_MAX;
            }
            // Only the fresh WQM result, intersected with the saved
            // whole-quad scope, may resume helper execution.
            if (!((src==expanded && b==beforeSelect) || (other==expanded && a==beforeSelect)) ||
                src==other) return false;
            expanded=UINT_MAX;
            FinishSelection(e);
            scope=Scope::LiveQuad;
            return true;
        }
        if (survivors!=UINT_MAX) {
            if (scope==Scope::LiveQuad || nullPath) {
                if (!((src==126 && other==survivors) || (other==126 && src==survivors))) return false;
                scope=Scope::Surviving;
                return true;
            }
            if (!emptyPath || nullPath || testSurvivors || (src!=survivors && other!=survivors) ||
                scope!=Scope::Selected) return false;
            if (localSave!=UINT_MAX) {
                if ((src!=localSave && other!=localSave) ||
                    (beforeSelect!=Scope::Covered && beforeSelect!=Scope::Surviving)) return false;
                saved[localSave]=Scope::Unknown;
                localSave=UINT_MAX;
            }
            // The remaining lanes did not run the CMPX-selected arm.
            FinishSelection(e);
            scope=Scope::Surviving;
            return true;
        }
        const auto restored=(a==Scope::Covered || b==Scope::Covered) ? Scope::Covered : Scope::Quad;
        if (scope==Scope::Selected) {
            if (beforeSelect!=restored || outstanding.any()) return false;
            FinishSelection(e);
        }
        scope=restored;
        if (scope==Scope::Covered) quadInputs=false;
        e.masked=false;
        return e.valid;
    }

    bool Expand(Emitter& e)
    {
        flow.execVote=false;
        // Every quad reaching this unguarded site contains at least one
        // covered lane. Pixel-shader QuadRead* includes its helper lanes.
        if (join || scope==Scope::Selected || survivors!=UINT_MAX) return false;
        // Rasterizer-provided SV_Position and SV_IsFrontFace are also
        // defined for helpers. A guest VGPR write before WQM, including
        // an overwrite of one of these inputs, is covered lanes only.
        if (scope==Scope::Covered) quadInputs=!coveredWrites;
        scope=Scope::Quad;
        // S_WQM also replaces SCC with a nonzero test. An entering
        // covered quad is nonempty, regardless of any prior comparison.
        e.state.scc=e.state.uniformScc=true;
        e.state.knownScc=1;
        e.body+="active=true;scc=true;\n";
        return true;
    }

    bool ExpandSurvivors(Emitter& e, UINT op)
    {
        const UINT dst=(op>>16)&127;
        if (!quadInputs || expanded!=UINT_MAX || dst==localSave || testSurvivors || !emptyPath || nullPath ||
            scope!=Scope::Selected || (beforeSelect!=Scope::Quad && beforeSelect!=Scope::LiveQuad) ||
            (op&255)!=survivors || dst==survivors || dst>=106 || e.state.pendingScalar[dst] ||
            (e.waveSize==64 && ((dst&1) || e.state.pendingScalar[dst+1]))) return false;
        // As in LARP quad_live, ask both axes before a host discard.
        // Helpers can contribute derivatives but never keep a quad alive.
        const auto live=e.Mask(survivors);
        e.body+="{"+live+"="+live+"&&!IsHelperLane();uint own=uint("+live+");"
                "uint xy=own|QuadReadAcrossX(own);"+e.Mask(dst)+"=(xy|QuadReadAcrossY(xy))!=0u;}\n";
        e.DefinePredicate(dst);
        flow.uniform.reset(dst);
        saved[dst]=Scope::LiveQuad;
        expanded=dst;
        return true;
    }

    bool Complement(Emitter& e, UINT op)
    {
        // ANDN2 EXEC, saved, EXEC begins the opposite arm. Both direct
        // fallthrough and EXECZ must restore the exact saved parent.
        const UINT src=op&255;
        if (scope!=Scope::Selected || join || (flow.Open() && src!=localSave) || survivors!=UINT_MAX ||
            outstanding.any() || Mask(e,src)!=beforeSelect || !e.Instruction(op)) return false;
        firstArm=e.state.v;
        FinishSelection(e,true);
        flow.uniform.reset();
        const UINT expected=(e.waveSize==64 ? 0xbefe0400u : 0xbefe0300u)|src;
        UINT next=0;
        if (!compute_detail::ReadPod(e.code,e.pc*4,next)) return false;
        if (next>>16!=0xbf88) {
            inlineRestore=expected;
            return true;
        }
        ++e.pc;
        UINT restore=0;
        return BranchEmpty(e,next) && compute_detail::ReadPod(e.code,join*4,restore) && restore==expected;
    }

    bool Exclude(Emitter& e, UINT op)
    {
        const UINT dst=(op>>16)&127, src=op&255;
        if (flow.Open() && survivors==UINT_MAX) {
            // In a conditional first kill the untaken path already owns
            // the complete coverage predicate. The taken path must only
            // shrink that same word and restore its own parent locally.
            if (flow.arms.size()!=1 || flow.arms.back().alternate || !flow.loops.empty() ||
                localSave==UINT_MAX || dst!=src || dst>=106 || dst==localSave) return false;
            const auto& parent=flow.arms.back().incoming;
            if (parent.s[dst]!=compute_detail::rdna::Predicate || parent.pendingScalar[dst] ||
                (e.waveSize==64 && (parent.s[dst+1]!=compute_detail::rdna::Predicate ||
                                    parent.pendingScalar[dst+1]))) return false;
        }
        if (scope!=Scope::Selected || join || outstanding.any() || selectedPredicates.any() ||
            dst>=106 || e.state.pendingScalar[dst] || (e.waveSize==64 && e.state.pendingScalar[dst+1]) ||
            (survivors==UINT_MAX ? Mask(e,src)!=Scope::Covered : src!=survivors || dst!=survivors) ||
            ((op>>8)&255)!=126 ||
            !e.Instruction(op) || !e.IsPredicate(dst)) return false;
        liveParents.reset();
        survivors=dst;
        saved[dst]=Scope::Surviving;
        testSurvivors=true;
        return true;
    }

    bool BranchNoSurvivors(const Emitter& e, UINT op)
    {
        const auto distance=static_cast<int16_t>(op);
        if (!testSurvivors || distance<=0) return false;
        // Every exclusion must target the same terminal, side-effect
        // free null export. A jump into its middle is not equivalent.
        const size_t target=e.pc+static_cast<UINT>(distance);
        if (target>=e.code.size()/4 || (emptyPath && emptyPath!=target)) return false;
        emptyPath=target;
        testSurvivors=false;
        return true;
    }

    bool Export(Emitter& e, UINT op)
    {
        if (!e.masked) return !nullPath;
        if (scope!=Scope::Surviving || !emptyPath) return false;
        if (nullPath) {
            if (nullExport || (op&0x1fff)!=0x1890) return false;
            nullExport=true;
        } else if (!discarded) {
            e.body+="if(!active)discard;\n";
            discarded=true;
        }
        return true;
    }

    bool End(const Emitter& e, bool& ended)
    {
        if (join || outstanding.any()) return false;
        if (!emptyPath) {
            if (e.masked) return false;
        } else if (!nullPath) {
            if (!discarded || e.pc!=emptyPath) return false;
            nullPath=true;
            return true;
        } else if (!nullExport) return false;
        ended=true;
        return true;
    }

    bool BranchEmpty(const Emitter& e, UINT op)
    {
        const auto distance=static_cast<int16_t>(op);
        if (join || scope!=Scope::Selected || distance<=0 || !flow.Contains(e.pc+static_cast<UINT>(distance)) ||
            e.pc+static_cast<UINT>(distance)>=e.code.size()/4) return false;
        // Vector writes are EXEC-predicated. Record scalar identities
        // separately so a skipped descriptor cannot reach the join.
        join=e.pc+static_cast<UINT>(distance);
        bypass=std::make_unique<compute_detail::rdna::State>(e.state);
        return true;
    }

    // Inside a nonempty EXECZ arm a uniform comparison is true for all
    // selected lanes or none. A VCC branch around an exclusion can thus
    // be evaluated locally: inactive lanes clear no bits in either case.
    // Accept only monotone removal, a shared empty exit and a matching
    // EXEC intersection. No selected values may escape via the bypass.
    bool GuardDiscard(Emitter& e, UINT op)
    {
        const auto distance=static_cast<int16_t>(op);
        if (beforeSelect!=Scope::Surviving || !join || distance<=0 || !emptyPath ||
            !selectedVote || !flow.uniform[106] || !e.IsPredicate(106)) return false;
        const auto target=e.pc+static_cast<UINT>(distance);
        if (target>join) return false;
        const bool wide=e.waveSize==64;
        enum class Step { Remove, Test, Intersect, Done };
        auto step=Step::Remove;
        e.body+=((op>>16)&1) ? "if(!mask[106]){\n" : "if(mask[106]){\n";
        while (e.pc<target) {
            if (flow.latches.contains(e.pc)) return false;
            const UINT word=e.Next(), src=word&255, other=(word>>8)&255;
            if (!e.valid) return false;
            if ((word>>16)==0xbf80) continue;
            if (step==Step::Remove && (word>>23)==(wide ? 0x115u : 0x114u) &&
                ((word>>16)&127)==survivors && src==survivors && other==126 &&
                e.Instruction(word)) {
                testSurvivors=true;
                step=Step::Test;
            } else if (step==Step::Test && word>>16==0xbf84 && BranchNoSurvivors(e,word)) {
                step=Step::Intersect;
            } else if (step==Step::Intersect && (word>>16)==(wide ? 0x87feu : 0x877eu) &&
                ((src==126 && other==survivors) || (other==126 && src==survivors)) &&
                e.Instruction(word)) step=Step::Done;
            else return false;
        }
        e.body+="}\n";
        // The fallthrough updated SCC whereas the taken edge kept its
        // old wave-wide value. Neither one can be consumed as a scalar.
        e.state.scc=e.state.uniformScc=false;
        e.state.knownScc=-1;
        liveParents.reset();
        selectedVote=false;
        flow.uniform.reset();
        return step==Step::Done && e.valid;
    }

    // The inner selection can only subtract lanes from a saved coverage
    // mask. Its EXECZ bypass and the surrounding uniform bypass retain
    // that mask. Both converge on the original parent before further ALU.
    bool NestedKill(Emitter& e, UINT op)
    {
        const bool wide=e.waveSize==64;
        const UINT inner=(op>>16)&127, predicate=op&255;
        const bool quad=beforeSelect==Scope::Quad || beforeSelect==Scope::LiveQuad;
        if (!join || firstArm.any() || outstanding.any() || !bypass || localSave==UINT_MAX ||
            flow.arms.size()!=1 || flow.arms.back().alternate ||
            flow.arms.back().end!=join+(quad ? 2 : 1) || join<e.pc ||
            (join-e.pc!=2 && (!quad || join-e.pc!=6)) ||
            !e.IsPredicate(predicate) || !selectedPredicates[predicate] ||
            inner>=106 || inner==localSave || e.state.pendingScalar[inner] ||
            (wide && ((inner&1) || e.state.pendingScalar[inner+1]))) return false;
        const UINT remove=e.Next(), branch=e.Next(), live=remove&255;
        if (!e.valid || live>=106 || live==inner || live==localSave ||
            (remove>>23)!=(wide ? 0x115u : 0x114u) || ((remove>>16)&127)!=live ||
            ((remove>>8)&255)!=126 || branch>>16!=0xbf84 ||
            (survivors==UINT_MAX ? Mask(e,live)!=Scope::Covered : live!=survivors) ||
            selectedPredicates[live] || temporaryScalars[live]) return false;
        const auto retained=[&](const auto& state) {
            return state.s[live]==compute_detail::rdna::Predicate && !state.pendingScalar[live] &&
                   (!wide || (state.s[live+1]==compute_detail::rdna::Predicate &&
                              !state.pendingScalar[live+1]));
        };
        if (!retained(*bypass) || !retained(flow.arms.back().incoming) ||
            !e.Instruction(op) || !e.Instruction(remove)) return false;
        liveParents.reset();
        survivors=live;
        saved[live]=Scope::Surviving;
        selectedPredicates.set(inner);
        saved[inner]=Scope::Unknown;
        testSurvivors=true;
        if (!BranchNoSurvivors(e,branch)) return false;
        if (e.pc==join) return true;
        // Two WQM/intersection pairs without intervening consumers
        // retire the inner mask. The outer WQM recomputes quad liveness
        // from the same survivors. Never publish dead temporary values.
        const UINT expand=e.Next(), narrow=e.Next(), again=e.Next(), restore=e.Next();
        const UINT tmp=(expand>>16)&127, andExec=wide ? 0x87feu : 0x877eu;
        const auto intersection=[&](UINT word, UINT src) {
            return (word>>16)==andExec &&
                ((word&65535)==((tmp<<8)|src) || (word&65535)==((src<<8)|tmp));
        };
        if (!e.valid || e.pc!=join || tmp>=106 || tmp==live || tmp==localSave || tmp==inner ||
            (expand&0xff80ff00)!=(wide ? 0xbe800a00u : 0xbe800900u) ||
            (expand&255)!=live || again!=expand || !intersection(narrow,126) ||
            !intersection(restore,inner) || e.state.pendingScalar[tmp] ||
            (wide && ((tmp&1) || e.state.pendingScalar[tmp+1]))) return false;
        selectedPredicates.set(tmp);
        saved[tmp]=Scope::Unknown;
        return true;
    }

    bool localCompare=false;

    bool CompareScalar(Emitter& e, UINT op)
    {
        if (!flow.loops.empty()) return false;
        if (!e.masked || Live()) return e.Instruction(op);
        if (!join || scope!=Scope::Selected) return false;
        // Only the current subset has initialized its SMEM operands.
        // This comparison can feed a mask select, never a host branch.
        e.body+="if(active){\n";
        if (!e.Instruction(op)) return false;
        e.body+="}else{scc=false;}\n";
        localCompare=true;
        return true;
    }

    bool SelectedLoad(Emitter& e, UINT op)
    {
        // An image atomic updates memory, so its scope must exclude
        // helper lanes by construction. A CMPX selection derived from
        // Covered (or from Surviving after a discard) and the Surviving
        // scope itself both denote active covered lanes only; Quad and
        // LiveQuad scopes still reject writes. The emitter emits its
        // own active guard and bounds check, and the wrapper below
        // also guards the GLC result publication.
        const bool selectedAtomic=(op>>26)==0x3c && (op&0x1000)!=0 &&
            ((op>>18)&127)>=0x0f && ((op>>18)&127)<=0x1f &&
            ((scope==Scope::Selected &&
              (beforeSelect==Scope::Covered || beforeSelect==Scope::Surviving)) ||
             (Live() && scope==Scope::Surviving));
        if ((!Live() && (!join || scope!=Scope::Selected) && !selectedAtomic) ||
            outstanding.any()) return false;
        if (op>>26==0x3d) {
            const UINT kind=(op>>18)&255, base=(op&63)*2;
            if (kind==8 || kind==9) {
                // S_BUFFER_LOAD_DWORD[X2] is a data fetch. Guard the
                // access itself, retain the regular descriptor/offset
                // validation, and invalidate the words at the bypass.
                const UINT dst=(op>>6)&127, width=1u<<(kind-8);
                if (!join || dst+width>106) return false;
                for (UINT i=dst;i<dst+width;++i) if (!TemporaryWord(e,i)) return false;
                e.body+="[branch]if(active){\n";
                if (!e.Instruction(op) || e.hasStore) return false;
                e.body+="}\n";
                return true;
            }
            // S_LOAD_DWORDX4/X8 from a table names a view.
            return (kind==2 || kind==3) && base<105 && e.state.s[base]<=compute_detail::rdna::Table &&
                   e.Instruction(op);
        }
        if ((op&~0x00040f3au)!=0xf0001000 && !(scope==Scope::LiveQuad && !(op&0x1000)) &&
            !selectedAtomic) return false;
        // Mask the load itself. Inactive lanes may have no coordinate.
        // Derivative sampling needs a separate quad-scope restore.
        e.body+="if(active){\n";
        if (!e.Instruction(op) || (e.hasStore && !selectedAtomic)) return false;
        e.body+="}\n";
        return true;
    }

    bool Swizzle(Emitter& e, UINT op)
    {
        const UINT arg=e.Next(), src=arg&255, dst=arg>>24;
        const auto whole=scope==Scope::Selected ? beforeSelect : scope;
        if (!e.valid || (arg&0xffff00) || outstanding[dst] || e.state.pendingBuffer[dst] ||
            (whole!=Scope::Quad && whole!=Scope::LiveQuad))
            return false;
        mixedLgkm|=e.state.pendingScalar.any();
        // Bit 15 selects a two-bit source per corner. The alternate
        // AND/OR/XOR encoding is quad-local only if bits 2..4 survive.
        if (!(op&0x8000) && ((op&28)!=28 || ((op>>5)&28) || ((op>>10)&28))) return false;
        std::array<UINT,4> pick{};
        for (UINT lane=0;lane<4;++lane)
            pick[lane]=(op&0x8000) ? (op>>(2*lane))&3 :
                ((lane&(op&3))|((op>>5)&3))^((op>>10)&3);
        // Broadcast and exchange are defined for helper lanes. Evaluate
        // the quad read before applying EXEC to the destination. The
        // ISA specifies zero when the source is outside EXEC.
        const auto input=e.Read(256+src,0);
        if (!e.valid) return false;
        const auto x=e.masked ? "(active?"+input+":0u)" : input;
        const auto id=std::to_string(e.temp++), value="swizzled"+id;
        e.body+="uint "+value+"=";
        if (pick[0]==pick[1] && pick[1]==pick[2] && pick[2]==pick[3])
            e.body+="QuadReadLaneAt("+x+","+e.Bits(pick[0])+");\n";
        else {
            // Exchange operators avoid assuming the wave's lane index
            // is the screen-space corner number.
            for (UINT lane=1;lane<4;++lane) if ((lane^pick[lane])!=pick[0]) return false;
            constexpr const char* swaps[]{"","QuadReadAcrossX","QuadReadAcrossY","QuadReadAcrossDiagonal"};
            e.body+=std::string(swaps[pick[0]])+"("+x+");\n";
        }
        e.Put(dst,value,e.state.packed[src]);
        for (auto& n:age) if (n && n<64) ++n;
        age[dst]=1;
        outstanding.set(dst);
        e.state.v.reset(dst);
        return true;
    }

    void Wait(Emitter& e, UINT op)
    {
        const UINT left=(op>>8)&63;
        // SMEM and DS share LGKM but do not retire in a common issue
        // order. Only a complete drain proves both classes have retired.
        if (mixedLgkm && left) return;
        mixedLgkm=false;
        for (UINT i=0;i<age.size();++i) if (age[i]>left && left<63) {
            age[i]=0;
            outstanding.reset(i);
            e.state.v.set(i);
        }
    }
};

} // namespace pc_compat::native_shader
