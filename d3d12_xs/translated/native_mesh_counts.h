#pragma once

namespace pc_compat::native_shader {

// Facts that follow from a rejection predicate being false. An OR of
// rejection tests implies every bound on the surviving path. A reject
// predicate may also test registers beyond the two counts consumed by
// GS_ALLOC_REQ, so retain up to four distinct registers; a register
// beyond that simply has no proven bound and fails closed at allocation.
struct MeshCountLimits {
    struct Limit { UINT reg=UINT_MAX, upper=UINT_MAX; bool positive=false; };
    std::array<Limit,4> limits{};
    bool Known() const { return limits[0].reg<106; }
    bool Uses(UINT reg) const
    {
        for (const auto& x:limits)
            if (x.reg==reg) return true;
        return false;
    }
    UINT Upper(UINT reg) const
    {
        for (const auto& x:limits)
            if (x.reg==reg && x.positive) return x.upper;
        return UINT_MAX;
    }
    MeshCountLimits Intersect(const MeshCountLimits& other) const
    {
        if (!Known() || !other.Known()) return {};
        auto result=*this;
        for (const auto& x:other.limits) {
            if (x.reg>=106) continue;
            Limit* dest=nullptr;
            for (auto& slot:result.limits)
                if (slot.reg==x.reg) { dest=&slot; break; }
            if (!dest)
                for (auto& slot:result.limits)
                    if (slot.reg>=106) { dest=&slot; break; }
            if (!dest) continue;
            dest->reg=x.reg;
            dest->upper=(std::min)(dest->upper,x.upper);
            dest->positive|=x.positive;
        }
        return result;
    }
};

// Wave-uniform does not imply group-uniform. Track possible dependence
// on a lane or a wave separately from the emitter's availability checks.
// Inside conditional code a write cannot clear a previous dependency:
// the other arm may still supply that value at the join.
struct MeshGroupValues {
    std::bitset<128> scalar;
    // A scalar edge selected by the entire group may overwrite a
    // wave-varying SGPR (e.g. a wave ID reused as a descriptor offset).
    // Dependents in this arm read the replacement, while the merge
    // still keeps the union of both arms' possible dependencies.
    std::bitset<128> localScalar;
    size_t scalarEdge=0;
    void EnterScalarEdge(size_t end)
    {
        if (!end || scalarEdge!=end) localScalar.reset();
        scalarEdge=end;
    }
    std::bitset<256> vector;
    // A lane-dependent value can still agree at the first lane of
    // every logical wave. Only converged READFIRSTLANE consumes this
    // narrower proof. It cannot establish a per-lane prefix bound.
    std::bitset<256> sameFirst;
    bool divergent=false, scc=false, whole=false;

    bool Varying(UINT src,bool first=false) const
    {
        if (src>=256) return vector[src-256] && !(first && sameFirst[src-256]);
        if (src==126) return divergent;
        return src<128 && scalar[src] && !localScalar[src];
    }
    void Scalar(UINT dst, bool varies, UINT width=1)
    {
        for (UINT i=dst;i<128 && i<dst+width;++i) {
            scalar.set(i,divergent || varies || (!whole && scalar[i]));
            localScalar.set(i,scalarEdge && !divergent && !varies);
        }
    }
    void Vector(UINT dst, bool varies, UINT width=1)
    {
        for (UINT i=dst;i<256 && i<dst+width;++i) {
            sameFirst.reset(i);
            vector.set(i,divergent || varies || (!whole && vector[i]));
        }
    }

    void ScalarOp(UINT op, bool waveInput)
    {
        const UINT a=op&255,b=(op>>8)&255,tag=op>>23,dst=(op>>16)&127,head=op>>16;
        if (head>=0xbf84 && head<=0xbf87) {
            divergent|=head<0xbf86 ? scc : scalar[106];
            return;
        }
        if (tag==0x17f) return;
        if (tag==0x17e || (tag>=0x163 && tag<=0x16e)) {
            const bool varies=tag==0x17e ? Varying(a)||Varying(b) : Varying(dst);
            scc=varies || divergent || (!whole && scc);
            return;
        }
        if (tag==0x175) return;
        const bool pair=tag==0x10b || tag==0x10f || tag==0x111 || tag==0x113 || tag==0x115 ||
                        tag==0x11f || (tag==0x17d && (b==4 || b==0x24));
        bool varies=true, writesScc=true;
        if (tag==0x17d && (b==3 || b==4 || b==7 || b==0x24)) {
            varies=Varying(a);
            writesScc=b==7 || b==0x24;
        } else if (tag==0x160) varies=writesScc=false;
        else if (tag==0x16f || tag==0x170) {
            varies=Varying(dst);
            writesScc=tag==0x16f;
        } else if (tag==0x10a || tag==0x10b) {
            varies=scc || Varying(a) || Varying(b);
            writesScc=false;
        } else if ((tag>=0x102 && tag<=0x103) || (tag>=0x106 && tag<=0x109) ||
                   (tag>=0x10e && tag<=0x115) || tag==0x11e || tag==0x120 ||
                   tag==0x122 || (tag>=0x126 && tag<=0x128) || tag==0x135) {
            varies=waveInput || Varying(a) || Varying(b);
            writesScc=tag!=0x126 && tag!=0x135;
        }
        if (dst==126 || (tag==0x17d && b==0x24)) divergent|=varies;
        Scalar(dst,varies,pair ? 2u : 1u);
        if (writesScc) scc=varies || divergent || (!whole && scc);
    }

    void VectorOp(UINT op,UINT arg,UINT dst)
    {
        const bool ext=op>>26==0x35;
        const UINT tag=op>>25,kind=ext ? (op>>16)&1023 : tag==63 ? 384+((op>>9)&255) : 256+tag;
        const UINT a=ext ? arg&511 : op&511,b=ext ? (arg>>9)&511 : 256+((op>>9)&255);
        // Evaluate both sets of input facts before writing an aliased
        // destination. These operations are pure functions of their
        // word operands and have no dependence on an implicit lane.
        const auto varies=[&](bool first) {
            if (op>>26==0x33 || (!ext && (a==233 || a==234 || a==249 || a==250)))
                return true;
            if (kind==0x181 || (kind>=0x185 && kind<=0x188) ||
                (kind>=0x191 && kind<=0x194) || kind==0x1ab) return Varying(a,first);
            if (kind==0x101) return Varying(a,first) || Varying(b,first) ||
                                      Varying(ext ? (arg>>18)&511 : 106,first);
            if ((kind>=0x103 && kind<=0x105) || (kind>=0x107 && kind<=0x11e) ||
                (kind>=0x125 && kind<=0x127) || kind==0x169 || kind==0x16a)
                return Varying(a,first) || Varying(b,first);
            if (kind==0x148 || kind==0x346 || kind==0x347 || kind==0x36d || kind==0x371)
                return Varying(a,first) || Varying(b,first) || Varying((arg>>18)&511,first);
            return true;
        };
        const bool all=varies(false),equal=whole && all && !varies(true);
        Vector(dst,all);
        sameFirst.set(dst,equal);
    }
};

} // namespace pc_compat::native_shader
