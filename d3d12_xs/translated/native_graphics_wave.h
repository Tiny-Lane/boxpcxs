#pragma once

#include "native_graphics_io.h"

namespace pc_compat::native_shader {

// Pixel waves execute on a host that can partition guest lanes differently.
// Keep EXEC symbolic: a saved starting mask contains covered samples, WQM
// also contains their helper lanes. No wave-wide host ballot is needed.
struct PixelExecution {
    using Emitter=compute_detail::rdna::Emitter;
    enum class Scope : uint8_t { Unknown, Covered, Quad, Selected, Surviving };
    Scope scope=Scope::Covered, beforeSelect=Scope::Unknown;
    std::array<Scope,107> saved{};
    std::bitset<256> incoming, outstanding;
    std::array<uint8_t,256> age{};
    size_t join=0;
    // A scalar nonzero test of surviving lanes is wave-wide. An empty
    // branch is equivalent to per-lane discard only if its entire path
    // is side-effect free and the other arm exports under that same mask.
    UINT survivors=UINT_MAX;
    size_t emptyPath=0;
    bool nullPath=false, nullExport=false, discarded=false;

    bool Begin(Emitter& e)
    {
        if ((join && e.pc>join) || (emptyPath && !nullPath && e.pc>=emptyPath)) return false;
        if (join && e.pc==join) join=0;
        return (outstanding&e.state.v).none();
    }

    bool Select(Emitter& e, UINT op)
    {
        if (scope==Scope::Selected || outstanding.any() || survivors!=UINT_MAX) return false;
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
            }
            e.body+="active="+value+";\n";
            scope=contents;
        } else {
            if (survivors!=UINT_MAX) return false;
            e.DefinePredicate(dst);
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
        // Each intervening write must be EXEC-predicated. If the whole
        // wave is empty it performs no writes, exactly the taken edge.
        join=e.pc+static_cast<UINT>(distance);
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
