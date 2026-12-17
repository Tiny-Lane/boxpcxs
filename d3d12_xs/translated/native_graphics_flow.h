#pragma once

#include "native_graphics_io.h"

namespace pc_compat::native_shader {

// Guest graphics waves need not match a host wave. Scalar conditions and
// proven uniform votes may control a host branch. EXECZ regions run on
// their active lanes, with definitions intersected at joins. Only the mesh
// stage has a verified group lane, allocation site and output prefixes.
struct GraphicsWaveFlow {
    explicit GraphicsWaveFlow(Stage stage) : vertex(stage==Stage::Vertex) {}
    const bool vertex;
    using Emitter=compute_detail::rdna::Emitter;
    using State=compute_detail::rdna::State;
    enum class Kind { Unknown, All, Uniform, First, Prefix, ValidFirst, Subset, ActiveMask, LocalFlag, Confined };
    struct Scope {
        Kind kind=Kind::Unknown;
        UINT lane=UINT_MAX, count=UINT_MAX, filter=UINT_MAX;
        size_t definition=0;
        UINT shift=UINT_MAX;
        bool operator==(const Scope&) const = default;
        bool Scalar() const { return kind==Kind::All || kind==Kind::Uniform; }
    };
    using Masks=std::array<Scope,107>;
    enum class Branch { Scalar, Else, Exec, Null, Subset, Complement, Predicated };
    // A copied sampler is opaque. Its VGPR carries the selected heap
    // slot for HLSL, never guest bits usable by arithmetic. At a join,
    // union slot choices only for two independently complete tuples.
    struct SamplerWords {
        struct Word {
            UINT field;
            State::SamplerSet slots;
            bool operator==(const Word&) const = default;
        };
        std::map<UINT,Word> words;
        bool operator==(const SamplerWords&) const = default;

        bool Complete(UINT first) const
        {
            auto it=words.find(first);
            if (it==words.end()) return false;
            const auto& slots=it->second.slots;
            for (UINT i=0;i<4;++i,++it)
                if (it==words.end() || it->first!=first+i || it->second.field!=i ||
                    it->second.slots!=slots) return false;
            return true;
        }

        void Merge(const SamplerWords& other)
        {
            for (auto it=words.begin();it!=words.end();) {
                const auto match=other.words.find(it->first);
                if (match!=other.words.end() && !it->second.field && Complete(it->first) &&
                    other.Complete(it->first)) {
                    const auto slots=it->second.slots|match->second.slots;
                    for (UINT i=0;i<4;++i,++it) it->second.slots=slots;
                } else if (match!=other.words.end() && it->second==match->second &&
                           it->second.slots.count()==1) ++it;
                else it=words.erase(it);
            }
        }
    } copied;
    struct Edge {
        State state;
        Masks masks;
        std::bitset<256> uniform;
        SamplerWords copies;

        void Merge(const State& other,const Masks& predicates,const std::bitset<256>& local,
                   const SamplerWords& incoming)
        {
            uniform=(uniform|state.uniform)&(local|other.uniform);
            copies.Merge(incoming);
            state.Merge(other);
            state.conditional.reset();
            for (size_t i=0;i<masks.size();++i) if (masks[i]!=predicates[i]) masks[i]={};
        }
    };
    struct Forward {
        std::string name;
        std::map<size_t,Edge> pending;
        bool fallthrough=true;

        bool Add(size_t target,const State& state,const Masks& masks,
                 const std::bitset<256>& uniform,const SamplerWords& copied)
        {
            auto it=pending.find(target);
            if (it!=pending.end()) it->second.Merge(state,masks,uniform,copied);
            else {
                if (pending.size()>=64) return false;
                pending.emplace(target,Edge{state,masks,uniform,copied});
            }
            return true;
        }
    };
    // Mesh rendezvous can suspend and later reopen guarded basic blocks.
    // Their outgoing PCs therefore live at function scope, by guard depth.
    size_t meshNextWords=0;
    bool meshVote=false;
    // Reaching definitions within one VS basic block only. A table
    // S_BUFFER_LOAD can supply a descriptor index, a scalar shift its
    // byte offset and a ResourceHeap load the eight captured SRV words.
    // Never infer agreement from a HeapWord register tag alone.
    std::bitset<106> uniformHeapWords;
    struct SharedTail {
        Edge active;
        size_t restore;
        // A nested scalar branch can be the only edge into the tail.
        // In that case the sibling keeps EXEC but jumps to the restore.
        std::string route;
        bool siblingSkipped=false;
        std::bitset<108> scalarWrites{};
        bool writesM0=false;
    };
    // When every bypass wrote a nonzero flag, a zero test identifies
    // the producer edge. Only its numeric VGPRs are recovered.
    struct ZeroEdge {
        std::bitset<256> flags, vectors;
    };
    struct Arm {
        size_t end;
        Branch branch;
        State incoming;
        Masks masks;
        Scope parent{};
        std::bitset<108> scalarWrites{};
        bool writesM0=false;
        size_t opening=0;
        std::unique_ptr<Forward> forward;
        bool suspended=false;
        bool inverse=false;
        std::bitset<256> uniformAtSplit{};
        // A masked register ALU can replace the value on selected
        // lanes while the exact complement retains its old input.
        // This narrower fact must never contribute to the final join.
        std::bitset<256> inactiveUniform{};
        // Both edges independently narrowed EXEC and must reach the
        // same restore with the identical parent mask.
        bool sharedRestore=false;
        std::unique_ptr<SharedTail> tail;
        // One-based SGPR at the entry of this predicated arm. A nested
        // scalar arm can borrow untouched input identities only locally.
        std::array<uint8_t,106> entryWord{};
        // Outer guards already dirty when the copy was made must
        // remain dirty even if an inner arm puts back its own input.
        std::array<uint8_t,106> entryDepth{};
        // A scalar diamond may restore a borrowed parent word in both
        // arms. Retain the first arm's source until the second confirms
        // the same reaching definition, independently of its value tag.
        struct Restore { uint8_t dst,src; bool both=false, capture=false; };
        std::vector<Restore> restores;
        SamplerWords copies;
        // A scalar alternative laid out between two blocks of the
        // first arm. It jumps past that arm's EXEC restore.
        struct Sibling { size_t begin, resume, join; };
        std::optional<Sibling> displaced;
        std::bitset<256> nonzero{};
        ZeroEdge whenZero;
    };
    Scope exec{Kind::All};
    Masks masks{};
    std::vector<Arm> arms;
    std::optional<Scope> narrowing, restore;
    std::unique_ptr<Arm> alternate;
    // A narrowed vertex/primitive producer can be consumed under the
    // same upper bound (including a further whole-wave restriction).
    struct Definition { UINT lane, count; std::bitset<256> words,zeros; UINT shift=UINT_MAX; };
    std::vector<Definition> definitions;
    // A saved predicate may guard a second producer after the scalar
    // count has already been scaled. This is a bound on consumers only,
    // never a reason to replace the predicate itself.
    struct ScaledCount { UINT count, shift, result; };
    std::vector<ScaledCount> scaledCounts;
    // A divergent vector bound and its READFIRSTLANE scalar need not
    // describe the same prefix. Keep those definitions separate: only
    // a checked mesh EXP can consume them under their original predicate.
    struct GuardedExport { Scope domain; std::bitset<256> words; };
    std::vector<GuardedExport> guardedExports;
    UINT nullMask=UINT_MAX;
    bool deferredBarrier=false;
    // MeshExports supplies the source version before each instruction.
    // A generic compare with an immediate need not compare a lane ID.
    bool laneCompare=false, firstLaneCompare=false, varyingBound=false;
    UINT shiftedLane=UINT_MAX, laneShift=UINT_MAX;
    UINT vectorPrefix=UINT_MAX;
    // Full-wave facts live on State. These facts hold on this EXEC
    // only, and intersect across edges selected by a uniform vote.
    std::bitset<256> localUniform;
    // A flag that is definitely zero on one incoming edge can prove
    // register definitions from the other edge. The implication
    // survives only until the next split or a write to either operand.
    using Words=std::bitset<106>;
    struct ConditionalWords {
        struct Reaching {
            Words words;
            std::bitset<256> vectors;

            void Apply(State& state) const
            {
                // A flag proves a numeric definition, never a descriptor,
                // a spilled word, or completion of a pending memory read.
                if (vectors.any()) for (UINT i=0;i<256;++i)
                    if (vectors[i] && !state.HasSpill(i)) state.v.set(i);
                if (words.any()) for (UINT i=0;i<106;++i)
                    if (words[i] && state.s[i]==compute_detail::rdna::Unknown)
                        state.s[i]=compute_detail::rdna::Data;
            }
        };
        struct Fact { std::bitset<256> flags; Reaching valid; };
        std::array<Fact,2> facts;
        std::array<Reaching,2> vote;
        Reaching selected, inactive;
        ZeroEdge whenZero;
        bool onRestore=false;

        void Remember(UINT index,const State& zero,const State& other)
        {
            auto& fact=facts[index];
            fact.flags=zero.zero & zero.v & other.v & ~other.zero;
            if (fact.flags.none()) return;
            // The vote may recover a word defined only on this edge.
            // Keep all waits and type facts at their ordinary meet.
            fact.valid.vectors=other.v & ~zero.v;
            using namespace compute_detail::rdna;
            // The bypass can still hold an old predicate or descriptor.
            // Its type is immaterial when a nonzero flag proves the other
            // edge ran. Only that edge's actual numeric writes qualify.
            for (UINT i=0;i<106;++i)
                if (other.s[i]==Data || other.s[i]==Immediate || other.s[i]==Zero) fact.valid.words.set(i);
        }

        void Compare(const State& state,UINT kind,UINT a,UINT b)
        {
            if (kind!=0xc2 && kind!=0x82 && kind!=0xc5 && kind!=0x85) return;
            if (a>=256) std::swap(a,b);
            UINT bits=0;
            if (b<256 || a==255 || !state.Constant(a,0,bits)) return;
            // EQ to a nonzero word or NE to zero implies a nonzero
            // flag. The opposite cases imply it on the false edge.
            const bool edge=((kind&7)==2)==(bits!=0);
            if (!bits && whenZero.flags[b-256]) vote[!edge].vectors|=whenZero.vectors;
            for (const auto& fact:facts) if (fact.flags[b-256]) {
                vote[edge].words|=fact.valid.words;
                vote[edge].vectors|=fact.valid.vectors;
            }
        }
    } conditional;
    // A forward edge may enter a natural loop after its increment
    // block. Only unfinished lanes traverse that block on a back edge.
    struct ContinueBlock {
        size_t start;
        UINT remaining, previous;
        bool closing=false, drained=false, priorStore=false;
        // Counter form: start holds a scalar increment and a vector move.
        // updateWhenMask selects the guard polarity matching the VCC latch.
        bool counter=false, updateWhenMask=false;
    };
    // A per-lane exit before the loop's scalar or remaining-mask latch.
    // Keep the state of the retiring lanes until the ordinary latch
    // reaches the same EXEC restore, including a masked final copy.
    struct Retired {
        Edge edge;
        UINT remaining;
        size_t target;
        bool copy, jump, overwritten=false;
    };
    struct LoopVote {
        size_t header;
        UINT source;
        bool invert;
        bool operator==(const LoopVote&) const = default;
    };
    // A single meshAny can serve repeated uses of one invariant mask.
    // Its preheader survives a fixed-point replay of the loop body.
    std::optional<LoopVote> hoistedVote;
    struct Loop {
        size_t header, edge, depth, body;
        Scope domain;
        State incoming;
        Masks predicates;
        std::bitset<256> uniform;
        SamplerWords copies;
        std::optional<ContinueBlock> advance;
        std::unique_ptr<Forward> exits;
        std::bitset<108> scalarWrites{};
        std::bitset<256> vectorWrites{};
        bool writesM0=false;
        std::optional<LoopVote> candidate;
        std::unique_ptr<Retired> retired;
        // A group-wide rendezvous cannot execute behind a per-lane break.
        // Continue loops retire lanes logically until the group is empty.
        std::string rendezvous;
        std::unique_ptr<Edge> waveExit;
    };
    std::map<size_t,size_t> latches;
    std::map<size_t,size_t> execExits;
    std::map<size_t,size_t> directJumps;
    std::map<size_t,ContinueBlock> entries;
    std::vector<Loop> loops;
    UINT retries=0;
    // Like LARP's unspill, a constant VGPR lane can name a parked
    // scalar even when that lane is inactive. State::spills propagates
    // reaching definitions through joins and invalidates vector writes.
    struct Parked {
        UINT source;
        Scope domain;
        size_t depth;
        int tag;
        Scope predicate;
        size_t entryDepth;
    };
    std::vector<Parked> parked;
    // A half-written pair is valid only within one basic block. The
    // saved words themselves survive across blocks via State::spills.
    std::array<UINT,106> saving{}, restoring{};
    void SplitParkedPairs()
    {
        if (parked.empty()) return;
        saving.fill(0);
        restoring.fill(0);
    }
    // A descriptor waterfall partitions the live lanes by equal keys.
    // Once equality, read-only effects and exact removal of the selected
    // lanes are proven, each lane can use its own key directly. The heap
    // access itself uses the ordinary NonUniformResourceIndex lowering.
    struct SamplerMatch {
        UINT first=UINT_MAX, saved=UINT_MAX;
        unsigned fields=0;
        // For each temporary predicate, the descriptor fields which
        // its true lanes have proven equal to the representative.
        std::array<unsigned,107> tests{};
    };
    struct Partition {
        size_t edge;
        UINT key=UINT_MAX, scalar=UINT_MAX, descriptor=UINT_MAX;
        UINT samplerKey=UINT_MAX, samplerScalar=UINT_MAX, sampler=UINT_MAX;
        Words inputs{}, writes{};
        bool selected=false, keyOverwritten=false, read=false, drained=false, singleClass=false;
        std::optional<SamplerMatch> match;
        compute_detail::rdna::RelativeIndex m0;
        bool relative=false, loadedM0=false;
        UINT saved=UINT_MAX, uniformExtent=UINT_MAX;

        // The mask width belongs to the guest program. B32 consumes
        // exactly the named SGPR, including an odd register.
        static bool Drains(const Emitter& e,UINT op)
        {
            return (op&0xff80ff00u)==(e.waveSize==32 ? 0xbe804700u : 0xbe803a00u);
        }

        // ALIGNBIT can read a split texture extent without a following
        // MIMG. Require both operands from this class's complete, waited
        // SRV. Vector and DimensionWord validate the actual bit window.
        bool ReadImageExtent(Emitter& e,UINT op)
        {
            const UINT dst=op&255;
            UINT arg=0;
            if (!selected || read || drained || samplerKey!=UINT_MAX ||
                dst==key || e.state.PendingVector(dst) || descriptor>98 ||
                !compute_detail::ReadPod(e.code,e.pc*4,arg) ||
                (arg&511)-descriptor>=8 || ((arg>>9)&511)-descriptor>=8 ||
                ((arg>>18)&511)-128u>64 || !e.HeapImage(descriptor) ||
                !e.Vector(op) || !e.valid || e.pc>edge) return false;
            // SMEM itself does not constrain DIM or the numeric format.
            for (const auto& shape:compute_detail::imageShapes)
                e.out.directTextureLoadMask|=1u<<shape.dim;
            read=true;
            return true;
        }

        // Once SMEM has captured an offset, its register can become a
        // new key or a saved mask. Never reuse a live descriptor word.
        bool CapturedOffset(const Emitter& e,UINT reg) const
        {
            if (reg>=106 || e.state.pendingScalar[reg]) return false;
            const auto tag=e.state.s[reg];
            return sampler!=UINT_MAX ? tag==compute_detail::rdna::Aligned16 :
                descriptor!=UINT_MAX && !keyOverwritten &&
                (tag==compute_detail::rdna::Data || tag==compute_detail::rdna::Aligned16);
        }

        // Both orders partition EXEC by the same pair. Park the first
        // key until CMPX confirms the second equality. A resource-first
        // split needs an actual outer SMEM use to identify its role.
        void ResourceFirst()
        {
            std::swap(key,samplerKey);
            std::swap(scalar,samplerScalar);
        }
        bool SplitKey()
        {
            if (!selected || samplerKey!=UINT_MAX || read || drained ||
                (descriptor!=UINT_MAX && sampler!=UINT_MAX)) return false;
            samplerKey=key;
            samplerScalar=scalar;
            key=scalar=UINT_MAX;
            selected=false;
            return true;
        }
    };
    std::map<size_t,size_t> partitions;
    std::optional<Partition> partition;
    // Key VGPR of the current and previous waterfall segments. A
    // segment whose key register matches the previous segment may
    // reuse the uniformity recorded by its own compare even after
    // the flow exec has returned to Full between segments.
    UINT partitionKey=UINT_MAX,lastPartitionKey=UINT_MAX;
    // Straight-line VS scalar facts. Track both fixed zeroes and ones.
    // Never infer an array length from a stride or carry a definition
    // across a control-flow join.
    std::array<compute_detail::rdna::RelativeIndex,106> relativeIndices{};
    // Shifted lane keys have fixed low zeroes. A waterfall itself
    // preserves the key, but an enclosing split or a write kills it.
    std::map<UINT,UINT> relativeKeyZeros;
    // A uniform PS diamond may share a single EXEC restore after
    // two independent descriptor waterfalls.
    std::optional<size_t> pixelRestore;
    std::vector<UINT> ordered;
    bool OrderVertexBlocks(Emitter& e,std::vector<UINT>& words,size_t firstEnd);

    // A negative scalar edge is not necessarily a loop. Two predecessor
    // blocks can test the same condition with opposite layout: A jumps
    // over C and B to D, while B jumps back to C and falls through to D.
    // When C exits past D it cannot close a loop with B. Put B before C
    // and join the two register states at one common test. No ALU work
    // moves across a taken edge, and GETPC keeps its original guest PC.
    bool OrderSharedSuccessor(Emitter& e,std::vector<UINT>& words,size_t end)
    {
        for (const auto& [first,last]:latches) {
            if (!first || last<=first || last>=end) continue;
            const UINT condition=words[last]>>16;
            if (words[first-1]>>16!=(condition^1u) ||
                first+static_cast<int16_t>(words[first-1])!=last+1) continue;
            auto exit=directJumps.lower_bound(first);
            if (exit==directJumps.end() || exit->first+1>=last ||
                exit->second<=last+1 || exit->second>end) continue;
            const size_t sibling=exit->first+1, test=first+(last-sibling);
            // Only decoded boundaries may supply the test and the
            // sibling entry. No other edge may enter or leave either
            // moved block. The rest of the graph stays at its old PCs.
            bool split=false, boundary=false, valid=true;
            std::vector<size_t> siblingEdges;
            for (size_t pc=0;pc<end;) {
                const UINT word=words[pc], head=word>>16;
                const size_t length=compute_detail::InstructionLength(words,pc);
                if (!length || length>end-pc) return false;
                if (pc==first-1) split=true;
                if (pc==exit->second) boundary=true;
                if ((head==0xbf82 || (head>=0xbf84 && head<=0xbf89)) &&
                    pc!=first-1 && pc!=exit->first && pc!=last) {
                    const auto target=int64_t(pc+length)+static_cast<int16_t>(word);
                    if (pc>=first && pc<=last) { valid=false; break; }
                    if (target>=int64_t(first) && target<=int64_t(last)) {
                        if (target!=int64_t(sibling) || pc>=first) { valid=false; break; }
                        siblingEdges.push_back(pc);
                    }
                }
                pc+=length;
            }
            if (!valid || !split || siblingEdges.empty() || (!boundary && exit->second!=end)) continue;
            for (size_t pc:siblingEdges) words[pc]=(words[pc]&0xffff0000u)|UINT(first-pc-1);
            std::rotate(words.begin()+first,words.begin()+sibling,words.begin()+last+1);
            words[first-1]=0xbf820000u|UINT(test-first);
            words[test]=((condition^1u)<<16)|UINT(last-test);
            words[last]=0xbf820000u|UINT(exit->second-last-1);
            const compute_detail::ComputeSchedule::GraphicsCopy copies[]{
                {sibling,last,0},{first,sibling-1,test+1-first}};
            e.schedule.RelocateGraphics(first,last+1,last+1-first,copies);
            return true;
        }
        return false;
    }

    // Detect natural SCC/VCC loops at instruction boundaries. An inline
    // literal or NSA extension can have the bit pattern of a back edge.
    bool LocateLoops(Emitter& e)
    {
        auto& code=e.code;
        std::vector<UINT> words(code.size()/4);
        if (words.empty() || code.size()%4) return false;
        std::memcpy(words.data(),code.data(),code.size());
        size_t lastTarget=0;
        bool backwardsJump=false;
        for (size_t i=0;i<words.size();) {
            const auto length=compute_detail::InstructionLength(words,i);
            if (!length || length>words.size()-i) return false;
            // ENDPGM has no fallthrough. The record may include a data
            // section after it, which must never supply loop latches or
            // instructions. Only visit a later block with a decoded
            // incoming edge. Keep program.code intact for GETPC loads.
            if (words[i]==0xbf810000) {
                const bool reorder=lastTarget>i || (vertex && ordered.empty() && backwardsJump);
                if (reorder || (!vertex && ordered.empty() && OrderSharedSuccessor(e,words,i))) {
                    if (reorder && (!vertex || !ordered.empty() || !OrderVertexBlocks(e,words,i)))
                        return false;
                    ordered=std::move(words);
                    code={reinterpret_cast<const uint8_t*>(ordered.data()),ordered.size()*sizeof(UINT)};
                    latches.clear();
                    partitions.clear();
                    execExits.clear();
                    directJumps.clear();
                    return LocateLoops(e);
                }
                code=code.first((i+length)*4);
                return true;
            }
            const UINT head=words[i]>>16;
            if (head==0xbf82 || (head>=0xbf84 && head<=0xbf89)) {
                const auto delta=static_cast<int16_t>(words[i]);
                if (head==0xbf82 && delta<0) backwardsJump=true;
                if (delta>=0) lastTarget=(std::max)(lastTarget,i+length+size_t(delta));
                if (head==0xbf88 && delta>0) execExits.emplace(i,i+length+size_t(delta));
                if (head==0xbf82 && delta>0) directJumps.emplace(i,i+length+size_t(delta));
            }
            if ((words[i]&0xfffe8000u)==0xbf848000u ||
                (words[i]&0xfffe8000u)==0xbf868000u) {
                const size_t back=65536u-(words[i]&65535u);
                if (back>i+1 || !latches.emplace(i+1-back,i).second) return false;
            } else if ((words[i]&0xffff8000u)==0xbf898000u) {
                const size_t back=65536u-(words[i]&65535u);
                if (back>i+1 || !partitions.emplace(i+1-back,i).second) return false;
            }
            i+=length;
        }
        return true;
    }

    bool EnterLoop(Emitter& e)
    {
        if (e.pc==0 && latches.empty() && partitions.empty() && !LocateLoops(e)) return false;
        if (!loops.empty() && e.pc>loops.back().edge) return false;
        if (const auto it=partitions.find(e.pc);it!=partitions.end()) {
            if (partition || (!Full() && !Selected()) || e.waveSize!=64 ||
                (!arms.empty() && it->second>=arms.back().end) ||
                narrowing || restore || alternate || deferredBarrier || NullPath() ||
                (!loops.empty() && it->second>=loops.back().edge)) return false;
            conditional={};
            partition=Partition{it->second};
        }
        const auto entry=entries.find(e.pc);
        const auto it=latches.find(entry==entries.end() ? e.pc : entry->second.start);
        if (it==latches.end()) return true;
        if (vertex) relativeIndices.fill({});
        if (loops.size()>=8 || (!Full() && !Selected()) ||
            narrowing || restore || alternate || deferredBarrier || NullPath() ||
            (!arms.empty() && it->second>=arms.back().end) ||
            (!loops.empty() && it->second>=loops.back().edge)) return false;
        SplitParkedPairs();
        // No path-local fact from outside the loop can prove a later
        // iteration. Each latch must compute its own scalar condition.
        auto& state=e.state;
        state.scc=state.uniformScc=false;
        state.knownScc=-1;
        state.path=state.vccVote=0;
        state.wordWhen.fill(0);
        state.wholeMask.fill(0);
        state.ResetVote();
        state.edges={};
        state.activeZero.reset();
        state.nonemptyMasks.fill({});
        state.conditional.reset();
        conditional={};
        // A fresh iteration cannot rely on a preheader VGPR offset.
        // Reset only this edge, retaining facts owned by its siblings.
        e.ResetVectorFacts();
        loops.push_back({e.pc,it->second,arms.size(),e.body.size(),exec,state,masks,localUniform,copied});
        if (entry!=entries.end()) {
            const auto& block=entry->second;
            if (!block.counter && (!e.IsPredicate(block.remaining) || masks[block.remaining]!=exec ||
                state.pendingScalar[block.remaining] || state.pendingScalar[block.remaining+1])) return false;
            loops.back().advance=block;
            // Only stores in the repeated region can be reordered by
            // retiring lanes separately. Preserve a preheader write for
            // enclosing loops, retries and subsequent barrier checks.
            loops.back().advance->priorStore=e.hasStore;
            e.hasStore=false;
        }
        e.body+="[loop]do{\n";
        return true;
    }

    bool EnterAfterContinue(Emitter& e,size_t start,size_t target)
    {
        // The first trip skips the update. The backedge is allowed
        // to retire lanes only by subtracting the terminal CMPX from
        // the original live mask, then intersecting with the pre-CMPX
        // EXEC. No header jump, literal or data word can stand in for it.
        const auto it=latches.find(start);
        if (it==latches.end() || e.waveSize!=64 || partition || latches.contains(target) ||
            target>=it->second || (!arms.empty() && it->second>=arms.back().end)) return false;
        UINT remove=0, intersect=0;
        if (compute_detail::ReadPod(e.code,(it->second-1)*4,remove) &&
            compute_detail::ReadPod(e.code,start*4,intersect) &&
            remove>>23==0x115 && ((remove>>8)&255)==126 && intersect>>16==0x87fe) {
            const UINT remaining=remove&255, a=intersect&255, b=(intersect>>8)&255;
            const UINT previous=a==remaining ? b : a;
            if (remaining>=106 || remaining!=((remove>>16)&127) || previous>=106 || previous==remaining ||
                (a!=remaining && b!=remaining) || (previous&1)) return false;
            const auto [where,inserted]=entries.emplace(target,ContinueBlock{start,remaining,previous});
            if (!inserted && where->second.start!=start) return false;
            e.pc=target;
            return true;
        }
        // Counter form: the backedge returns to a scalar increment and a
        // vector move, the first trip reads the move target through
        // READFIRSTLANE, and a scalar AND two words later rewrites the
        // SCC the increment produced. The latch is a whole-wave VCC
        // branch back to the increment, never to the header.
        UINT latch=0, add=0, vmov=0, readlane=0, maskand=0;
        if (!compute_detail::ReadPod(e.code,it->second*4,latch) ||
            !compute_detail::ReadPod(e.code,start*4,add) ||
            !compute_detail::ReadPod(e.code,(start+1)*4,vmov) ||
            !compute_detail::ReadPod(e.code,target*4,readlane) ||
            !compute_detail::ReadPod(e.code,(target+2)*4,maskand)) return false;
        const UINT addDst=(add>>16)&127, addSrc=add&255, vmovDst=(vmov>>17)&255;
        if (target!=start+2 || ((latch>>16)!=0xbf86 && (latch>>16)!=0xbf87) ||
            it->second+1-start!=65536u-(latch&65535u) ||
            add>>23!=0x102 || addDst>=106 || addSrc>=106 || ((add>>8)&255)!=129 ||
            e.state.pendingScalar[addDst] ||
            vmov>>25!=63 || ((vmov>>9)&255)!=1 || (vmov&511)!=addDst || !e.state.v[vmovDst] ||
            readlane>>25!=63 || ((readlane>>9)&255)!=2 || (readlane&511)!=vmovDst+256 ||
            maskand>>23!=0x10e) return false;
        const auto [where,inserted]=entries.emplace(target,
            ContinueBlock{start,UINT_MAX,UINT_MAX,false,false,false,true,(latch>>16)==0xbf87});
        if (!inserted && where->second.start!=start) return false;
        e.pc=target;
        return true;
    }

    bool EmitContinue(Emitter& e,Loop& loop)
    {
        auto& block=*loop.advance;
        if (block.counter) {
            // The guest runs the increment only on trips that continue.
            // Guard the replay with the same whole-wave VCC result the
            // latch tests, then restore the latch state so facts reaching
            // the exit describe the body end, not the skipped update.
            if (e.hasStore) return false;
            e.body+=block.updateWhenMask ? "if(mask[106]){\n" : "if(!mask[106]){\n";
            const auto saved=e.state;
            const auto after=e.pc;
            e.pc=block.start;
            const bool replayed=e.Instruction(e.Next()) && e.valid && !e.hasStore &&
                                 e.Instruction(e.Next()) && e.valid && !e.hasStore &&
                                 e.pc==loop.header;
            e.state=saved;
            e.pc=after;
            if (!replayed) return false;
            e.body+="}\n";
            return true;
        }
        if (!block.drained || !e.state.scc || e.hasStore || !e.IsPredicate(block.previous) ||
            masks[block.previous]!=loop.domain || !e.IsPredicate(block.remaining)) return false;
        // A lane that just finished skips the update. No cross-lane
        // operation or side effect is permitted by this loop lowering.
        // The shared SALU decoder still emits the actual mask and moves.
        if (loop.rendezvous.empty()) e.body+="if(!scc)break;\n";
        else e.body+="meshRun=scc; if(meshRun){\n";
        const auto after=e.pc;
        e.pc=block.start;
        if (!e.Instruction(e.Next()) || !e.valid) return false;
        while (e.pc<loop.header) {
            const UINT update=e.Next(), dst=(update>>16)&127, src=update&255;
            if (update>>16!=0xbf80) {
                using namespace compute_detail::rdna;
                if ((update&0xff80ff00)!=0xbe800300 || dst>=106 || src>=106 ||
                    (dst&~1u)==block.remaining || e.state.pendingScalar[src] ||
                    !ObserveWrites(e,update)) return false;
                // Only continuing lanes execute this copy. Never let
                // a descriptor from the update escape via the exit.
                const auto value=e.state.s[src];
                if (value!=Data && value!=Immediate && value!=Zero && value!=Aligned16 &&
                    value!=BoundedOffset) return false;
            }
            if (!e.Instruction(update) || !e.valid) return false;
        }
        if (e.pc!=loop.header) return false;
        if (!loop.rendezvous.empty()) e.body+="}\n";
        e.pc=after;
        e.masked=!Full();
        e.state.nonemptyExec=loop.incoming.nonemptyExec;
        return true;
    }

    // A lane leaves when its bit is subtracted from the loop's original
    // remaining mask. The guest SCC0 edge is taken by the *whole* wave
    // only after its last lane leaves. Retiring individually is equivalent
    // for read-only bodies with no lane exchange or escaping scalar writes.
    // The latch can test a scalar bound or remove another set of lanes
    // from exactly the same mask. Both exits must share the EXEC restore.
    bool RetireLanes(Emitter& e,UINT op)
    {
        auto& loop=loops.back();
        const auto& arm=arms.back();
        const UINT remaining=op&255;
        // A second CMPX can retire lanes within a guarded subset. The
        // first EXECZ must land on exactly the same parent intersection.
        const bool nested=!loop.rendezvous.empty() && arms.size()==loop.depth+2 &&
            arms[loop.depth].branch==Branch::Subset && !arms[loop.depth].inverse &&
            arms[loop.depth].parent==loop.domain && arm.parent.kind==Kind::Subset &&
            arm.end==arms[loop.depth].end && !arms[loop.depth].sharedRestore;
        if (loops.size()!=1 || loop.retired || loop.exits ||
            e.waveSize!=64 || e.hasStore || arms.size()<=loop.depth ||
            arm.inverse || (!nested && arm.parent!=loop.domain) ||
            (loop.domain.kind!=Kind::Subset && loop.domain.kind!=Kind::Prefix) ||
            arm.scalarWrites.any() || arm.writesM0 || remaining>=106 ||
            remaining!=((op>>16)&127) || !e.IsPredicate(remaining) ||
            loop.scalarWrites[remaining] || loop.scalarWrites[remaining+1] ||
            loop.predicates[remaining]!=loop.domain || masks[remaining]!=loop.domain ||
            e.state.pendingScalar.any() || e.state.spills) return false;
        for (UINT i=0;i<256;++i) if (e.state.PendingVector(i)) return false;
        // A scalar bypass may skip the removal altogether, in which
        // case the remaining mask simply carries through from the header.
        for (size_t i=loop.depth+size_t(nested);i+1<arms.size();++i)
            if (arms[i].branch!=Branch::Scalar || arms[i].parent!=loop.domain ||
                arms[i].forward || arms[i].sharedRestore || arms[i].displaced) return false;
        const UINT branch=e.Next();
        if ((branch&0xffff8000u)!=0xbf840000u) return false;
        const auto target=e.pc+(branch&65535u);
        UINT move=0,tail=0;
        if (target<=loop.edge || !compute_detail::ReadPod(e.code,target*4,move) ||
            move>>8!=0xbefe04 || (move&255)>=106 || !e.IsPredicate(move&255) ||
            (move&255)==remaining ||
            !compute_detail::ReadPod(e.code,(loop.edge+1)*4,tail)) return false;
        if (loop.advance && (loop.advance->remaining!=remaining || target!=loop.edge+1))
            return false;
        // A loop within an EXECZ arm may restore the enclosing EXEC
        // directly. Begin will also check this mask after the arm meets
        // its bypass. An outer sibling's saved mask cannot substitute.
        const bool shared=loop.depth && arms[loop.depth-1].branch==Branch::Subset &&
                          arms[loop.depth-1].end==target;
        if (masks[move&255]!=(shared ? arms[loop.depth-1].parent : loop.domain)) return false;
        const bool jump=(tail&0xffff8000u)==0xbf820000u && loop.edge+2+(tail&65535u)==target;
        const bool copy=loop.edge+2==target && (tail&0xfe01fe00u)==0x7e000200u &&
                        (tail&511)>=128 && (tail&511)<=208;
        if (!jump && !copy && loop.edge+1!=target) return false;
        UINT update=e.Next();
        while (update>>16==0xbf80 && e.pc<loop.edge) {
            if (!e.Instruction(update)) return false;
            update=e.Next();
        }
        const UINT a=update&255,b=(update>>8)&255;
        const UINT previous=a==remaining ? b : a;
        if (e.pc>loop.edge || (nested ? e.pc!=arm.end+1 : e.pc>arm.end) || update>>16!=0x87fe ||
            (a!=remaining && b!=remaining) || previous==remaining || previous>=106 ||
            !e.IsPredicate(previous) || masks[previous]!=loop.domain) return false;
        if (nested) {
            const auto& guard=arms[loop.depth];
            if (guard.masks[previous]!=loop.domain || guard.masks[remaining]!=loop.domain ||
                guard.scalarWrites[previous] || guard.scalarWrites[previous+1] ||
                guard.scalarWrites[remaining] || guard.scalarWrites[remaining+1]) return false;
        }
        // The retiring lanes see the predicated VGPR results. Continuing
        // lanes see exactly the input to that arm. The mask operation
        // itself executes outside the guard, including on an empty EXEC.
        e.body+="}\n";
        if (!e.Instruction(op) || !e.valid || !e.state.scc) return false;
        Invalidate(remaining,2,true);
        loop.retired=std::make_unique<Retired>(Retired{
            {std::move(e.state),masks,localUniform,std::move(copied)},remaining,target,copy,jump});
        e.state=std::move(arms.back().incoming);
        masks=arm.masks;
        localUniform=arm.uniformAtSplit;
        copied=std::move(arms.back().copies);
        arms.pop_back();
        conditional={};
        if (nested) {
            // The bypass never ran ANDN2. Its removal mask is empty,
            // so the same pair still contains its remaining bit. No
            // other scalar write can escape this EXECZ. Join also meets
            // the outstanding waits and VGPRs before widening EXEC.
            auto& guard=arms.back();
            guard.scalarWrites.reset(remaining);
            guard.scalarWrites.reset(remaining+1);
            Join(guard,e);
            arms.pop_back();
            e.body+="}\n";
            if (!e.IsPredicate(previous) || !e.IsPredicate(remaining) ||
                masks[previous]!=loop.domain || masks[remaining]!=loop.domain) return false;
        }
        if (!loop.rendezvous.empty()) {
            if (copy || jump || arms.size()!=loop.depth) return false;
            e.body+="meshRun="+e.Mask(remaining)+"; if(meshRun){\n";
        } else e.body+=copy ? "if(!scc){active=false;break;}\n" : "if(!scc)break;\n";
        if (!e.Instruction(update) || !e.valid) return false;
        exec=loop.domain;
        e.masked=true;
        return true;
    }

    bool MergeRetired(Emitter& e,Loop& loop)
    {
        auto& exit=*loop.retired;
        conditional={};
        // Only lanes still live at the scalar limit execute a final MOV.
        // The shared decoder checks the actual source and destination.
        if (exit.copy) {
            const UINT op=e.Next();
            if (!e.masked || !ObserveWrites(e,op) || !e.Vector(op) || !e.valid) return false;
            // The final MOV runs only on the scalar-limit edge. A
            // subsequent nonzero test of its zero destination therefore
            // selects retired lanes, which retain their own VGPRs. No
            // scalar made private by retirement can escape this merge.
            const UINT flag=(op>>17)&255;
            if ((op&511)==128 && !loop.waveExit && exit.edge.state.v[flag] &&
                !exit.edge.state.PendingVector(flag) && !e.state.PendingVector(flag)) {
                auto& fact=conditional.facts[0];
                fact.flags.set(flag);
                fact.valid.vectors=exit.edge.state.v & ~e.state.v;
                conditional.onRestore=true;
            }
        }
        UINT move=0;
        if (!compute_detail::ReadPod(e.code,exit.target*4,move) ||
            loop.scalarWrites[move&255] || loop.scalarWrites[(move&255)+1]) return false;
        exit.edge.Merge(e.state,masks,localUniform,copied);
        e.state=std::move(exit.edge.state);
        masks=exit.edge.masks;
        localUniform=exit.edge.uniform;
        copied=std::move(exit.edge.copies);
        return true;
    }

    // The branch leaves the innermost loop on a single guest-wave
    // decision. Retain the state at the break, before any of the
    // remaining body writes or waits. Each fixed-point replay starts
    // a new set of exits together with its fresh loop body.
    bool ExitLoop(Emitter& e,UINT kind,size_t target)
    {
        auto& loop=loops.back();
        if (!loop.rendezvous.empty()) {
            // A uniform decision may retire a complete guest wave. Its
            // bypass contributes independent register and wait facts.
            if (loop.retired || loop.waveExit || loop.depth!=arms.size() || exec!=loop.domain ||
                target!=loop.edge+1 || !e.state.scc || !e.state.uniformScc ||
                (kind!=0xbf84 && kind!=0xbf85)) return false;
            loop.waveExit=std::make_unique<Edge>(Edge{e.state,masks,localUniform,copied});
            e.body+=kind==0xbf85 ? "meshRun=!scc; if(meshRun){\n" : "meshRun=scc; if(meshRun){\n";
            return true;
        }
        if (loop.advance || loop.retired || loop.depth!=arms.size() || exec!=loop.domain ||
            (!arms.empty() && target>arms.back().end) ||
            (loops.size()>1 && target>loops[loops.size()-2].edge)) return false;
        const char* condition=nullptr;
        if ((kind==0xbf84 || kind==0xbf85) && e.state.scc && e.state.uniformScc &&
            !NullPath() && exec.kind!=Kind::First && Filter()==UINT_MAX)
            condition=kind==0xbf84 ? "!scc" : "scc";
        else if ((kind==0xbf86 || kind==0xbf87) && UniformVote(e))
            condition=kind==0xbf86 ? "!mask[106]" : "mask[106]";
        else return false;
        if (!loop.exits) {
            loop.exits=std::make_unique<Forward>();
            loop.exits->name="loopExit"+std::to_string(e.temp++);
        }
        if (!loop.exits->Add(target,e.state,masks,localUniform,copied)) return false;
        e.body+="if("+std::string(condition)+"){"+loop.exits->name+"="+
                std::to_string(target)+"u;break;}\n";
        return true;
    }

    bool Latch(Emitter& e,UINT op)
    {
        // A VCC latch needs the same whole-wave proof as a forward
        // branch. The body can define VCC before its first use.
        const bool vcc=(op>>16)==0xbf86 || (op>>16)==0xbf87;
        if (loops.empty() || (!vcc && (op>>17)!=(0xbf84u>>1))) return false;
        auto& loop=loops.back();
        const auto& state=e.state;
        const auto back=loop.advance ? loop.advance->start : loop.header;
        // A later write, even another predicate with the same type,
        // changes the value consumed on the following iteration.
        if (hoistedVote && hoistedVote->header==loop.header &&
            (loop.scalarWrites[hoistedVote->source] || loop.scalarWrites[hoistedVote->source+1]))
            return false;
        if (loop.edge+1!=e.pc || back+65536u-(op&65535u)!=e.pc ||
            arms.size()!=loop.depth || exec!=loop.domain || narrowing || restore || alternate ||
            // A parked word may cross a loop only if every slot
            // keeps its exact reaching definition on the backedge.
            state.spills!=loop.incoming.spills ||
            (loop.advance ? (loop.advance->counter ? (!vcc || !UniformVote(e)) : op>>16!=0xbf85) :
             vcc ? !UniformVote(e) : (!state.scc || !state.uniformScc)) ||
            (state.pendingScalar&~loop.incoming.pendingScalar).any() ||
            ((loop.advance || loop.retired) && std::any_of(state.pendingLocal.begin(),state.pendingLocal.end(),
                                         [](auto age){return age!=0;}))) return false;
        // A scalar loop may overlap an earlier VMEM load. Its pending
        // word must be the same untouched writer at the same age on
        // entry and on every backedge. Keep the wait obligation after
        // the loop. A new load of the same age cannot replace it.
        for (UINT i=0;i<state.pendingBuffer.size();++i) if (state.pendingBuffer[i]) {
            if (loop.advance || loop.retired || loop.vectorWrites[i] ||
                state.pendingBuffer[i]!=loop.incoming.pendingBuffer[i]) return false;
        }
        if (loop.advance && !EmitContinue(e,loop)) return false;
        if (loop.retired && (e.hasStore || vcc || !state.scc || (!loop.advance && !state.uniformScc) ||
            loop.retired->overwritten ||
            masks[loop.retired->remaining]!=loop.domain ||
            (hoistedVote && hoistedVote->header==loop.header))) return false;
        // An initially constant counter can become a runtime value, and
        // a uniform accumulator can become varying after the first trip.
        // Re-emit only this loop until every header assumption holds for
        // both the entry and back edge. Never promote a missing definition.
        const auto& before=loop.incoming;
        auto joined=before;
        joined.Merge(state);
        joined.conditional.reset();
        auto predicates=loop.predicates;
        for (size_t i=0;i<predicates.size();++i)
            if (predicates[i]!=masks[i]) predicates[i]={};
        const auto uniform=loop.uniform&localUniform;
        auto copies=loop.copies;
        copies.Merge(copied);
        if (joined.s!=before.s || joined.literals!=before.literals ||
            joined.images!=before.images || joined.samplers!=before.samplers ||
            joined.v!=before.v || joined.uniform!=before.uniform || joined.packed!=before.packed ||
            joined.zero!=before.zero || joined.aligned16!=before.aligned16 || joined.payloadLow!=before.payloadLow ||
            joined.payloadHigh!=before.payloadHigh || joined.hasM0!=before.hasM0 ||
            joined.m0!=before.m0 || joined.nonemptyExec!=before.nonemptyExec ||
            predicates!=loop.predicates || uniform!=loop.uniform || copies!=loop.copies) {
            if (++retries>32) return false;
            e.state=std::move(joined);
            masks=predicates;
            localUniform=uniform;
            copied=std::move(copies);
            e.pc=loop.header;
            e.body.resize(loop.body);
        } else {
            const bool nonzero=(op>>16)&1;
            if ((loop.advance && !loop.advance->counter) || loop.retired) {
                if (!loop.rendezvous.empty()) {
                    if (!loop.advance || loop.exits) return false;
                    if (loop.retired) e.body+="}\n";
                    if (loop.waveExit) e.body+="}\n";
                    // Retired lanes still execute both barriers. The
                    // shared continuation word is distinct from the
                    // per-wave reduction values used in the loop.
                    const auto& word=loop.rendezvous;
                    e.body+="}\nif(lane==0u)"+word+"=0u;\nGroupMemoryBarrierWithGroupSync();\n"
                            "if(meshRun)InterlockedOr("+word+",1u);\nGroupMemoryBarrierWithGroupSync();\n"
                            "meshMore="+word+"!=0u;\nGroupMemoryBarrierWithGroupSync();\n}while(meshMore);\n";
                    e.body+="meshResumeDepth=meshLoopDepth;meshLoopDepth=0u;\n";
                    for (size_t i=1;i<=loop.depth;++i) {
                        // Reopen exactly the guards closed above this
                        // loop, switching nested forward blocks to the
                        // saved PC only after the last fixed-point pass.
                        auto& arm=arms[i-1];
                        if (i>1 && arm.branch==Branch::Scalar) {
                            arm.suspended=true;
                            if (arm.forward) arm.forward->name=MeshNext(i-1);
                        }
                        e.body+="if(meshResumeDepth>="+std::to_string(i)+"u){\n";
                    }
                } else if (loop.advance) e.body+="}while(true);\n";
                else {
                    if (state.knownScc==int(nonzero)) return false;
                    e.body+=nonzero ? "}while(scc);\n" : "}while(!scc);\n";
                }
                if (loop.retired && !MergeRetired(e,loop)) return false;
                if (loop.waveExit) {
                    auto& exit=*loop.waveExit;
                    exit.Merge(e.state,masks,localUniform,copied);
                    e.state=std::move(exit.state);
                    masks=exit.masks;
                    localUniform=exit.uniform;
                    copied=std::move(exit.copies);
                }
                // Different lanes may leave on different trips. Numeric
                // SGPRs and predicates from the last guest trip cannot
                // escape as per-lane data. Fixed descriptor tags retain
                // their resource identity independently of trip count.
                using namespace compute_detail::rdna;
                for (UINT i=0;i<108;++i) if (loop.scalarWrites[i]) {
                    const auto tag=state.s[i];
                    if (!((tag>=0 && tag<HeapBuffer) || (tag>=HeapSampler && tag<RootWord)))
                        e.state.s[i]=Unknown;
                    e.state.wholeMask[i]=e.state.wordWhen[i]=0;
                    if (i<masks.size()) masks[i]={};
                }
                e.state.scc=e.state.uniformScc=loop.advance.has_value() && !loop.waveExit;
                e.state.knownScc=e.state.scc ? 0 : -1;
                e.state.vccVote=0;
                // Even a perfectly uniform value on each trip can be
                // different on the trips where individual lanes exit.
                e.state.uniform&=~loop.vectorWrites;
                localUniform&=~loop.vectorWrites;
                if (loop.writesM0) {
                    e.state.hasM0=false;
                    e.state.m0.reset();
                }
                if (!loop.retired || !loop.retired->jump) restore=loop.domain;
            } else if (vcc) e.body+=nonzero ? "}while(mask[106]);\n" : "}while(!mask[106]);\n";
            else {
                if (state.knownScc==int(nonzero)) return false;
                e.body+=nonzero ? "}while(scc);\n" : "}while(!scc);\n";
            }
            if (loop.exits) {
                // Zero denotes ordinary fallthrough. Forward blocks
                // resume at the selected PC and intersect only the
                // definitions reaching the same instruction boundary.
                e.body.insert(loop.body,"uint "+loop.exits->name+"=0u;\n");
                e.body+="if("+loop.exits->name+"==0u){\n";
                arms.push_back({loop.exits->pending.begin()->first,Branch::Scalar,{}, {},exec});
                arms.back().forward=std::move(loop.exits);
                conditional={};
            }
        }
        if (loop.advance) e.hasStore|=loop.advance->priorStore;
        loops.pop_back();
        return true;
    }

    bool Full() const { return exec.kind==Kind::All; }
    bool First(UINT lane) const
    {
        return arms.size()==1 && (arms.front().branch==Branch::Exec ||
               arms.front().branch==Branch::Predicated) &&
               exec.kind==Kind::First && exec.lane==lane;
    }
    bool Prefix(UINT lane, UINT count) const
    {
        return exec.kind==Kind::Prefix && exec.shift==UINT_MAX && exec.lane==lane && exec.count==count;
    }
    UINT Filter() const { return exec.filter; }
    UINT NullMask() const { return nullMask; }
    bool NullPath() const { return nullMask!=UINT_MAX; }
    bool Open() const { return !arms.empty() || !loops.empty() || partition || pixelRestore ||
                               deferredBarrier || narrowing || restore || alternate; }

    // A per-lane branch cannot make an SGPR written by one subset
    // available to its siblings. The original EXEC save must survive.
    void DiscardWrites(const Arm& arm, Emitter& e)
    {
        for (size_t i=0;i<arm.scalarWrites.size();++i) {
            if (!arm.scalarWrites[i]) continue;
            e.state.s[i]=compute_detail::rdna::Unknown;
            e.state.wordWhen[i]=0;
            e.state.wholeMask[i]=0;
            if (i<masks.size()) masks[i]={};
        }
        if (arm.writesM0) {
            e.state.hasM0=false;
            e.state.m0.reset();
        }
    }

    void Join(const Arm& arm, Emitter& e)
    {
        conditional={};
        if (!vertex && !arm.sharedRestore && !arm.forward && !arm.tail && !arm.displaced &&
            arm.nonzero.any()) {
            // The complementary EXEC arm writes a nonzero sentinel on
            // exactly the lanes that missed the first producer. A wider
            // scalar alternative must independently prove the same fact.
            auto& zero=conditional.whenZero;
            if (arm.inverse || arm.branch==Branch::Complement) {
                zero.flags=arm.incoming.zero & arm.incoming.v & arm.nonzero & e.state.v;
                zero.vectors=arm.incoming.v & ~e.state.v;
                conditional.onRestore=zero.flags.any();
            } else if (arm.branch==Branch::Else) {
                zero.flags=arm.whenZero.flags & arm.nonzero & e.state.v;
                zero.vectors=arm.whenZero.vectors;
            }
        }
        if (arm.branch==Branch::Scalar || arm.branch==Branch::Else) {
            conditional.Remember(0,e.state,arm.incoming);
            conditional.Remember(1,arm.incoming,e.state);
            localUniform=(localUniform|e.state.uniform) &
                         (arm.uniformAtSplit|arm.incoming.uniform);
        } else {
            // Predication partitions the parent lanes. Even a uniform
            // child write can disagree with retained lanes, so recover
            // only parent facts whose VGPR was untouched in every arm.
            localUniform=arm.uniformAtSplit;
        }
        e.state.Merge(arm.incoming);
        if (arm.branch==Branch::Else && !arm.sharedRestore && !arm.forward &&
            !arm.restores.empty() && arms.size()>=2 && &arm==&arms.back()) {
            auto& parent=arms[arms.size()-2];
            for (const auto& copy:arm.restores) {
                const auto dst=copy.dst, src=copy.src;
                // Both paths can also save the same untouched parent
                // word before a later borrow. Do not infer the alias
                // merely because the two results have equal type tags.
                if (copy.capture) {
                    if (copy.both && !parent.scalarWrites[src] && !e.state.pendingScalar[dst] &&
                        e.state.s[dst]==parent.incoming.s[src]) {
                        parent.entryWord[dst]=uint8_t(src+1);
                        parent.entryDepth[dst]=uint8_t(arms.size()-2);
                    }
                    continue;
                }
                // entryWord is invalidated on every source write in either
                // arm. Even an identical numeric tag cannot recreate it.
                if (!copy.both || parent.entryWord[src]!=dst+1 ||
                    e.state.pendingScalar[src] || e.state.pendingScalar[dst] ||
                    e.state.s[dst]!=parent.incoming.s[dst]) continue;
                for (size_t i=parent.entryDepth[src];i+1<arms.size();++i)
                    arms[i].scalarWrites.reset(dst);
            }
        }
        copied.Merge(arm.copies);
        e.state.conditional.reset();
        for (size_t i=0;i<masks.size();++i)
            if (masks[i]!=arm.masks[i]) masks[i]={};
        DiscardWrites(arm,e);
        if (arm.branch==Branch::Exec || arm.branch==Branch::Subset ||
            arm.branch==Branch::Complement || arm.branch==Branch::Predicated) {
            // Scalar code inside the per-lane guard may have changed SCC
            // even though both incoming paths had a scalar Boolean.
            e.state.scc=e.state.uniformScc=false;
            e.state.knownScc=-1;
        }
    }

    // Repeated intersections may all branch to a single MOV to EXEC.
    // Only their innermost live lanes reach the tail. Meet the inactive
    // edges now, leaving the current active definitions untouched.
    void FoldSubsetExits(Emitter& e,size_t first)
    {
        if (first>=arms.size() || arms[first].branch!=Branch::Subset) return;
        auto& root=arms[first];
        for (size_t i=first+1;i<arms.size();++i)
            if (arms[i].branch!=Branch::Subset || arms[i].end!=root.end || arms[i].inverse)
                return;
        while (arms.size()>first+1) {
            const auto& child=arms.back();
            root.incoming.Merge(child.incoming);
            root.copies.Merge(child.copies);
            root.uniformAtSplit&=child.uniformAtSplit;
            root.scalarWrites|=child.scalarWrites;
            root.writesM0|=child.writesM0;
            for (size_t i=0;i<root.masks.size();++i)
                if (root.masks[i]!=child.masks[i]) root.masks[i]={};
            arms.pop_back();
            e.body+="}\n";
        }
    }

    // Two scalar alternatives may each narrow EXEC, skip to one
    // restore on EXECZ and reach an earlier common block when active.
    // Meet the active edges first. The bypasses must not see the
    // common block's temporaries until the final EXEC restore.
    bool MergeSharedTail(Emitter& e,size_t outer)
    {
        FoldSubsetExits(e,outer+1);
        // A uniform branch inside the second child may bypass the tail.
        // Its fallthrough reaches the same block as the first child.
        // Carry the taken edge across the join with its original state,
        // as a per-lane CFG edge, without predicating on a later VCC.
        if (arms.size()==outer+3) {
            const auto& split=arms[outer];
            const auto& child=arms[outer+1];
            const auto& vote=arms.back();
            if (!split.tail->route.empty() || vote.branch!=Branch::Scalar ||
                vote.forward || vote.sharedRestore || vote.parent!=exec ||
                vote.end<=e.pc || vote.end>=child.end || !loops.empty()) return false;
            const auto bypass="tailBypass"+std::to_string(e.temp++);
            e.body.insert(split.opening,"bool "+bypass+"=false;\n");
            e.body+="}else{"+bypass+"=true;}\n";
            auto edge=std::move(arms.back());
            arms.pop_back();
            if (!MergeSharedTail(e,outer)) return false;
            // Only the two paths reaching the common code meet above.
            // Pending loads, EXEC copies and definitions on the bypass
            // must meet them at the branch's actual destination.
            edge.opening=e.body.size();
            edge.parent=exec;
            edge.entryWord.fill(0);
            edge.restores.clear();
            arms.push_back(std::move(edge));
            e.body+="if(!"+bypass+"){\n";
            return true;
        }
        if (arms.size()!=outer+2 || restore || narrowing || alternate) return false;
        auto& split=arms[outer];
        auto& child=arms.back();
        if (split.branch!=Branch::Else || e.pc!=split.end || child.branch!=Branch::Subset ||
            child.end!=split.tail->restore || child.parent!=split.parent ||
            exec.kind!=Kind::Subset || child.inverse) return false;
        auto& active=split.tail->active;
        const auto& route=split.tail->route;
        if (route.empty()) active.Merge(e.state,masks,localUniform,copied);
        else {
            // The sibling does not reach the tail. Its pending reads
            // and definitions join only at the final EXEC restoration.
            if (!split.tail->siblingSkipped) return false;
            Join(child,e);
            child.incoming=std::move(e.state);
            child.masks=masks;
            child.copies=std::move(copied);
            child.uniformAtSplit=localUniform;
        }
        e.state=std::move(active.state);
        masks=active.masks;
        localUniform=active.uniform;
        copied=std::move(active.copies);
        conditional={};
        SplitParkedPairs();
        exec={Kind::Subset,UINT_MAX,UINT_MAX,UINT_MAX,e.pc};
        child.entryWord.fill(0);
        child.inactiveUniform.reset();
        e.body+="}\n}\n";
        if (!route.empty()) {
            // EXEC alone cannot identify this edge. Keep a scalar arm
            // around the subset so mesh exchange cannot suspend it and
            // accidentally include active lanes that skipped the tail.
            e.body+="if("+route+"){\nif(active){\n";
            split.end=child.end;
            split.tail.reset();
            return true;
        }
        // Both active edges run the common tail, including its waits.
        // Meet only the two EXECZ bypasses here. Writes made under
        // either mask still invalidate escaping scalar identities.
        child.scalarWrites|=split.tail->scalarWrites;
        child.writesM0|=split.tail->writesM0;
        child.incoming.Merge(split.incoming);
        child.copies.Merge(split.copies);
        child.uniformAtSplit&=split.uniformAtSplit;
        for (size_t i=0;i<child.masks.size();++i)
            if (child.masks[i]!=split.masks[i]) child.masks[i]={};
        split=std::move(child);
        arms.pop_back();
        e.body+="if(active){\n";
        return true;
    }

    void EnterElse(Emitter& e,Arm& arm,size_t end)
    {
        std::swap(arm.incoming,e.state);
        std::swap(arm.masks,masks);
        std::swap(arm.uniformAtSplit,localUniform);
        std::swap(arm.copies,copied);
        arm.end=end;
        arm.branch=Branch::Else;
        e.body+="}else{\n";
    }

    bool Begin(Emitter& e)
    {
        if (vertex && (narrowing || restore || partition || !Full() || latches.contains(e.pc) ||
                       (!arms.empty() && e.pc>=arms.back().end))) uniformHeapWords.reset();
        if (narrowing || (!arms.empty() && e.pc>=arms.back().end))
            relativeKeyZeros.clear();
        if (vertex && !arms.empty() && e.pc>=arms.back().end)
            relativeIndices.fill({});
        if (narrowing || (!arms.empty() && e.pc>=arms.back().end)) SplitParkedPairs();
        laneCompare=firstLaneCompare=varyingBound=false;
        shiftedLane=laneShift=UINT_MAX;
        vectorPrefix=UINT_MAX;
        if (narrowing && !loops.empty() && loops.back().advance) {
            auto& loop=loops.back();
            size_t next=e.pc;
            UINT word=0;
            while (next+1<loop.edge && compute_detail::ReadPod(e.code,next*4,word) &&
                   word>>16==0xbf80) ++next;
            if (next+1==loop.edge && *narrowing==loop.domain && arms.size()==loop.depth) {
                // The terminal CMPX is the lane exit condition itself.
                // Do not open a predicated region around its mask ALU.
                loop.advance->closing=true;
                narrowing.reset();
                exec=loop.domain;
            }
        }
        // CMPX alone predicates straight-line vector work, even when no
        // EXECZ skips the empty wave. A matching restore closes this arm.
        if (narrowing || (!arms.empty() && arms.back().branch==Branch::Predicated)) {
            UINT next=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,next)) return false;
            if (narrowing && next>>16!=0xbf88) {
                const size_t limit=arms.empty() ? e.code.size()/4 : arms.back().end;
                if (arms.size()>=16 || e.pc>=limit) return false;
                if (alternate) {
                    // A complementary mask can also predicate straight
                    // vector code without an EXECZ edge. Its join still
                    // needs the taken arm's definitions, not the entry.
                    alternate->branch=Branch::Predicated;
                    alternate->end=limit;
                    alternate->inverse=true;
                    arms.push_back(std::move(*alternate));
                    alternate.reset();
                } else {
                    arms.push_back({limit,Branch::Predicated,e.state,masks,*narrowing});
                    arms.back().uniformAtSplit=localUniform;
                    arms.back().copies=copied;
                    conditional.selected.Apply(e.state);
                    conditional.inactive.Apply(arms.back().incoming);
                }
                conditional={};
                narrowing.reset();
                e.body+="if(active){\n";
            }
            if (!arms.empty() && arms.back().branch==Branch::Predicated) {
                // An inline scalar assignment has no lane-dependent
                // inputs or side effects. A guarded copy is usable only
                // in this arm. DiscardWrites prevents either sibling
                // or the postdominator from seeing an old SGPR value.
                const UINT dst=(next>>16)&127;
                const bool move=dst<106 && !e.state.pendingScalar[dst] &&
                    (next>>23==0x160 || ((next&0xff80ff00)==0xbe800300 && (next&255)>=128) ||
                     (next&0xff80ffff)==0xbe80047e);
                const bool combine=dst<=106 && next>>23==0x111;
                const bool retire=!loops.empty() && (next&0xff80ff00u)==0x8a807e00u;
                if ((next&0xffffff00)==0xbefe0400 || (next&0xffffff00)==0x8afe7e00)
                    arms.back().end=e.pc;
                else if (e.pc>=arms.back().end || ((next>>31) && next>>26!=0x35 &&
                         next>>26!=0x33 && next>>16!=0xbf80 && !move && !combine && !retire &&
                         !(next>>26==0x36 && !vertex && exec.kind==Kind::First))) return false;
            }
        }
        // A child EXECZ may span a scalar sibling only when its last
        // reachable instruction closes the scalar edge in Jump. Never
        // accept an apparent branch hidden inside an operand or literal.
        for (size_t i=0;i<arms.size();++i) {
            const auto& arm=arms[i];
            if (!arm.sharedRestore || e.pc<arm.end) continue;
            if (arm.branch==Branch::Scalar) return false;
            if (arm.tail && !MergeSharedTail(e,i)) return false;
        }
        while (!arms.empty() && e.pc>=arms.back().end) {
            auto& arm=arms.back();
            if (e.pc!=arm.end) return false; // target in an extension word
            if (arm.displaced) {
                // Revisit the sibling exactly once. Its terminating
                // S_BRANCH must be consumed by Jump before the join.
                if (arm.branch!=Branch::Scalar || arm.parent!=exec || arm.forward ||
                    arm.suspended || restore || alternate || narrowing || partition ||
                    !loops.empty() || e.pc!=arm.displaced->join) return false;
                EnterElse(e,arm,arm.displaced->resume);
                e.pc=arm.displaced->begin;
                conditional={};
                continue;
            }
            if (arm.forward) {
                conditional={};
                auto& flow=*arm.forward;
                // A masked fallthrough and a scalar jump may meet on
                // the MOV to EXEC itself. The jump still carries the
                // parent domain. Merge its saved predicate below before
                // Instruction validates the restore on every path.
                if (restore ? (!flow.fallthrough || arm.parent!=*restore) :
                              arm.parent!=exec) return false;
                auto it=flow.pending.begin();
                if (it==flow.pending.end() || it->first!=e.pc) return false;
                auto& edge=it->second;
                if (flow.fallthrough) {
                    e.body+="}\n";
                    edge.Merge(e.state,masks,localUniform,copied);
                }
                e.state=std::move(edge.state);
                masks=edge.masks;
                localUniform=edge.uniform;
                copied=std::move(edge.copies);
                flow.pending.erase(it);
                if (flow.pending.empty()) arms.pop_back();
                else {
                    flow.fallthrough=true;
                    arm.end=flow.pending.begin()->first;
                    e.body+="if("+flow.name+"<="+std::to_string(e.pc)+"u){\n";
                }
                continue;
            }
            if (arm.branch==Branch::Subset || arm.branch==Branch::Complement ||
                arm.branch==Branch::Predicated) {
                // Several nested masks may share a single postdominator.
                // Keep the outermost EXEC to prove its restore below.
                UINT next=0;
                if (!compute_detail::ReadPod(e.code,e.pc*4,next)) return false;
                if ((next&0xffffff00)==0x8afe7e00) {
                    // EXEC = saved & ~EXEC partitions the parent's active
                    // lanes. The second subset must start with the split's
                    // input, and merge with the first subset at its end.
                    const auto src=next&255;
                    if (restore || arm.branch==Branch::Complement || arm.inverse ||
                        (arms.size()>=2 && arms[arms.size()-2].end<=e.pc) ||
                        src>=106 || !e.IsPredicate(src) ||
                        arm.scalarWrites[src] || arm.scalarWrites[src+1] ||
                        masks[src]!=arm.parent || arm.masks[src]!=arm.parent) return false;
                    alternate=std::make_unique<Arm>(std::move(arm));
                    std::swap(alternate->incoming,e.state);
                    std::swap(alternate->masks,masks);
                    std::swap(alternate->copies,copied);
                    // EXEC partitions lanes, not the wave's scalar scoreboard.
                    // A sibling must still wait before overwriting an SMEM result.
                    e.state.pendingScalar |= alternate->incoming.pendingScalar;
                    DiscardWrites(*alternate,e);
                    arms.pop_back();
                    e.body+="}\n";
                    break;
                }
                if ((next&0xffffff00)!=0xbefe0400) return false;
                if (!vertex && arms.size()==1 && loops.empty() && arm.branch==Branch::Subset &&
                    arm.parent.kind==Kind::All) {
                    const Scope domain=restore.value_or(exec);
                    if (domain.kind==Kind::Subset && domain.count<106)
                        guardedExports.push_back({domain,e.state.v & ~arm.incoming.v});
                }
                restore=arm.parent;
                // Consecutive unbranched subsets may restore a common
                // ancestor directly. Pop only as far as the matching
                // saved mask. Instruction verifies it again after joins.
                const UINT src=next&255;
                if (src>106 || !e.IsPredicate(src)) return false;
                if (masks[src]!=*restore && arms.size()>1) {
                    auto& outer=arms[arms.size()-2];
                    if (outer.branch==Branch::Predicated && outer.end>=e.pc)
                        outer.end=e.pc;
                }
            } else if (arm.branch==Branch::Exec) {
                // A nested CMPX can share the outer EXECZ target. Its
                // join just intersected the definitions of the two paths
                // inside the prefix. The single restore must now name
                // the original full EXEC, not the intermediate prefix.
                const Scope domain=restore.value_or(exec);
                if (domain.kind==Kind::Prefix && domain.filter==UINT_MAX) {
                    definitions.push_back({domain.lane,domain.count,e.state.v & ~arm.incoming.v,
                                           e.state.v & e.state.zero,domain.shift});
                    if (domain.shift!=UINT_MAX) for (const auto& scale:scaledCounts)
                        if (domain.count==scale.count && domain.shift==scale.shift) {
                            definitions.back().count=scale.result;
                            definitions.back().shift=UINT_MAX;
                            break;
                        }
                }
                if (restore) restore=Scope{Kind::All};
            } else if (arm.sharedRestore) {
                // The second arm must have closed its own EXECZ at this
                // exact target. Join intersects both saved-mask identities
                // before Instruction decodes the shared MOV to EXEC.
                if (arm.branch!=Branch::Else || !restore || *restore!=arm.parent) return false;
            } else if (restore && ((arm.branch!=Branch::Scalar && arm.branch!=Branch::Else) ||
                                  arm.parent!=*restore)) return false;
            if (arm.branch==Branch::Null) nullMask=UINT_MAX;
            Join(arm,e);
            e.body+="}\n";
            arms.pop_back();
        }
        if (!EnterLoop(e)) return false;
        e.guarded=!arms.empty() || !loops.empty();
        // A singleton allocation fallback may rendezvous before exporting
        // a null primitive. Its exports are staged privately until Finish.
        // Move the rendezvous past private work only, to converged control.
        if (deferredBarrier && Full() && arms.empty()) {
            e.body+="GroupMemoryBarrierWithGroupSync();\n";
            deferredBarrier=false;
        }
        return true;
    }

    std::string MeshNext(size_t index)
    {
        meshNextWords=(std::max)(meshNextWords,index+1);
        return "meshNext["+std::to_string(index)+"]";
    }

    // Called immediately after closing each scalar guard. Its enclosing
    // guard is still live, so both taken and bypass lanes can save the
    // pending block PC before the local goes out of scope.
    void SuspendForward(Emitter& e,size_t index)
    {
        auto& arm=arms[index];
        if (arm.branch!=Branch::Scalar || arm.suspended || !index) return;
        arm.suspended=true;
        if (arm.forward) {
            const auto global=MeshNext(index);
            e.body+=global+"="+arm.forward->name+";\n";
            arm.forward->name=global;
        }
    }

    // A forward edge can cross the join of a previous scalar branch.
    // Promote just that region to guarded basic blocks. Each destination
    // owns its incoming register facts, including outstanding memory waits.
    // EXEC changes still have to reconverge within a single block.
    bool ForwardJump(Emitter& e,size_t target,const char* taken)
    {
        // Several scalar tests can skip to the same block. When a
        // deeper edge skips beyond that block, the enclosing tests
        // must share its pending PC. Meet only their bypass states;
        // reaching the deeper test does not imply any bypass ran.
        size_t first=arms.size()-1;
        while (first && target>arms[first-1].end) {
            const auto& inner=arms[first];
            const auto& outer=arms[first-1];
            if ((!loops.empty() && first<=loops.back().depth) ||
                inner.branch!=Branch::Scalar || outer.branch!=Branch::Scalar ||
                inner.forward || outer.forward || inner.sharedRestore || outer.sharedRestore ||
                inner.displaced || outer.displaced ||
                inner.parent!=exec || outer.parent!=exec || inner.end!=outer.end) return false;
            --first;
        }
        const size_t extra=arms.size()-first-1;
        auto& arm=arms[first];
        if ((arm.branch!=Branch::Scalar && arm.branch!=Branch::Else) || arm.parent!=exec || arm.displaced)
            return false;
        if (!arm.forward) {
            arm.forward=std::make_unique<Forward>();
            auto& flow=*arm.forward;
            flow.name=arm.suspended ? MeshNext(first) : "nextBlock"+std::to_string(e.temp++);
            e.body.insert(arm.opening,(arm.suspended ? "" : "uint ")+flow.name+"="+std::to_string(arm.end)+"u;\n");
            flow.pending.emplace(arm.end,Edge{std::move(arm.incoming),arm.masks,arm.uniformAtSplit,
                                              std::move(arm.copies)});
        }
        auto& flow=*arm.forward;
        while (arms.size()>first+1) {
            const auto& child=arms.back();
            if (!flow.Add(child.end,child.incoming,child.masks,child.uniformAtSplit,child.copies))
                return false;
            arms.pop_back();
        }
        if (!flow.Add(target,e.state,masks,localUniform,copied)) return false;
        arm.end=flow.pending.begin()->first;
        flow.fallthrough=taken!=nullptr;
        e.body+=flow.name+"=";
        if (taken) e.body+=std::string(taken)+"?";
        e.body+=std::to_string(target)+(taken ? "u:0u;\n}\n" : "u;\n}\n");
        for (size_t i=0;i<extra;++i) e.body+="}\n";
        if (taken) e.body+="if("+flow.name+"<="+std::to_string(e.pc)+"u){\n";
        else {
            // An unconditional branch has no fallthrough state. Between
            // it and the next reachable block only alignment is legal.
            while (e.pc<arm.end) if (e.Next()>>16!=0xbf80) return false;
        }
        return true;
    }

    bool UniformVote(const Emitter& e) const
    {
        return e.IsPredicate(106) && !e.state.pendingScalar[106] &&
               (e.waveSize!=64 || !e.state.pendingScalar[107]) &&
               ((Full() && masks[106].Scalar()) || (Selected() && ActiveUniform(masks[106])));
    }

    void OpenScalarArm(Emitter& e,size_t target)
    {
        arms.push_back({target,Branch::Scalar,e.state,masks,exec});
        auto& arm=arms.back();
        arm.opening=e.body.size();
        arm.uniformAtSplit=localUniform;
        arm.copies=copied;
        if (arms.size()<2) return;
        // Plain scalar guards leave EXEC unchanged. An inner guard may
        // therefore borrow a word from the same EXEC entry, provided no
        // preceding path wrote it. Every write marks that enclosing arm
        // even if it occurred under a different scalar test.
        size_t owner=arms.size()-2;
        while (owner && arms[owner].branch==Branch::Scalar && !arms[owner].forward &&
               !arms[owner].sharedRestore && arms[owner].parent==exec) --owner;
        const auto& parent=arms[owner];
        if (parent.branch!=Branch::Subset && parent.branch!=Branch::Exec) return;
        // A restore in the scalar arm also preserves the original EXEC
        // input on the bypass only if it was intact before the split.
        for (UINT i=0;i<106;++i)
            if (!parent.scalarWrites[i]) arm.entryWord[i]=uint8_t(i+1);
    }

    // A scalar alternate can occupy the gap before the earliest
    // pending inner edge. If it unconditionally exits past the EXECZ
    // target, finish the masked arm first, including the restore.
    // Begin then emits the alternate from the original split state.
    void DeferSibling(Emitter& e,size_t target)
    {
        if (!loops.empty() || partition || alternate || restore || narrowing) return;
        size_t resume=target;
        for (size_t i=arms.size();i-->0;) {
            auto& arm=arms[i];
            if (arm.suspended || arm.tail || arm.forward || arm.displaced) return;
            if (arm.end>e.pc) {
                resume=(std::min)(resume,arm.end);
                continue;
            }
            if (!arm.sharedRestore || arm.branch!=Branch::Scalar || arm.end!=e.pc ||
                i+1>=arms.size() || resume<=e.pc+1) return;
            const auto& child=arms[i+1];
            // A first trip may jump over both the sibling and the
            // loop update. The back edge owns that update, so keep it
            // on the masked side. EnterAfterContinue still validates
            // its EXEC intersection and EmitContinue emits each copy.
            if (resume==target && !directJumps.contains(resume-1)) {
                auto header=latches.lower_bound(resume);
                if (header==latches.begin()) return;
                --header;
                if (header->first<=e.pc+1 || header->second<=target ||
                    header->second>=child.end) return;
                resume=header->first;
            }
            const auto exit=directJumps.find(resume-1);
            if (child.branch!=Branch::Subset || child.inverse || child.parent!=arm.parent ||
                exit==directJumps.end() || exit->second<=child.end ||
                exit->second>=e.code.size()/4 || (i && exit->second>=arms[i-1].end)) return;
            arm.displaced=Arm::Sibling{e.pc,resume,exit->second};
            arm.end=exit->second;
            arm.sharedRestore=false;
            e.pc=resume;
            return;
        }
    }

    bool Jump(Emitter& e, UINT op)
    {
        uniformHeapWords.reset();
        relativeKeyZeros.clear();
        if (vertex) relativeIndices.fill({});
        SplitParkedPairs();
        if (!loops.empty()) loops.back().candidate.reset();
        const UINT kind=op>>16, delta=op&65535;
        const auto vote=conditional.vote;
        const auto selected=conditional.selected;
        const auto inactive=conditional.inactive;
        const auto whenZero=conditional.whenZero;
        conditional={};
        if (delta>=32768) return Latch(e,op);
        if (e.pc+delta>=e.code.size()/4) return false;
        size_t target=e.pc+delta;
        if (!loops.empty() && target>loops.back().edge) return ExitLoop(e,kind,target);
        bool inForward=!arms.empty() && arms.back().forward &&
                       (loops.empty() || arms.size()>loops.back().depth);
        if (inForward && kind>=0xbf84 && kind<=0xbf87 && target<arms.back().end) {
            // Keep an inner scalar split structured when its EXECZ
            // exits cross the sibling entry. Flattening that split into
            // the enclosing block PC would lose its saved EXEC. The
            // ordinary shared-tail checks still validate both arms.
            for (auto it=execExits.lower_bound(e.pc);it!=execExits.end() && it->first<target;++it)
                if (it->second>target && it->second<=arms.back().end) {
                    inForward=false;
                    break;
                }
        }
        if (kind==0xbf82) {
            if (inForward) return ForwardJump(e,target,nullptr);
            if (!arms.empty() && arms.back().displaced && arms.back().end==e.pc) {
                auto& arm=arms.back();
                if (arm.branch!=Branch::Else || arm.displaced->join!=target ||
                    arm.parent!=exec || restore || alternate || narrowing || partition ||
                    !loops.empty()) return false;
                arm.displaced.reset();
                e.pc=arm.end=target;
                return true;
            }
            DeferSibling(e,target);
            if (!arms.empty() && arms.back().branch==Branch::Subset) {
                size_t first=arms.size()-1;
                while (first && arms[first-1].branch==Branch::Subset) --first;
                if (first && arms[first-1].sharedRestore && arms[first-1].end==e.pc)
                    FoldSubsetExits(e,first);
            }
            // A nested uniform vote may branch over the entire sibling
            // to a block before the shared restore. Preserve the state
            // at that vote, not the state at either exit to the restore.
            if (arms.size()>=3 && arms.back().branch==Branch::Scalar &&
                arms[arms.size()-2].branch==Branch::Subset) {
                auto& split=arms[arms.size()-3];
                const auto& child=arms[arms.size()-2];
                auto& voteArm=arms.back();
                if (split.sharedRestore && split.branch==Branch::Scalar && e.pc==split.end) {
                    if (target!=child.end || voteArm.end<=e.pc || voteArm.end>=target ||
                        voteArm.parent!=exec || voteArm.sharedRestore || child.inverse ||
                        child.parent!=split.parent || split.tail || !loops.empty()) return false;
                    target=voteArm.end;
                    const auto route="tailEdge"+std::to_string(e.temp++);
                    split.tail=std::make_unique<SharedTail>(SharedTail{
                        {std::move(voteArm.incoming),voteArm.masks,voteArm.uniformAtSplit,
                         std::move(voteArm.copies)},child.end,route});
                    e.body.insert(split.opening,"bool "+route+"=false;\n");
                    e.body+="}else{"+route+"=true;}\n";
                    arms.pop_back();
                }
            }
            if (arms.size()>=2 && arms.back().branch==Branch::Subset) {
                auto& outer=arms[arms.size()-2];
                if (outer.tail && !outer.tail->route.empty() && e.pc==outer.end &&
                    outer.branch==Branch::Else && target==outer.tail->restore) {
                    outer.tail->siblingSkipped=true;
                    return true;
                }
                if (outer.sharedRestore && outer.branch==Branch::Scalar && e.pc==outer.end) {
                    auto& child=arms.back();
                    if (target>child.end || target<=e.pc || outer.parent!=child.parent) return false;
                    if (target<child.end && !outer.tail) {
                        // An active path going to the shared block has
                        // not reached the restore. Merging it with EXECZ
                        // now would resurrect pre-wait SMEM at the exit.
                        outer.tail=std::make_unique<SharedTail>(
                            SharedTail{{std::move(e.state),masks,localUniform,std::move(copied)},child.end});
                        outer.tail->scalarWrites=child.scalarWrites;
                        outer.tail->writesM0=child.writesM0;
                        e.state=std::move(child.incoming);
                        masks=child.masks;
                        localUniform=child.uniformAtSplit;
                        copied=std::move(child.copies);
                    } else Join(child,e);
                    exec=outer.parent;
                    e.masked=!Full();
                    arms.pop_back();
                    e.body+="}\n";
                }
            }
            // A fallthrough edge can have alignment NOPs before the
            // target. Preserve the current facts and let Begin close the
            // join at the destination. Never cross an earlier edge.
            const size_t stop=arms.empty() ? target : (std::min)(target,arms.back().end);
            for (size_t pc=e.pc;pc<stop;++pc) {
                UINT pad=0;
                if (!compute_detail::ReadPod(e.code,pc*4,pad)) return false;
                if (pad>>16!=0xbf80) return target==stop && EnterAfterContinue(e,pc,target);
            }
            e.pc=stop;
            if (target==stop) return true;
            // An unconditional edge may close the first arm of a diamond.
            // The second arm starts from the state before the split.
            if (arms.empty() || arms.back().branch!=Branch::Scalar ||
                arms.back().end!=e.pc || (arms.size()>1 && target>arms[arms.size()-2].end)) return false;
            if (arms.back().displaced) return false;
            EnterElse(e,arms.back(),target);
            arms.back().whenZero=whenZero;
            return true;
        }
        if (!delta || arms.size()>=16) return false;
        const bool crosses=!arms.empty() && target>arms.back().end;
        if (meshVote) {
            // Only the branch consumes this reduction. Keep VCC itself
            // lane-local, and do not infer per-lane facts from WaveAny.
            meshVote=false;
            if (vertex || (kind!=0xbf86 && kind!=0xbf87) || !e.IsPredicate(106)) return false;
            if (inForward || crosses) return ForwardJump(e,target,kind==0xbf86 ? "!meshAny" : "meshAny");
            OpenScalarArm(e,target);
            e.body+=kind==0xbf86 ? "if(meshAny){\n" : "if(!meshAny){\n";
            return true;
        }
        if ((kind==0xbf86 || kind==0xbf87) && UniformVote(e)) {
            // A uniform VCC under full EXEC, or a scalar condition ANDed
            // with this exact EXEC, gives the whole-wave vote to every
            // participating lane. Empty waves bypass the enclosing arm.
            if (inForward || crosses) return ForwardJump(e,target,kind==0xbf86 ? "!mask[106]" : "mask[106]");
            OpenScalarArm(e,target);
            // The taken edge may skip a load precisely because a prior
            // arm already populated its destination. Keep each proof on
            // the corresponding edge until the ordinary join intersects
            // it with definitions and pending loads from the other path.
            vote[kind==0xbf87].Apply(arms.back().incoming);
            vote[kind==0xbf86].Apply(e.state);
            e.body+=kind==0xbf86 ? "if(mask[106]){\n" : "if(!mask[106]){\n";
        } else if (kind==0xbf84 || kind==0xbf85) {
            if (!e.state.scc || !e.state.uniformScc || NullPath() ||
                exec.kind==Kind::First || Filter()!=UINT_MAX) return false;
            if (inForward || crosses) return ForwardJump(e,target,kind==0xbf84 ? "!scc" : "scc");
            OpenScalarArm(e,target);
            e.body+=kind==0xbf84 ? "if(scc){\n" : "if(!scc){\n";
        } else if (kind==0xbf88) {
            // An EXECZ test can be repeated after a scalar split without
            // an intervening EXEC write. Every invocation in the original
            // guard is active, and a wave with empty EXEC skipped that
            // guard altogether. Keep the repeated edge as a structured
            // branch so both its destination and sibling remain checked.
            if (!narrowing && !alternate && !crosses && Selected() && !NullPath() &&
                loops.empty() && !inForward) {
                for (auto it=arms.rbegin();it!=arms.rend();++it) {
                    if (it->branch==Branch::Subset || it->branch==Branch::Exec ||
                        it->branch==Branch::Complement) {
                        OpenScalarArm(e,target);
                        e.body+="if(active){\n";
                        return true;
                    }
                    if ((it->branch!=Branch::Scalar && it->branch!=Branch::Else) ||
                        it->parent!=exec || it->forward || it->sharedRestore || it->displaced) break;
                }
                return false;
            }
            if (crosses) {
                auto& outer=arms.back();
                if (!narrowing || alternate || outer.forward || outer.displaced || outer.parent!=*narrowing ||
                    (arms.size()>1 && target>arms[arms.size()-2].end)) return false;
                if (outer.tail) {
                    if (outer.branch!=Branch::Else || target!=outer.tail->restore) return false;
                } else {
                    if (outer.branch!=Branch::Scalar || outer.sharedRestore) return false;
                    outer.sharedRestore=true;
                }
            }
            if (narrowing) {
                if (exec.kind!=Kind::Subset) return false;
                if (alternate) {
                    alternate->branch=Branch::Complement;
                    alternate->end=target;
                    arms.push_back(std::move(*alternate));
                    alternate.reset();
                } else {
                    arms.push_back({target,Branch::Subset,e.state,masks,*narrowing});
                    arms.back().uniformAtSplit=localUniform;
                    arms.back().copies=copied;
                    selected.Apply(e.state);
                    inactive.Apply(arms.back().incoming);
                }
                narrowing.reset();
            } else {
                if (!arms.empty() || Full() || exec.kind==Kind::Unknown) return false;
                arms.push_back({target,Branch::Exec,e.state,masks});
                arms.back().copies=copied;
            }
            if (exec.kind==Kind::Prefix)
                for (const auto& d:definitions)
                    if (d.shift==UINT_MAX && Prefix(d.lane,d.count)) {
                        e.state.v|=d.words;
                        e.state.zero|=d.zeros;
                    }
            if (!vertex && arms.size()==1 && loops.empty() &&
                exec.kind==Kind::Subset && exec.count<106)
                e.body+="bool meshGuard"+std::to_string(exec.definition)+"=active;\n";
            e.body+="if(active){\n";
        } else if (kind==0xbf87) {
            if (crosses) return false;
            // EXEC is a singleton. VCC = EXEC & ~invalid, so the active
            // lane itself determines the whole-wave nonzero bit.
            if (arms.size()!=1 || arms.back().branch!=Branch::Exec ||
                exec.kind!=Kind::First || !e.IsPredicate(106) ||
                masks[106].kind!=Kind::ValidFirst || masks[106].lane!=exec.lane) return false;
            nullMask=masks[106].filter;
            arms.push_back({target,Branch::Null,e.state,masks});
            arms.back().copies=copied;
            e.body+="if(!mask[106]){\n";
        } else return false;
        return true;
    }

    Scope Source(const Emitter& e, UINT src) const
    {
        if (src==126) return exec;
        if (src==193) return {Kind::All};
        if (src==128) return {Kind::Uniform};
        return e.IsPredicate(src) ? masks[src] : Scope{};
    }

    bool Selected() const
    {
        return !arms.empty() && (exec.kind==Kind::Prefix || exec.kind==Kind::Subset);
    }

    bool ActiveUniform(const Scope& mask,bool local=false) const
    {
        if (mask.kind!=Kind::ActiveMask && !(local && mask.kind==Kind::LocalFlag)) return false;
        if (mask.definition==exec.definition) return true;
        // Restricting a uniform predicate to a descendant of the same
        // EXEC preserves uniformity. Check only open subset ancestors:
        // neither a sibling mask nor a previously closed one qualifies.
        for (const auto& arm:arms)
            if ((arm.branch==Branch::Subset || arm.branch==Branch::Complement ||
                 arm.branch==Branch::Predicated) &&
                arm.parent.definition==mask.definition) return true;
        return false;
    }

    bool UniformWord(const Emitter& e, UINT src) const
    {
        return src<256 || e.state.uniform[src-256] || (Selected() && localUniform[src-256]);
    }

    Scope CompareScope(const Emitter& e, UINT kind, UINT arg, bool extended) const
    {
        // A vector compare always zeros bits outside EXEC. Comparing two
        // scalar words (or uniform VGPRs) therefore yields EXEC or zero,
        // never a vote determined by an arbitrary host wave. Exclude
        // double-word operands and special encodings with extra selectors.
        const UINT a=arg&511, b=extended ? (arg>>9)&511 : 256+((arg>>9)&255);
        if ((kind>=128 && (kind&32)) || (!extended &&
            (a==233 || a==234 || a==249 || a==250)) ||
            !UniformWord(e,a) || !UniformWord(e,b)) return {};
        if (Full()) return {Kind::Uniform};
        if (Selected()) return {Kind::ActiveMask,UINT_MAX,UINT_MAX,UINT_MAX,exec.definition};
        return {};
    }

    // Register numbers alone are not value identities. Kill the proof
    // on either input write, even when only one arm can execute it.
    void Invalidate(UINT first, UINT width, bool scalar)
    {
        if (scalar) {
            if (vertex)
                for (UINT i=first;i<106 && i<first+width;++i) relativeIndices[i]={};
            for (auto& loop:loops) {
                if (first==124) loop.writesM0=true;
                if (loop.retired && !(loop.advance && loop.advance->closing) &&
                    first<=loop.retired->remaining+1 && first+width>loop.retired->remaining)
                    loop.retired->overwritten=true;
                if (first<108 && first+width>106) loop.candidate.reset();
                for (UINT i=first;i<108 && i<first+width;++i) loop.scalarWrites.set(i);
            }
            if (!parked.empty()) for (UINT i=first;i<106 && i<first+width;++i) {
                saving[i&~1u]=0;
                restoring[i]=0;
            }
            for (auto& arm:arms) {
                if (!arm.restores.empty()) {
                    // Only the last write on each edge can restore the
                    // original. A later write to the saved copy also
                    // retires the proof, including in a nested guard.
                    const auto hit=[&](UINT reg){return reg>=first && reg-first<width;};
                    std::erase_if(arm.restores,[&](const Arm::Restore& copy) {
                        return hit(copy.src) || (arm.branch!=Branch::Else && hit(copy.dst));
                    });
                    if (arm.branch==Branch::Else)
                        for (auto& copy:arm.restores) if (hit(copy.dst)) copy.both=false;
                }
                if (arm.branch==Branch::Scalar)
                    for (UINT i=first;i<first+width && i<106;++i) arm.entryWord[i]=0;
                if (arm.branch==Branch::Exec || arm.branch==Branch::Subset ||
                    arm.branch==Branch::Complement || arm.branch==Branch::Predicated) {
                    if (first==124) arm.writesM0=true;
                    for (UINT i=first;i<first+width && i<108;++i) {
                        arm.scalarWrites.set(i);
                        if (i<106) arm.entryWord[i]=0;
                    }
                }
            }
        }
        // MeshExports verifies the group-lane operand at comparison time.
        // Changing the VGPR afterwards does not change the saved mask.
        // A scalar bound, however, is compared with its later value at EXP.
        if (!scalar) {
            for (UINT i=first;i<first+width && i<256;++i) {
                localUniform.reset(i);
                if (!relativeKeyZeros.empty()) relativeKeyZeros.erase(i);
                if (!copied.words.empty()) copied.words.erase(i);
                for (auto& loop:loops) loop.vectorWrites.set(i);
                // Preserve scalar-branch snapshots for their ordinary
                // meet. ObserveWrites may re-establish a fact for the
                // immediate complement, never for an enclosing split.
                for (auto& arm:arms)
                    if (arm.branch==Branch::Subset || arm.branch==Branch::Complement ||
                        arm.branch==Branch::Predicated) {
                        arm.uniformAtSplit.reset(i);
                        arm.inactiveUniform.reset(i);
                    }
                for (auto& arm:arms) arm.nonzero.reset(i);
                conditional.whenZero.flags.reset(i);
                conditional.whenZero.vectors.reset(i);
                // A later masked write can preserve availability but
                // never preserves the old constant on every lane.
                for (auto& def:definitions) def.zeros.reset(i);
                for (auto& def:guardedExports) def.words.reset(i);
                for (auto& fact:conditional.facts) {
                    fact.flags.reset(i);
                    fact.valid.vectors.reset(i);
                }
                for (auto& edge:conditional.vote) edge.vectors.reset(i);
            }
            return;
        }
        for (UINT i=first;i<first+width && i<108;++i) {
            if (i<106) uniformHeapWords.reset(i);
            if (i>=106) conditional.vote={};
            else {
                for (auto& fact:conditional.facts) fact.valid.words.reset(i);
                for (auto& edge:conditional.vote) edge.words.reset(i);
            }
        }
        const auto hit=[&](UINT word){return word>=first && word-first<width;};
        const auto clobber=[&](Scope& s) {
            if (s.kind==Kind::Prefix && (hit(s.count) || hit(s.shift))) s={};
        };
        clobber(exec);
        for (auto& s:masks) clobber(s);
        std::erase_if(definitions,[&](const Definition& d){return hit(d.count) || hit(d.shift);});
        std::erase_if(scaledCounts,[&](const ScaledCount& s){
            return hit(s.count) || hit(s.shift) || hit(s.result);
        });
        std::erase_if(guardedExports,[&](const GuardedExport& d){return hit(d.domain.count);});
    }

    bool ObserveWrites(Emitter& e, UINT op)
    {
        const UINT family=op>>26, tag=op>>23;
        if (family==0x3d) {
            const UINT dst=(op>>6)&127, width=1u<<((op>>18)&7);
            bool same=false;
            if (vertex && Full() && !e.masked && dst+width<=106) {
                using namespace compute_detail::rdna;
                UINT arg=0;
                if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
                const UINT base=(op&63)*2, selector=arg>>25, kind=(op>>18)&255;
                // The ordinary decoder validates the table, byte address,
                // SGPR availability and load width. Only a word from a
                // fixed read-only table may start this proof. A waterfall
                // with per-lane representatives bypasses ObserveWrites.
                const bool table=base<106 && e.state.s[base]>=0 &&
                    !(e.state.s[base]%8) && UINT(e.state.s[base])/8<e.out.views.size();
                const bool heap=base<106 && e.state.s[base]==ResourceHeap;
                // Numeric VS words are full-wave SALU or a proven
                // READFIRSTLANE. Subset writes die in DiscardWrites.
                const bool numeric=selector<106 && !e.state.pendingScalar[selector] &&
                    (e.state.s[selector]==Data || e.state.s[selector]==Aligned16 ||
                     e.state.s[selector]==Zero || e.state.s[selector]==Immediate);
                same=(kind>=8 && kind<=12 && table && (selector==125 || numeric)) ||
                     (kind==3 && heap && numeric && uniformHeapWords[selector]);
            }
            Invalidate(dst,width,true);
            if (same) for (UINT i=dst;i<dst+width;++i) uniformHeapWords.set(i);
        } else if (family==0x36) {
            const UINT kind=(op>>18)&255;
            if (op>>16==0xd8d4 || (kind>=54 && kind<=56)) {
                UINT arg=0;
                if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
                Invalidate(arg>>24,kind<=54 ? 1u : 2u,false);
            }
        }
        else if ((op&~0x000c0fffu)==0xdc308000) {
            UINT arg=0;
            constexpr UINT widths[]{1,2,4,3};
            if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
            Invalidate(arg>>24,widths[(op>>18)&3],false);
        }
        else if (op>>30==2) {
            if (tag!=0x17e && tag!=0x17f && !(tag>=0x163 && tag<=0x16e) && tag!=0x175) {
                // Width is that of the destination. B64 reductions, for
                // example, consume two words but produce just one.
                const UINT sub=(op>>8)&255;
                const bool pair=tag==0x10b || tag==0x10f || tag==0x111 || tag==0x113 ||
                                tag==0x115 || tag==0x11f ||
                                (vertex && (tag==0x121 || tag==0x123)) ||
                                (tag==0x17d && (sub==4 || sub==6 || sub==8 || sub==0xa ||
                                 sub==0xc || sub==0x1c || sub==0x1e || sub==0x1f || sub==0x2d ||
                                 (sub>=0x24 && sub<=0x2b) || (sub>=0x37 && sub<=0x3a)));
                const UINT dst=(op>>16)&127;
                if ((dst==106 || dst==107) &&
                    (tag==0x102 || tag==0x103 || tag==0x126 || tag==0x135))
                    masks[106]={}; // A numeric half invalidates the previous ballot.
                Invalidate(dst,pair ? 2u : 1u,true);
            }
        } else if (family==0x33) {
            // Packed VOP3P shares neither the VOP3 compare opcode
            // space nor its scalar destinations. A partial half write
            // invalidates uniformity of the whole destination DWORD.
            Invalidate(op&255,1,false);
        } else if (!(op>>31) || family==0x35) {
            const bool ext=family==0x35;
            const UINT kind=ext ? (op>>16)&1023 : op>>25==62 ? (op>>17)&255 :
                            op>>25==63 ? 384+((op>>9)&255) : 256+(op>>25);
            // Comparisons invalidate the decoded destination below.
            // SDWA can select an SGPR pair other than VCC.
            if (kind>=256 && kind!=0x180) {
                if (compute_detail::RelativeVector(op) || kind==0x1e5) return false;
                // Carry destinations replace a predicate just as a CMP
                // does, even when the instruction's main result is a VGPR.
                if ((kind>=0x128 && kind<=0x12a) || kind==0x30f || kind==0x310 || kind==0x319) {
                    const UINT target=ext ? (op>>8)&127 : 106;
                    if (target>106 || e.state.pendingScalar[target] || e.state.pendingScalar[target+1])
                        return false;
                    Invalidate(target,2,true);
                    masks[target]={};
                }
                const UINT dst=ext ? op&255 : (op>>17)&255;
                const bool scalar=kind==0x182 || kind==0x360;
                bool retained=false;
                if (!scalar && e.masked && Selected() && e.state.v[dst] &&
                    !e.state.PendingVector(dst)) {
                    const auto& arm=arms.back();
                    // Only an ordinary single-result ALU goes through
                    // Put's inactive-lane preservation. A nested split,
                    // lane write or outstanding load cannot certify it.
                    const auto any=[](UINT){return true;};
                    retained=!arm.inverse &&
                        (arm.branch==Branch::Subset || arm.branch==Branch::Predicated) &&
                        (arm.parent.kind==Kind::Prefix || arm.parent.kind==Kind::Subset) &&
                        (arm.uniformAtSplit[dst] || arm.inactiveUniform[dst]) &&
                        arm.incoming.v[dst] && !arm.incoming.PendingVector(dst) &&
                        UniformAlu(e,op,any,any);
                }
                Invalidate(dst,1,scalar);
                if (retained) arms.back().inactiveUniform.set(dst);
            }
        }
        return true;
    }

    void InvalidatePublished(const State& state,UINT dst)
    {
        // PublishLoad first ages all older writes, then marks only the
        // returned DWORDs as age one. This already accounts for DMASK
        // compaction, Gather taps, D16 packing and returning atomics.
        const auto& pending=state.pendingBuffer;
        UINT count=0;
        while (dst+count<pending.size() && pending[dst+count]==1) ++count;
        if (count) Invalidate(dst,count,false);
    }

    // VADDR may alias VDATA. Capture address agreement before the normal
    // MIMG decoder overwrites it. A vertex sample with an explicit mip
    // has no implicit gradients. All address words (including the mip)
    // and the SRV and sampler must agree across the participating lanes.
    bool UniformImageLoad(const Emitter& e,UINT op,UINT arg) const
    {
        if (e.waveSize!=64 || (!Selected() && (!Full() || e.masked)) || partition) return false;
        const UINT opcode=op&~0xf3eu;
        const bool sample=vertex && Full() && !e.masked &&
            (opcode==0xf0900000 || opcode==0xf09c0000 || opcode==0xf11c0000);
        const UINT base=((arg>>16)&31)*4;
        if (base+8>106) return false;
        if (sample) {
            // A waterfall's representative is lane-private. Here the
            // descriptor comes from ordinary SALU/SMEM under full EXEC.
            // The scalar-loop meet rechecks all inputs on every replay.
            // Exclude joined handles and loops with per-lane exits.
            using namespace compute_detail::rdna;
            for (const auto& loop:loops)
                if (loop.advance || loop.retired || loop.waveExit) return false;
            const UINT sampler=((arg>>21)&31)*4;
            if (sampler+4>106) return false;
            const auto slot=e.state.s[sampler];
            if (slot!=Zero && slot!=Immediate && !(slot>=HeapSampler && slot<RootWord)) return false;
            const auto image=e.state.s[base];
            if (image==Emitter::HeapWord(base,0,true)) {
                for (UINT i=0;i<8;++i)
                    if (!uniformHeapWords[base+i] ||
                        e.state.descriptorDefined[base+i]!=e.state.descriptorDefined[base]) return false;
            } else if (image<0 || image%8 || UINT(image)/8>=e.out.views.size()) return false;
        } else if (!loops.empty() || (op&~0x00040f3au)!=0xf0001000 || (arg&0x3fe00000) ||
                   e.state.s[base]<0 || e.state.s[base]%8 || UINT(e.state.s[base])/8>=e.out.views.size())
            return false;
        for (const auto& shape:compute_detail::imageShapes) {
            if (shape.dim!=((op>>3)&7)) continue;
            if (!sample && shape.srv!=e.out.views[UINT(e.state.s[base])/8].kind) return false;
            const UINT components=shape.coords+UINT(sample ? opcode==0xf0900000 : (op&0x40000)!=0);
            const UINT count=(arg&0x40000000) ? (components+1)/2 : components;
            const bool nsa=(op&2)!=0;
            UINT extra=0;
            if (nsa && !compute_detail::ReadPod(e.code,e.pc*4+4,extra)) return false;
            for (UINT i=0;i<count;++i) {
                const UINT src=nsa && i ? (extra>>(8*(i-1)))&255 : (arg&255)+i;
                if (src>=256 || !UniformWord(e,256+src)) return false;
            }
            return true;
        }
        return false;
    }

    bool ImageInstruction(Emitter& e,UINT op)
    {
        // Capture VDATA before Image consumes any NSA words. A store
        // or non-returning atomic reads VDATA (requiring retirement)
        // and does not publish a new vector result.
        UINT arg=0;
        if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
        const bool same=UniformImageLoad(e,op,arg);
        if (!e.Instruction(op) || !e.valid) return false;
        const UINT data=(arg>>8)&255;
        InvalidatePublished(e.state,data);
        // The checked decoder has now published the precise DMASK/D16
        // span. Availability still requires the ordinary VM wait.
        if (same) for (UINT i=data;i<256 && e.state.pendingBuffer[i]==1;++i) {
            if (Full()) e.state.uniform.set(i);
            else localUniform.set(i);
        }
        return true;
    }

    bool BufferInstruction(Emitter& e,UINT op)
    {
        // Compute address uniformity before a load overwrites its own
        // index. Buffer validates every descriptor word, offset and
        // format, then publishes the result with its original VM age.
        UINT arg=0;
        if (!compute_detail::ReadPod(e.code,e.pc*4,arg) || (!Full() && arms.empty())) return false;
        const UINT data=(arg>>8)&255, addr=arg&255, base=((arg>>16)&31)*4;
        const bool typed=op>>26==0x3a;
        const UINT kind=typed ? (op>>16)&7 : (op>>18)&255;
        const bool indexed=(op&0x2000)!=0, offset=(op&0x1000)!=0;
        const bool same=(!indexed || UniformWord(e,256+addr)) &&
            (!offset || (addr+UINT(indexed)<256 && UniformWord(e,256+addr+UINT(indexed))));
        if (!e.Instruction(op) || !e.valid) return false;
        const bool format=(kind&127)<4, raw=!typed && kind>=12 && kind<=15;
        constexpr UINT widths[]{1,2,4,3};
        const UINT count=raw ? widths[kind&3] : format ? (kind&128 ? ((kind&3)+2)/2 : (kind&3)+1) : 4;
        Invalidate(data,count,false);
        if (!same || (!format && !raw) || base>=106) return true;
        // A mutable UAV cannot supply a wave-uniformity proof even when
        // every invocation used the same address. Restrict this to the
        // immutable view selected by the actual validated operation.
        using ViewKind=compute_detail::rdna::Kind;
        const auto view=static_cast<UINT>(e.state.s[base])/8;
        const auto type=view<e.out.views.size() ? e.out.views[view].kind : ViewKind::None;
        if (type!=ViewKind::UintSrv && type!=ViewKind::Structured && type!=ViewKind::Constants &&
            type!=ViewKind::RootSrv && e.state.s[base]!=Emitter::HeapWord(base,0,false)) return true;
        if (data+count>256) return false;
        for (UINT i=data;i<data+count;++i) {
            if (Full() && !e.masked) e.state.uniform.set(i);
            else if (Selected()) localUniform.set(i);
        }
        return true;
    }

    // Like LARP's waterfall proof, track which READFIRSTLANE values
    // each compare tests. The intersection must cover the whole sampler,
    // and XOR must leave precisely the lanes outside that intersection.
    bool MatchSampler(Emitter& e,UINT op)
    {
        auto& group=*partition;
        auto& match=*group.match;
        const UINT dst=(op>>16)&127, a=op&255, b=(op>>8)&255;
        if (group.selected) {
            if (!group.read || op>>16!=0x89fe ||
                !((a==126 && b==match.saved) || (b==126 && a==match.saved)) ||
                !e.IsPredicate(match.saved) || !e.Instruction(op)) return false;
            group.drained=true;
            return e.valid;
        }
        if ((op&0xfe01ff00)==0x7e000500) {
            const UINT reg=(op>>17)&255, field=reg&3;
            if (a<field || reg>=104 || e.state.pendingScalar[reg] || e.state.PendingVector(a) ||
                e.state.v[a] || group.writes[reg]) return false;
            if (!match.fields) {
                match.first=a-field;
                group.sampler=reg-field;
                if (!copied.Complete(match.first)) return false;
                e.state.samplers[group.sampler]=copied.words.at(match.first).slots;
            }
            if (reg-field!=group.sampler || a-field!=match.first) return false;
            // Only the slot travels through HLSL. The four opaque tags
            // retain the complete slot set for normal binding validation.
            Invalidate(reg,1,true);
            e.state.s[reg]=compute_detail::rdna::JoinedSampler+int(field);
            e.state.descriptorDefined[reg]=e.pc;
            e.body+=e.S(reg)+"="+e.V(a)+";\n";
            group.writes.set(reg);
            match.fields|=1u<<field;
            return true;
        }
        if (match.fields!=15) return false;
        const auto mark=[&](UINT reg,unsigned fields) {
            if (reg>106 || (reg&1) || e.state.pendingScalar[reg] || e.state.pendingScalar[reg+1] ||
                (reg>=group.sampler && reg<group.sampler+4)) return false;
            Invalidate(reg,2,true);
            if (reg<106) group.writes.set(reg).set(reg+1);
            masks[reg]={};
            match.tests[reg]=fields;
            return true;
        };
        const bool extended=op>>26==0x35;
        if (extended || op>>25==62) {
            const UINT kind=extended ? (op>>16)&1023 : (op>>17)&255;
            // Integer equality ignores signedness. No floating-point
            // comparison, subword selector or modifier proves bit identity.
            if ((kind&~0x60u)!=0x82 || (extended && (op&0xff00))) return false;
            const UINT arg=extended ? e.Next() : op;
            if (!e.valid || (extended && (arg>>18))) return false;
            UINT left=arg&511, right=extended ? (arg>>9)&511 : 256+((arg>>9)&255);
            if (left>=256) std::swap(left,right);
            const UINT width=(kind&32) ? 2u : 1u, field=left-group.sampler;
            const UINT target=extended ? op&255 : 106;
            if (field>4-width || right!=256+match.first+field ||
                !mark(target,((1u<<width)-1)<<field)) return false;
            // Each lane is its own representative. Comparing slot IDs
            // may refine equal descriptor bits into distinct classes,
            // which is safe for this one read with no escaping ballots.
            e.DefinePredicate(target);
            e.body+=e.Mask(target)+"=active&&("+e.S(left)+"=="+e.V(right-256)+");\n";
            return true;
        }
        if (op>>23==0x10f) {
            if (a>106 || b>106 || !match.tests[a] || !match.tests[b] ||
                !mark(dst,match.tests[a]|match.tests[b])) return false;
            return e.Instruction(op) && e.valid;
        }
        if ((op&0xff80ff00)!=0xbe802400 || a>106 || match.tests[a]!=15 ||
            !mark(dst,0) || !e.Instruction(op)) return false;
        match.saved=dst;
        group.selected=true;
        return e.valid;
    }

    // A scalar key can select the entire incoming EXEC. Track exact
    // copies of that mask, so a closing XOR proves a single trip. The
    // regular SALU and VGPR decoders still execute each operation and
    // validate every possible source of an M0-relative read.
    bool SingleClassInstruction(Emitter& e,UINT op)
    {
        auto& group=*partition;
        const UINT dst=(op>>16)&127,a=op&255,b=(op>>8)&255;
        const auto sameExec=[&](UINT reg) {
            return reg==126 || (reg<106 && e.IsPredicate(reg) && masks[reg]==exec &&
                !e.state.pendingScalar[reg] && !e.state.pendingScalar[reg+1]);
        };
        if (op>>16==0xbf00 || op>>16==0xbf06) {
            if (!e.Instruction(op) || !e.valid || !e.state.uniformScc) return false;
            // Integer equality is reflexive for every DWORD. Only
            // infer it after the common decoder validated the source.
            if (a==b) e.state.knownScc=1;
            return true;
        }
        const bool select=op>>23==0x10b, save=(op&0xff80ff00u)==0xbe802400u;
        if (select || save || (op&0xff80ff00u)==0xbe800400u) {
            if (dst>=106 || (dst&1) || e.state.pendingScalar[dst] || e.state.pendingScalar[dst+1])
                return false;
            if (select && (!e.state.uniformScc || e.state.knownScc<0)) return false;
            if (!sameExec(select && !e.state.knownScc ? b : a) || !e.Instruction(op) || !e.valid)
                return false;
            Invalidate(dst,2,true);
            masks[dst]=exec;
            group.selected|=save;
            return true;
        }
        if (op>>8==0xbefc03) {
            Invalidate(124,1,true);
            group.m0=a<106 ? relativeIndices[a] : compute_detail::rdna::RelativeIndex{};
            return e.Instruction(op) && e.valid;
        }
        if ((op&0xfe01ff00u)==0x7e008700u) {
            const UINT reg=(op>>17)&255;
            auto index=group.m0;
            index.vertexPartition=vertex && Selected() && loops.empty();
            if (!group.selected || e.state.PendingVector(reg) || !e.Vector(op,index) || !e.valid) return false;
            Invalidate(reg,1,false);
            return true;
        }
        if (op>>16!=0x89fe || !group.selected || !sameExec(a) || !sameExec(b) ||
            !e.Instruction(op) || !e.valid) return false;
        group.drained=true;
        return true;
    }

    // A read-only VGPR waterfall partitions EXEC by an integer key.
    // READFIRSTLANE supplied this lane's representative. Exact equality
    // gives every member the same M0, so each lane can execute its own
    // relative read once. The common decoder still checks every possible
    // source, including the physical-file overflow case.
    bool RelativePartition(Emitter& e,UINT op)
    {
        auto& group=*partition;
        const UINT a=op&255, b=(op>>8)&255;
        if (!group.selected) {
            const UINT dst=(op>>16)&127;
            if ((op&0xff80ffffu)!=0xbe80246au || dst>106 || (dst&1) ||
                dst==(group.scalar&~1u) || !e.IsPredicate(106) ||
                !e.Instruction(op) || !e.valid) return false;
            Invalidate(dst,2,true);
            masks[dst]={};
            if (dst<106) group.writes.set(dst).set(dst+1);
            group.saved=dst;
            group.selected=true;
            return true;
        }
        if (!group.loadedM0) {
            if (op>>8!=0xbefc03 || a!=group.scalar || !e.Instruction(op) || !e.valid) return false;
            Invalidate(124,1,true);
            group.loadedM0=true;
            return true;
        }
        if ((op&0xfe01ff00u)==0x7e008700u) {
            const UINT dst=(op>>17)&255;
            // Only a single read is independent of later classes. A
            // write to the key would change the partition on re-entry.
            if (group.read || dst==group.key || e.state.PendingVector(dst) ||
                e.state.HasSpill(dst) || !e.Vector(op,group.m0) || !e.valid) return false;
            Invalidate(dst,1,false);
            group.read=true;
            return true;
        }
        if (!group.read || op>>16!=0x89fe ||
            !((a==126 && b==group.saved) || (b==126 && a==group.saved)) ||
            !e.IsPredicate(group.saved) || !e.Instruction(op) || !e.valid) return false;
        group.drained=true;
        return true;
    }

    bool PartitionInstruction(Emitter& e,UINT op,const std::bitset<256>* quadOperands=nullptr)
    {
        auto& group=*partition;
        const UINT head=op>>16, family=op>>26;
        if (e.pc>group.edge) {
            if (e.pc!=group.edge+1 || head!=0xbf89 || !group.drained ||
                (group.inputs&group.writes).any()) return false;
            // All equivalence classes have executed. No invocation may
            // observe the last class's private SGPRs. The guest latch
            // now sees empty EXEC and SCC=0 from the actual WREXEC.
            for (UINT i=0;i<106;++i) if (group.writes[i]) {
                if (e.state.pendingScalar[i]) return false;
                if (i!=group.uniformExtent) e.state.s[i]=compute_detail::rdna::Unknown;
                e.state.wholeMask[i]=e.state.wordWhen[i]=0;
                masks[i]={};
            }
            if (group.relative) {
                // Last-class M0 and the ballot are wave values. Neither
                // can be reconstructed from a lane-local representative.
                e.state.hasM0=false;
                e.state.m0.reset();
                masks[106]={};
            }
            if (group.relative || (group.match && (group.match->tests[106] || group.match->saved==106))) {
                e.state.s[106]=e.state.s[107]=compute_detail::rdna::Unknown;
                e.state.wholeMask[106]=e.state.vccVote=0;
            }
            e.state.uniformScc=true;
            e.state.knownScc=0;
            if (vertex && !group.singleClass) relativeIndices.fill({});
            partition.reset();
            restore=exec;
            return true;
        }
        // Scheduling gaps can use S_MOV_B32 NULL, src. The destination
        // is unobservable, but the operand and any literal still require
        // the ordinary decoder's availability and length checks.
        if (head==0xbf80 || op==0x7e000000 || (op>>8)==0xbefd03) return e.Instruction(op);
        if (group.drained) return false;
        if (head==0xbf8c) return !group.read && e.Instruction(op);
        if (vertex && !group.match && group.key==UINT_MAX && (head==0xbf00 || head==0xbf06))
            group.singleClass=true;
        if (group.singleClass) return SingleClassInstruction(e,op);
        if (group.relative) return RelativePartition(e,op);
        if (!e.pixelShader && !group.match && group.key==UINT_MAX &&
            (op&0xfe01ff00)==0x7e000500 && copied.words.contains(op&255))
            group.match.emplace();
        if (group.match && (!group.selected || (family!=0x3c && family!=0x3d)))
            return MatchSampler(e,op);
        if (vertex && head==0xd54e) {
            if (!group.ReadImageExtent(e,op)) return false;
            Invalidate(op&255,1,false);
            return true;
        }
        if (vertex && op>>23==0x127) {
            // An S_BFE_U32 result belongs to the last descriptor class.
            // It may escape the waterfall only if all participating lanes
            // select the same descriptor. Limit the result to a scratch
            // word of this SRV, never the loop mask or table base.
            const UINT dst=head&127,base=group.descriptor,src=op&255;
            // When the extract source is independent of this segment's
            // SMEM descriptor, the result does not depend on the
            // selected descriptor class: every trip extracts the same
            // fields from the same source, so it may escape the
            // waterfall. Require source and result to lie outside the
            // descriptor window and this segment's write set, without
            // overwriting the input base pair or the broadcast scalar.
            const bool outside=group.selected && !group.read && group.key<256 &&
                dst<106 && src<106 && !group.writes[dst] && !group.writes[src] &&
                !group.inputs[dst] && dst!=group.scalar && src!=group.scalar && dst!=src &&
                !e.state.pendingScalar[dst] && !e.state.pendingScalar[src] &&
                (dst<base || dst-base>=8) && (src<base || src-base>=8) &&
                ((op>>8)&255)==255 && base<=98 && e.HeapImage(base);
            bool keyUniform=group.key<256 && UniformWord(e,256+group.key);
            if (!keyUniform && group.key<256 && group.key==lastPartitionKey &&
                localUniform[group.key]) {
                // Reused uniformity is valid only when the result is
                // consumed inside this segment. Exporting the final
                // class's scalar past the latch is rejected.
                const size_t scanStart=e.pc+(((op>>8)&255)==255 && e.waveSize==64 ? 1:0);
                for (size_t pc=scanStart;pc<group.edge;) {
                    UINT words[5]{};
                    const auto count=(std::min)(std::size(words),group.edge-pc);
                    std::memcpy(words,e.code.data()+pc*4,count*4);
                    const auto n=compute_detail::InstructionLength({words,count},0);
                    if (!n || n>count) break;
                    bool read=false;
                    compute_detail::ComputeSchedule::ScalarOperands({words,n},0,e.waveSize,
                        [](UINT,UINT){},[&](UINT reg){ if (reg==dst) read=true; });
                    if (read) { keyUniform=true; break; }
                    pc+=n;
                }
            }
            // Scratch results may also live outside the descriptor
            // window, provided they were not written this segment and
            // do not overwrite the broadcast scalar or an input base.
            const bool scratch=(dst-base<8 && group.writes[dst]) ||
                (dst==group.scalar && group.writes[dst]) ||
                (dst!=group.scalar && !group.writes[dst] && !group.inputs[dst] &&
                 !e.state.pendingScalar[dst]);
            if (!outside && (!group.selected || group.read || group.key>=256 || base>98 ||
                !scratch || group.inputs[dst] ||
                (op&255u)-base>=8 || ((op>>8)&255)!=255 ||
                !keyUniform || !e.HeapImage(base))) return false;
            if (!e.Instruction(op) || !e.valid || e.pc>group.edge) return false;
            for (const auto& shape:compute_detail::imageShapes)
                e.out.directTextureLoadMask|=1u<<shape.dim;
            Invalidate(dst,1,true);
            group.writes.set(dst);
            group.uniformExtent=dst;
            group.read=true;
            return true;
        }
        if ((op&0xfe01ff00)==0x7e000500) {
            const UINT dst=(op>>17)&255, key=op&255;
            if (group.key!=UINT_MAX || dst>=106 || e.state.pendingScalar[dst]) return false;
            if (group.writes[dst] && (dst!=group.samplerScalar || !group.CapturedOffset(e,dst)))
                return false;
            // Every member has exactly the representative's bits. The
            // comparison below must select on this same unmodified VGPR.
            const auto word=e.Read(256+key,0);
            if (!e.valid) return false;
            lastPartitionKey=partitionKey;
            partitionKey=key;
            group.key=key;
            group.scalar=dst;
            group.writes.set(dst);
            Invalidate(dst,1,true);
            e.state.s[dst]=e.pixelShader && e.state.aligned16[key] ?
                compute_detail::rdna::Aligned16 : compute_detail::rdna::Data;
            e.body+=e.S(dst)+"="+word+";\n";
            return true;
        }
        if (!vertex && !e.pixelShader && op>>25==62 && ((op>>17)&0xbf)==0x82) {
            if (group.selected || group.key!=((op>>9)&255) || group.scalar!=(op&511) ||
                e.state.pendingScalar[106] || e.state.pendingScalar[107] ||
                !e.Vector(op) || !e.valid) return false;
            Invalidate(106,2,true);
            masks[106]={};
            group.relative=true;
            if (const auto it=relativeKeyZeros.find(group.key);it!=relativeKeyZeros.end()) {
                group.m0.mask=it->second;
                // Only a verified shifted key outside a loop may index
                // a sparse file. No backedge can introduce new writers.
                group.m0.meshPartition=loops.empty();
            }
            return true;
        }
        if (op>>25==62 && ((op>>17)&255)==0xd2) {
            if (group.selected || group.key!=((op>>9)&255) || group.scalar!=(op&511) ||
                !e.Vector(op)) return false;
            if (group.samplerKey!=UINT_MAX && group.descriptor!=UINT_MAX)
                group.ResourceFirst();
            group.selected=true;
            // The equality compare leaves only lanes whose key VGPR
            // equals the broadcast scalar, so the key is uniform on
            // the selected lanes. Later writes invalidate this fact
            // through the ordinary Invalidate paths.
            if (group.key<256) localUniform.set(group.key);
            return e.valid;
        }
        if (family==0x3d) {
            const UINT kind=(op>>18)&255, dst=(op>>6)&127, base=(op&63)*2;
            UINT arg=0;
            if (!group.selected || group.read || (kind!=2 && kind!=3) || base>=106 ||
                e.state.pendingScalar[base] || e.state.pendingScalar[base+1] ||
                !compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
            const UINT width=1u<<kind, scalar=arg>>25;
            if (dst+width>106) return false;
            group.inputs.set(base).set(base+1);
            // Both SMEM reads may follow both key comparisons. Only
            // the first keyed load can then identify their roles. The
            // second load and image operands must agree with that choice.
            if (group.samplerKey!=UINT_MAX && group.sampler==UINT_MAX && group.descriptor==UINT_MAX &&
                ((scalar==group.scalar && e.state.s[base]==compute_detail::rdna::SamplerHeap) ||
                 (scalar==group.samplerScalar && e.state.s[base]==compute_detail::rdna::ResourceHeap)))
                group.ResourceFirst();
            const UINT samplerOffset=group.samplerKey==UINT_MAX ? group.scalar : group.samplerScalar;
            const bool keyedSampler=e.pixelShader && scalar==samplerOffset &&
                                    e.state.s[base]==compute_detail::rdna::SamplerHeap;
            if (keyedSampler) {
                // The offset register identity and the sampler-heap
                // base tag already pin this load's role; the offset
                // word need only be a defined numeric value.
                if (kind!=2 || group.sampler!=UINT_MAX ||
                    (e.state.s[scalar]!=compute_detail::rdna::Aligned16 &&
                     e.state.s[scalar]!=compute_detail::rdna::Data)) return false;
                group.sampler=dst;
            } else if (scalar==group.scalar) {
                if (e.state.s[base]!=compute_detail::rdna::ResourceHeap ||
                    group.descriptor!=UINT_MAX) return false;
                group.descriptor=dst;
            } else if (scalar!=125) return false;
            for (UINT i=dst;i<dst+width;++i) {
                // SMEM snapshots its offset at issue. After the unique
                // keyed load has consumed it, this load or a later fixed
                // sampler load may reuse the key SGPR exactly once. Never
                // overlap an earlier descriptor, even after a wait.
                if (e.state.pendingScalar[i]) return false;
                if (group.writes[i]) {
                    // AND_SAVEEXEC has consumed the comparison tree.
                    // Its scratch pairs can become image descriptors,
                    // but the saved EXEC and sampler tuple stay live.
                    if (group.match && group.match->tests[i&~1u]) continue;
                    if (keyedSampler && i==samplerOffset) continue;
                    // An early sampler load captured the outer offset.
                    // A following resource descriptor can occupy that
                    // word only while it still has the original key tag.
                    if (i==group.samplerScalar && i!=group.scalar && group.sampler!=UINT_MAX &&
                        e.state.s[i]==compute_detail::rdna::Aligned16) continue;
                    if (i!=group.scalar || group.descriptor==UINT_MAX || group.keyOverwritten)
                        return false;
                    group.keyOverwritten=true;
                }
                group.writes.set(i);
            }
            if (group.match) for (UINT i=dst;i<dst+width;i+=2) group.match->tests[i]=0;
            Invalidate(dst,width,true);
            return e.Instruction(op) && e.valid;
        }
        if (family==0x3c || family==0x38 || family==0x3a) {
            UINT arg=0;
            if (!group.selected || group.read || !compute_detail::ReadPod(e.code,e.pc*4,arg))
                return false;
            const bool image=family==0x3c;
            const UINT base=((arg>>16)&31)*4, dst=(arg>>8)&255;
            if (group.match) {
                if (!image || (op&0x1000) || ((arg>>21)&31)*4!=group.sampler ||
                    e.state.SamplerChoices(group.sampler)!=copied.words.at(group.match->first).slots)
                    return false;
            } else if (base!=group.descriptor || base>=106 ||
                       e.state.s[base]!=Emitter::HeapWord(base,0,image)) return false;
            if (group.samplerKey!=UINT_MAX &&
                (!image || group.sampler!=((arg>>21)&31)*4 || group.sampler>=106 ||
                 e.state.s[group.sampler]!=compute_detail::rdna::DynamicSampler)) return false;
            if (!image) {
                const UINT kind=family==0x38 ? (op>>18)&255 : (op>>16)&7;
                if ((kind>=4 && (kind<12 || kind>15)) || (arg>>24!=128 && arg>>24!=125)) return false;
            }
            // Selected lanes may form different descriptor classes.
            // Compute derivatives from the proven whole-quad inputs
            // before branching on EXEC or the per-lane descriptor type.
            if (image && e.pixelShader) {
                if ((op&0x1000) || !quadOperands || !e.Image(op,quadOperands) || !e.valid) return false;
            } else if (!e.Instruction(op) || !e.valid) return false;
            // A later guest trip must still be able to read its key.
            const auto& pending=e.state.pendingBuffer;
            if (pending[dst]!=1 || (group.key<256 && pending[group.key]==1) ||
                (group.samplerKey!=UINT_MAX && pending[group.samplerKey]==1)) return false;
            if (group.match) for (UINT i=0;i<4;++i)
                if (pending[group.match->first+i]==1) return false;
            InvalidatePublished(e.state,dst);
            group.read=true;
            return true;
        }
        if (Partition::Drains(e,op)) {
            const UINT dst=(op>>16)&127;
            // REMAINING = REMAINING & ~EXEC. Requiring the loop-carried
            // mask to start as this exact EXEC rules out dropped lanes.
            if (!group.read || dst>=106 || dst!=(op&255) || !e.IsPredicate(dst) ||
                masks[dst]!=exec || !e.Instruction(op)) return false;
            Invalidate(dst,e.waveSize==32 ? 1 : 2,true);
            masks[dst]={};
            group.drained=true;
            return e.valid;
        }
        return false;
    }

    // All graphics stages use the same explicit and implicit VALU
    // dependencies. The stage owns the domain of each uniform proof.
    template<class Word, class Predicate>
    static bool UniformAlu(const Emitter& e, UINT op, const Word& same, const Predicate& predicate)
    {
        const bool ext=op>>26==0x35;
        const UINT tag=op>>25;
        if (!ext && ((op>>31) || tag==62)) return false;
        const UINT kind=ext ? (op>>16)&1023 : tag==63 ? 384+((op>>9)&255) : 256+tag;
        UINT arg=op;
        if (ext && !compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
        const UINT a=arg&511, b=ext ? (arg>>9)&511 : 256+((op>>9)&255);
        if (!ext && a==249) {
            // A binary integer SDWA with a full DWORD destination only
            // selects fields within each lane. Resolve both register
            // banks before an aliased write. Vector's DecodeSdwa still
            // validates the selectors, modifiers and actual operands.
            if (!((kind>=0x11a && kind<=0x11e) || (kind>=0x125 && kind<=0x127)) ||
                !compute_detail::ReadPod(e.code,e.pc*4,arg) || ((arg>>8)&31)!=6) return false;
            const UINT left=(arg&255)+((arg&0x800000) ? 0u : 256u);
            const UINT right=arg>>31 ? b-256 : b;
            return same(left) && same(right);
        }
        // DPP can read a different lane.
        if ((!ext && (a==233 || a==234 || a==250)) || !same(a)) return false;
        if (kind==0x181 || (kind>=0x185 && kind<=0x188) || (kind>=0x191 && kind<=0x194) ||
            (kind>=0x1a0 && kind<=0x1a5) || kind==0x1a7 || kind==0x1aa || kind==0x1ab ||
            kind==0x1ae || kind==0x1b3 || (kind>=0x1b5 && kind<=0x1bb)) return true;
        if (!same(b)) return false;
        // MAD/FMA MK and AK carry a literal factor or addend after the
        // two register operands. Only the registers can vary by lane.
        if (kind==0x120 || kind==0x121 || kind==0x12c || kind==0x12d)
            return !ext && a!=255;
        if (kind==0x101) {
            const UINT pred=ext ? (arg>>18)&511 : 106;
            return e.IsPredicate(pred) && predicate(pred);
        }
        // Resolve all dependencies before ObserveWrites invalidates an
        // aliased source. MAC's implicit accumulator is a third input.
        if (kind==0x106 || kind==0x11f || kind==0x12b)
            return same(256+(ext ? op&255 : (op>>17)&255));
        if ((kind>=0x140 && kind<=0x148) || kind==0x14a || kind==0x14b ||
            (kind>=0x151 && kind<=0x159) || (kind>=0x344 && kind<=0x347) ||
            kind==0x36d || kind==0x36f || kind==0x371 || kind==0x372)
            return ext && same((arg>>18)&511);
        // BCNT adds a population count to its second input. MBCNT
        // also depends on the lane index and cannot use this proof.
        return kind==0x364 || (kind>=0x103 && kind<=0x105) || (kind>=0x107 && kind<=0x10c) ||
               (kind>=0x10f && kind<=0x11e) || (kind>=0x125 && kind<=0x127) ||
               (kind>=0x169 && kind<=0x16c);
    }

    bool UniformAlu(const Emitter& e, UINT op) const
    {
        return Selected() && UniformAlu(e,op,
            [&](UINT src){return UniformWord(e,src);},
            [&](UINT pred){return masks[pred].Scalar() || ActiveUniform(masks[pred]);});
    }

    // A pair may be borrowed across several nested guards. Record the
    // last guard whose entry already differs, considering both halves.
    // A later restore must preserve that earlier write in its owner.
    size_t PairEntryDepth(UINT reg) const
    {
        size_t depth=arms.size();
        while (depth && !arms[depth-1].scalarWrites[reg] &&
               !arms[depth-1].scalarWrites[reg+1]) --depth;
        return depth;
    }

    void RestorePair(UINT reg,size_t depth)
    {
        for (size_t i=depth;i<arms.size();++i)
            arms[i].scalarWrites.reset(reg).reset(reg+1);
    }

    // S_MOV_B64 can save a predicate around a loop that borrows its
    // SGPRs for scalar memory. Only the identical unbroken pair may
    // restore it. Invalidate kills either copied half on every write.
    void TrackPredicateCopy(const Emitter& e,UINT dst,UINT src)
    {
        if (arms.empty() || !loops.empty() || dst>=106 || src>=106 || dst==src ||
            !e.IsPredicate(src) || !e.IsPredicate(dst)) return;
        auto& arm=arms.back();
        const bool scalar=arm.branch==Branch::Scalar && !arm.forward && !arm.sharedRestore;
        if (!scalar && arm.branch!=Branch::Subset && arm.branch!=Branch::Exec) return;
        const bool alias=scalar || arm.scalarWrites[src] || arm.scalarWrites[src+1];
        const UINT origin=alias ? arm.entryWord[src] : src+1;
        if (!origin || !(origin&1) || origin>=106 ||
            arm.incoming.s[origin-1]!=compute_detail::rdna::Predicate ||
            arm.incoming.s[origin]!=compute_detail::rdna::Predicate ||
            (alias && (arm.entryWord[src+1]!=origin+1 ||
                       arm.entryDepth[src]!=arm.entryDepth[src+1]))) return;
        const auto depth=origin==src+1 ? PairEntryDepth(src) : arm.entryDepth[src];
        for (UINT i=0;i<2;++i) {
            arm.entryWord[dst+i]=uint8_t(origin+i);
            arm.entryDepth[dst+i]=uint8_t(depth);
        }
        if (origin==dst+1) RestorePair(dst,depth);
    }

    // Scalar moves in an EXECZ region can temporarily reuse a parent
    // register. Restore its reaching definition only when the exact
    // original word comes back. The regular SALU path emits both moves.
    void TrackScalarCopy(const Emitter& e, UINT dst, UINT src)
    {
        if (arms.empty() || src>=106 || dst>=106 || dst==src ||
            e.state.pendingScalar[src] || e.state.pendingScalar[dst]) return;
        auto& arm=arms.back();
        const bool scalar=arm.branch==Branch::Scalar && !arm.forward && !arm.sharedRestore &&
                          arms.size()>=2;
        // Never let a preheader alias certify a different loop trip.
        if (!loops.empty() && arms.size()<=loops.back().depth) return;
        using namespace compute_detail::rdna;
        const int tag=e.state.s[src];
        if (tag!=Data && tag!=Zero && tag!=Immediate && tag!=Aligned16) return;
        if (scalar || (arm.branch==Branch::Else && !arm.forward && !arm.sharedRestore && arms.size()>=2)) {
            const auto& parent=arms[arms.size()-2];
            if (parent.branch==Branch::Subset || parent.branch==Branch::Exec) {
                const bool capture=!parent.scalarWrites[src];
                const auto input=capture ? src : dst;
                if ((capture || (parent.entryWord[src]==dst+1 && parent.scalarWrites[dst])) &&
                    !parent.incoming.pendingScalar[input] && parent.incoming.s[input]==tag &&
                    (tag!=Immediate || parent.incoming.literals[input]==e.state.literals[src])) {
                    if (scalar) arm.restores.push_back({uint8_t(dst),uint8_t(src),false,capture});
                    else for (auto& copy:arm.restores)
                        if (copy.dst==dst && copy.src==src && copy.capture==capture) copy.both=true;
                }
            }
        }
        if (!scalar && arm.branch!=Branch::Subset && arm.branch!=Branch::Exec) return;
        const auto origin=scalar || arm.scalarWrites[src] ? arm.entryWord[src] : uint8_t(src+1);
        if (!origin || arm.incoming.s[origin-1]!=tag ||
            (tag==Immediate && arm.incoming.literals[origin-1]!=e.state.literals[src])) return;
        auto depth=arm.entryDepth[src];
        if (origin==src+1) {
            // A write is recorded in every enclosing EXEC guard. At
            // capture, remember the last guard whose entry differs.
            depth=static_cast<uint8_t>(arms.size());
            while (depth && !arms[depth-1].scalarWrites[src]) --depth;
        }
        arm.entryWord[dst]=origin;
        arm.entryDepth[dst]=depth;
        if (origin==dst+1) {
            // All paths through this arm now preserve the word. A
            // bypass retains that same identity up to the capture depth.
            for (size_t i=depth;i<arms.size();++i) arms[i].scalarWrites.reset(dst);
            // The scalar arm borrowed the prefix count, not EXEC itself.
            // Its exact entry word is now back on both paths. Never
            // resurrect a filtered or shifted domain from count alone.
            if (scalar && exec.kind==Kind::Unknown && arm.parent.kind==Kind::Prefix &&
                arm.parent.count==dst && arm.parent.shift==UINT_MAX &&
                arm.parent.filter==UINT_MAX) exec=arm.parent;
        }
    }

    bool ParkLane(Emitter& e, UINT op)
    {
        using namespace compute_detail::rdna;
        const bool write=(op>>16)==0xd761;
        const UINT arg=e.Next(), src=arg&511, sel=(arg>>9)&511, dst=op&255;
        if (!e.valid || (op&0xff00) || (arg>>18) || sel<128 || sel>=192 ||
            (write ? src>=106 : (src<256 || dst>=106)) || !loops.empty() ||
            (!Full() && arms.empty())) return false;
        const UINT reg=write ? src : dst, vg=write ? dst : src-256;
        const UINT key=vg*64+sel-128, pair=reg&~1u;
        if (e.state.pendingScalar[reg] || e.state.PendingVector(vg)) return false;
        if (write) {
            const bool predicate=e.IsPredicate(pair);
            const int tag=e.state.s[reg];
            const bool descriptor=tag>=0 && tag<HeapBuffer;
            if (!predicate && !descriptor && tag!=Data && tag!=Aligned16 &&
                tag!=Zero && tag!=Immediate) return false;
            if (predicate && e.state.pendingScalar[reg^1]) return false;
            // Distinct saves of a pair share an identity only while
            // neither SGPR was overwritten. Never synthesize a ballot.
            UINT id=predicate ? saving[pair] : 0;
            if (!id) {
                size_t depth=predicate ? PairEntryDepth(pair) : arms.size();
                if (!predicate && !descriptor && !arms.empty()) {
                    // A parked numeric word may restore this guard's
                    // unmodified input. A save after a clobber, even a
                    // same-tag clobber, never certifies the old value.
                    // A scalar sibling that bypasses the entire borrow
                    // keeps the input. Writes in either sibling have
                    // already marked the nearest enclosing EXEC guard.
                    size_t owner=arms.size()-1;
                    while (owner && (arms[owner].branch==Branch::Scalar ||
                           arms[owner].branch==Branch::Else) && arms[owner].parent==exec &&
                           !arms[owner].forward && !arms[owner].sharedRestore &&
                           !arms[owner].displaced && !arms[owner].tail) --owner;
                    const auto& arm=arms[owner];
                    if ((arm.branch==Branch::Exec || arm.branch==Branch::Subset) &&
                        !arm.scalarWrites[reg] && !arm.incoming.pendingScalar[reg] &&
                        arm.incoming.s[reg]==tag &&
                        (tag!=Immediate || arm.incoming.literals[reg]==e.state.literals[reg]))
                        depth=owner;
                }
                parked.push_back({predicate ? pair : reg,exec,arms.size(),tag,masks[pair],depth});
                id=static_cast<UINT>(parked.size());
                if (predicate) saving[pair]=id;
                if (!descriptor) {
                    const auto name="parked"+std::to_string(id);
                    e.body+=(predicate ? "bool " : "uint ")+name+"="+
                            (predicate ? e.Mask(pair) : e.S(reg))+";\n";
                }
            }
            // A prefix saved before the lane write no longer proves
            // an ordinary numeric value in every lane of this VGPR.
            for (auto& def:definitions) def.words.reset(vg);
            e.state.EditSpills()[key]=HeapBuffer+int(id*2+(reg&1));
            e.DefineVector(vg,false,true);
            return true;
        }
        if (!e.state.spills) return false;
        const auto it=e.state.spills->find(key);
        if (it==e.state.spills->end() || it->second<HeapBuffer+2) return false;
        const UINT id=UINT(it->second-HeapBuffer)/2;
        const auto& value=parked[id-1];
        // A conditional save can be observed only in its own arm.
        // A forwarded basic block may have closed the HLSL scope.
        if (value.depth!=arms.size() || value.domain!=exec ||
            (!arms.empty() && arms.back().forward)) return false;
        masks[pair]={};
        e.state.s[reg]=Unknown;
        e.state.wholeMask[pair]=0;
        const auto name="parked"+std::to_string(id);
        if (value.tag==Predicate) {
            if ((UINT(it->second-HeapBuffer)&1)!=(reg&1)) return false;
            restoring[reg]=id;
            if (!restoring[reg^1]) return true;
            if (restoring[reg^1]!=id || e.state.pendingScalar[reg^1]) return false;
            restoring[pair]=restoring[pair+1]=0;
            e.DefinePredicate(pair);
            e.body+=e.Mask(pair)+"="+name+";\n";
            // A prefix also depends on the old count SGPR. Its
            // provenance cannot follow an arbitrary spill interval.
            if (value.predicate.count==UINT_MAX && value.predicate.filter==UINT_MAX)
                masks[pair]=value.predicate;
            if (value.source==pair) RestorePair(pair,value.entryDepth);
        } else if (value.tag>=0) {
            e.state.s[reg]=value.tag;
            e.state.descriptorDefined[reg]=e.pc;
        } else {
            e.state.s[reg]=Data;
            e.body+=e.S(reg)+"="+name+";\n";
            if (value.source==reg && value.entryDepth<arms.size())
                arms[value.entryDepth].scalarWrites.reset(reg);
        }
        return true;
    }

    bool Instruction(Emitter& e, UINT op, bool& handled)
    {
        const UINT head=op>>16, tag=op>>23, family=op>>26;
        const UINT dst=head&127, a=op&255, b=(op>>8)&255;
        handled=true;
        if (partition) return PartitionInstruction(e,op);
        if (!loops.empty() && !arms.empty() && arms.back().branch==Branch::Predicated &&
            tag==0x115 && b==126) return RetireLanes(e,op);
        if (!loops.empty() && loops.back().advance && loops.back().advance->closing) {
            auto& loop=loops.back();
            auto& block=*loop.advance;
            if (head==0xbf80 && e.pc<loop.edge) return e.Instruction(op);
            // RetireLanes already checked the entry definition at the
            // first subtraction. No intervening write may have replaced
            // either word before this final subtraction.
            if (e.pc!=loop.edge || tag!=0x115 || dst!=block.remaining || a!=dst || b!=126 ||
                (loop.retired ? loop.retired->overwritten :
                 (loop.scalarWrites[dst] || loop.scalarWrites[dst+1])) ||
                !e.Instruction(op)) return false;
            Invalidate(dst,2,true);
            block.closing=false;
            block.drained=true;
            return e.valid;
        }
        if (narrowing && head!=0xbf88) return false;
        if (alternate && !narrowing) {
            conditional={};
            if ((op&0xffffff00)!=0x8afe7e00 || !e.IsPredicate(a) ||
                !e.Instruction(op)) return false;
            // Begin verified both the saved mask and its identity at
            // the split. The complement reads the pre-arm VGPR, never
            // a uniform value first produced inside the selected arm.
            if (alternate->parent.kind==Kind::Prefix || alternate->parent.kind==Kind::Subset)
                localUniform=(alternate->uniformAtSplit | alternate->inactiveUniform) &
                             e.state.v & alternate->incoming.v;
            else localUniform.reset();
            alternate->inactiveUniform.reset();
            narrowing=alternate->parent;
            exec={Kind::Subset,UINT_MAX,UINT_MAX,UINT_MAX,e.pc};
            return true;
        }
        if (restore) {
            // A join with any enclosing bypass already discarded this
            // proof. Only the retired loop's own restore preserves it.
            if (!conditional.onRestore) conditional={};
            conditional.onRestore=false;
            if ((op&0xffffff00)!=0xbefe0400 || !e.IsPredicate(a) ||
                masks[a]!=*restore || !e.Instruction(op)) return false;
            exec=*restore;
            e.masked=!Full();
            e.state.nonemptyExec=Full();
            restore.reset();
            return true;
        }
        if (vertex) {
            // Neither an IA fetch nor a host export can be missing on a
            // path reaching the vertex shader's return.
            if ((family==0x3e || op==0xbe842104 || op==0xbf810000) &&
                (Open() || !Full() || e.masked)) return false;
            if (head==0xbf90 || head==0xbf8a) return false;
        }
        // WAKEUP (BF83) occupies the gap between branch opcodes.
        if (compute_detail::FallthroughSopp(op)) return e.Instruction(op);
        if (head>=0xbf82 && head<=0xbf89) return Jump(e,op);
        // Loop replay is local to registers and read-only resources.
        // Exports, allocation, LDS and rendezvous are owned by the
        // mesh stage and must remain outside a repeating region.
        if (!loops.empty() && (head==0xbf90 || head==0xbf8a || family==0x36 ||
            family==0x3e || op==0xbe842104 || op==0xbf810000 || op==0xbf9f0000))
            return false;
        if (op==0xbf8a0000) {
            if (e.hasStore || deferredBarrier) return false;
            if (Full() && arms.empty()) e.body+="GroupMemoryBarrierWithGroupSync();\n";
            else if (NullPath()) deferredBarrier=true;
            else return false;
            return true;
        }
        if (deferredBarrier && family>=0x36 && family!=0x3e) return false;
        if (op==0xbf810000 && Open()) return false;
        // Scalar comparisons have identical SCC semantics on both
        // wave widths and can supply the latch without a lane ballot.
        if ((head>=0xbf00 && head<=0xbf0b) || head==0xbf12 || head==0xbf13 ||
            (tag>=0x163 && tag<=0x16e))
            return (Full() || !arms.empty()) && e.Instruction(op) && !e.reduces;
        if (family==0x38 || family==0x3a) return BufferInstruction(e,op);
        if (e.waveSize!=64) { handled=false; return true; }
        if (family==0x3c) return ImageInstruction(e,op);
        // Scalar and descriptor writes made by a subset are local to
        // this guard. Join kills them before other lanes can read them.
        if (exec.kind==Kind::Subset && (family==0x3e || head==0xbf90)) return false;
        if ((head==0xbf90 || family==0x3e) && !arms.empty() &&
            (arms.back().branch==Branch::Scalar || arms.back().branch==Branch::Else)) return false;
        const bool uniformResult=UniformAlu(e,op);
        const auto previousVote=conditional.vote;
        compute_detail::rdna::RelativeIndex index;
        if (vertex && dst<106 && loops.empty()) {
            if ((op&0xff80ff00u)==0xbe800300u && a<106) index=relativeIndices[a];
            else if (tag==0x11e && b>=128 && b<=192) {
                if (a<106) index=relativeIndices[a];
                const UINT shift=b&31u;
                index.mask=(index.mask<<shift)|((1u<<shift)-1u);
                index.bits<<=shift;
            } else if (tag==0x10e || tag==0x110 || tag==0x112) {
                const UINT reg=a<106 ? a : b, imm=a<106 ? b : a;
                if (reg<106 && ((imm>=128 && imm<=208) || imm==255)) {
                    UINT bits=imm<=192 ? imm-128 : 192u-imm;
                    if (imm==255 && !compute_detail::ReadPod(e.code,e.pc*4,bits)) return false;
                    index=relativeIndices[reg];
                    if (tag==0x10e) {
                        index.mask|=~bits;
                        index.bits&=bits;
                    } else if (tag==0x110) {
                        index.mask|=bits;
                        index.bits|=bits;
                    } else index.bits^=bits&index.mask;
                }
            }
        }
        if (vertex && Full() && !e.masked && head==0xcc20) {
            // V_FMA_MIX_F32 writes a whole word. OP_SEL and OP_SEL_HI
            // select fields within each source, never another lane. The
            // MIXLO/HI variants retain half the old destination instead.
            UINT arg=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
            const bool same=UniformWord(e,arg&511) && UniformWord(e,(arg>>9)&511) &&
                            UniformWord(e,(arg>>18)&511);
            if (!ObserveWrites(e,op) || !e.Vector(op) || !e.valid) return false;
            if (same) e.state.uniform.set(op&255);
            return true;
        }
        // Read the offset source before invalidating an aliased shift.
        const bool scaled=vertex && tag==0x11e && a<106 && b>=128 && b<=192 &&
                          dst<106 && uniformHeapWords[a];
        if (!ObserveWrites(e,op)) return false;
        if (scaled) uniformHeapWords.set(dst);
        if (index.mask) relativeIndices[dst]=index;
        if (!vertex && !arms.empty() && loops.empty() && (op&0xfe01fe00u)==0x7e000200u &&
            (op&511)>128 && (op&511)<=208) {
            auto& arm=arms.back();
            if (arm.inverse || arm.branch==Branch::Complement || arm.branch==Branch::Else)
                arm.nonzero.set((op>>17)&255);
        }
        if (!vertex && !partitions.empty() && loops.empty() && op>>25==0x1a) {
            // V_LSHLREV_B32 uses the low five bits of SRC0. For SDWA
            // require a scalar DWORD shift and a full DWORD result.
            // Vector validates both fields and the actual operands.
            UINT src=op&511, shift=0, arg=0;
            if (src==249 && compute_detail::ReadPod(e.code,e.pc*4,arg) &&
                (arg&0x00ffff00u)==0x00860600u) src=arg&255;
            if (src!=255 && e.state.Constant(src,0,shift) && (shift&31u))
                relativeKeyZeros[(op>>17)&255]=(1u<<(shift&31u))-1u;
        }
        // lane < (count << shift) implies (lane >> shift) < count,
        // even if the left shift wrapped. A later regular prefix can
        // therefore consume every word defined by this wider producer.
        // Both operands still name the versions used by the comparison.
        if (!vertex && Full() && !Open() && tag==0x11e && dst<106 && a<106 && b<106) {
            for (auto& def:definitions) if (def.count==a && def.shift==b) {
                def.count=dst;
                def.shift=UINT_MAX;
            }
            if (dst!=a && dst!=b && std::any_of(masks.begin(),masks.end(),[&](const Scope& mask) {
                    return mask.kind==Kind::Prefix && mask.count==a && mask.shift==b;
                })) scaledCounts.push_back({a,b,dst});
        }
        if (head==0xd761 || head==0xd760) return ParkLane(e,op);
        if ((op&0xfe01ff00)==0x7e000200 && a<106 &&
            e.state.s[a]>=compute_detail::rdna::HeapSampler &&
            e.state.s[a]<compute_detail::rdna::RootWord) {
            const UINT reg=(op>>17)&255;
            if (e.state.pendingScalar[a] || e.state.PendingVector(reg) ||
                e.state.HasSpill(reg) || (!Full() && !Selected())) return false;
            const UINT word=UINT(e.state.s[a]-compute_detail::rdna::HeapSampler);
            // Snapshot the actual heap slot, including under a divergent
            // mask. Its identity survives SGPR reuse but cannot be read
            // as a numeric VGPR or resurrected by a later prefix.
            e.Put(reg,e.Bits(word/4));
            e.state.v.reset(reg);
            for (auto& def:definitions) def.words.reset(reg);
            auto& copy=copied.words[reg];
            copy.field=word%4;
            copy.slots.set(word/4);
            return e.valid;
        }
        if ((op&0xff80ff00)==0xbe800300) TrackScalarCopy(e,dst,a);
        if (uniformResult) localUniform.set(family==0x35 ? op&255 : (op>>17)&255);
        // A VS has no group lane input. Never interpret raw SGPR pairs
        // as per-lane masks, or convert a predicate to ballot DWORDs.
        const auto predicate=[&](UINT src) {
            return src==126 || src==128 || src==193 || e.IsPredicate(src);
        };
        if ((op&0xff80ff00)==0xbe800400 || (op&0xff80ff00)==0xbe802400) {
            const bool save=b==0x24;
            if (save || dst==126) conditional={};
            const auto src=Source(e,a);
            if (dst<106 && (e.state.pendingScalar[dst] || e.state.pendingScalar[dst+1])) return false;
            if (vertex && !predicate(a) && (save || !e.RootWordAt(a,0))) return false;
            if (save && (vertex || (!arms.empty() && (exec.kind==Kind::Prefix ||
                         exec.kind==Kind::Subset) && Filter()==UINT_MAX))) {
                // AND_SAVEEXEC is another intersection. Its old EXEC
                // destination is the identity a later restore must name.
                if (!e.IsPredicate(a) || !e.Instruction(op)) return false;
                masks[dst]=exec;
                narrowing=exec;
                exec={Kind::Subset,UINT_MAX,UINT_MAX,UINT_MAX,e.pc};
                return true;
            }
            if (save || dst==126) {
                if (!arms.empty() || (save && !Full()) ||
                    (save ? src.kind!=Kind::Prefix && src.kind!=Kind::First :
                            src.kind!=Kind::All)) return false;
                if (!e.Instruction(op)) return false;
                if (save) masks[dst]=exec;
                if (save && src.kind==Kind::First) {
                    UINT next=0;
                    if (!compute_detail::ReadPod(e.code,e.pc*4,next)) return false;
                    if (next>>16!=0xbf88) narrowing=exec;
                }
                exec=src;
                e.masked=!Full();
                e.state.nonemptyExec=Full();
                return true;
            }
            if (dst>106 || !e.Instruction(op)) return false;
            masks[dst]=src;
            TrackPredicateCopy(e,dst,a);
            return true;
        }
        if (!Full() && arms.empty() && head!=0xbf8c && head!=0xbf80 && op!=0xbf810000 &&
            op!=0xbf9f0000) return false;
        if (tag==0x10b || tag==0x10f || tag==0x111 || tag==0x113 || tag==0x115) {
            if (vertex && (!predicate(a) || !predicate(b))) return false;
            if (dst>106 || e.state.pendingScalar[dst] || e.state.pendingScalar[dst+1] ||
                (tag==0x10b && !e.state.uniformScc)) return false;
            const auto x=Source(e,a), y=Source(e,b);
            Scope result;
            if (x.Scalar() && y.Scalar()) result={Kind::Uniform};
            if (Selected()) {
                const auto same=[&](const Scope& s) {
                    return s.Scalar() || ActiveUniform(s,true);
                };
                const bool select=tag==0x10b && ((a==126 && b==128) || (b==126 && a==128));
                const bool intersect=tag==0x10f && ((a==126 && same(y)) || (b==126 && same(x)));
                const bool exclude=tag==0x115 && a==126 && same(y);
                if (select || intersect || exclude)
                    result={Kind::ActiveMask,UINT_MAX,UINT_MAX,UINT_MAX,exec.definition};
                // EXEC & ~P is confined too. P & ~EXEC is not.
                else if (!vertex && dst==106 && ((tag==0x10f && (a==126 || b==126)) ||
                         (tag==0x115 && a==126)))
                    result={Kind::Confined,UINT_MAX,UINT_MAX,UINT_MAX,exec.definition};
                // Combining uniform values from different ancestor
                // masks preserves agreement on the current lanes only.
                // Bits outside EXEC may remain set, so require an actual
                // EXEC intersection before admitting a VCC branch.
                else if (!result.Scalar() && tag!=0x10b && same(x) && same(y))
                    result={Kind::LocalFlag,UINT_MAX,UINT_MAX,UINT_MAX,exec.definition};
            }
            if (tag==0x10f && Full() && x.kind==Kind::Prefix && y.Scalar() && b<106)
                result={Kind::Prefix,x.lane,x.count,b,e.pc,x.shift};
            if (tag==0x10f && Full() && x.kind==Kind::First && y.Scalar() && b<106)
                result={Kind::Prefix,x.lane,129,b,e.pc}; // lane == 0 iff lane < inline 1
            if (tag==0x115 && a==126 && exec.kind==Kind::First && b<106 && y.Scalar())
                result={Kind::ValidFirst,exec.lane,UINT_MAX,b};
            if (!e.Instruction(op)) return false;
            masks[dst]=result;
            // The intersection remains an ordinary in-loop VCC write.
            // Record its original SGPR only within this basic block.
            if (result.kind==Kind::Confined && loops.size()==1) {
                auto& loop=loops.front();
                const UINT src=a==126 ? b : a;
                if (src<106 && e.IsPredicate(src) && loop.domain==exec && loop.depth==arms.size() &&
                    loop.incoming.s[src]==compute_detail::rdna::Predicate &&
                    loop.incoming.s[src+1]==compute_detail::rdna::Predicate &&
                    !loop.incoming.pendingScalar[src] && !loop.incoming.pendingScalar[src+1])
                    loop.candidate=LoopVote{loop.header,src,tag==0x115};
            }
            // Intersecting VCC with EXEC preserves its value on active
            // lanes. EXEC & ~VCC inverts the two implications there.
            if (dst==106 && a==126 && b==106 && (tag==0x10f || tag==0x115)) {
                conditional.vote=previousVote;
                if (tag==0x115) std::swap(conditional.vote[0],conditional.vote[1]);
            }
            return true;
        }
        if (tag==0x17d && (b==0x0f || b==0x13 || b==0x15 || b==0x17)) {
            if (dst>=106 || e.state.pendingScalar[dst] || (a&~1u)==126 ||
                e.IsPredicate(a&~1u)) return false;
            return e.Instruction(op) && !e.ballots;
        }
        if (!vertex && tag==0x17d && (b==0x1b || b==0x1d) && dst<106) {
            // BITSET reads its old destination and preserves SCC. Only
            // ordinary numeric words belong here, never a saved wave
            // mask or a descriptor (root strides use their own path).
            using namespace compute_detail::rdna;
            const auto word=e.state.s[dst];
            if (word==Data || word==Zero || word==Immediate)
                return e.Instruction(op) && e.valid;
        }
        if (vertex && (tag==0x11f || tag==0x121 || tag==0x123)) {
            // Numeric pair shifts use the common decoder's alias-safe
            // two-word operation and SCC. No ballot is a numeric input.
            if (dst>=105 || a>=105 || ((dst|a)&1) || e.IsPredicate(a) ||
                (b<106 ? e.IsPredicate(b&~1u) : b!=124 && b<128)) return false;
            masks[dst]={};
            return e.Instruction(op) && e.valid && !e.ballots;
        }
        if (tag==0x112 || tag==0x114 || tag==0x122) {
            // Numeric XOR, ANDN2 and ASHR read individual scalar words.
            // An EXEC/VCC half or saved ballot would require materializing
            // the guest wave. Preserve the separate mask lowering above.
            const auto numeric=[&](UINT reg) {
                if (reg<106) return !e.state.pendingScalar[reg] &&
                                    !e.IsPredicate(reg&~1u);
                return reg==124 || reg>=128;
            };
            if (dst>=106 || e.state.pendingScalar[dst] || !numeric(a) || !numeric(b))
                return false;
            return e.Instruction(op) && e.valid;
        }
        if (vertex && ((op&0xffffff00)==0xbefd0300 || (op&0xff80ff00)==0xbe800b00)) {
            if (dst<106 && e.state.pendingScalar[dst]) return false;
            return e.Instruction(op) && !e.reduces;
        }
        if (tag==0x10a || (tag==0x127 && (vertex || (op&0xff80ffff)!=0x9380ff03)) || tag==0x128) {
            if (tag==0x10a && !e.state.uniformScc) return false;
            return e.Instruction(op) && !e.reduces;
        }
        if ((op&0xfe01ff00)==0x7e000500 && Selected() && (e.state.uniform[a] || localUniform[a])) {
            // Each executing invocation holds the same word as the first
            // active guest lane. The value remains local to this guard.
            const UINT scalar=(op>>17)&255;
            if (scalar>=106 || e.state.pendingScalar[scalar]) return false;
            const auto word=e.Read(256+a,0);
            if (!e.valid) return false;
            e.state.s[scalar]=compute_detail::rdna::Data;
            e.body+=e.S(scalar)+"="+word+";\n";
            return true;
        }
        if ((op&0xfe01ff00)==0x7e000500 && Full() && e.state.uniform[a]) {
            const UINT scalar=(op>>17)&255;
            return scalar<106 && !e.state.pendingScalar[scalar] && e.Vector(op) && e.valid;
        }
        const bool ext=family==0x35;
        if (vertex && op>>25==1 && !e.IsPredicate(106)) return false;
        if (vertex && head==0xd501) {
            UINT arg=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,arg) || !e.IsPredicate((arg>>18)&511))
                return false;
        }
        if (ext || op>>25==62) {
            const UINT kind=ext ? head&1023 : (op>>17)&255;
            if (kind<256) {
                UINT pred=ext ? op&255 : 106;
                const bool sdwa=!ext && (op&511)==249;
                UINT arg=op;
                if ((ext || sdwa) && !compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
                if (sdwa && (arg&0x8000)) pred=(arg>>8)&127;
                // A subword selector can change either register bank.
                // Let Vector validate the extension and apply selectors.
                // No plain lane or whole-word proof survives a selector.
                Scope scope=(sdwa || (kind&16)) ? Scope{} : CompareScope(e,kind,arg,ext);
                // CMP into a saved predicate and CMPX directly into EXEC
                // have the same unsigned prefix. The former still needs a
                // validated EXEC intersection before it guards any work.
                if (!vertex && Full() && !Open() && (kind==0xc4 || kind==0xd4) &&
                    shiftedLane<256 && laneShift<106 && (arg&511)<106 &&
                    (kind==0xd4 || (pred!=(laneShift&~1u) && pred!=(arg&510))))
                    scope={Kind::Prefix,shiftedLane,arg&511,UINT_MAX,e.pc,laneShift};
                if (!vertex && Full() && laneCompare) {
                    const UINT lane=(arg>>9)&255, count=arg&511;
                    if ((kind==0xd2 || kind==0xc2) && count==128)
                        scope={Kind::First,lane};
                    if ((kind==0xd4 || kind==0xc4) &&
                        (count<106 || (count>=129 && count<=192)))
                        scope={Kind::Prefix,lane,count,UINT_MAX,e.pc};
                }
                // The lane may be the left operand of an unsigned LT.
                // MeshExports proves that the right-hand VGPR still
                // holds this exact scalar count at the comparison.
                if (!sdwa && !ext && !vertex && Full() && firstLaneCompare &&
                    vectorPrefix<106 && (arg&511)>=256 && (kind==0xd1 || kind==0xc1))
                    scope={Kind::Prefix,(arg&511)-256,vectorPrefix,UINT_MAX,e.pc};
                if (kind&16) {
                    // CMPX is a per-lane intersection, not a scalar
                    // branch. Recover only VGPRs, and only after saving
                    // the inactive edge when the new guard opens.
                    conditional.vote={};
                    if (!sdwa && (!ext || (!(op&0xff00) && !(arg>>18))))
                        conditional.Compare(e.state,kind&~16u,arg&511,
                                            ext ? (arg>>9)&511 : 256+((arg>>9)&255));
                    const auto selected=conditional.vote[1].vectors;
                    const auto inactive=conditional.vote[0].vectors;
                    conditional={};
                    if (vertex || !arms.empty() || scope.kind==Kind::Unknown) {
                        if (!Full() && ((exec.kind!=Kind::Prefix && exec.kind!=Kind::Subset) ||
                            Filter()!=UINT_MAX)) return false;
                        narrowing=exec;
                        conditional.selected.vectors=selected;
                        conditional.inactive.vectors=inactive;
                        scope={Kind::Subset,UINT_MAX,UINT_MAX,UINT_MAX,e.pc};
                        if (!sdwa && !ext && !vertex && Full() && arms.empty() && loops.empty() &&
                            varyingBound && vectorPrefix<106 && (arg&511)>=256 && kind==0xd1) {
                            scope.lane=(arg&511)-256;
                            scope.count=vectorPrefix;
                        }
                    }
                    if (scope.kind==Kind::Unknown || !e.Vector(op)) return false;
                    exec=scope;
                } else {
                    if (pred>106 || e.state.pendingScalar[pred] || e.state.pendingScalar[pred+1] ||
                        !e.Vector(op)) return false;
                    Invalidate(pred,2,true);
                    masks[pred]=scope;
                    if (pred==106 && !sdwa && (scope.Scalar() || ActiveUniform(scope)))
                        conditional.Compare(e.state,kind,arg&511,ext ? (arg>>9)&511 : 256+((arg>>9)&255));
                }
                return e.valid;
            }
        }
        if (Full() && (head==0xd501 || (vertex && op>>25==1))) {
            // Both VOP2 (implicit VCC) and VOP3 must prove the two
            // numeric inputs and the selector before an aliased write.
            // A later READFIRSTLANE may only use a whole-wave result.
            const bool uniform=UniformAlu(e,op,
                [&](UINT src){return UniformWord(e,src);},
                [&](UINT pred){return Source(e,pred).Scalar();});
            if (!e.Vector(op)) return false;
            e.state.uniform.set(ext ? op&255 : (op>>17)&255,uniform);
            return true;
        }
        handled=false;
        return true;
    }
};

} // namespace pc_compat::native_shader
