#pragma once

#include <algorithm>
#include <bit>
#include <bitset>
#include <cfloat>
#include <cmath>
#include <map>
#include <vector>

namespace pc_compat::compute_detail::rdna {

// A saved EXEC can cover both the lanes selected by CMPX/AND_SAVEEXEC
// and lanes that retained a prior index. Keep numeric bounds for that
// complement only while every intervening EXEC is a subset of the
// selected lanes. No address, carry, or nonzero proof is restored.
struct MaskedIndexRanges {
    using Masks=std::bitset<108>;
    struct Word { UINT reg, bits, maximum; };
    struct Split {
        UINT id;
        size_t depth;
        Masks parent, inside, equal;
        bool complete=true; // Current EXEC covers all selected lanes.
        std::bitset<256> written;
        std::vector<Word> prior;
    };
    Masks copies;
    std::vector<Split> splits;

    const Split* Find(UINT id) const
    {
        for (const auto& s:splits) if (s.id==id) return &s;
        return nullptr;
    }
    void Prune()
    {
        std::erase_if(splits,[](const Split& s) { return s.parent.none(); });
    }
    void CopyExec(UINT reg)
    {
        copies.set(reg);
        for (auto& s:splits) {
            s.inside.set(reg);
            s.equal.set(reg,s.complete);
        }
    }
    void WritePredicate(UINT reg)
    {
        copies.reset(reg);
        if (splits.empty()) return;
        for (auto& s:splits) {
            s.inside.reset(reg);
            s.equal.reset(reg);
            s.parent.reset(reg);
        }
        Prune();
    }
    void WriteVector(UINT reg, bool laneWrite)
    {
        // WRITELANE can reach an excluded lane even under empty EXEC.
        if (laneWrite) splits.clear();
        else for (auto& s:splits) s.written.set(reg);
    }
    // Before another narrowing or a loop header discards the current
    // facts, join a complete write with the retained lanes. A scratch
    // value with no bound remains dirty until a later complete write.
    template<class Words>
    void Capture(const Words& v, size_t depth)
    {
        for (auto& s:splits) if (s.depth==depth && s.complete && s.written.any()) {
            for (auto& w:s.prior) if (s.written[w.reg]) {
                const auto& active=v[w.reg];
                if (active.base!=UINT_MAX || active.Upper()==UINT_MAX) continue;
                w.bits|=active.bits;
                w.maximum=(std::max)(w.maximum,active.Upper());
                s.written.reset(w.reg);
            }
        }
    }
    template<class Words>
    void Narrow(const Words& v, UINT& serial, size_t depth)
    {
        Capture(v,depth);
        for (auto& s:splits) s.complete=false;
        if (copies.none()) return;
        Split next{++serial,depth,copies};
        copies.reset();
        for (UINT i=0;i<v.size();++i)
            if (v[i].base==UINT_MAX && v[i].Upper()!=UINT_MAX)
                next.prior.push_back({i,v[i].bits,v[i].Upper()});
        if (!next.prior.empty()) splits.push_back(std::move(next));
    }
    template<class Words>
    std::vector<Word> Restore(const Words& v, size_t depth, UINT source, UINT intersect)
    {
        Capture(v,depth);
        copies.reset();
        std::vector<Word> result;
        for (auto& s:splits) {
            // MOV restores an exact mask. AND and ANDN2 can only
            // prove containment in a source, never equality.
            const bool move=intersect==UINT_MAX && source<s.parent.size();
            const bool parent=move && s.parent[source];
            const auto contained=[&](UINT src) {
                return src==126 || (src<s.inside.size() && s.inside[src]);
            };
            const bool inside=contained(source) || contained(intersect);
            if ((parent || inside) && s.depth==depth) {
                for (const auto& w:s.prior) if (!s.written[w.reg]) result.push_back(w);
            }
            s.complete=move && s.equal[source];
            if (!inside) s.parent.reset();
        }
        Prune();
        return result;
    }
    void Merge(const MaskedIndexRanges& other)
    {
        copies&=other.copies;
        for (auto& s:splits) {
            if (const auto* incoming=other.Find(s.id)) {
                s.complete&=incoming->complete;
                s.inside&=incoming->inside;
                s.equal&=incoming->equal;
                s.written|=incoming->written;
                s.parent&=incoming->parent;
                // The same split owns one immutable register list.
                // Either side may have captured newer bounds.
                for (size_t i=0;i<s.prior.size();++i) {
                    auto& w=s.prior[i];
                    w.bits|=incoming->prior[i].bits;
                    w.maximum=(std::max)(w.maximum,incoming->prior[i].maximum);
                }
            } else s.parent.reset();
        }
        Prune();
    }
    void OpenLoop(const Masks& written)
    {
        // A previous iteration may have changed any mask written by
        // this loop. No outer bound is consumed until its latch closes.
        copies.reset();
        for (auto& s:splits) {
            s.complete=false;
            s.inside&=~written;
            s.equal&=~written;
            s.parent&=~written;
        }
        Prune();
    }
    void CloseLoop(size_t depth, const MaskedIndexRanges& latch)
    {
        for (auto& s:splits) {
            const auto* edge=latch.Find(s.id);
            if (s.depth<depth && edge) s.written|=edge->written;
            else s.parent.reset();
        }
        Prune();
    }
};

// A scaled float can be range checked before another affine transform
// of the same input is truncated into a table index. Keep one relation
// at a time. Losing any part of it only disables the address proof.
struct CodeIndexRange {
    struct Scale {
        UINT input=UINT_MAX, product=UINT_MAX;
        float factor=0;
        bool operator==(const Scale&) const = default;
    };
    struct Bounds {
        float lo=-FLT_MAX, hi=FLT_MAX;
        bool operator==(const Bounds&) const = default;
    };
    Scale scale, inactive;
    UINT savedExec=UINT_MAX;
    Bounds selected;
    std::map<UINT,Bounds> predicates;
    UINT result=UINT_MAX, resultMaximum=UINT_MAX;
    // V_FRACT_F32 produces [0,1) or NaN. The conversion proof is
    // for the integer result, never the bits of the float itself.
    std::bitset<256> fractions;

    // A table value can be a one-based index into a second table.
    // The unsigned upper bound alone cannot rule out subtraction
    // underflow. Retain nonzero lower bounds for the current EXEC.
    std::map<UINT,UINT> minimums;
    UINT Minimum(UINT reg) const
    {
        const auto it=minimums.find(reg);
        return it==minimums.end() ? 0u : it->second;
    }
    void SaveMinimum(UINT reg, UINT value)
    {
        if (value) minimums[reg]=value;
    }
    static UINT Cover(UINT maximum)
    {
        const auto width=std::bit_width(maximum);
        return width==32 ? UINT_MAX : (1u<<width)-1;
    }

    // Track k * floor(x * m / 2^(32+s)) modulo 2^32. The dividend
    // must still be the same VGPR definition on every incoming edge.
    struct Product {
        UINT input=UINT_MAX, m=0, s=0, k=1;
        bool operator==(const Product&) const = default;

        Product Shift(UINT n, bool right) const
        {
            auto p=*this;
            n&=31;
            if (right) {
                // Shifting a previously scaled or wrapped product right
                // does not in general commute with multiplication.
                if (k!=1 || s+n>=32) return {};
                p.s+=n;
            } else p.k<<=n;
            return p;
        }
        Product Add(const Product& other) const
        {
            if (input!=other.input || m!=other.m || s!=other.s) return {};
            return {input,m,s,k+other.k};
        }
        UINT RemainderLimit(UINT source) const
        {
            if (source<256 || input!=source-256 || !k || !m) return UINT_MAX;
            // D=2^(32+s). When 0 <= m*k-D <= 2^s, the excess
            // x*(m*k-D) is strictly below D for every uint32 x.
            // Thus floor(x*m/D)==floor(x/k) and x-q*k is in [0,k).
            const UINT64 d=UINT64{1}<<(32+s), product=UINT64{m}*k;
            return product>=d && product-d<=(UINT64{1}<<s) ? k-1 : UINT_MAX;
        }
    };
    std::map<UINT,Product> products;
    Product Term(UINT source) const
    {
        const auto it=products.find(source-256);
        return it==products.end() ? Product{} : it->second;
    }
    void SaveProduct(UINT dst, Product term)
    {
        if (term.input<256 && term.input!=dst && term.m && term.k) products[dst]=term;
    }

    void SetScale(Scale next)
    {
        scale=next;
        selected={};
        predicates.clear();
    }
    void WriteVector(UINT dst, bool laneWrite)
    {
        fractions.reset(dst);
        if (!minimums.empty()) minimums.erase(dst);
        if (!products.empty())
            std::erase_if(products,[&](const auto& p){ return p.first==dst || p.second.input==dst; });
        if (dst==scale.input || dst==scale.product) SetScale({});
        if (dst==result) result=UINT_MAX;
        // WRITELANE can modify a lane outside the current EXEC.
        if (laneWrite) savedExec=UINT_MAX;
    }
    void WritePredicate(UINT reg)
    {
        if (reg==savedExec) savedExec=UINT_MAX;
        predicates.erase(reg);
    }
    void Merge(const CodeIndexRange& other)
    {
        fractions&=other.fractions;
        // Both incoming definitions must exclude zero. Take their
        // union, independently of the upper-bound and bit-mask join.
        for (auto it=minimums.begin();it!=minimums.end();) {
            const UINT incoming=other.Minimum(it->first);
            if (!incoming) it=minimums.erase(it);
            else {
                it->second=(std::min)(it->second,incoming);
                ++it;
            }
        }
        std::erase_if(products,[&](const auto& p){return p.second!=other.Term(256+p.first);});
        if (scale!=other.scale) SetScale({});
        if (selected!=other.selected) selected={};
        if (predicates!=other.predicates) predicates.clear();
        if (savedExec!=other.savedExec || inactive!=other.inactive) savedExec=UINT_MAX;
        if (result!=other.result || resultMaximum!=other.resultMaximum) result=UINT_MAX;
    }

    // Only ordered comparisons qualify. Strict endpoints can be widened
    // to closed intervals because the final check is against table size.
    void Compare(UINT reg, UINT relation, bool constantLeft, UINT value)
    {
        const float limit=std::bit_cast<float>(value);
        if (!std::isnormal(limit) && limit!=0) return;
        if (relation!=1 && relation!=3 && relation!=4 && relation!=6) return;
        if ((relation<=3)==constantLeft) predicates[reg].lo=limit;
        else predicates[reg].hi=limit;
    }
    Bounds Predicate(UINT reg) const
    {
        const auto it=predicates.find(reg);
        return it!=predicates.end() ? it->second : Bounds{};
    }
    Bounds Intersect(UINT a, UINT b) const
    {
        const auto x=Predicate(a),y=Predicate(b);
        return {(std::max)(x.lo,y.lo),(std::min)(x.hi,y.hi)};
    }

    // Given lo <= round(x*factor) <= hi, bound trunc(mad(x,m,b)).
    // Expand in double by one binary32 relative spacing on each side,
    // including flush-to-zero. Budget both a rounded product and a
    // rounded sum so that fused and unfused MAD are covered. Decline
    // overflow, non-finite constants and signed negative indices.
    UINT ConvertedMaximum(UINT multiplier, UINT bias) const
    {
        const float m=std::bit_cast<float>(multiplier), b=std::bit_cast<float>(bias);
        if (!(scale.factor>0) || !(m>0) || !std::isnormal(m) ||
            (!std::isnormal(b) && b!=0) || selected.lo>selected.hi ||
            selected.lo==-FLT_MAX || selected.hi==FLT_MAX) return UINT_MAX;
        const auto expand=[](double value, int direction) {
            return value+direction*(std::abs(value)*FLT_EPSILON+FLT_MIN);
        };
        const auto endpoint=[&](double limit, int direction) {
            const double input=expand(limit,direction)/scale.factor;
            const double product=input*m;
            if (std::abs(input)>FLT_MAX || std::abs(product)>FLT_MAX)
                return direction*double(FLT_MAX);
            return expand(expand(product,direction)+b,direction);
        };
        const double lo=endpoint(selected.lo,-1), hi=endpoint(selected.hi,1);
        if (lo<=-1 || hi>=2147483648.0 || hi<lo) return UINT_MAX;
        return static_cast<UINT>((std::max)(hi,0.0));
    }
};

} // namespace pc_compat::compute_detail::rdna
