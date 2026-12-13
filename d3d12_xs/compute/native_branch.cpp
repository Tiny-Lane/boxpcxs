#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

void Emitter::EndBlock()
{
    if (guarded) body += "}\n";
    guarded = false;
}

void Emitter::BeginBlock(size_t start)
{
    if (guarded || (targets.empty() && loops.empty() && !earlyExit)) return;
    body+="if(jump<="+to_string(start)+"u){\n";
    guarded=true;
}

std::string Emitter::CountMask(UINT src)
{
    if (waveSize!=64 || threads%64) { valid=false; return {}; }
    ballots=true;
    EndBlock();
    const auto name="ballot"+to_string(temp++);
    body+="uint2 "+name+"=guestMask("+PredicateSource(src)+",lane);\n";
    BeginBlock(pc-1);
    return name;
}

bool Emitter::CloseLoop(size_t target, UINT kind)
{
    const bool vcc=kind==6 || kind==7;
    if (schedule.Active()) {
        if (kind!=2 || loops.empty() || loops.back().header!=target ||
            headers.at(target)!=pc-1) return false;
        EndBlock();
        const auto& loop=loops.back();
        for (UINT i=0;i<106;++i)
            if (loop.required[i] && state.s[i]!=loop.initial[i]) return false;
        const auto id=to_string(target);
        body+="repeat"+id+"=jump<="+to_string(pc-1)+"u;"
              "if(repeat"+id+")jump="+id+"u;}while(groupAny(repeat"+id+",lane));\n";
        loops.pop_back();
        reachable=false;
        return true;
    }
    if (loops.empty() || target!=loops.back().updatePc ||
        (vcc ? state.s[106]!=Predicate || state.s[107]!=Predicate : !state.scc)) return false;
    const Loop edge=loops.back();
    const bool predicate=(edge.update>>16)==0x87fe;
    // The loop either removes completed lanes from a saved EXEC or
    // compares a scalar countdown with zero. Reject other back edges.
    UINT prev=0, prior=0;
    if (pc<3 || !ReadPod(code,(pc-2)*4,prev) ||
        !ReadPod(code,(pc-3)*4,prior)) return false;
    if (!edge.update) {
        if (headers.at(target)!=pc-1 || (!vcc && kind!=4)) return false;
    } else if (predicate) {
        const UINT mask=(edge.update>>8)&255;
        if (kind!=5 || prev!=(0x8a807e00u|(mask<<16)|mask)) return false;
    } else {
        const UINT counter=prev&255;
        if (kind!=4 || (prev>>8)!=0xbf0680 || counter>=106 ||
            prior!=(0x8100c100u|(counter<<16)|counter)) return false;
    }
    EndBlock();
    // Every host wave participates in the vote. A finished guest wave
    // parks at the exit PC while its peers continue their own work.
    const auto id=to_string(edge.header);
    body+="bool take"+id+"=anyLane("+(vcc ? "mask[106]" : "scc")+",lane);\n";
    body+="repeat"+id+"=jump<="+to_string(pc-1)+"u&&"+(kind&1 ? "" : "!")+"take"+id+";\n";
    body+="if(repeat"+id+"){\n";
    State exit=state;
    if (edge.update && !ScalarBinary(edge.update)) return false;
    for (UINT i=0;i<106;++i) if (edge.required[i] && state.s[i]!=edge.initial[i]) return false;
    state=exit;
    state.knownScc=-1;
    body+="jump="+id+"u;}else{jump=max(jump,"+to_string(pc)+"u);}\n";
    body+="}while(groupAny(repeat"+id+",lane));\n";
    loops.pop_back();
    blockStart=pc;
    return true;
}

bool Emitter::Preheader(size_t target)
{
    const size_t start=pc;
    size_t update=0;
    UINT instruction=0;
    while (pc<target) {
        boundaries[pc]=true;
        const UINT word=Next();
        if ((word>>16)==0xbf80) continue;
        if (instruction) return false;
        update=pc-1;
        instruction=word;
    }
    if (!instruction) return true;
    const UINT reg=instruction&255;
    const UINT step=(instruction>>8)&255;
    const bool add=(instruction>>23)==0x102 && reg<106 && ((instruction>>16)&127)==reg;
    // Constant updates such as -4 select a different group of VGPRs
    // through M0 on each pass. Keep the proven unroll path for them.
    UINT value=0;
    if (add && step!=129 && state.Constant(reg,0,value) && state.Constant(step,0,value) && step!=255) {
        blockStart=start;
        return true;
    }
    const bool induction=add && step==129;
    const bool predicate=(instruction>>16)==0x87fe;
    if (!predicate && !induction) return false;
    if (induction && state.s[reg]!=Data && state.s[reg]!=Immediate && state.s[reg]!=Zero)
        return false;
    return OpenLoop(update,target,instruction,induction);
}

bool Emitter::OpenLoop(size_t update, size_t target, UINT instruction, bool induction)
{
    if (loops.size()>=8 || waveSize!=64) return false;
    EndBlock();
    // The update is physically before the header but runs only on
    // subsequent visits. Guard effects even if the first visit is full.
    if ((instruction>>16)==0x87fe) masked=true;
    runtimeLoop=reduces=true;
    loops.push_back({update,target,instruction,state.s,{}});
    body+="bool repeat"+to_string(target)+";[loop] do{\n";
    // A register carried around the loop can change after its first
    // iteration. Refrain from folding its initial numeric value.
    for (size_t i=0;i<state.s.size();++i) {
        // Zero is also the upper word of a table address. Preserve
        // that identity, but never fold a zero-initialized counter.
        const bool tableHigh=i && (state.s[i-1]<=Table || state.s[i-1]==ResourceHeap);
        if (state.s[i]==Immediate || (state.s[i]==Zero && !tableHigh)) state.s[i]=Data;
    }
    if (induction) state.s[instruction&255]=Data;
    state.knownScc=-1;
    state.m0.reset();
    blockStart=target;
    return valid;
}

bool Emitter::Branch(UINT op)
{
    if (targets.empty() && loops.empty() && headers.empty() && threads<=waveSize)
        epilogue.Arrange(code,pc,op);
    if (!epilogue.Rebase(pc,op)) return false;
    const UINT kind = (op>>16)&127;
    if (op&0x8000) {
        // Expand loops with a constant SCC and resolved joins. Each
        // pass re-evaluates the induction SGPR and any M0-relative reads.
        // Other back edges must match a checked structured loop.
        const size_t delta=65536-(op&65535);
        if (delta<=pc && !loops.empty() && pc-delta==loops.back().updatePc)
            return CloseLoop(pc-delta,kind);
        if ((kind!=4 && kind!=5) || state.knownScc<0 ||
            delta>pc || !boundaries[pc-delta]) return false;
        if (pc-delta<blockStart && (!loops.empty() || !targets.empty() || earlyExit)) return false;
        if (state.knownScc==int(kind&1)) {
            if (++repeats>64) return false;
            if (pc-delta<blockStart) {
                EndBlock();
                // A forward jump taken in the previous iteration
                // must not suppress the next iteration's first block.
                body+="jump="+to_string(pc-delta)+"u;\n";
            }
            pc-=delta;
        }
        return true;
    }
    const size_t target = pc+(op&65535);
    if (target>=code.size()/4) return false;
    if (!schedule.Active() && kind==2 && (targets.empty() || targets.begin()->first>target)) {
        return Preheader(target);
    }
    std::string test;
    if (kind>=4 && kind<=9) {
        if (kind<6 && !state.scc) return false;
        if ((kind==6 || kind==7) && (state.s[106]!=Predicate || state.s[107]!=Predicate)) return false;
        // Votes must run outside skipped blocks. A group contains
        // independently branching guest waves, but all host lanes must
        // still encounter the same sequence of group barriers.
        EndBlock();
        reduces = true;
        const auto vote = "vote"+to_string(temp++);
        const auto predicate = kind<6 ? "scc" : kind<8 ? "mask[106]" : "active";
        body += "bool "+vote+"=anyLane("+predicate+",lane);\n";
        if (!targets.empty() || !loops.empty() || earlyExit) body += "if(jump<="+to_string(pc-1)+"u) ";
        test = kind&1 ? vote : "!"+vote;
    } else if (kind!=2) return false;
    blockStart=pc;
    auto [pending, fresh] = targets.emplace(target,state);
    if (!fresh) pending->second.Merge(state);
    if (!test.empty()) body += "if ("+test+") ";
    body += "jump="+to_string(target)+"u;\n";
    EndBlock();
    reachable = kind!=2;
    return true;
}

} // namespace pc_compat::compute_detail::rdna
