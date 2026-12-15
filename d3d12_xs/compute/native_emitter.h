#pragma once

#include "native_image.h"
#include "native_schedule.h"
#include "native_code_range.h"
#include "../translated/compute_shader_compiler.h"
#include "../descriptors/stride_layout.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <map>
#include <memory>
#include <optional>

namespace pc_compat::compute_detail::rdna {

using native_shader::Bytes;
using translated_shader_cache::owned_cpp_compute::kMaxNativeSourceBytes;
using std::to_string;
using View = translated_shader_cache::NativeView;
using Kind = View::Kind;
// Only table descriptors are moved as opaque four-word values. A root
// SRV instead carries a VA pair and an independently validated control.
constexpr bool IsBufferDescriptor(Kind type)
{
    return type==Kind::Constants || type==Kind::Structured || type==Kind::BufferUav ||
           type==Kind::UintUav || type==Kind::DwordSrv || type==Kind::UintSrv || type==Kind::Bvh;
}

// SGPRs can hold a scalar word, a lane predicate, or part of a descriptor. Keep
// these distinct and intersect definite assignments at each join.
enum Value : int {
    Unknown = -1, Data = -2, LoopInput = -3, Zero = -4, Predicate = -5, Immediate = -6,
    ResourceHeap = -7, SamplerHeap = -8, PixelParameter = -9,
    // The NGG payload pointer has distinct packed, aligned and byte
    // address forms. None of them can be read as a scalar number.
    PayloadPackedHi = -10, PayloadEncodedLo = -11, PayloadEncodedHi = -12,
    PayloadLow = -13, PayloadHigh = -14, Table = -64,
    // A numeric SGPR with known zero low nibble, never a descriptor.
    Aligned16 = -15,
    // Valid on matched VCC lanes only. Never a numeric SGPR or a
    // whole-wave predicate until a Boolean operation proves every bit.
    GuardedPredicate = -16,
    // Eight opaque component tags (-17 through -24) awaiting relocation
    // of a complete dynamic texture. No component is a scalar value.
    PartialImage = -17,
    // A reduced unsigned DWORD in [0,65535]. Unlike BoundedOffset it
    // proves neither alignment nor eligibility for a table access.
    Unsigned16 = PartialImage-8,
    // A checked GETPC pair carries address provenance. Its low word
    // must never pass a numeric range test or survive as a scalar at a join.
    CheckedCodeLow=Unsigned16-1, CheckedCodeHigh=CheckedCodeLow-1,
    HeapBuffer = ImageProgram::maxViews*8, HeapTexture = HeapBuffer+108,
    HeapTextureTail = HeapTexture+108, CodeLow=HeapTextureTail+108, CodeHigh,
    // A numeric low word awaiting a matching READFIRSTLANE of the high
    // word. It cannot serve as an SMEM base on its own.
    FirstCodeLow, BoundedOffset, IndexedCodeLow, JoinedImage,
    JoinedBuffer=JoinedImage+8, JoinedSampler=JoinedBuffer+4, HeapSampler=JoinedSampler+4,
    // These identities describe values, never guest addresses. The low
    // five bits of the index identify the word within its root block.
    RootWord=HeapSampler+4*D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE,
    RootSamplerOffset=RootWord+1024, RootSampler=RootSamplerOffset+1024,
    // The four tagged words carry one byte offset selected at SMEM
    // issue. The actual sampler state is validated at dispatch.
    DynamicSampler=RootSampler+4*1024
};
static_assert(CheckedCodeHigh>Table && CheckedCodeLow!=Unsigned16);
using ViewSet = std::bitset<ImageProgram::maxViews>;

// Keep the offset bits separate from the PC base. At a CFG join a lane
// can come from either incoming edge, but both must name the same table.
struct CodeFacts {
    struct VectorWord {
        UINT bits=UINT_MAX, base=UINT_MAX, maximum=UINT_MAX;
        // Paired words share a definition, positive for low, negative
        // for high. Offset pairs cannot themselves name the code table.
        int offset=0, address=0;
        // A paired, dynamic code address needs a GPU range check.
        // Never confuse this provenance with a statically bounded base.
        UINT checkedBase=UINT_MAX;
        // Zero offset means an ordinary DWORD, not a pair whose two
        // incoming definitions disagree. Keep that distinction at joins.
        bool lostPair=false;
        bool LosesPairWith(const VectorWord& other) const
        {
            return lostPair || other.lostPair || offset!=other.offset || base!=other.base ||
                   address!=other.address || checkedBase!=other.checkedBase;
        }
        UINT Upper() const { return (std::min)(bits,maximum); }
    };
    std::array<VectorWord,256> v{};
    // A completed load or an extracted integer field can supply a
    // dynamic index. An EXEC change can expose previously inactive
    // values: the field tag never grants a static bound on those lanes.
    std::bitset<256> runtimeIndex;
    // Bit i proves that v[i+1] is the sign extension of v[i].
    // Either word being overwritten invalidates this relation.
    std::bitset<256> signExtended;
    // Only raw integer definitions can start a new signed offset.
    // ASHR by itself cannot prove that a preceding float conversion
    // was finite and in range. Such conversions need the affine proof.
    struct Origins {
        std::bitset<256> field, integer;
        bool any() const { return field.any() || integer.any(); }
        void Invalidate(UINT reg) { field.reset(reg); integer.reset(reg); }
        void Intersect(const Origins& rhs)
        {
            // A field is also an integer. Joining a field with a
            // replacement DWORD loses only the extraction proof.
            integer=(integer|field)&(rhs.integer|rhs.field);
            field&=rhs.field;
        }
        void Restore(const Origins& rhs) { field|=rhs.field; integer|=rhs.integer; }
    } origins;
    // Suspended at the outer loop header. No instruction can use this
    // set until the merged latch proves that every backedge preserves it.
    Origins deferredFields;
    std::bitset<108> noCarry;
    struct Carry {
        int address=0, offset=0;
        UINT base=UINT_MAX;
        bool operator==(const Carry&) const = default;
    };
    std::array<Carry,108> carries{};
    int firstAddress=0;
    CodeIndexRange range;
    MaskedIndexRanges indices;

    void Merge(const CodeFacts& other)
    {
        for (size_t i=0;i<v.size();++i) {
            const bool lost=v[i].LosesPairWith(other.v[i]);
            if (v[i].base!=other.v[i].base) v[i]={};
            else {
                const auto& incoming=other.v[i];
                // Each edge may encode a tighter bound in its bit mask.
                // Joining the bits first can invent a larger index.
                // Identical bit masks with no explicit range still have
                // no range proof. Alignment alone (e.g. index << 3)
                // must not turn a checked dynamic index into a bounded one.
                if (v[i].bits!=incoming.bits || v[i].maximum!=incoming.maximum)
                    v[i].maximum=(std::max)(v[i].Upper(),incoming.Upper());
                v[i].bits|=incoming.bits;
                if (v[i].offset!=incoming.offset) v[i].offset=0;
                if (v[i].address!=incoming.address) v[i].address=0;
                if (v[i].checkedBase!=incoming.checkedBase) v[i].checkedBase=UINT_MAX;
            }
            v[i].lostPair=lost;
            if (lost) runtimeIndex.reset(i);
        }
        for (size_t i=0;i<carries.size();++i)
            if (carries[i]!=other.carries[i]) carries[i]={};
        if (firstAddress!=other.firstAddress) firstAddress=0;
        noCarry&=other.noCarry;
        runtimeIndex&=other.runtimeIndex;
        signExtended&=other.signExtended;
        origins.Intersect(other.origins);
        deferredFields.Intersect(other.deferredFields);
        range.Merge(other.range);
        indices.Merge(other.indices);
    }
};

struct State {
    std::array<int, 108> s;
    // CodeLow/CodeHigh use this same slot for an exact code-relative
    // word. UINT_MAX loses the proof, not the runtime address or its tag.
    // BoundedOffset and IndexedCodeLow instead carry an inclusive upper
    // byte bound, aligned to DWORDs, starting at zero or the table base.
    std::array<UINT,108> literals{};
    // For LoopInput only, one bit per open loop whose backedge must
    // preserve the literal. A sibling's already checked latch must not
    // bind the word to an unrelated outer header.
    std::array<uint8_t,108> literalHeaders{};
    // If every incoming edge reloads a descriptor inside this loop, a
    // prior iteration need not carry that descriptor around the latch.
    std::array<size_t,108> descriptorDefined{};
    // A branch can choose between several complete table views in
    // the same SGPR tuple. Track only actual joins, indexed by SGPR.
    std::map<UINT,ViewSet> images;
    // A wave can spill a complete dynamic texture into consecutive
    // VGPRs. Only an intact tuple may recover the selector and its
    // projected dimensions. An individual word is never numeric.
    struct ImageMove {
        UINT first=256, from=0, parts=0, snapshot=0;
        size_t issue=0, block=0;
        UINT to=106, restored=0;
        size_t stamp=0;
        bool operator==(const ImageMove&) const = default;
        void EndExec()
        {
            if (parts!=255) *this={};
            else { to=106; restored=0; stamp=block=0; }
        }
    } imageMove;
    std::bitset<256> opaque;
    // A numeric ALU write reached this image spill on each incoming
    // path with potentially active lanes. Which lanes it actually
    // covered is a runtime fact only.
    std::bitset<256> imageNumeric;
    // Fixed sampler-heap offsets can differ after a scalar branch.
    // Store candidate sets only for a proven join, keyed by the first SGPR.
    using SamplerSet=std::bitset<D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE>;
    std::map<UINT,SamplerSet> samplers;
    // WRITELANE can spill immutable table descriptor words. They have
    // no host integer value. Share the sparse map across CFG edges
    // until a lane is changed, keyed by VGPR and guest lane number.
    using Spills=std::map<UINT,int>;
    std::shared_ptr<Spills> spills;
    // Only counted-table programs allocate this state. A branch retains
    // its snapshot until the next vector or predicate write.
    std::shared_ptr<CodeFacts> codeFacts;
    CodeFacts& EditCodeFacts()
    {
        if (codeFacts.use_count()>1) codeFacts=std::make_shared<CodeFacts>(*codeFacts);
        return *codeFacts;
    }
    std::bitset<256> v, conditional, uniform, packed, zero;
    // A masked ALU overwrite of a sparse VGPR defines its active lanes
    // only. Keep this separate from the words available to READLANE.
    std::bitset<256> sparseLocal;
    // A flat pixel input agrees within a primitive's quad, never across
    // the wave. Only whole-quad writes can establish this weaker fact.
    std::bitset<256> quadUniform;
    // Per-quad VCMP agreement can select flat CNDMASK values. It is
    // never sufficient to take a guest wave's scalar branch.
    std::bitset<107> quadPredicates;
    // A byte offset may vary by lane yet still name an aligned sampler.
    std::bitset<256> aligned16;
    // A proven payload address in a VGPR is not ordinary numeric data.
    std::bitset<256> payloadLow, payloadHigh;
    // VM and LDS issue in separate domains. A partial wait retires
    // results older than the N youngest instructions in that domain.
    using PendingAges=std::array<uint8_t,256>;
    PendingAges pendingBuffer{}, pendingLocal{};
    bool PendingVector(UINT reg) const { return pendingBuffer[reg] || pendingLocal[reg]; }
    static void Retire(PendingAges& ages, UINT remaining)
    {
        if (remaining==63) return; // Encoded "no wait", even after saturation.
        for (auto& age:ages) if (age>remaining) age=0;
    }
    static void MergeAges(PendingAges& ages, const PendingAges& other)
    {
        // A consumer must be safe on the edge with the youngest writer.
        for (size_t i=0;i<ages.size();++i)
            if (!ages[i] || (other[i] && other[i]<ages[i])) ages[i]=other[i];
    }
    bool scc = false, uniformScc = false;
    int knownScc = -1;
    // A whole-wave scalar select yields either an empty or a full mask.
    // Its unique definition, not the current register number, identifies
    // a predicate across reconvergence and later narrowing of EXEC.
    std::array<int,108> wholeMask{}, wordWhen{};
    // Definition IDs are positive. A saved, complete entry wave is
    // unconditionally full and must never act as a branch identity.
    static constexpr int FullMask=-1, EmptyMask=-2;
    int vccVote=0, path=0;
    // Nonempty EXEC can be saved in an SGPR and restored later. Depth
    // zero is unconditional. A loop invariant cannot justify a read
    // until its merged latch proves it for every subsequent iteration.
    struct Nonempty {
        uint8_t depth;
        Nonempty(bool proven=false) : depth(proven ? 0 : 255) {}
        operator bool() const { return depth==0; }
        void Merge(Nonempty other) { depth=(std::max)(depth,other.depth); }
        Nonempty Union(Nonempty other) const { return depth<=other.depth ? *this : other; }
    };
    Nonempty nonemptyExec=true;
    // Unknown EXEC is distinct from a zero mask proven by EXECZ/NZ.
    bool emptyExec=false;
    // When the final wave needs dormant lane storage, widening EXEC
    // must not let those lanes issue memory operations. A saved mask
    // restores the original participants only until it is overwritten.
    static constexpr UINT LostTailMask=UINT_MAX-1;
    UINT tailMask=UINT_MAX;
    // System inputs and earlier predicated writes are only defined for
    // the original threads. Newly enabled lanes must initialize a word
    // themselves before they can contribute it to a shuffle.
    std::bitset<256> tailDefined, tailLocal;
    bool tailFull=false;
    std::array<Nonempty,108> nonemptyMasks{};
    // Exact copies of EXEC can outlive further changes to EXEC. Track
    // equivalence classes only for code-table shaders. A mask result
    // A&B or A&~B is contained in every surviving copy of A. If SCC
    // proves that result nonempty, intersecting it with such a copy
    // recovers the very same lanes, even when the result overwrote A.
    struct MaskCopies {
        using Set=std::bitset<127>;
        // A copy made inside an inner loop need not depend on any
        // alias at the outer header. Track exactly which headers lent
        // the class an assumed equality until their latches confirm it.
        struct Group {
            Set regs;
            unsigned headers;
            bool operator==(const Group&) const = default;
        };
        std::vector<Group> groups;
        Set parents, direct;
        unsigned parentHeaders=0;
        UINT child=UINT_MAX;
        bool testsChild=false;

        Set Copies(UINT reg) const
        {
            for (const auto& group:groups) if (group.regs[reg]) return group.regs;
            return Set{}.set(reg);
        }
        unsigned Headers(UINT reg) const
        {
            for (const auto& group:groups) if (group.regs[reg]) return group.headers;
            return 0;
        }
        void ResolveHeader(unsigned header)
        {
            for (auto& group:groups) group.headers&=~header;
            parentHeaders&=~header;
        }
        void Forget(UINT reg)
        {
            parents.reset(reg);
            direct.reset(reg);
            if (child==reg) { child=UINT_MAX; testsChild=false; }
            for (auto& group:groups) if (group.regs[reg]) {
                group.regs.reset(reg);
                if (group.regs.count()<2) { group=groups.back(); groups.pop_back(); }
                break;
            }
        }
        // Called after Forget(dst). Copies of a source that is not
        // already shared form a new two-element class.
        void Copy(UINT dst, UINT src, unsigned headers=0)
        {
            if (dst==src) return;
            for (auto& group:groups) if (group.regs[src]) {
                group.regs.set(dst);
                group.headers|=headers;
                return;
            }
            groups.push_back({Set{}.set(src).set(dst),headers});
        }
        void Merge(const MaskCopies& other)
        {
            if (child!=other.child) child=UINT_MAX;
            testsChild=testsChild && other.testsChild && child!=UINT_MAX;
            parents&=other.parents;
            direct&=other.direct;
            parentHeaders|=other.parentHeaders;
            if (groups==other.groups) return;
            std::vector<Group> common;
            for (const auto& a:groups) for (const auto& b:other.groups) {
                const auto regs=a.regs&b.regs;
                if (regs.count()>1) common.push_back({regs,a.headers|b.headers});
            }
            groups=std::move(common);
        }
    } copies;
    void ResolveLoop(size_t depth, Nonempty latch)
    {
        const auto resolve=[&](Nonempty& proof) {
            if (proof.depth==depth)
                proof.depth=latch.depth<=depth ? uint8_t(depth-1) : 255;
        };
        resolve(nonemptyExec);
        for (auto& proof:nonemptyMasks) resolve(proof);
    }
    // On a nonempty edge, a zero VGPR rules out an all-lanes match
    // against a nonzero integer. Record which *other* edge's scalar
    // words are then available. No descriptor tags cross this proof.
    struct EdgeWords {
        std::bitset<256> zeros;
        // If this edge was an empty EXEC bypass, the other edge
        // supplied these integer words on every selected lane.
        std::bitset<256> selectedIntegers;
        std::bitset<108> words;
        // On this predecessor, EXEC is empty and each marked
        // predicate has at least one bit set in the guest wave.
        std::bitset<108> savedWhenEmpty;
    };
    std::array<EdgeWords,2> edges{};
    std::bitset<256> activeZero;
    std::bitset<108> whenVccFull, whenVccEmpty, whenExecEmpty;
    std::bitset<256> integersWhenExecEmpty;
    // A marked SGPR predicate contains every active lane that failed
    // the current VCC comparison. Its other bits can be arbitrary.
    std::bitset<108> coversUnmatched;
    // A failed match can bypass a scalar load. In that case SCC and
    // predicates derived from it are valid only on VCC's matching lanes.
    bool matchedScc=false;
    std::bitset<108> matchedMasks;
    bool vccSubset=false;
    void ResetVote()
    {
        vccSubset=false;
        coversUnmatched.reset();
        matchedScc=false;
        matchedMasks.reset();
        whenVccFull.reset();
        whenVccEmpty.reset();
    }
    void ForgetZero(UINT dst)
    {
        activeZero.reset(dst);
        for (auto& edge:edges) edge.zeros.reset(dst);
    }
    void RecoverWords(const std::bitset<108>& available)
    {
        if (available.none()) return;
        // Recover only the word's type. A load still in flight keeps
        // its pendingScalar bit until an actual LGKM wait retires it.
        for (UINT i=0;i<106;++i)
            if (available[i] && s[i]==Unknown) s[i]=Data;
    }
    // A live M0 may be a different scalar on different incoming edges.
    // Keep validity separate from a proven compile-time index.
    bool hasM0=false;
    std::optional<UINT> m0;
    std::bitset<108> pendingScalar;
    // A DS issue advances LGKM once, including a write with no result.
    // Both words of READ2 and each cross-lane read retire by issue age.
    void IssueLocal(UINT dst, UINT count)
    {
        for (auto& age:pendingLocal) if (age && age<64) ++age;
        for (UINT i=0;i<count;++i) pendingLocal[dst+i]=1;
    }
    void WaitCounters(UINT op)
    {
        const UINT lgkm=(op>>8)&63;
        // SMEM completes out of order. It shares LGKM with LDS, but
        // only a full LGKM wait can retire the scalar scoreboard.
        if (!lgkm) pendingScalar.reset();
        Retire(pendingLocal,lgkm);
        Retire(pendingBuffer,(op&15)|((op>>10)&48));
    }
    State() { s.fill(Unknown); }

    bool HasSpill(UINT reg) const
    {
        if (!spills) return false;
        const auto it=spills->lower_bound(reg*64);
        return it!=spills->end() && it->first/64==reg;
    }

    Spills& EditSpills()
    {
        if (!spills) spills=std::make_shared<Spills>();
        else if (spills.use_count()>1) spills=std::make_shared<Spills>(*spills);
        return *spills;
    }

    void OverwriteSpills(UINT reg, bool partial)
    {
        if (!HasSpill(reg)) return;
        auto& words=EditSpills();
        auto it=words.lower_bound(reg*64);
        const auto end=words.lower_bound((reg+1)*64);
        // A masked write can leave descriptor lanes unwritten. Neither
        // a definite descriptor nor a numeric VGPR can be inferred.
        if (partial) for (;it!=end;++it) it->second=Unknown;
        else words.erase(it,end);
        if (words.empty()) spills.reset();
    }

    void Narrow(int condition)
    {
        if (!condition) return;
        path=condition;
        for (UINT i=0;i<106;++i)
            if (s[i]==Unknown && wordWhen[i]==condition) s[i]=Data;
    }

    bool Constant(UINT src, UINT literal, UINT& value) const
    {
        if (src<106 && (s[src]==Zero || s[src]==Immediate)) value=literals[src];
        else if (src==124 && m0) value=*m0;
        else if (src==255) value=literal;
        else return native_shader::InlineBits(src,value);
        return true;
    }

    void SetConstant(UINT dst, UINT bits)
    {
        s[dst]=bits ? Immediate : Zero;
        literals[dst]=bits;
    }

    ViewSet TableChoices(UINT first, UINT width) const
    {
        if ((width!=4 && width!=8) || first>106-width || (first&3)) return {};
        const int joined=width==8 ? JoinedImage : JoinedBuffer;
        const auto tag=s[first];
        if (tag!=joined && (tag<0 || tag>=HeapBuffer || tag%8)) return {};
        for (UINT i=1;i<width;++i) if (s[first+i]!=tag+int(i)) return {};
        if (tag==joined) {
            const auto it=images.find(first);
            return it!=images.end() ? it->second : ViewSet{};
        }
        ViewSet one;
        one.set(tag/8);
        return one;
    }

    ViewSet ImageChoices(UINT first) const { return TableChoices(first,8); }

    SamplerSet SamplerChoices(UINT first) const
    {
        if (first>102 || (first&3)) return {};
        const auto tag=s[first];
        if (tag!=JoinedSampler && (tag<HeapSampler || tag>=RootWord || (tag-HeapSampler)%4)) return {};
        for (UINT i=1;i<4;++i) if (s[first+i]!=tag+int(i)) return {};
        if (tag==JoinedSampler) {
            const auto it=samplers.find(first);
            return it!=samplers.end() ? it->second : SamplerSet{};
        }
        SamplerSet one;
        one.set((tag-HeapSampler)/4);
        return one;
    }

    void Merge(const State& other)
    {
        if (imageMove!=other.imageMove) {
            // The selector survives joins of distinct restores of the
            // same saved tuple. Neither SGPR restore dominates that join.
            if (imageMove.snapshot && imageMove.snapshot==other.imageMove.snapshot)
                imageMove.EndExec();
            else imageMove={};
        }
        // Both arms may replace the same descriptor word with a
        // numeric load. Only their active lanes are safe, even after
        // reconvergence. WriteExec discards this proof on a mask change.
        sparseLocal&=other.sparseLocal & opaque & other.opaque;
        // An EXECZ bypass contributes no active writes. Retain the
        // other arm's check candidate, never its numeric definition.
        // After restoring EXEC every selected lane must still prove
        // its own bit, including any lane from the empty predecessor.
        if (emptyExec==other.emptyExec) imageNumeric&=other.imageNumeric;
        else if (emptyExec) imageNumeric=other.imageNumeric;
        opaque|=other.opaque;
        edges={};
        integersWhenExecEmpty.reset();
        if (codeFacts && other.codeFacts) {
            if (emptyExec && other.nonemptyExec)
                edges[0].selectedIntegers=other.codeFacts->origins.integer|other.codeFacts->origins.field;
            if (other.emptyExec && nonemptyExec)
                edges[1].selectedIntegers=codeFacts->origins.integer|codeFacts->origins.field;
        }
        if (codeFacts) copies.Merge(other.copies);
        if (codeFacts!=other.codeFacts) {
            if (!other.codeFacts) codeFacts.reset();
            else if (codeFacts) EditCodeFacts().Merge(*other.codeFacts);
        }
        // Keep a conditional numeric word only when its defining path
        // is proven. Never promote descriptors, pending reads or masks.
        const auto word=[](int x) { return x==Data || x==Unsigned16 || x==Aligned16 || x==BoundedOffset || x==LoopInput ||
            x==Zero || x==Immediate || x==FirstCodeLow; };
        // Rebuild at every join. Further predecessors may invalidate
        // either the zero on one path or the definition on the other.
        ResetVote();
        whenExecEmpty.reset();
        if (nonemptyExec) edges[0].zeros=activeZero;
        if (other.nonemptyExec) edges[1].zeros=other.activeZero;
        activeZero&=other.activeZero;
        for (size_t i=0;i<s.size();++i) {
            if (wholeMask[i]!=other.wholeMask[i]) wholeMask[i]=0;
            if (emptyExec && s[i]==Predicate && nonemptyMasks[i])
                edges[0].savedWhenEmpty.set(i);
            if (other.emptyExec && other.s[i]==Predicate && other.nonemptyMasks[i])
                edges[1].savedWhenEmpty.set(i);
            nonemptyMasks[i].Merge(other.nonemptyMasks[i]);
            const int a=s[i]==Unknown ? wordWhen[i] : 0;
            const int b=other.s[i]==Unknown ? other.wordWhen[i] : 0;
            wordWhen[i]=0;
            if (!word(s[i]) && word(other.s[i])) edges[0].words.set(i);
            if (!word(other.s[i]) && word(s[i])) edges[1].words.set(i);
            if (pendingScalar[i] || other.pendingScalar[i]) continue;
            if (a && (a==b || word(other.s[i]))) wordWhen[i]=a;
            else if (b && word(s[i])) wordWhen[i]=b;
            else if (path && path==-other.path) {
                if (word(s[i]) && other.s[i]==Unknown) wordWhen[i]=path;
                if (word(other.s[i]) && s[i]==Unknown) wordWhen[i]=other.path;
            }
        }
        if (path!=other.path) path=0;
        if (vccVote!=other.vccVote) vccVote=0;
        nonemptyExec.Merge(other.nonemptyExec);
        emptyExec&=other.emptyExec;
        if (tailMask!=other.tailMask) tailMask=LostTailMask;
        tailDefined&=other.tailDefined;
        tailLocal.reset();
        tailFull&=other.tailFull;
        for (size_t i=0; i<s.size(); ++i) {
            // Both edges must supply a whole sampler load. Preserve pending
            // flags until a common wait or matching waits on both paths.
            if (!(i&3) && (s[i]==JoinedSampler || s[i]!=other.s[i]) &&
                s[i]>=JoinedSampler && other.s[i]>=JoinedSampler) {
                const auto a=SamplerChoices(UINT(i)), b=other.SamplerChoices(UINT(i));
                if (a.any() && b.any()) {
                    samplers[UINT(i)]=a|b;
                    for (int k=0;k<4;++k) {
                        s[i+k]=JoinedSampler+k;
                        descriptorDefined[i+k]=(std::min)(descriptorDefined[i+k],other.descriptorDefined[i+k]);
                    }
                    i+=3;
                    continue;
                }
            }
            // Match complete images before four-word buffers. At use,
            // validate every candidate against the instruction's view
            // class so a partial image cannot become a buffer access.
            if (!(i&3) && (s[i]==JoinedImage || s[i]==JoinedBuffer || s[i]!=other.s[i]) &&
                s[i]>=0 && other.s[i]>=0) {
                const auto join=[&](UINT width, int tag) {
                    const auto a=TableChoices(UINT(i),width), b=other.TableChoices(UINT(i),width);
                    if (a.none() || b.none()) return false;
                    images[UINT(i)]=a|b;
                    for (UINT k=0;k<width;++k) {
                        s[i+k]=tag+int(k);
                        descriptorDefined[i+k]=(std::min)(descriptorDefined[i+k],other.descriptorDefined[i+k]);
                    }
                    i+=width-1;
                    return true;
                };
                if (join(8,JoinedImage) || join(4,JoinedBuffer)) continue;
            }
            descriptorDefined[i]=(std::min)(descriptorDefined[i],other.descriptorDefined[i]);
            // A scalar code address survives an EXEC change or a diamond
            // only if all incoming definitions agree on this word.
            if (s[i]==other.s[i] && (s[i]==CodeLow || s[i]==CodeHigh) &&
                literals[i]!=other.literals[i]) literals[i]=UINT_MAX;
            if (s[i]==other.s[i] && (s[i]==BoundedOffset || s[i]==IndexedCodeLow))
                literals[i]=(std::max)(literals[i],other.literals[i]);
            if (s[i]==LoopInput && other.s[i]==LoopInput)
                literalHeaders[i]|=other.literalHeaders[i];
            if (s[i] == other.s[i] && ((s[i]!=Immediate && s[i]!=LoopInput && s[i]!=FirstCodeLow) ||
                                       literals[i]==other.literals[i])) continue;
            // A conditional reload of the same literal preserves the
            // weaker loop proof. Keep arithmetic dynamic and still
            // require every backedge at a static sampler use. Data
            // and pending loads never establish a literal identity.
            if (((s[i]==LoopInput && (other.s[i]==Immediate || other.s[i]==Zero)) ||
                 (other.s[i]==LoopInput && (s[i]==Immediate || s[i]==Zero))) &&
                !pendingScalar[i] && !other.pendingScalar[i] && literals[i]==other.literals[i]) {
                if (other.s[i]==LoopInput) literalHeaders[i]=other.literalHeaders[i];
                s[i]=LoopInput;
                continue;
            }
            s[i] = word(s[i]) && word(other.s[i]) ? Data : Unknown;
        }
        // A lane can leave a masked retry loop with a value that the
        // lanes taking the early exit never needed. Keep those definitions
        // separate from unconditional values and from never-written VGPRs.
        conditional |= other.conditional | (v ^ other.v);
        v &= other.v;
        if (opaque.any()) { conditional &= ~opaque; v &= ~opaque; }
        uniform &= other.uniform;
        quadUniform &= other.quadUniform & v;
        quadPredicates.reset();
        aligned16 &= other.aligned16;
        packed &= other.packed;
        zero &= other.zero;
        payloadLow &= other.payloadLow;
        payloadHigh &= other.payloadHigh;
        if (spills!=other.spills) {
            // Different identities, or a word absent from one arm,
            // cannot be restored as either data or a descriptor.
            auto& joined=EditSpills();
            for (auto& [key,tag]:joined)
                if (!other.spills || !other.spills->contains(key) || other.spills->at(key)!=tag)
                    tag=Unknown;
            if (other.spills)
                for (const auto& item:*other.spills) joined.try_emplace(item.first,Unknown);
            for (const auto& item:joined) conditional.reset(item.first/64);
        }
        MergeAges(pendingBuffer,other.pendingBuffer);
        MergeAges(pendingLocal,other.pendingLocal);
        if (knownScc!=other.knownScc) knownScc=-1;
        hasM0 &= other.hasM0;
        if (!hasM0 || m0!=other.m0) m0.reset();
        pendingScalar |= other.pendingScalar;
        scc &= other.scc;
        uniformScc &= other.uniformScc;
    }
};

// One instance owns one lowering. Code is never shared across concurrent
// compilations. All instruction families update this same validation state.
void AppendValidationHelpers(const ImageProgram& out, std::string& source, UINT space);
void AppendHeapHelpers(const ImageProgram& out, std::string& source, UINT space);

// Bits guaranteed by the scalar definition reaching a relative read.
// An empty mask requires the complete physical source range.
struct RelativeIndex {
    UINT mask=0, bits=0;
    // A proven read-only mesh partition can report a lane fault at
    // the collective output barrier. Other stages cannot use this exit.
    bool meshPartition=false;
    // VS can leave a selected invocation before EXP. Only a proven
    // single class permits an invocation-local check inside an EXEC arm.
    bool vertexPartition=false;
};

struct Emitter {
    const native_shader::Program& program;
    ImageProgram& out;
    Bytes code=program.code;
    ComputeSchedule schedule;
    State state;
    // A provably untaken EXECZ can still delimit a guest LDS producer.
    // Keep its rendezvous without making it an incoming register state.
    struct Target : State {
        bool barrierOnly=false;
        explicit Target(const State& incoming) : State(incoming) {}
    };
    std::map<size_t, Target> targets;
    // The runtime mask is private to each lane. This set only controls
    // code generation: a possible M0 destination is never proof of a write.
    std::bitset<256> relativeDestinations;
    UINT imageSnapshots=0;
    bool meshRelativeFaults=false;
    // A self-preserving BFI can build a word over several loop passes.
    // Keep it out of State::v until a consumer proves every selected bit.
    // Derived bitwise temporaries may only live within one EXEC domain.
    // selectedWords is the subset of bitFields produced by whole-word
    // CNDMASK writes. A lane's mask remains zero until its first write.
    std::bitset<256> vectorWrites, bitFields, bitTemps, bitMasks, selectedWords;
    static std::string DefinedBits(UINT reg) { return "definedBits"+to_string(reg); }
    bool PartialSource(UINT src) const
    {
        return src>=256 && src<512 && (bitFields[src-256] || bitTemps[src-256]);
    }
    void RequireBits(UINT src, UINT needed)
    {
        if (PartialSource(src)) RequireDefined(src-256,DefinedBits(src-256),needed);
    }
    void RequireDefined(UINT reg, const std::string& defined, UINT needed)
    {
        if (graphicsStage || !program.resources || out.directRegister!=UINT_MAX ||
            state.tailMask!=UINT_MAX || state.PendingVector(reg) || state.HasSpill(reg) ||
            pc>=0xf00000u) { valid=false; return; }
        // A vote must include parked host waves, even inside a branch.
        // Only an executing lane can fault. Park the whole guest wave
        // before the consumer so its invalid bits never reach a store.
        out.registerFaults=reduces=true;
        // Inside a barrier loop the loop guard already protects every
        // instruction and branch. This fault always parks a whole wave,
        // so publish it as an early exit only after checking the latch.
        // Lane-local faults continue to set earlyExit immediately.
        // A nested loop's latch only returns to the guarded outer body.
        // Retain the vote until the latch that owns the rendezvous. An
        // inner latch must not turn it into a lane-local exit.
        if (!loops.empty() && loops.front().terminalBarrier) loops.front().bitFaultExit=true;
        else earlyExit=true;
        EndBlock();
        const auto bad="missingBits"+to_string(temp++);
        body+="bool "+bad+"=anyLane(jump<="+Bits(UINT(pc-1))+"&&active&&(("+
              defined+"&"+Bits(needed)+")!="+Bits(needed)+"),lane);\n"
              "if("+bad+"){uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"+
              Bits((UINT(pc)<<8)|reg)+",prev);jump=~0u;}\n";
        BeginBlock(pc-1);
    }
    // One bit per VGPR in each invocation. Only executed numeric writes
    // can authorize an indexed read of that particular guest lane.
    bool tracksLaneWrites=false;
    std::string MarkLane(UINT reg,bool numeric)
    {
        tracksLaneWrites=true;
        return "laneWritten["+to_string(reg/32)+"]"+(numeric ? "|=" : "&=~")+
               Bits(1u<<(reg&31u))+";";
    }
    std::bitset<ImageProgram::maxViews> accessed;
    // Views born as the unspecialized DwordSrv placeholder. Only these
    // may gain one opposite-kind twin sharing the same table slot.
    std::bitset<ImageProgram::maxViews> dwordSrv;
    ViewSet measured;
    ViewSet fixedScalarReads, otherBufferReads;
    // An existing write fixes the UAV's type and arity. Until then,
    // the widest typed read determines the final buffer declaration.
    ViewSet typedWrites;
    // Defer typed reads and descriptor selectors in source order. Read
    // width zero is a FORMAT_X that still uses the uint path. A selector
    // is a zero-length insertion at the defining edge, never at the join.
    struct TypedUse {
        size_t begin, end;
        UINT view, width, selector=UINT_MAX;
        auto operator<=>(const TypedUse&) const = default;
    };
    std::vector<TypedUse> typedUses;
    ViewSet joinedTyped;
    void BufferSelector(UINT dst, UINT index);
    std::string body;
    size_t pc = 0;
    bool valid = true, reachable = true, guarded = false, hasStore = false, reduces = false;
    // A descriptor fetch or a dimension field alone never executes checkImage.
    bool checkedImageRead = false;
    bool masked = false;
    bool graphicsStage = false;
    // Only VS invocations can retire independently here. Compute and
    // mesh groups must never return early across a rendezvous.
    std::string vertexFaultExit;
    void CheckVertexRead(const std::string& invalid,const std::string& reason)
    {
        out.registerFaults=true;
        body+="[branch]if(active&&("+invalid+")){uint previous;"
              "registerFaults.InterlockedCompareExchange(0u,0u,"+reason+",previous);"+
              vertexFaultExit+"}\n";
    }
    bool usesVccWords = false;
    bool pixelShader = false;
    bool pixelRepeat = false;
    // After PS coverage shrinks, a value can still agree across the
    // entire remaining parent EXEC. It cannot be inferred in a sub-arm.
    bool pixelUniformScope = false;
    // A selected loop can inherit unfinished VM results from either
    // its preheader or a back edge. Protect those destinations until wait.
    std::bitset<256> pixelLoopPending;
    // Pixel EXEC splits may only narrow a parent's predicate domain.
    // Invalidate on every predicate definition, including nested arms.
    std::bitset<107> pixelParentPredicates;
    // A selected branch can reconverge for an implicit gradient only
    // when every inactive corner retains defined spatial coordinates.
    size_t quadSplit = std::string::npos;
    std::bitset<256> quadSources;
    std::vector<UINT> pixelPaths;
    // A selected scalar branch is emitted under EXEC. Derivatives and
    // lane exchange need all four invocations, including inactive ones.
    // Resume exactly the recorded edges after computing the shared value.
    std::string AcrossPixelPaths(const std::string& expression) const
    {
        std::string block(pixelPaths.size(),'}');
        block+=expression;
        for (const auto id:pixelPaths) block+="if(pixelPath"+to_string(id)+"){\n";
        return block;
    }
    bool usesTruncation = false;
    bool selectWrites = false;
    UINT temp = 0;
    // Reused blocks have private lexical scopes. Keep the global proof
    // counter monotonic and number only their local HLSL names relatively.
    size_t sharedPc=SIZE_MAX;
    UINT sharedTemp=0;
    // Only the oversized cyclic schedule parameterizes register numbers.
    // Each local ID is private to its lowered scope. The register class
    // remains part of the expression and the proof still uses guest IDs.
    bool sharedLoops=false;
    UINT sharedStep=0;
    mutable std::vector<UINT> blockRegisters;
    std::string RegisterIndex(UINT bank,UINT reg) const
    {
        if (!sharedLoops || sharedPc==SIZE_MAX || reg>255) return to_string(reg);
        const auto id=bank*256+reg;
        const auto it=std::find(blockRegisters.begin(),blockRegisters.end(),id);
        const size_t index=it-blockRegisters.begin();
        if (it==blockRegisters.end()) blockRegisters.push_back(id);
        return "q"+to_string(index/4)+"."+"xyzw"[index%4];
    }
    // In nested schedules, equal operations can jump to distinct exits
    // or materialize distinct guest PC literals. Keep those operands in
    // execution order. Their static proof still uses the original words.
    std::string blockData;
    std::vector<UINT> blockArgs;
    std::string BlockArgument(UINT value)
    {
        if (blockData.empty()) return Bits(value);
        const auto index=blockArgs.size();
        blockArgs.push_back(value);
        return blockData+"[blockBase+"+to_string(index)+"u]";
    }
    std::string LocalId()
    {
        const auto id=temp++;
        return sharedPc==SIZE_MAX ? to_string(id) : "b"+to_string(id-sharedTemp);
    }
    std::string CycleId() { return sharedLoops ? LocalId() : to_string(temp++); }
    std::string PcValue(size_t word) const
    {
        if (sharedPc==SIZE_MAX) return to_string(word)+"u";
        return word==sharedPc ? "blockPc" : "blockPc+"+to_string(word-sharedPc)+"u";
    }
    // Mask identities are analysis-only. Allocating one must not
    // renumber HLSL temporaries or change an existing cache key.
    UINT indexSerial=0;
    UINT waveSize = 0, threads = 0, snapshots = 0;
    UINT localWords = 0;
    std::array<UINT,256> snapshot{};
    void ResetVectorFacts()
    {
        // A wider EXEC could expose an inactive lane's old contents.
        // Discard the current edge's facts without altering a sibling.
        if (!state.codeFacts) return;
        for (auto& edge:state.edges) edge.selectedIntegers.reset();
        state.integersWhenExecEmpty.reset();
        if (state.codeFacts.use_count()>1) state.codeFacts=std::make_shared<CodeFacts>();
        else *state.codeFacts=CodeFacts{};
    }
    UINT CodeWord(UINT reg)
    {
        // Code pointers inherited at loop entry must have the same
        // provenance and numeric value when the latch re-enters.
        RequireIdentity(reg,1);
        return state.literals[reg];
    }
    UINT PossibleBits(UINT reg, UINT literal) const
    {
        if (reg>=256) {
            const auto& word=state.codeFacts->v[reg-256];
            return word.base==UINT_MAX ? word.bits : UINT_MAX;
        }
        UINT value=0;
        return state.Constant(reg,literal,value) ? value : UINT_MAX;
    }
    bool sampled = false, readsCode = false, quadLanes = false;
    ViewSet imageReads, imageWrites, wideReads, halfAccess;
    size_t blockStart = 0;
    std::map<size_t,UINT> staticPasses;
    size_t expandedWords=0;
    // A single latch merges all backedges. Descriptor identity required
    // on entry must hold on every one of those edges.
    struct Loop {
        size_t header;
        std::array<int,108> initial;
        std::array<UINT,108> literals;
        std::bitset<108> required;
        std::shared_ptr<State::Spills> spills;
        // A later iteration may initialize a missing source. Only guard
        // holes which remain unwritten on every path through the loop.
        std::bitset<256> unavailable;
        // A checked M0 read can reach a word written later in this
        // loop. A per-lane bit records whether the write actually ran.
        std::bitset<256> carriedReads;
        UINT imageAtHeader=0;
        std::bitset<256> numericAtHeader;
        // Parked waves may only bypass a UAV rendezvous by finishing.
        bool terminalBarrier=false, bitFaultExit=false;
        bool enteredNonempty=false, requiresNonempty=false;
        State::MaskCopies::Set execCopies;
        bool requiresCopies=false;
        UINT headerStep=0;
    };
    std::vector<Loop> loops;
    bool runtimeLoop = false, firstActive = false;
    bool exchange = false, ballots = false, earlyExit = false;

    void RequireIdentity(UINT reg, UINT count)
    {
        for (auto& loop : loops)
            for (UINT i=reg;i<reg+count;++i)
                if (state.descriptorDefined[i]<=loop.header && loop.initial[i]==state.s[i]) loop.required.set(i);
    }

    UINT Next()
    {
        UINT word = 0;
        if (!ReadPod(code, pc*4, word)) valid = false;
        ++pc;
        return word;
    }
    std::string V(UINT i) const { return "v[" + RegisterIndex(0,i) + "]"; }
    std::string S(UINT i) const { return "s[" + RegisterIndex(1,i) + "]"; }
    std::string Mask(UINT i) const { return "mask[" + RegisterIndex(2,i) + "]"; }
    static std::string Bits(UINT value) { return to_string(value)+"u"; }
    bool AppendCodeTable(std::string& source) const;
    bool AppendGroupHelpers();
    bool AppendComputeSource(UINT x, UINT y, UINT z);
    bool GuestMemory()
    {
        if (graphicsStage || !program.resources || out.directRegister!=UINT_MAX) return false;
        out.guestMemory=out.registerFaults=true;
        return true;
    }
    // B32 logic on Wave64 writes just one half of VCC. On Wave32
    // the same opcodes may combine lane predicates instead. Keep that
    // dispatch on the mask path. NumericWord checks both source tags.
    bool GraphicsVccBinary(UINT op) const
    {
        const UINT dst=(op>>16)&127,tag=op>>23;
        if (!graphicsStage || (dst!=106 && !(waveSize==64 && dst==107))) return false;
        return tag==0x102 || tag==0x103 || tag==0x126 || tag==0x135 ||
               (pixelShader && (tag==0x11e || tag==0x120 ||
                   (waveSize==64 && tag>=0x10e && tag<=0x11c && !(tag&1))));
    }
    bool GraphicsVccWord(UINT src) const
    {
        return graphicsStage && usesVccWords && (src==106 || (waveSize==64 && src==107)) &&
               state.s[src]==Data && !state.pendingScalar[src];
    }
    std::string Read(UINT src, UINT literal, UINT needed=UINT_MAX, bool provenLanes=false)
    {
        if (src==124 && state.hasM0) return "m0";
        if (GraphicsVccWord(src)) return S(src);
        if (src<106 && state.pendingScalar[src]) { valid=false; return {}; }
        if (src < 106 && ((state.s[src]>=RootWord && state.s[src]<RootSampler) ||
                          state.s[src]==Data || state.s[src]==Unsigned16 || state.s[src]==Aligned16 ||
                          state.s[src]==BoundedOffset || state.s[src]==LoopInput ||
                          state.s[src]==Zero || state.s[src]==Immediate ||
                          state.s[src]==CodeLow || state.s[src]==CodeHigh || state.s[src]==FirstCodeLow)) return S(src);
        if (src<106 && state.s[src]>=0) {
            // Only the address pair of a reflected acceleration structure
            // has a numeric value. The table selector is never a GPU VA.
            const UINT tag=UINT(state.s[src]), index=tag/8;
            if (tag<HeapBuffer && index<out.views.size() && tag%8<2 &&
                out.views[index].kind==Kind::Bvh && state.descriptorDefined[src] &&
                !out.views[index].variableAddress && GuestMemory()) {
                RequireIdentity(src,1);
                accessed.set(index);
                out.views[index].guestAddress=true;
                return "bvhAddress"+to_string(index)+(tag%8 ? ".y" : ".x");
            }
            // NUM_RECORDS is a complete DWORD. DimensionWord still
            // rejects any unknown bits of a texture or address field.
            auto value=DimensionWord(src,needed);
            if (!value.empty()) return value;
        }
        if (src>=256 && src<512 && state.tailMask!=UINT_MAX &&
            !provenLanes && !state.tailDefined[src-256]) { valid=false; return {}; }
        if (src >= 256 && src < 512 && !state.PendingVector(src-256) &&
            (state.v[src-256] || (masked && state.conditional[src-256]))) return V(src-256);
        if (src == 255) return Bits(literal);
        UINT value = 0;
        if (native_shader::InlineBits(src,value)) return Bits(value);
        valid = false;
        return {};
    }
    // An ordinary VMEM or ALU write can replace the numeric value for
    // active lanes only. Opaque lanes cannot supply broadcasts, implicit
    // gradients or exchanges that observe data outside EXEC.
    bool HasLocalImageWord(UINT src) const
    {
        return src>=256 && src<512 && state.opaque[src-256] &&
               state.sparseLocal[src-256] && !state.PendingVector(src-256);
    }
    void DefineVector(UINT dst, bool packed, bool laneWrite=false)
    {
        if (dst-state.imageMove.first<8) state.imageMove={};
        if (!masked && !laneWrite) {
            state.opaque.reset(dst);
            state.imageNumeric.reset(dst);
        }
        vectorWrites.set(dst);
        if (bitFields[dst] || bitTemps[dst]) valid=false;
        state.sparseLocal.reset(dst);
        // Mesh DS exchanges retire at LGKM waits. Check each real
        // destination, including the second word of a pair and every
        // compacted load component, before publishing a new definition.
        if (graphicsStage && state.pendingLocal[dst]) valid=false;
        if (pixelShader && pixelLoopPending[dst] && state.pendingBuffer[dst]) valid=false;
        if (out.registerFaults)
            for (const auto& loop:loops)
                if (loop.unavailable[dst] || (laneWrite && loop.carriedReads[dst])) valid=false;
        if (state.codeFacts) {
            auto& facts=state.EditCodeFacts();
            facts.v[dst]={};
            facts.runtimeIndex.reset(dst);
            facts.signExtended.reset(dst);
            if (dst) facts.signExtended.reset(dst-1);
            facts.origins.Invalidate(dst);
            facts.deferredFields.Invalidate(dst);
            for (auto& edge:state.edges) edge.selectedIntegers.reset(dst);
            state.integersWhenExecEmpty.reset(dst);
            facts.range.WriteVector(dst,laneWrite);
            facts.indices.WriteVector(dst,laneWrite);
        }
        state.payloadLow.reset(dst);
        state.payloadHigh.reset(dst);
        if (!laneWrite) state.OverwriteSpills(dst,masked);
        state.v.set(dst,!state.HasSpill(dst) && !state.opaque[dst]);
        state.conditional.reset(dst);
        state.packed.set(dst,packed);
        state.zero.reset(dst);
        state.ForgetZero(dst);
        snapshot[dst]=0;
        state.uniform.reset(dst);
        state.quadUniform.reset(dst);
        state.aligned16.reset(dst);
    }
    void Put(UINT dst, std::string rhs, bool packed=false, bool readsLds=false)
    {
        DefineVector(dst,packed);
        if (state.tailFull) state.tailDefined.set(dst);
        else if (state.tailMask!=UINT_MAX) state.tailLocal.set(dst);
        const auto word=V(dst);
        if (!graphicsStage && !state.v[dst] && schedule.indexedLanes[dst]) {
            // Keep the value and its proof inside the same write guard.
            // An inactive lane retains both across a loop iteration.
            if (relativeDestinations[dst] || state.PendingVector(dst)) { valid=false; return; }
            body+="if(active){"+word+"="+rhs+";"+MarkLane(dst,true)+"}\n";
            return;
        }
        // Keep this update under the caller's predicate too (DPP bank
        // masks, branch guards). A parked lane cannot fill a hole.
        if (relativeDestinations[dst] && std::any_of(loops.begin(),loops.end(),
                [&](const Loop& loop){ return loop.carriedReads[dst]; })) {
            body+="if(active){"+word+"="+rhs+";relativeWritten["+
                  to_string(dst/32)+"]|="+Bits(1u<<(dst&31u))+";}\n";
            return;
        }
        // Pure register updates preserve the old bits on inactive lanes.
        // One conditional block per ALU operation makes the DXC CFG grow
        // with every assignment. Keep reads of shared memory predicated
        // at the access, since select evaluates both of its operands.
        if (masked && selectWrites && !readsLds)
            body+=word+"=select(active,uint("+rhs+"),"+word+");\n";
        else {
            if (masked) body += "if(active) ";
            body+=word+"="+rhs+";\n";
        }
    }

    // Preserve VA provenance without exposing host address bits as SGPR data.
    bool RootWordAt(UINT reg, UINT part) const
    {
        if (reg>=106 || state.pendingScalar[reg]) return false;
        const UINT tag=static_cast<UINT>(state.s[reg]);
        return tag%8==part && tag/8<out.views.size() && out.views[tag/8].kind==Kind::RootSrv;
    }
    bool Descriptor(UINT first, UINT count, Kind expected, UINT& index, bool fixedScalar=false);
    bool UseView(UINT& index, Kind expected);
    static int HeapWord(UINT first, UINT component, bool texture);
    bool ScalarLoad(UINT op);
    bool GlobalCodeLoad(UINT op);
    void PublishLoad(UINT data, UINT width, const std::string& value, bool packed=false);
    void PublishBuffer(UINT data, UINT width, const std::string& value, UINT format, UINT channels);
    bool DirectDescriptor(UINT base);
    bool DirectBufferLoad(UINT base, UINT data, UINT addr, UINT width, UINT offset,
                          bool indexed, bool byteOffset, UINT scalar, UINT format, UINT channels);
    bool Buffer(UINT op);
    bool BufferAccess(UINT op, UINT arg, UINT selected);
    bool SampleImage(UINT op, UINT arg, const ImageShape& shape,
                     const std::bitset<256>* quadInputs);
    std::string Lanes(UINT reg);
    bool Swizzle(UINT op);
    bool LocalMemory(UINT op);
    bool DirectImage(UINT op, UINT arg, UINT base, const ImageShape& shape);
    bool HeapImage(UINT base);
    std::string DimensionWord(UINT src, UINT needed);
    void DeclareRecordCount(UINT index, std::string& declarations) const;
    bool DeclareImage(UINT index, const std::string& handle, std::string& declarations);
    static std::string SwizzleMask(UINT mask);
    bool Image(UINT op, const std::bitset<256>* quadInputs=nullptr);
    bool PermutedBinary(UINT op, UINT dst, UINT src);
    bool Vector(UINT op, RelativeIndex relative={});
    void EndBlock();
    void BeginBlock(size_t start);
    bool UniformScc();
    std::string CountMask(UINT src);
    void AlignMasks(const State& incoming, size_t target=SIZE_MAX);
    std::string ScalarWord(UINT src, UINT literal=0);
    std::string NumericWord(UINT src, UINT literal, UINT needed=UINT_MAX);
    bool OnlyTerminalTargets() const;
    // A complete address broadcast can depend on the active loop's
    // EXEC invariant. A join retains the maximum dependency depth, so
    // require every enclosing invariant through that depth as well.
    void RequireNonempty(State::Nonempty proof)
    {
        if (proof.depth>loops.size()) { valid=false; return; }
        for (size_t i=0;i<proof.depth;++i) loops[i].requiresNonempty=true;
    }
    // An LDS producer and consumer in opposite halves of the same
    // guest wave need the join rendezvous even on a uniform branch.
    bool NeedsLdsJoin() const
    {
        return localWords && threads<=waveSize && (!program.resources || threads>32);
    }
    bool CloseLoop(size_t target, UINT kind);
    bool FoldScalarLoop(size_t edge);
    bool OpenLoop(size_t target);
    bool Branch(UINT op);
    // GFX10 wave32 predicates occupy one SGPR, including odd SGPRs.
    // Never clobber the independent word next to a saved EXEC mask.
    bool IsPredicate(UINT reg) const
    {
        // VCC can be the destination of a scalar buffer load. Branch
        // votes and carry consumers read the mask without going through
        // NumericWord, so the LGKM dependency must also be checked here.
        if (reg==106 && (state.pendingScalar[106] ||
                         (waveSize==64 && state.pendingScalar[107]))) return false;
        return reg<=106 && state.s[reg]==Predicate &&
               (waveSize==32 || (!(reg&1) && state.s[reg+1]==Predicate));
    }
    // A conditional mask stays tied to the defining VCC comparison.
    // Its tag alone can survive a join or a write to the other half.
    bool IsMatchedPredicate(UINT reg) const
    {
        return reg<106 && state.s[reg]==GuardedPredicate && state.matchedMasks[reg] &&
               !state.pendingScalar[reg] && (waveSize==32 || (!(reg&1) &&
               state.s[reg+1]==GuardedPredicate && !state.pendingScalar[reg+1]));
    }
    State::Nonempty NonemptySource(UINT src) const
    {
        if (graphicsStage) return false;
        if (src==126) return state.nonemptyExec;
        if (IsPredicate(src)) return state.nonemptyMasks[src];
        return src==193; // All ones, including the lanes of a partial wave.
    }
    void DefinePredicate(UINT reg, State::Nonempty proof=false)
    {
        // An outstanding SMEM write can replace either half after the
        // mask is produced. A wait at the consumer cannot repair that
        // collision. Wave32 owns only the named word, even at odd SGPRs.
        if (reg>106 || state.pendingScalar[reg] ||
            (waveSize==64 && ((reg&1) || state.pendingScalar[reg+1]))) {
            valid=false;
            return;
        }
        state.nonemptyMasks[reg]=proof;
        if (state.tailMask==reg) state.tailMask=State::LostTailMask;
        for (auto& edge:state.edges) edge.savedWhenEmpty.reset(reg);
        state.coversUnmatched.reset(reg);
        state.matchedMasks.reset(reg);
        if (pixelShader) {
            pixelParentPredicates.reset(reg);
            state.quadPredicates.reset(reg);
        }
        if (state.codeFacts) {
            state.copies.Forget(reg);
            auto& facts=state.EditCodeFacts();
            facts.noCarry.reset(reg);
            facts.carries[reg]={};
            facts.range.WritePredicate(reg);
            facts.indices.WritePredicate(reg);
        }
        state.wholeMask[reg]=0;
        if (reg==106) {
            state.vccVote=0;
            state.ResetVote();
        }
        state.s[reg]=Predicate;
        if (waveSize==64) state.s[reg+1]=Predicate;
    }
    void SaveExecIndexBounds(UINT reg)
    {
        // A tail wave has absent bits. Subsequent scalar mask logic
        // could set those bits, so it does not prove an identity for AND.
        if (!graphicsStage && !masked && threads && waveSize && !(threads%waveSize))
            state.wholeMask[reg]=State::FullMask;
        if (!graphicsStage && state.codeFacts) {
            state.EditCodeFacts().indices.CopyExec(reg);
            state.copies.Copy(reg,126);
        }
    }
    void WriteExec(bool subset=false, State::Nonempty proof=false,
                   UINT source=UINT_MAX, UINT intersect=UINT_MAX)
    {
        state.imageMove.EndExec();
        // CMPX and AND_SAVEEXEC can only remove active lanes. Every
        // survivor still holds its local numeric overwrite of an image
        // spill. A restore or other widening must discard that proof.
        if (subset) state.sparseLocal&=state.opaque;
        else state.sparseLocal.reset();
        // Keep only the identity of unmodified extracted fields across
        // EXEC changes. A later access must still prove its complete
        // address and validate every active lane on the GPU.
        const auto fields=state.codeFacts ? state.codeFacts->origins : CodeFacts::Origins{};
        const auto deferred=state.codeFacts ? state.codeFacts->deferredFields : CodeFacts::Origins{};
        if (state.codeFacts) state.copies.Forget(126);
        if (!graphicsStage && state.codeFacts && intersect==UINT_MAX && IsPredicate(source))
            state.copies.Copy(126,source);
        // Never recover an index using a numeric or partial SGPR in
        // place of the original mask. Either operand can bound AND.
        if (!subset && state.codeFacts && !state.codeFacts->indices.splits.empty() &&
            source!=UINT_MAX) {
            const auto mask=[&](UINT reg) {
                return reg==126 || IsPredicate(reg) ? reg : 128u;
            };
            auto& facts=state.EditCodeFacts();
            auto saved=std::move(facts.indices);
            const auto bounds=saved.Restore(facts.v,loops.size(),mask(source),
                intersect==UINT_MAX ? UINT_MAX : mask(intersect));
            ResetVectorFacts();
            facts.indices=std::move(saved);
            for (const auto& w:bounds) facts.v[w.reg]={w.bits,UINT_MAX,w.maximum};
        } else if (!subset) ResetVectorFacts();
        else if (state.codeFacts) {
            auto& facts=state.EditCodeFacts();
            facts.indices.Narrow(facts.v,indexSerial,loops.size());
            facts.range.savedExec=UINT_MAX;
            // Two broadcasts must observe the same first active lane.
            facts.firstAddress=0;
        }
        if (!subset && state.codeFacts) {
            state.codeFacts->origins=fields;
            state.codeFacts->deferredFields=deferred;
        }
        masked=true;
        state.tailFull=false;
        state.tailLocal.reset();
        if (source==state.tailMask && source<108 && IsPredicate(source) && intersect==UINT_MAX)
            state.tailMask=UINT_MAX;
        state.nonemptyExec=proof;
        state.emptyExec=false;
        state.whenExecEmpty.reset();
        state.integersWhenExecEmpty.reset();
        state.activeZero.reset();
        state.edges={};
        state.ResetVote();
    }
    void WriteExec(bool subset, State::Nonempty proof, const MaskedIndexRanges::Masks& written)
    {
        MaskedIndexRanges saved;
        if (state.codeFacts && !state.codeFacts->indices.splits.empty()) {
            saved=std::move(state.EditCodeFacts().indices);
            saved.Capture(state.codeFacts->v,loops.size());
            // A wave64 mask is named by its low word, but a write
            // to either word destroys its identity at the header.
            saved.OpenLoop(waveSize==64 ? written|(written>>1) : written);
        }
        WriteExec(subset,proof);
        if (state.codeFacts) {
            state.codeFacts->indices=std::move(saved);
            // A nested loop can invalidate an outer proof, never renew
            // it through a fresh definition of the same VGPR.
            if (loops.empty()) state.codeFacts->deferredFields=state.codeFacts->origins;
            state.codeFacts->origins={};
        }
    }
    void DefineMaskOperation(UINT dst, UINT kind, UINT a, UINT b)
    {
        const auto full=[&](UINT src) { return src==193 || (src==126 && !masked); };
        const auto identity=[&](UINT src) {
            return IsPredicate(src) && state.wholeMask[src]>0 ? state.wholeMask[src] : 0;
        };
        int mask=0, vote=0;
        if ((kind|1u)==11 && ((full(a) && b==128) || (full(b) && a==128))) {
            // Scoped pixel loops can reuse HLSL names, never proof IDs.
            ++temp;
            mask=vote=static_cast<int>(pixelShader ? ++indexSerial : temp);
        } else if ((kind|1u)==15) {
            // An intersection with narrowed EXEC retains the original
            // nonzero test only on a proven nonempty incoming edge.
            if (full(a)) mask=vote=identity(b);
            else if (full(b)) mask=vote=identity(a);
            else if (state.nonemptyExec && (a==126 || b==126)) vote=identity(a==126 ? b : a);
        }
        // A zero result proves VCC covered EXEC whenever the output
        // contains EXEC & ~VCC. OR can only add bits. AND preserves
        // the implication if both inputs include every unmatched lane.
        // Take both facts before an aliased destination is overwritten.
        const bool subtract=(kind|1u)==21 && a==126;
        const auto fullWords=state.whenVccFull;
        bool covers=false;
        if (fullWords.any()) {
            const auto includes=[&](UINT src) {
                return src==126 || src==193 || (IsPredicate(src) && state.coversUnmatched[src]);
            };
            const bool left=includes(a), right=includes(b);
            switch (kind|1u) {
            case 11: case 15: covers=left && right; break;
            case 17: covers=left || right; break;
            case 19: covers=(left && b==106) || (right && a==106); break;
            case 21: covers=left && b==106; break;
            }
        }
        State::Nonempty proof;
        if ((kind|1u)==17) proof=NonemptySource(a).Union(NonemptySource(b));
        State::MaskCopies::Set parents;
        unsigned parentHeaders=0;
        if (!graphicsStage && state.codeFacts && ((kind|1u)==15 || (kind|1u)==21)) {
            const auto include=[&](UINT src) {
                if (src!=126 && !IsPredicate(src)) return;
                parents|=state.copies.Copies(src);
                parentHeaders|=state.copies.Headers(src);
            };
            include(a);
            if ((kind|1u)==15) include(b);
        }
        DefinePredicate(dst,proof);
        if (parents.reset(dst).any()) {
            state.copies.child=dst;
            state.copies.parents=parents;
            state.copies.parentHeaders=parentHeaders;
            // A direct operand is a parent by construction on this
            // iteration, independent of any saved EXEC equality.
            state.copies.direct.reset();
            if (a<127 && parents[a]) state.copies.direct.set(a);
            if ((kind|1u)==15 && b<127 && parents[b]) state.copies.direct.set(b);
            state.copies.testsChild=true;
        }
        state.wholeMask[dst]=mask;
        if (dst==106) {
            state.vccVote=vote;
            state.vccSubset=subtract || ((kind|1u)==15 && (a==126 || b==126));
            if (covers) state.whenVccEmpty=fullWords;
        } else if (covers) state.coversUnmatched.set(dst);
    }
    std::string PredicateSource(UINT src);
    bool ScalarBinary(UINT op);
    bool Instruction(UINT op);
    bool Run(UINT config, UINT wave);
};
} // namespace pc_compat::compute_detail::rdna
