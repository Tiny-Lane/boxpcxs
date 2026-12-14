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
    struct Arm { size_t end; State incoming; Predicates conditions; };
    std::vector<Arm> arms;
    std::map<size_t,size_t> latches;
    Predicates uniform;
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
        uniform.reset(106);
        loops.push_back({e.pc,it->second,e.body.size(),e.state,uniform});
        e.body+="[loop]do{\n";
        return true;
    }

    void Compare(const Emitter& e, UINT op, UINT kind, UINT dst)
    {
        if (dst>=uniform.size()) return;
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
        const UINT a=op&255, b=(op>>8)&255, dst=(op>>16)&127;
        const auto same=[&](UINT word){return word==126 || (e.IsPredicate(word) && uniform[word]);};
        if (e.masked || dst>106 || (!loops.empty() && dst!=106) || e.state.pendingScalar[dst] ||
            (e.waveSize==64 && e.state.pendingScalar[dst+1]) ||
            !same(a) || !same(b) || !e.Instruction(op)) return false;
        uniform.set(dst);
        return true;
    }

    bool MoveVcc(Emitter& e, UINT src)
    {
        if (e.masked || !e.IsPredicate(src) || !uniform[src] || e.state.pendingScalar[src] ||
            (e.waveSize==64 && e.state.pendingScalar[src+1])) return false;
        e.DefinePredicate(106);
        e.body+="mask[106]="+e.Mask(src)+";\n";
        uniform.set(106);
        return true;
    }

    bool Branch(Emitter& e, UINT op)
    {
        if (e.masked || !uniform[106] || !e.IsPredicate(106)) return false;
        const bool nonzero=(op>>16)&1;
        if (!(op&0x8000)) {
            const auto target=e.pc+(op&65535);
            if (arms.size()>=8 || target>=e.code.size()/4 || !Contains(target)) return false;
            arms.push_back({target,e.state,uniform});
            e.body+=nonzero ? "if(!mask[106]){\n" : "if(mask[106]){\n";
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
    enum class Scope : uint8_t { Unknown, Covered, Quad, Selected, Surviving };
    Scope scope=Scope::Covered, beforeSelect=Scope::Unknown;
    std::array<Scope,107> saved{};
    std::bitset<256> incoming, outstanding;
    std::array<uint8_t,256> age{};
    size_t join=0;
    std::unique_ptr<compute_detail::rdna::State> bypass;
    bool selectedVcc=false;
    // A scalar nonzero test of surviving lanes is wave-wide. An empty
    // branch is equivalent to per-lane discard only if its entire path
    // is side-effect free and the other arm exports under that same mask.
    UINT survivors=UINT_MAX;
    size_t emptyPath=0;
    bool nullPath=false, nullExport=false, discarded=false;

    bool Begin(Emitter& e)
    {
        if ((join && e.pc>join) || (emptyPath && !nullPath && e.pc>=emptyPath)) return false;
        if (join && e.pc==join) {
            // EXECZ may have bypassed every scalar descriptor write.
            // No such identity can escape the arm on its own.
            e.state.Merge(*bypass);
            e.state.conditional.reset();
            bypass.reset();
            join=0;
        }
        return (outstanding&e.state.v).none() && flow.Begin(e);
    }

    bool Select(Emitter& e, UINT op)
    {
        if (scope==Scope::Selected || outstanding.any() || survivors!=UINT_MAX || flow.Open()) return false;
        flow.uniform.reset();
        // VGPRs written on the selected edge become available to that
        // edge only. Restore the intersection once the old EXEC returns.
        incoming=e.state.v;
        beforeSelect=scope;
        scope=Scope::Selected;
        return e.Vector(op) && e.valid && e.masked;
    }

    Scope Mask(const Emitter& e, UINT src) const
    {
        if (src==126) return scope;
        return src<saved.size() && e.IsPredicate(src) ? saved[src] : Scope::Unknown;
    }

    bool Move(Emitter& e, UINT op)
    {
        const UINT src=op&255, dst=(op>>16)&127;
        const auto contents=Mask(e,src);
        if (join || contents==Scope::Unknown || contents==Scope::Selected ||
            (dst!=126 && (dst>=106 || (e.waveSize==64 && (dst&1))))) return false;
        const auto value=src==126 ? std::string("active") : e.Mask(src);
        if (dst==126) {
            if (contents==Scope::Surviving && (src!=survivors || !emptyPath)) return false;
            if (scope==Scope::Selected) {
                if (beforeSelect!=contents || outstanding.any()) return false;
                e.state.v&=incoming;
                e.state.uniform&=incoming;
                e.masked=false;
                if (selectedVcc) {
                    e.state.s[106]=e.state.s[107]=compute_detail::rdna::Unknown;
                    selectedVcc=false;
                }
            }
            e.body+="active="+value+";\n";
            scope=contents;
        } else {
            if (survivors!=UINT_MAX) return false;
            e.DefinePredicate(dst);
            flow.uniform.reset(dst);
            saved[dst]=contents;
            e.body+=e.Mask(dst)+"="+value+";\n";
        }
        return true;
    }

    bool Intersect(Emitter& e, UINT op)
    {
        const UINT src=op&255, other=(op>>8)&255;
        const auto a=Mask(e,src), b=Mask(e,other);
        if (join || a==Scope::Unknown || b==Scope::Unknown || a==Scope::Selected ||
            b==Scope::Selected || !e.Instruction(op)) return false;
        if (a==Scope::Surviving || b==Scope::Surviving) {
            if (!emptyPath || nullPath || (src!=survivors && other!=survivors) ||
                scope!=Scope::Selected) return false;
            // The remaining lanes did not run the CMPX-selected arm.
            e.state.v&=incoming;
            scope=Scope::Surviving;
            return true;
        }
        scope=(a==Scope::Covered || b==Scope::Covered) ? Scope::Covered : Scope::Quad;
        e.masked=false;
        return e.valid;
    }

    bool Expand(Emitter& e)
    {
        // Every quad reaching this unguarded site contains at least one
        // covered lane. Pixel-shader QuadRead* includes its helper lanes.
        if (join || scope==Scope::Selected || survivors!=UINT_MAX) return false;
        scope=Scope::Quad;
        e.body+="active=true;\n";
        return true;
    }

    bool Exclude(Emitter& e, UINT op)
    {
        const UINT dst=(op>>16)&127;
        if (scope!=Scope::Selected || join || outstanding.any() || survivors!=UINT_MAX ||
            dst>=106 || Mask(e,op&255)!=Scope::Covered || ((op>>8)&255)!=126 ||
            !e.Instruction(op) || !e.IsPredicate(dst)) return false;
        survivors=dst;
        saved[dst]=Scope::Surviving;
        return true;
    }

    bool BranchNoSurvivors(const Emitter& e, UINT op)
    {
        const auto distance=static_cast<int16_t>(op);
        if (survivors==UINT_MAX || emptyPath || distance<=0 ||
            e.pc+static_cast<UINT>(distance)>=e.code.size()/4) return false;
        emptyPath=e.pc+static_cast<UINT>(distance);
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
        if (join || scope!=Scope::Selected || distance<=0 ||
            e.pc+static_cast<UINT>(distance)>=e.code.size()/4) return false;
        // Vector writes are EXEC-predicated. Record scalar identities
        // separately so a skipped descriptor cannot reach the join.
        join=e.pc+static_cast<UINT>(distance);
        bypass=std::make_unique<compute_detail::rdna::State>(e.state);
        return true;
    }

    bool SelectedLoad(Emitter& e, UINT op)
    {
        if (!join || scope!=Scope::Selected || outstanding.any()) return false;
        if (op>>26==0x3d) {
            // S_LOAD_DWORDX4/X8 from a table names a view. No scalar
            // buffer fetch or external read may be speculated here.
            const UINT kind=(op>>18)&255, base=(op&63)*2;
            return (kind==2 || kind==3) && base<105 && e.state.s[base]<=compute_detail::rdna::Table &&
                   e.Instruction(op);
        }
        if ((op&~0x00040f3au)!=0xf0001000) return false;
        // Mask the load itself. Inactive lanes may have no coordinate.
        e.body+="if(active){\n";
        if (!e.Instruction(op) || e.hasStore) return false;
        e.body+="}\n";
        return true;
    }

    bool Swizzle(Emitter& e, UINT op)
    {
        const UINT arg=e.Next(), src=arg&255, dst=arg>>24;
        if (!e.valid || (arg&0xffff00) || outstanding[dst] || e.state.pendingBuffer[dst] ||
            e.state.pendingScalar.any() || (scope==Scope::Selected ? beforeSelect : scope)!=Scope::Quad)
            return false;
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
        for (UINT i=0;i<age.size();++i) if (age[i]>left && left<63) {
            age[i]=0;
            outstanding.reset(i);
            e.state.v.set(i);
        }
    }
};

} // namespace pc_compat::native_shader
