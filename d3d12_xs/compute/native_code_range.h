#pragma once

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <map>

namespace pc_compat::compute_detail::rdna {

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
    UINT result=UINT_MAX, mask=UINT_MAX;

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
        if (result!=other.result || mask!=other.mask) result=UINT_MAX;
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
    UINT ConvertedMask(UINT multiplier, UINT bias) const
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
        const UINT maximum=static_cast<UINT>((std::max)(hi,0.0));
        return (1u<<std::bit_width(maximum))-1u;
    }
};

} // namespace pc_compat::compute_detail::rdna
