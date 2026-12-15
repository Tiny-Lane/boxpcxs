#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

void Emitter::EndBlock()
{
    if (guarded) body += "}\n";
    guarded = false;
}

void Emitter::BeginBlock(size_t start)
{
    if (guarded || (sharedPc==SIZE_MAX && targets.empty() && loops.empty() && !earlyExit)) return;
    body+="if(jump<="+PcValue(start)+"){\n";
    guarded=true;
}

bool Emitter::UniformScc()
{
    if (!state.scc) return false;
    if (state.uniformScc) return true;
    // Logical mask instructions retain a per-lane predicate until a
    // scalar consumer needs the nonzero bit. The rendezvous is global,
    // but parked waves must keep their own pending SCC definition.
    EndBlock();
    reduces=true;
    const auto vote="vote"+LocalId();
    body+="bool "+vote+"=anyLane(scc,lane);\n";
    BeginBlock(pc-1);
    body+="scc="+vote+";\n";
    state.uniformScc=true;
    return true;
}

std::string Emitter::CountMask(UINT src)
{
    // ScalarWord can request a surviving half of a split predicate.
    // Its ballot still lives at the original even base. Exclude the
    // overwritten half here, without treating the pair as a predicate.
    const bool split=!graphicsStage && waveSize==64 && src<106 &&
                     state.s[src]==Predicate && !IsPredicate(src&~1u);
    const auto predicate=split ? "((lane&32u)=="+Bits((src&1u)*32u)+"&&"+Mask(src&~1u)+")" :
                                 PredicateSource(src);
    if (program.resources && out.directRegister==UINT_MAX && (waveSize==32 || threads<=32)) {
        // One host wave supplies exactly one guest mask, even at an
        // odd SGPR. No group scratch or cross-wave barrier is necessary.
        const auto name="ballot"+LocalId();
        body+="uint2 "+name+"=uint2(WaveActiveBallot("+predicate+").x,0u);\n";
        return name;
    }
    ballots=true;
    EndBlock();
    const auto name="ballot"+LocalId();
    body+="uint2 "+name+"=guestMask("+predicate+",lane);\n";
    BeginBlock(pc-1);
    return name;
}

// The first predecessor fixes the representation of each live SGPR.
// A later edge can carry the same mask as DWORDs after READLANE, or
// still hold a predicate when the first edge restored the spill.
// Convert only the arriving edge, while its jump guard is still open.
void Emitter::AlignMasks(const State& incoming, size_t target)
{
    // Either conversion requires a complete guest wave. Converting
    // DWORDs to a predicate in a short wave would discard high bits
    // that a later scalar ballot (e.g. S_NOT_B64) can still observe.
    if (!guarded || graphicsStage || !threads || threads%waveSize) return;
    const UINT width=waveSize/32;
    for (UINT i=0;i<106;i+=width) {
        const int from=state.s[i], to=incoming.s[i];
        if (!((from==Data && to==Predicate) || (from==Predicate && to==Data))) continue;
        if (state.pendingScalar[i] || incoming.pendingScalar[i]) continue;
        if (width==2 && (state.s[i+1]!=from || incoming.s[i+1]!=to ||
                         state.pendingScalar[i+1] || incoming.pendingScalar[i+1])) continue;
        // Restoring a fall-through spill already supplies an inexpensive
        // predicate. Avoid ballots and jump-edge copies for dead words.
        // A synthetic jump can have zero displacement. It remains a
        // taken edge, even if its destination equals the following PC.
        const bool fallthrough=target==SIZE_MAX;
        if ((from==Predicate || !fallthrough) &&
            !schedule.UsesMask(fallthrough ? pc : target,i,waveSize)) continue;
        if (from==Data) {
            body+=Mask(i)+"="+PredicateSource(i)+";\n";
            DefinePredicate(i);
        } else {
            // CountMask places any cross-half rendezvous outside the guard.
            const auto words=CountMask(i);
            body+=S(i)+"="+words+".x;\n";
            state.s[i]=Data;
            if (width==2) {
                body+=S(i+1)+"="+words+".y;\n";
                state.s[i+1]=Data;
            }
        }
    }
}

bool Emitter::OnlyTerminalTargets() const
{
    if (earlyExit) return false;
    for (const auto& edge:targets) {
        UINT target=0;
        if (!ReadPod(code,edge.first*4,target) || target!=0xbf810000) return false;
    }
    return true;
}

// A numeric overwrite can leave a prior mask name in the copy set.
// Require both words to remain readable predicates on entry and return.
static State::MaskCopies::Set ExecCopies(const Emitter& e)
{
    auto copies=e.state.copies.Copies(126);
    if (copies.count()>1) {
        for (UINT i=0;i<=106;++i)
            if (copies[i] && (!e.IsPredicate(i) || e.state.pendingScalar[i] ||
                (e.waveSize==64 && e.state.pendingScalar[i+1]))) copies.reset(i);
    }
    return copies;
}

bool Emitter::CloseLoop(size_t target, UINT kind)
{
    if (state.tailMask!=UINT_MAX) return false;
    if (kind!=2 || loops.empty() || loops.back().header!=target ||
        schedule.loops.at(target)!=pc-1) return false;
    EndBlock();
    const auto& loop=loops.back();
    // A saved image used at the top of the loop cannot silently become
    // another tuple, or supply an ordinary numeric input next iteration.
    if ((loop.imageAtHeader && state.imageMove.snapshot!=loop.imageAtHeader) ||
        (loop.numericAtHeader&state.opaque).any()) return false;
    // Recheck exits introduced after the barrier. A parked wave must
    // not execute a live epilogue while its peers can still iterate.
    if (loop.terminalBarrier && !OnlyTerminalTargets()) return false;
    // A checked field read votes across the entire guest wave. Faults
    // set jump=~0u, so the latch cannot restart them. They still execute
    // groupAny and every group rendezvous until all peers have finished.
    earlyExit|=loop.bitFaultExit;
    // A per-lane write bit proves initialization, never completion.
    // A still pending VM/LGKM result cannot reach the next M0 read.
    if (loop.carriedReads.any() || schedule.indexedLanes.any())
        for (UINT i=0;i<256;++i)
            if ((loop.carriedReads[i] || (schedule.indexedLanes[i] && state.HasSpill(i))) &&
                state.PendingVector(i)) return false;
    for (UINT i=0;i<106;++i) {
        if (!loop.required[i]) continue;
        // A descriptor can already be pending on entry, then retire at
        // a wait in the loop. Check readiness at the consuming operation.
        if (state.s[i]!=loop.initial[i]) return false;
        if (state.s[i]==LoopInput && state.pendingScalar[i]) return false;
        if ((state.s[i]==LoopInput || state.s[i]==CodeLow || state.s[i]==CodeHigh) &&
            state.literals[i]!=loop.literals[i]) return false;
    }
    // Every available header lane must retain its identity. An already
    // sparse VGPR can gain numeric scratch lanes inside the loop: a
    // missing header key cannot be read until WRITELANE defines it.
    if (loop.spills!=state.spills) {
        if (!loop.spills || !state.spills) return false;
        for (const auto& [key,tag]:*loop.spills) {
            const auto it=state.spills->find(key);
            if (it==state.spills->end()) return false;
            // A scratch lane starts every pass unreadable, even if a
            // previous pass left a numeric value. READLANE can only
            // observe a new definition dominating that read.
            if (it->second!=tag && !(tag==Unknown && it->second==Data)) return false;
        }
        for (const auto& [key,tag]:*state.spills) {
            if (loop.spills->contains(key)) continue;
            const auto first=loop.spills->lower_bound(key&~63u);
            // A conditional scratch write merges to Unknown. It is
            // unreadable just like the absent header lane. READLANE
            // still requires a new, definite definition before use.
            if ((tag!=Data && tag!=Unknown) || first==loop.spills->end() ||
                first->first/64!=key/64) return false;
        }
    }
    // Every lane executes the latch, including waves parked at an exit
    // or skipping this loop altogether. Only backedges reset their PC.
    if (sharedLoops) {
        // The uniform step counter visits even skipped blocks. Rewind it
        // only at the synthetic latch, after all lanes have voted. The
        // for-loop increment advances from headerStep-1 to the header.
        const auto header=BlockArgument(UINT(target));
        const auto previous=BlockArgument(loop.headerStep-1u);
        body+="bool again=jump<="+PcValue(pc-1)+";if(again)jump="+header+
              ";if(groupAny(again,lane))stepId="+previous+";\n";
    } else {
        const auto id=to_string(target);
        body+="repeat"+id+"=jump<="+to_string(pc-1)+"u;"
              "if(repeat"+id+")jump="+id+"u;}while(groupAny(repeat"+id+",lane));\n";
    }
    // The scheduler funnels every backedge through this latch. A
    // pending exit can depend on the loop's incoming EXEC only if
    // the latch preserves that fact on all paths, including aliases.
    const bool keptCopies=(loop.execCopies & ~ExecCopies(*this)).none();
    auto latch=state.nonemptyExec;
    if (!loop.enteredNonempty || (loop.requiresCopies && !keptCopies)) latch=false;
    if (loop.requiresNonempty && latch.depth>loops.size()) return false;
    for (auto& [exit,pending]:targets) {
        if (!keptCopies) pending.copies={};
        else pending.copies.ResolveHeader(1u<<(loops.size()-1));
        pending.ResolveLoop(loops.size(),latch);
        // An exit can carry a sampler word to a later sibling loop.
        // Even if this loop never sampled it, retain the literal proof
        // only when every backedge preserves the entry value. Leave
        // arithmetic as runtime data in both cases.
        const auto header=uint8_t(1u<<(loops.size()-1));
        for (UINT i=0;i<106;++i) {
            if (pending.s[i]!=LoopInput || !(pending.literalHeaders[i]&header)) continue;
            if (loop.initial[i]!=LoopInput || pending.literals[i]!=loop.literals[i] ||
                state.s[i]!=LoopInput || state.pendingScalar[i] ||
                state.literals[i]!=loop.literals[i]) pending.s[i]=Data;
            pending.literalHeaders[i]&=uint8_t(~header);
        }
        if (pending.codeFacts && (!pending.codeFacts->indices.splits.empty() ||
                                  pending.codeFacts->deferredFields.any())) {
            auto& facts=pending.EditCodeFacts();
            if (state.codeFacts) {
                facts.indices.CloseLoop(loops.size(),state.codeFacts->indices);
                facts.deferredFields.Intersect(state.codeFacts->deferredFields);
            } else {
                facts.indices={};
                facts.deferredFields={};
            }
            // An early exit may observe a value from a prior iteration.
            // Restore only the numeric origin after the outermost latch,
            // never an address, a carry or an active-lane range.
            if (loops.size()==1) {
                facts.origins.Restore(facts.deferredFields);
                facts.deferredFields={};
            }
        }
    }
    loops.pop_back();
    reachable=false;
    return true;
}

// Reuse the scalar emitter for proof of a bounded, constant SCC cycle.
// A dynamic condition goes through the ordinary CFG.
bool Emitter::FoldScalarLoop(size_t edge)
{
    // A single-block SCC loop can index a code table or a VGPR via M0.
    // A separate dynamic backedge forces scheduling of the whole shader,
    // but this loop may still have a constant induction SGPR. Probe
    // all instructions in isolation, including waits and VGPR writers,
    // then replay on the real emitter only after proving every backedge.
    if (!loops.empty()) return true;
    const bool replay=(state.codeFacts && schedule.tableStart) || schedule.RelativeAccess(pc,edge);
    if (!replay && (guarded || !targets.empty() || earlyExit)) return true;
    UINT op=0;
    if (!ReadPod(code,edge*4,op)) return false;
    ImageProgram preview;
    if (replay) preview=out;
    Emitter trial{program,replay ? preview : out};
    trial.code=code;
    trial.state=state;
    trial.temp=temp;
    trial.indexSerial=indexSerial;
    trial.waveSize=waveSize;
    trial.schedule.indexedLanes=schedule.indexedLanes;
    if (replay) {
        if (schedule.tableStart) trial.schedule=schedule;
        trial.masked=masked;
        trial.threads=threads;
        trial.localWords=localWords;
        trial.selectWrites=selectWrites;
    }
    for (unsigned pass=0;pass<64;++pass) {
        trial.pc=pc;
        while (trial.pc<edge) {
            const auto start=trial.pc;
            const UINT word=trial.Next();
            if (!replay) {
                if (word>>23!=0x17e && (word>>30!=2 || word>>28==11)) return true;
                // Without a private output the probe may only touch constants.
                UINT bits=0;
                if (!trial.state.Constant(word&255,0,bits) ||
                    !trial.state.Constant((word>>8)&255,0,bits)) return true;
            }
            if (!trial.Instruction(word) || !trial.valid || !schedule.Consumed(start,trial.pc)) return true;
            // Keep partial VGPRs on the normal scheduler path. Only it
            // checks their lifetime at every join and EXEC transition.
            if (trial.bitFields.any()) return true;
            if (!replay && (trial.masked || trial.ballots || trial.reduces || !trial.state.uniformScc))
                return true;
        }
        if (trial.pc!=edge || !trial.state.scc || !trial.state.uniformScc || trial.state.knownScc<0)
            return true;
        if (body.size()+trial.body.size()>kMaxNativeSourceBytes) {
            out.rejection={"source-size",pc,op};
            return false;
        }
        if (trial.state.knownScc==int((op>>16)&1)) continue;
        const auto header=pc;
        if (replay) {
            for (unsigned n=0;n<=pass;++n) {
                pc=header;
                while (pc<edge) {
                    const auto start=pc;
                    BeginBlock(start);
                    if (!Instruction(Next()) || !valid || !schedule.Consumed(start,pc) ||
                        body.size()>kMaxNativeSourceBytes) return false;
                }
                if (pc!=edge || !state.scc || !state.uniformScc ||
                    state.knownScc!=int(((op>>16)&1)^(n==pass))) return false;
            }
        } else {
            body+=trial.body;
            state=std::move(trial.state);
            temp=trial.temp;
        }
        pc=schedule.loops.at(header)+1;
        blockStart=pc;
        return true;
    }
    // An always-taken constant branch must not become an infinite GPU loop.
    return false;
}

bool Emitter::OpenLoop(size_t target)
{
    if (state.tailMask!=UINT_MAX) return false;
    // The loop latch votes once per guest wave. Wave32 uses the host
    // ballot directly, wave64 joins both halves through group memory.
    // In either case groupAny keeps exited waves parked at barriers.
    if (loops.size()>=8) return false;
    EndBlock();
    // An EXEC write can be ordered after all vector operations on the
    // first pass and reach their inputs on every subsequent pass.
    auto invariant=state.nonemptyExec;
    if (invariant.depth<=loops.size()) invariant.depth=uint8_t(loops.size()+1);
    const auto written=schedule.WrittenScalars(target,waveSize);
    // Retain only the header's exact EXEC copies. Any intersection
    // relying on these equalities requires them at the merged latch.
    const auto copies=ExecCopies(*this);
    const auto headers=state.copies.Headers(126) | (1u<<loops.size());
    WriteExec(false,invariant,written);
    state.copies={};
    if (copies.count()>1) state.copies.groups.push_back({copies,headers});
    // A saved EXEC can predate a loop and be restored on every exit.
    // Preserve its proof only when neither half can change on any pass.
    for (UINT i=0;i<108;++i) {
        if (!IsPredicate(i) || written[i] || (waveSize==64 && written[i+1])) {
            state.nonemptyMasks[i]=false;
            state.wholeMask[i]=0;
        } else if (state.wholeMask[i]!=State::FullMask) state.wholeMask[i]=0;
    }
    // A definition in a later dynamic iteration cannot prove which
    // scalar words a previous iteration supplied to the header.
    state.path=state.vccVote=0;
    state.wordWhen.fill(0);
    runtimeLoop=reduces=true;
    if (!sharedLoops) body+="bool repeat"+to_string(target)+";[loop] do{\n";
    // A register carried around the loop can change after its first
    // iteration. Refrain from folding its initial numeric value.
    const auto literalHeader=uint8_t(1u<<loops.size());
    for (size_t i=0;i<state.s.size();++i) {
        // Zero is also the upper word of a table address. Preserve
        // that identity, but never fold a zero-initialized counter.
        // Both direct heaps have the same two-word base identity as a descriptor table.
        const bool tableHigh=i && (state.s[i-1]<=Table || state.s[i-1]==ResourceHeap ||
                                   state.s[i-1]==SamplerHeap);
        // An incoming literal can still describe a static sampler.
        // LoopInput is a runtime word for arithmetic. A sampler relying
        // on it requires the same definition at every latch.
        if (state.s[i]==Immediate || (state.s[i]==Zero && !tableHigh)) {
            state.literalHeaders[i]=0;
            state.s[i]=LoopInput;
        }
        if (state.s[i]==LoopInput) state.literalHeaders[i]|=literalHeader;
    }
    // A loop can introduce its first sparse VGPR on a conditional
    // edge. Classify the otherwise undefined register before lowering
    // any path so an early exit cannot expose it as a whole vector.
    // Consumed excludes literal and operand words resembling WRITELANE.
    const auto latch=schedule.loops.at(target);
    for (size_t i=target;i<latch;++i) {
        UINT op=0;
        if (!ReadPod(code,i*4,op)) return false;
        if (op>>16!=0xd761 || !schedule.Consumed(i,i+2)) continue;
        const UINT reg=op&255;
        if (state.v[reg] || state.conditional[reg] || state.HasSpill(reg)) continue;
        UINT arg=0,lane=0;
        if (!ReadPod(code,(i+1)*4,arg)) return false;
        const UINT index=(arg>>9)&511;
        // An indexed write has no statically known target. An Unknown
        // entry keeps the register sparse without authorizing lane zero.
        if (!(index<106 && schedule.indexedLanes[reg]) &&
            (!native_shader::InlineBits(index,lane) || lane>=waveSize)) return false;
        state.EditSpills().emplace(reg*64+lane,Unknown);
    }
    loops.push_back({target,state.s,state.literals,{},state.spills});
    loops.back().headerStep=sharedStep;
    loops.back().imageAtHeader=state.imageMove.snapshot;
    loops.back().numericAtHeader=state.v|state.conditional;
    loops.back().enteredNonempty=invariant.depth==loops.size();
    loops.back().execCopies=copies;
    state.uniformScc=false;
    state.knownScc=-1;
    state.uniform.reset();
    state.zero.reset();
    state.m0.reset();
    blockStart=target;
    return valid;
}

bool Emitter::Branch(UINT op)
{
    const UINT kind = (op>>16)&127;
    if (FallthroughSopp(op)) return true;
    const size_t target=schedule.BranchTarget(pc-1,op);
    if (target>=code.size()/4) return false;
    if (target<pc) {
        // Expand loops with a constant SCC and resolved joins. Each
        // pass re-evaluates the induction SGPR and any M0-relative reads.
        // All runtime backedges point at a scheduler-generated latch.
        if (schedule.Active()) return CloseLoop(target,kind);
        ResetVectorFacts();
        if ((kind!=4 && kind!=5) || state.knownScc<0) return false;
        if (state.knownScc==int(kind&1)) {
            // Bound each induction independently. A nested reduction
            // can finish many short inner loops in one outer loop.
            // Also cap total expanded code, including no-op instructions.
            if (++staticPasses[pc]>64 || (expandedWords+=pc-target)>262144) return false;
            if (target<blockStart) {
                EndBlock();
                // Reset only participants. Waves parked beyond this
                // latch by an outer conditional keep their exit PC.
                body+="if(jump<="+to_string(pc-1)+"u)jump="+to_string(target)+"u;\n";
            }
            pc=target;
        } else staticPasses.erase(pc);
        return true;
    }
    // An impossible EXECZ edge cannot supply a descriptor-free
    // predecessor to a later join. Never fold a loop assumption.
    const bool untaken=kind==8 && !graphicsStage && state.nonemptyExec;
    if (untaken && !NeedsLdsJoin()) return true;
    if (!schedule.Active() && kind==2 && (targets.empty() || targets.begin()->first>target)) {
        // In an unrolled M0 cycle the initial edge skips the induction
        // block. Decode has already validated it and every entry into it.
        blockStart=pc;
        pc=target;
        return true;
    }
    // Reconcile all taken predecessors, including a conditional jump
    // to a target already reached by another jump. Retain the original
    // representation on the fall-through path of a conditional branch.
    const auto propagate=[&](State& taken, State& fall) {
        if ((kind==4 || kind==5) && fall.copies.testsChild && IsPredicate(fall.copies.child)) {
            (kind==5 ? taken : fall).nonemptyMasks[fall.copies.child]=true;
        } else if (kind>=8) {
            taken.nonemptyExec=kind==9;
            fall.nonemptyExec=kind==8;
            taken.emptyExec=kind==8;
            fall.emptyExec=kind==9;
            auto& empty=kind==8 ? taken : fall;
            empty.RecoverWords(empty.whenExecEmpty);
            if (empty.codeFacts && empty.integersWhenExecEmpty.any())
                empty.EditCodeFacts().origins.integer|=empty.integersWhenExecEmpty;
        } else if (kind==6 || kind==7) {
            const int condition=kind==7 ? fall.vccVote : -fall.vccVote;
            taken.Narrow(condition);
            fall.Narrow(-condition);
            // A nonempty subset implies a nonempty EXEC, even when
            // the other branch can execute with no lanes selected.
            if (fall.vccSubset) (kind==7 ? taken : fall).nonemptyExec=true;
            auto& empty=kind==7 ? fall : taken;
            empty.RecoverWords(empty.whenVccEmpty);
        }
    };
    const bool guardVote=!targets.empty() || !loops.empty() || earlyExit;
    auto [pending,fresh]=targets.try_emplace(target,state);
    if (untaken) {
        // The vote and the LDS join below remain on the host timeline.
        // Never discard another, reachable edge to this same target.
        if (fresh) pending->second.barrierOnly=true;
    } else if (fresh || pending->second.barrierOnly) {
        if (!fresh) pending->second=Target(state);
        propagate(pending->second,state);
    } else if (kind==2) {
        AlignMasks(pending->second,target);
        pending->second.Merge(state);
    } else {
        State fall=state;
        AlignMasks(pending->second,target);
        propagate(state,fall);
        pending->second.Merge(state);
        state=std::move(fall);
    }
    std::string test;
    bool selectTarget=false;
    if (kind>=4 && kind<=9) {
        if (kind<6 && !state.scc) return false;
        if ((kind==6 || kind==7) && !IsPredicate(106)) return false;
        // Votes must run outside skipped blocks. A group contains
        // independently branching guest waves, but all host lanes must
        // still encounter the same sequence of group barriers.
        EndBlock();
        // Arithmetic writes a whole-wave SCC. Only a mask result,
        // EXEC or VCC needs a reduction across host wave halves.
        std::string vote="scc";
        if (kind>=6 || !state.uniformScc) {
            reduces=true;
            // Keep the two uses of each ballot temporary short in large
            // Compute control-flow graphs. Preserve graphics cache keys.
            vote=(graphicsStage ? "vote" : "vt")+LocalId();
            const auto predicate=kind<6 ? "scc" : kind<8 ? "mask[106]" : "active";
            body+="bool "+vote+"=anyLane("+predicate+",lane);\n";
        }
        // Votes rendezvous even for parked waves. The compute prologue
        // also initializes SCC before any PC guard, so a uniform SCC and
        // a literal target can use the same branch-free update. Indexed
        // targets must stay guarded because the block may be skipped.
        selectTarget=guardVote && blockData.empty() && sharedPc==SIZE_MAX &&
            (!graphicsStage || kind>=6 || !state.uniformScc);
        if (guardVote && !selectTarget) body += "if(jump<="+PcValue(pc-1)+") ";
        test = kind&1 ? vote : "!"+vote;
    } else if (kind!=2) return false;
    blockStart=pc;
    const auto destination=blockData.empty() ? PcValue(target) : BlockArgument(UINT(target));
    if (selectTarget) {
        body+="jump=select((jump<="+PcValue(pc-1)+")&("+test+"),"+destination+",jump);\n";
    } else {
        if (!test.empty()) body += "if ("+test+") ";
        body += "jump="+destination+";\n";
    }
    EndBlock();
    reachable = kind!=2;
    return true;
}

} // namespace pc_compat::compute_detail::rdna
