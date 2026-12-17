#include "native_graphics_bindings.h"
#include "native_compile_cache.h"
#include "native_amplification.h"
#include "native_graphics_mesh.h"
#include "native_graphics_payload.h"
#include "native_graphics_flow.h"
#include "native_graphics_wave.h"
#include "native_graphics_reduction.h"

#include <algorithm>
#include <array>
#include <bit>
#include <string_view>

namespace pc_compat::native_shader {

// A cold scalar arm or a branch island may follow the hot ENDPGM.
// Decode instruction boundaries before following either. Keep the
// original guest PC of every moved GETPC, including copies in a loop.
bool GraphicsWaveFlow::OrderVertexBlocks(Emitter& e,std::vector<UINT>& words,size_t firstEnd)
{
    const size_t budget=words.size()*3;
    for (UINT pass=0;pass<24;++pass) {
        PixelRegion::Edges edges;
        std::vector<bool> boundary(words.size());
        size_t furthest=0;
        for (size_t i=0;i<words.size();) {
            const auto n=compute_detail::InstructionLength(words,i);
            if (!n || n>words.size()-i) return false;
            boundary[i]=true;
            const UINT op=words[i],head=op>>16;
            if (op==0xbf810000) {
                if (i>=firstEnd && furthest<=i) break;
            }
            if (head==0xbf82 || (head>=0xbf84 && head<=0xbf89)) {
                const auto to=int64_t(i+n)+static_cast<int16_t>(op);
                if (to<0 || size_t(to)>=words.size()) return false;
                edges.emplace(i,size_t(to));
                furthest=(std::max)(furthest,size_t(to));
            }
            i+=n;
        }
        for (const auto& [from,to]:edges) if (!boundary[to]) return false;
        if (furthest<=firstEnd) {
            // A negative S_BRANCH can reach a shared straight-line
            // successor, not a loop. Copy it at the second edge only
            // when its sole exit jumps over that edge to the join.
            // Decode the copy normally with the second incoming state.
            bool copiedTail=false;
            for (const auto& [back,start]:edges) {
                if (start>=back || words[back]>>16!=0xbf82) continue;
                const auto edge=edges.lower_bound(start);
                if (edge==edges.end() || edge->first>=back || edge->first==start ||
                    words[edge->first]>>16!=0xbf82) continue;
                const auto [jump,join]=*edge;
                const auto count=jump-start;
                if (join<=back || join>firstEnd || words.size()+count>budget ||
                    !std::all_of(words.begin()+back+1,words.begin()+join,
                                 [](UINT op){return op==0xbf800000;})) continue;
                const auto move=[&](size_t pc){return pc<join ? pc : pc-(join-back)+count;};
                for (const auto& [from,to]:edges) if (from!=back) {
                    // No outside predecessor may enter the elided
                    // scheduling gap, or branch into a copied literal.
                    if (to>back && to<join) return false;
                    const auto delta=int64_t(move(to))-int64_t(move(from))-1;
                    if (delta<-32768 || delta>32767) return false;
                    words[from]=(words[from]&0xffff0000u)|static_cast<uint16_t>(delta);
                }
                const PixelRegion::Schedule::GraphicsCopy range[]{ {start,jump,0} };
                e.schedule.RelocateGraphics(back,join,count,range);
                std::vector<UINT> tail(words.begin()+start,words.begin()+jump);
                words.erase(words.begin()+back,words.begin()+join);
                words.insert(words.begin()+back,tail.begin(),tail.end());
                firstEnd=move(firstEnd);
                copiedTail=true;
                break;
            }
            if (copiedTail) continue;
            return true;
        }
        const auto previous=words.size();
        if (PixelRegion::FoldColdArm(words,edges,boundary,firstEnd,e.schedule)) {
            // The shared scalar transform inserts the cold payload
            // and its optional edge before the original first exit.
            firstEnd=0;
            while (firstEnd<words.size() && words[firstEnd]!=0xbf810000) {
                const auto n=compute_detail::InstructionLength(words,firstEnd);
                if (!n || n>words.size()-firstEnd) return false;
                firstEnd+=n;
            }
            if (firstEnd==words.size() || words.size()>previous) return false;
            continue;
        }
        // A selected EXEC arm may be laid out after its complement.
        // Rotate complete basic blocks when both ends have explicit
        // jumps. The intervening branch island must have no effects.
        bool changed=false;
        for (const auto& [last,island]:edges) {
            if (last>=firstEnd || island<=firstEnd || words[last]>>16!=0xbf82 ||
                words[island]>>16!=0xbf82) continue;
            const auto first=edges.at(island);
            if (!first || first>=last || (words[first]>>8)!=0x8afe7e) continue;
            const auto before=edges.lower_bound(first);
            if (before==edges.begin()) continue;
            const auto [jump,second]=*std::prev(before);
            if (!jump || !boundary[jump-1] || words[jump-1]>>16!=0xbf88 ||
                edges.at(jump-1)!=first || words[jump]>>16!=0xbf82 ||
                second<=first || second>last || !boundary[second-1] ||
                words[second-1]>>16!=0xbf82 || edges.at(second-1)!=last+1) continue;
            const auto move=[&](size_t pc) {
                if (pc<first || pc>last) return pc;
                return pc<second ? pc+(last+1-second) : first+(pc-second);
            };
            for (const auto& [from,to]:edges) {
                const size_t target=from==last ? first : to;
                const auto delta=int64_t(move(target))-int64_t(move(from))-1;
                if (delta<-32768 || delta>32767) return false;
                words[from]=(words[from]&0xffff0000u)|static_cast<uint16_t>(delta);
            }
            const PixelRegion::Schedule::GraphicsCopy copies[]{
                {second,last+1,0},{first,second,last+1-second}};
            e.schedule.RelocateGraphics(first,last+1,last+1-first,copies);
            std::rotate(words.begin()+first,words.begin()+second,words.begin()+last+1);
            changed=true;
            break;
        }
        if (!changed) return false;
    }
    return false;
}

namespace {

using compute_detail::ReadPod;
using compute_detail::rdna::Emitter;
using std::to_string;

// A patch slot describes an export instruction in code. A logical RTV
// number instead belongs to CB_SHADER_MASK and the output signature.
struct PixelExports {
    UINT slots=0, targets=0, depthKind=0;
    std::array<UINT,8> widths{}, masks{}, types{};
    bool depth=false, coverageOnly=false, storeOnly=false, nullExport=false;
    bool writesUav=false, earlyDepth=false;

    bool Prepare(Program& program, Bytes container)
    {
        const auto io=program.io;
        UINT mask=0, words=0, db=0;
        if (!ReadPod(io,0x13c,mask) || !ReadPod(io,0x138,db) ||
            !ReadPod(io,0x148,words) || words>10) return false;
        if (db&1) depthKind=65;
        // With no color/depth outputs a kill-only PS can still affect
        // coverage. Outside the 0x1630 control set the only permitted
        // bit is KILL_ENABLE, which must be set.
        coverageOnly=!mask && (db&~0x1630u)==0x40u;
        // UAV-only programs may also set execution controls for
        // hierarchical failure and depth testing. EXP_NULL carries
        // no value and cannot replace a depth, stencil or mask export.
        storeOnly=!mask && !(db&~0x1670u);
        // DB_SHADER_CONTROL.DEPTH_BEFORE_SHADER, as in LARP early_depth.
        // Late testing would let rejected fragments modify the UAV.
        earlyDepth=(db&0x1000u) && !(db&0x107u);
        std::array<UINT,8> starts{};
        for (UINT i=0;i<8;++i) {
            masks[i]=(mask>>(4*i))&15;
            types[i]=3; // A raw, untyped export uses the float output ABI.
            if (masks[i]) targets |= 1u<<i;
            const size_t entry=0x14c+404*i;
            auto& start=starts[i];
            if (!ReadPod(io,entry,start)) return false;
            if (start==UINT_MAX) continue;
            const auto bytes=words*4;
            const size_t patch=entry+4+9*40; // 32_ABGR, before render-target conversion
            if (!bytes || !compute_detail::ContainsRange(io.size(),patch,bytes) ||
                !compute_detail::ContainsRange(program.code.size(),start*4ull,bytes)) return false;
            for (UINT j=0;j<i;++j)
                if (starts[j]!=UINT_MAX && start<starts[j]+words && starts[j]<start+words) return false;
            const auto offset=program.code.data()-program.storage.data();
            std::memcpy(program.storage.data()+offset+start*4ull,io.data()+patch,bytes);
        }
        Bytes table;
        if (!translated_shader_cache::detail::FindDxbcChunk(container,"OSG1",table)) return true;
        UINT n=0, first=0, sig=0;
        if (!ReadPod(table,0,n) || !ReadPod(table,4,first) || first!=8 || n>9) return false;
        bool declaredDepth=false;
        for (UINT i=0;i<n;++i) {
            std::array<UINT,8> row{};
            if (!ReadPod(table,first+i*32,row)) return false;
            const UINT kind=row[3], index=row[2], channels=row[6]&255;
            if (row[0] || row[4]<1 || row[4]>3 || !channels || channels>15) return false;
            if (kind==65 || kind==67 || kind==68) {
                if (declaredDepth || !depthKind || row[4]!=3 || channels!=1) return false;
                declaredDepth=true;
                depthKind=kind;
                continue;
            }
            if (kind!=64 || index>=8 || row[5]!=index || (sig & (1u<<index))) return false;
            sig|=1u<<index;
            masks[index]&=channels;
            types[index]=row[4];
        }
        return sig==targets && declaredDepth==bool(depthKind);
    }

    bool Finish(std::string& args, std::string& body, GraphicsSignature& signature) const
    {
        // Some compilers emit dense physical slots even for a sparse
        // logical signature. Decide once over all exports, never per slot.
        if (!slots && !depth && !nullExport) return false;
        if (depth!=bool(depthKind)) return false;
        if (slots!=targets && slots!=(1u<<std::popcount(targets))-1) return false;
        UINT remaining=slots;
        for (UINT pending=targets;pending;pending&=pending-1) {
            const UINT target=std::countr_zero(pending), slot=std::countr_zero(remaining);
            remaining&=remaining-1;
            const UINT width=widths[slot], type=types[target];
            if (!width || (((1u<<width)-1)&~masks[target])) return false;
            const auto n=to_string(target);
            if (type==1) signature.uintTargets|=1u<<target;
            if (type==2) signature.intTargets|=1u<<target;
            if (!args.empty()) args+=",";
            args+="out "+std::string(type==1 ? "uint" : type==2 ? "int" : "float")+
                  to_string(width)+" color"+n+":SV_Target"+n;
            const auto value="exported"+to_string(slot);
            body+="color"+n+"="+(type==1 ? value : (type==2 ? "asint(" : "asfloat(")+value+")")+";\n";
        }
        if (depth) {
            if (!args.empty()) args+=",";
            args+="out float depth:";
            args+=depthKind==67 ? "SV_DepthGreaterEqual" : depthKind==68 ? "SV_DepthLessEqual" : "SV_Depth";
        }
        signature.colorTargets=targets;
        signature.writesDepth=depth;
        return true;
    }
};

// Word-valued SALU instructions can compute an SMEM address or inline
// sampler state inside an EXEC arm. Mask operations are dispatched first.
// A multiply, MOVK or bit reverse leaves the incoming SCC untouched.
ScalarEffect ScalarWordEffect(UINT op)
{
    const UINT dst=(op>>16)&127;
    if (dst>=106) return ScalarEffect::None;
    if ((op&0xff80ff00)==0xbe800b00) return ScalarEffect::Word;
    if ((op&0xff80ff00)==0xbe800700) return ScalarEffect::WordAndScc;
    switch (op>>23) {
    case 0x160: case 0x170:
        return ScalarEffect::Word;
    case 0x10e: case 0x110: case 0x16f:
        return ScalarEffect::WordAndScc;
    default: return PixelExecution::InlineArithmeticEffect(op);
    }
}

// Share register ALU and memory decoding across stages. Pixel UAV writes
// require covered EXEC. Stage-specific flow owns votes and group barriers.
bool RegisterInstruction(Emitter& e, UINT op, PixelExecution* ps,
                         const std::array<UINT,256>& partial)
{
    const UINT family=op>>26;
    const auto numeric=[&](UINT src) {
        UINT bits=0;
        return src==255 || InlineBits(src,bits) ||
               (src<106 && !e.state.pendingScalar[src] &&
                // A shifted DWORD is still numeric. A subsequent add can
                // destroy its alignment and the scalar decoder then returns
                // ordinary Data. Keep code addresses and descriptors out.
                (e.state.s[src]==compute_detail::rdna::Data || e.state.s[src]==compute_detail::rdna::Unsigned16 ||
                 e.state.s[src]==compute_detail::rdna::Aligned16 || e.state.Constant(src,0,bits)));
    };
    // Uniformity belongs to the whole live parent, including helpers
    // in WQM. Selected writes can never claim that wider fact.
    e.pixelUniformScope=ps && ps->Live();
    const bool vector=!(op>>31) || family==0x35;
    if (ps) {
        PixelHalfStep(e,*ps,op);
        if (const auto handled=PixelLaneStep(e,*ps,op,partial)) return *handled;
        if (ps->inlineScalarEdge!=SIZE_MAX) return ps->InlineScalarStep(e,op);
    }
    // A relative zero S_BRANCH falls through, preserving VCC and EXEC.
    if (ps && op==0xbf820000) return true;
    // Scheduling hints preserve both pending wait ages and EXEC.
    if (ps && compute_detail::FallthroughSopp(op)) return e.Instruction(op);
    if (ps && (op&0xff80ffffu)==(e.waveSize==64 ? 0xbe8025c1u : 0xbe803dc1u))
        return LowerPixelReduction(e,*ps,(op>>16)&127,partial);
    // A child EXECZ target still belongs to its enclosing selection.
    // Its ANDN2 selects sibling lanes and must never discard coverage.
    // CMPX narrows EXEC but cannot suppress a scalar immediate move.
    // Let the regular selected-word path check the destination pair,
    // including saved coverage and the local parent, before writing.
    const bool scalarConstant=PixelExecution::InlineLiteral(op);
    if (ps && ps->scope==PixelExecution::Scope::Selected &&
        (ps->inlineRestore || ps->inlineNarrow || ps->armPartition!=UINT_MAX) &&
        PixelExecution::InlineArithmetic(op)) {
        const UINT dst=(op>>16)&127, pair=e.waveSize==64 ? dst&~1u : dst;
        if (!numeric(op&255) || !numeric((op>>8)&255) || pair==ps->subset ||
            pair==ps->armPartition || (ps->inlineRestore && pair==(ps->inlineRestore&255)) ||
            !ps->TemporaryWord(e,dst)) return false;
        // Without an EXECZ bypass the result is visible after restoring
        // EXEC, including when the final subset was empty. Within a scalar
        // arm only members of its saved parent have valid numeric sources.
        if (ps->join) {
            if (ps->armPartition>=106 || !e.IsPredicate(ps->armPartition)) return false;
            e.body+="if("+e.Mask(ps->armPartition)+"){\n";
        }
        if (!e.Instruction(op)) return false;
        if (ps->join) {
            e.body+="}\n";
            if (ScalarWordEffect(op)==ScalarEffect::WordAndScc) ps->localCompare=true;
            ps->uniformEnd=e.pc;
        } else ps->temporaryScalars.reset(dst);
        return e.valid;
    }
    // WAITCNT retires memory regardless of EXEC. A narrowed post-kill
    // mask without an EXECZ edge still shares the issuing scoreboard.
    if (ps && (op>>16)==0xbf8c && !ps->nullPath) {
        if (ps->outstanding.any()) ps->Wait(e,op);
        return e.Instruction(op);
    }
    // An inline narrowing need not have EXECZ. Compact arithmetic,
    // including FMAC's implicit accumulator, obeys the same saved EXEC
    // as VOP3. A non-CMPX compare writes a temporary predicate only.
    const UINT compact=op>>25, unary=(op>>9)&255;
    const bool compare=compact==62 && !(op&0x200000);
    const bool saveExec=(op&0xff80ffffu)==(e.waveSize==64 ? 0xbe80047eu : 0xbe80037eu);
    // Include compact ADDC/SUBB/SUBBREV. Their incoming VCC must
    // reach the same carry checks as the explicit VOP3B form below.
    const bool arithmetic=(compact>=1 && compact<=0x2d) ||
        (compact==63 && (op&511)!=250 && (unary==1 || (unary>=5 && unary<=0x3b)));
    if (ps && ps->survivors!=UINT_MAX && !ps->Live() && !ps->join && ps->parents.empty() &&
        !((vector || family==0x33 || scalarConstant || (saveExec && ps->CanNarrowInline())) &&
          ps->LiveSelection()) &&
        !ps->InlineMask(e,op) &&
        !((family==0x35 || family==0x33 || arithmetic || compare || scalarConstant) &&
          ps->HasSurvivorRestore(e))) {
        const bool wide=e.waveSize==64;
        if ((op>>16)==0xbf80) return true;
        // The empty-wave epilogue may still retire earlier memory
        // operations before EXP_NULL. The live edge has already ended,
        // so this wait cannot authorize any of its register reads.
        if (ps->nullPath && !ps->nullExport && (op>>16)==0xbf8c)
            return e.Instruction(op);
        if ((op>>16)==(wide ? 0x87feu : 0x877eu)) return ps->Intersect(e,op);
        if (ps->expanded!=UINT_MAX) return false;
        if (ps->scope==PixelExecution::Scope::Empty || ps->scope==PixelExecution::Scope::ParentCoverage ||
            ps->scope==PixelExecution::Scope::SurvivingSubset ||
            (ps->scope==PixelExecution::Scope::Selected && !ps->excluded &&
             (saveExec || vector)))
            return ps->CoverageInstruction(e,op);
        if ((op&0xff80ff00)==(wide ? 0xbe800a00u : 0xbe800900u))
            return ps->ExpandSurvivors(e,op);
        if ((op>>16)==0xbf88 && !ps->testSurvivors) return ps->BranchEmpty(e,op);
        // ANDN2 EXEC, saved, EXEC is always a complement, never an
        // exclusion: its destination field is EXEC itself. Keep any
        // specialized Exclude owner (sibling kill, repeat or drain)
        // ahead of this branch so its state machine still receives it.
        if ((op>>8)==(wide ? 0x8afe7eu : 0x8a7e7eu) &&
            (ps->LiveSelection() ||
             (ps->killSibling==SIZE_MAX && !ps->repeat &&
              !(ps->scope==PixelExecution::Scope::Selected &&
                (ps->drain || ps->flow.latches.contains(e.pc+1))))))
            return ps->Complement(e,op);
        if (ps->scope==PixelExecution::Scope::Selected && !ps->testSurvivors &&
            (op>>23)==(wide ? 0x115u : 0x114u)) return ps->Exclude(e,op);
        if ((op>>16)==0xbf84) return ps->BranchNoSurvivors(e,op);
        if ((op>>8)==(wide ? 0xbefe04u : 0xbefe03u)) return ps->Move(e,op);
        return false;
    }
    // VOP3P encodes operand selectors across both words. Its low bits
    // are the destination and modifiers, never a compact source code.
    if (family==0x33) return e.Vector(op);
    if (vector) {
        const UINT tag=op>>25;
        const UINT kind=family==0x35 ? (op>>16)&1023 : tag==63 ? 384+((op>>9)&255) :
                        tag==62 ? (op>>17)&255 : 256+tag;
        const bool selected=ps && e.masked && ps->scope==PixelExecution::Scope::Selected && ps->join;
        if (kind==0x182) {
            // Uniform values need no lane exchange. Varying inputs
            // require a vote in the selected guest wave.
            UINT source=op;
            if (family==0x35 && !ReadPod(e.code,e.pc*4,source)) return false;
            source&=511;
            const UINT dest=family==0x35 ? op&255 : (op>>17)&255;
            if (source<256 || !e.state.v[source-256] ||
                e.state.PendingVector(source-256) || dest>=106 || e.state.pendingScalar[dest]) return false;
            const bool parent=e.state.uniform[source-256];
            if (selected) {
                if (!parent && !ps->selectedUniform[source-256])
                    return PixelFirstLane(e,*ps,op,source,dest);
                if (!ps->TemporaryWord(e,dest)) return false;
                // Only this consumer may use the narrower proof. Let the
                // shared decoder check the opcode, modifiers and operands,
                // then restore the parent fact before any subsequent read.
                e.state.uniform.set(source-256);
                e.body+="if(active){\n";
                const bool ok=e.Vector(op);
                e.body+="}\n";
                e.state.uniform.set(source-256,parent);
                if (ok && ps->selectedU16[source-256] && e.state.s[dest]==compute_detail::rdna::Data)
                    e.state.s[dest]=compute_detail::rdna::Unsigned16;
                ps->uniformEnd=e.pc;
                return ok && !e.exchange && !e.firstActive && !e.snapshots;
            }
            if (e.masked && !e.pixelUniformScope) return false;
            if (!parent) return ps && PixelFirstLane(e,*ps,op,source,dest);
            if (ps) {
                const UINT pair=e.waveSize==64 ? dest&~1u : dest;
                if (pair==ps->survivors || pair==ps->expanded || pair==ps->localSave) return false;
                ps->saved[pair]=PixelExecution::Scope::Unknown;
                ps->flow.uniform.reset(pair);
                ps->liveParents.reset(pair);
            }
        }
        if (kind==0x360 || kind==0x361) {
            // A fixed spill read inside a scalar arm uses the reaching
            // slot, not a physical lane. Alternate swaps the incoming
            // state, and State::Merge retains only identical spill tags.
            // A local snapshot has a fresh token, so cannot escape its
            // HLSL block. Do not carry these tokens through loop replay.
            if (!ps || !ps->flow.loops.empty() || ps->outstanding.any() ||
                ps->drain || ps->repeat) return false;
            UINT arg=0;
            if (!ReadPod(e.code,e.pc*4,arg)) return false;
            const UINT lane=(arg>>9)&511;
            if (lane>=128) {
                if (lane>=128+e.waveSize) return false;
            } else if (lane>=106 || (op>>16)!=0xd760) return false;
            // WRITELANE ignores EXEC even between CMPX and EXECZ. Only
            // a reaching scalar may be saved there, with no intervening
            // scalar bypass or narrower child selection.
            const bool inlineWrite=kind==0x361 && e.masked && !ps->join &&
                ps->scope==PixelExecution::Scope::Selected && ps->parents.empty() &&
                !ps->flow.Open() && !ps->inlineNarrow;
            if (!selected && !inlineWrite && ((e.masked && !ps->Live()) || ps->join ||
                !ps->parents.empty())) return false;
            const UINT dst=op&255;
            if (kind==0x361) {
                // Barycentrics and unfinished VINTRP pairs live outside
                // the numeric VGPR set. A lane write would clobber them.
                if (dst<2 || partial[dst]) return false;
                // No pre-split definition may resurrect the old VGPR
                // when a sibling restores its incoming register set.
                if ((selected || inlineWrite) && (e.state.v[dst] || ps->incoming[dst] || ps->firstArm[dst] ||
                    ps->restIncoming[dst] || std::any_of(ps->parents.begin(),ps->parents.end(),
                        [dst](const auto& p){return p.incoming[dst] || p.first[dst];}))) return false;
                if (std::any_of(ps->flow.arms.begin(),ps->flow.arms.end(),
                    [dst](const auto& arm){return arm.incoming.v[dst] || arm.helperInputs[dst];}))
                    return false;
                e.quadSources.reset(dst);
                ps->quadEntry.reset(dst);
                ps->survivorInputs.reset(dst);
                for (auto& p:ps->parents) p.quadEntry.reset(dst);
            }
            if (const auto handled=ParkPixelMask(e,*ps,op,partial)) return *handled;
            if (kind==0x360) {
                // P1 invalidates a previous spill before P2 publishes its
                // numeric result through Put and clears the spill map.
                if (partial[arg&255]) return false;
                const UINT pair=e.waveSize==64 ? dst&~1u : dst;
                if (dst>=106 || pair==ps->survivors || pair==ps->expanded ||
                    pair==ps->localSave) return false;
                // A fixed lane may overwrite a dead comparison. Keep the
                // restore words of every enclosing arm, and invalidate
                // both halves of the old Boolean before publishing one
                // numeric or descriptor word through the shared decoder.
                if (e.IsPredicate(pair)) {
                    if (!ps->CanSave(e,pair) || pair==ps->subset || pair==ps->armPartition)
                        return false;
                    // MOV EXEC has already consumed this alias. Retire
                    // its identity just as a subsequent MOV to it does.
                    if (pair==ps->releasedSave) ps->releasedSave=UINT_MAX;
                    if (e.waveSize==64) e.state.s[dst^1]=compute_detail::rdna::Unknown;
                    e.state.wholeMask[pair]=0;
                    e.state.quadPredicates.reset(pair);
                    e.pixelParentPredicates.reset(pair);
                    ps->selectedPredicates.reset(pair);
                    ps->flow.liveVotes.reset(pair);
                }
                if (selected && !ps->TemporaryWord(e,dst)) return false;
                ps->saved[pair]=PixelExecution::Scope::Unknown;
                ps->flow.uniform.reset(pair);
                ps->liveParents.reset(pair);
                ps->selectedCopies.reset(pair);
            }
            // A selected scalar could have been assigned only to one
            // side of a previous EXEC split. Only a parked predicate
            // can be restored as a whole mask across those boundaries.
            if ((selected || inlineWrite) && kind==0x361) {
                const UINT reg=arg&511;
                if (reg>=106 || ps->temporaryScalars[reg] ||
                    std::any_of(ps->parents.begin(),ps->parents.end(),
                        [reg](const auto& p){return p.scalars[reg];})) return false;
            }
            if (const auto handled=ParkPixelBinding(e,*ps,op,arg)) return *handled;
            return e.Vector(op);
        }
        if (kind==0x365 || kind==0x366) {
            // A PS cannot request a physical wave size. HelperWaves checks
            // that each raster wave holds at least one complete Wave32.
            // For -1 the prefix is independent of EXEC and helper coverage.
            // A ballot needs its own layout proof, and a Wave64 can straddle
            // two host waves with no shared raster lane index.
            UINT arg=0;
            if (!ps || !ReadPod(e.code,e.pc*4,arg) || (arg&511)!=193)
                return false;
            if (e.waveSize==64) {
                if (kind==0x365) {
                    if (ps->prefixHigh!=SIZE_MAX || !PixelQuadPrefix(e,*ps,op&255)) return false;
                } else {
                    if (ps->prefixHigh!=e.pc-1) return false;
                    ps->prefixHigh=SIZE_MAX;
                }
            }
            ps->profile=PixelProfile::HelperWaves;
            e.body+=e.waveSize==64 ? "{uint lane=(WaveGetLaneIndex()&~3u)|pixelCorner;\n" :
                                     "{uint lane=WaveGetLaneIndex();\n";
            // The shared decoder computes each half, validates SRC1
            // and modifiers, and predicates the destination on EXEC.
            if (!e.Vector(op)) return false;
            e.body+="}\n";
            return e.valid;
        }
        if (kind==0x362 || kind==0x377 || kind==0x378) return false;
        if (ps && family!=0x35 && kind==0x181 && (op&511)==250)
            return ps->Swizzle(e,op,true);
        if (family!=0x35 && ((op&511)==233 || (op&511)==234 || (op&511)==250)) return false;
        if (kind<256 && (kind&16)) return ps && ps->Select(e,op);
        // An explicit predicate destination can clobber a saved EXEC.
        const bool predicate=kind<256 || kind==0x30f || kind==0x310 || kind==0x319 ||
                             (kind>=0x128 && kind<=0x12a);
        UINT quadPredicate=UINT_MAX;
        const bool quadAlu=ps && kind>=256 && ps->WholeQuads(true);
        const auto quadWord=[&](UINT src) {
            if (src<256) return numeric(src);
            const UINT reg=src-256;
            return e.state.v[reg] && !e.state.PendingVector(reg) &&
                   (e.state.uniform[reg] || e.state.quadUniform[reg]);
        };
        // These instructions have two destinations and cannot enter
        // UniformAlu's single-write walk. Snapshot all dependencies
        // before Vector replaces an input pair or the carry predicate.
        bool quadPair=false;
        if (quadAlu && kind>=0x2ff && kind<=0x301) {
            UINT arg=0;
            if (!ReadPod(e.code,e.pc*4,arg)) return false;
            const UINT src=(arg>>9)&511;
            const bool pair=(src<105 && !(src&1)) || (src>=256 && src<511);
            // ReadPair expands one inline constant or literal to both
            // words. A register pair needs two independent proofs.
            quadPair=quadWord(arg&511) && quadWord(src) &&
                     (pair ? quadWord(src+1) : src>=128 && src<256);
        }
        if (ps && predicate) {
            const bool sdwa=family!=0x35 && (op&511)==249;
            UINT dst=family!=0x35 ? 106 : kind<256 ? op&255 : (op>>8)&127;
            if (sdwa && kind<256) {
                UINT extra=0;
                if (!ReadPod(e.code,e.pc*4,extra)) return false;
                if (extra&0x8000) dst=(extra>>8)&127;
            }
            if (dst>106 || e.state.pendingScalar[dst] ||
                (e.waveSize==64 && e.state.pendingScalar[dst+1])) return false;
            if (ps->repeat) {
                // Includes implicit VCC and the explicit SDWA selector.
                // A bare CMPX was handled above and has no SGPR result.
                ps->repeat->writes.set(dst);
                if (e.waveSize==64) ps->repeat->writes.set(dst+1);
            }
            if (!ps->flow.loops.empty() && dst!=106 &&
                (dst==ps->localSave || dst==ps->survivors || dst==ps->expanded ||
                 ps->Mask(e,dst)!=PixelExecution::Scope::Unknown)) return false;
            if (e.masked && !ps->Live()) {
                // Without EXECZ both arms still execute the comparison.
                // Its mask already includes active, and FinishSelection
                // retires it before either a complement or a restore.
                // Keep all saved EXEC identities out of the write set.
                // A post-discard CMPX may predicate a multiword add.
                // Like VCMP, its carry is valid only inside this EXEC.
                // HasSurvivorRestore proves the parent independently of
                // VCC. The destination checks below protect that save.
                if (!ps->join && !ps->inlineRestore &&
                    (ps->scope!=PixelExecution::Scope::Selected || !ps->parents.empty() ||
                     (ps->survivors!=UINT_MAX && !ps->LiveSelection() &&
                      !ps->HasSurvivorRestore(e)))) return false;
                // VOP2 and VOP3B snapshot carry-in first. The shared
                // decoder writes active && carry to the predicate and
                // predicates the VGPR write separately. Neither output
                // can prove a whole-wave vote in this selected arm.
                if (kind>=256) {
                    // CMPX may have no EXECZ at all. A carry then runs
                    // under the same lane predicate as an inline compare.
                    // FinishSelection invalidates the output on restore.
                    if (ps->scope!=PixelExecution::Scope::Selected) return false;
                    if (kind>=0x128 && kind<=0x12a) {
                        UINT mask=106;
                        if (family==0x35) {
                            UINT extra=0;
                            if (!ReadPod(e.code,e.pc*4,extra)) return false;
                            mask=(extra>>18)&511;
                        }
                        if (!e.IsPredicate(mask) || e.state.pendingScalar[mask] ||
                            (e.waveSize==64 && e.state.pendingScalar[mask+1])) return false;
                    }
                    for (const auto& parent:ps->parents) if (parent.mask==dst) return false;
                }
                // SDWA can compare against the very SGPR pair it writes.
                // Vector reads both old words before publishing active &&
                // result. A saved EXEC must survive, and the new predicate
                // belongs only to this arm, never to its EXECZ bypass.
                if ((sdwa || !ps->join || kind>=256) && (dst==ps->localSave || dst==ps->survivors ||
                    dst==ps->expanded || dst==ps->subset ||
                    (ps->Mask(e,dst)!=PixelExecution::Scope::Unknown &&
                     !(kind<256 && ps->ReleasedPredicate(e,dst))))) return false;
                ps->selectedPredicates.set(dst);
                if (dst==106) ps->selectedVote=true; // Both VCMP and carry-out include EXEC.
            }
            if (quadAlu && !sdwa) {
                UINT arg=op;
                if (family==0x35 && !ReadPod(e.code,e.pc*4,arg)) return false;
                const UINT rhs=family==0x35 ? (arg>>9)&511 : 256+((op>>9)&255);
                const bool carryIn=kind>=0x128 && kind<=0x12a;
                const UINT mask=family==0x35 ? (arg>>18)&511 : 106;
                if (quadWord(arg&511) && quadWord(rhs) &&
                    (!carryIn || (e.IsPredicate(mask) &&
                        (ps->flow.uniform[mask] || e.state.quadPredicates[mask]))))
                    quadPredicate=dst;
            }
            // Agreement on a selected EXEC is sufficient for a local
            // comparison. The wider domain cannot inherit this fact.
            const auto parentUniform=e.state.uniform;
            if (selected) e.state.uniform|=ps->selectedUniform;
            ps->flow.Compare(e,op,kind,dst);
            e.state.uniform=parentUniform;
            // Only a comparison on the whole WQM domain can establish
            // agreement for a later quad selector. Capture both operands
            // before the destination overwrites an aliased predicate.
            if (!e.masked && ps->WholeQuads() && !ps->flow.uniform[dst] &&
                PixelFlow::CompareAgrees(e,op,kind,[&](UINT src) {
                    if (src<256) return numeric(src);
                    return ps->QuadCompareSource(e,op,kind,src-256);
                })) quadPredicate=dst;
            ps->saved[dst]=PixelExecution::Scope::Unknown;
            ps->liveParents.reset(dst);
            ps->selectedCopies.reset(dst);
        }
        // Read all dependency facts before a destination aliases a source.
        // EXEC, VCC, lane selectors and unproven CNDMASK predicates cannot
        // supply a numeric wave-uniform input to the pixel scalar path.
        // Keep independent definitions across a varying ALU operation.
        // UniformAlu enumerates the inputs of single-result operations.
        // Complete that walk even if the first operand varies, so that
        // an unknown write set still terminates the interval.
        bool same=true;
        const bool tracked=selected && GraphicsWaveFlow::UniformAlu(e,op,[&](UINT src) {
            same&=src>=256 ? e.state.uniform[src-256] || ps->selectedUniform[src-256] : numeric(src);
            return true;
        },[&](UINT pred) {
            // CNDMASK agrees across this EXEC only if both alternatives
            // and its actual selector agree. A varying predicate still
            // defines a known destination, but kills that VGPR's proof.
            same&=ps->flow.uniform[pred];
            return true;
        });
        // A varying predicate can choose different small values in each
        // lane. READFIRSTLANE still has that range for every possible
        // winner. An absolute/negate modifier can change the DWORD.
        UINT choice=0,left=0,right=0;
        const bool smallChoice=tracked && kind==0x101 && family==0x35 && !(op&0xff00) &&
            ReadPod(e.code,e.pc*4,choice) && !(choice>>27) &&
            InlineBits(choice&511,left) && InlineBits((choice>>9)&511,right) && (left|right)<=65535;
        // Three-input integer operations (including MED3 and BFE) and
        // CNDMASK can feed CMPX before a gradient. Account for every
        // input, including the selector, before overwriting an alias.
        const bool uniformAlu=ps && kind>=256 &&
            ((!e.masked && ps->scope==PixelExecution::Scope::Covered) ||
             (ps->quadInputs && (ps->scope==PixelExecution::Scope::Quad ||
              (ps->scope==PixelExecution::Scope::LiveQuad && ps->Live())))) &&
            GraphicsWaveFlow::UniformAlu(e,op,[&](UINT src) {
                return src>=256 ? e.state.uniform.test(src-256) : numeric(src);
            },[&](UINT pred){return ps->flow.uniform[pred];});
        // A flat operand limits the result to the quad. Even a constant
        // written under a quad-selective EXEC can differ from the word
        // retained by another quad, so it cannot supply a wave vote.
        const bool quad=quadAlu && !uniformAlu && (quadPair || quadPredicate!=UINT_MAX ||
            GraphicsWaveFlow::UniformAlu(e,op,quadWord,[&](UINT pred) {
                return ps->flow.uniform[pred] || e.state.quadPredicates[pred];
            }));
        if (!e.Vector(op) || e.exchange || e.firstActive || e.snapshots) return false;
        if (quadPredicate!=UINT_MAX) e.state.quadPredicates.set(quadPredicate);
        if (quad) {
            const UINT result=family==0x35 ? op&255 : (op>>17)&255;
            e.state.quadUniform.set(result);
            if (quadPair) e.state.quadUniform.set(result+1);
        }
        if (uniformAlu) e.state.uniform.set(family==0x35 ? op&255 : (op>>17)&255);
        if (tracked) {
            const UINT result=family==0x35 ? op&255 : (op>>17)&255;
            ps->selectedUniform.set(result,same);
            // Compact LSHRREV with an inline count writes the entire
            // DWORD. Other ALU definitions kill an aliased upper bound.
            UINT count=0;
            ps->selectedU16.set(result,smallChoice || (kind==0x116 && family!=0x35 &&
                InlineBits(op&511,count) && (count&31)>=16));
            ps->boundEnd=e.pc;
            ps->uniformEnd=e.pc;
        } else if (selected && kind<256) ps->uniformEnd=e.pc; // VCMP only writes a mask.
        return true;
    }
    // GETPC uses the original next-word address. PixelFlow carries its
    // decoded site through each transformation, including tail copies.
    const bool getPc=(op&0xff80ffffu)==0xbe801f00u;
    const UINT salu=op>>23;
    if (ps && e.GraphicsVccBinary(op)) {
        // A selected write cannot escape to helper or bypass lanes.
        // Keep VCC ballots and coverage saves distinct from raw words.
        if (ps->survivors==106 || ps->expanded==106 || ps->localSave==106) return false;
        ps->flow.execVote=false;
        ps->selectedVote=false;
        if (e.masked && !ps->Live())
            return ps->SelectedWord(e,op,salu!=0x126 && salu!=0x135,true);
        if (ps->join) return false;
        ps->saved[106]=PixelExecution::Scope::Unknown;
        ps->liveParents.reset(106);
        ps->selectedCopies.reset(106);
        ps->flow.uniform.reset(106);
        return e.Instruction(op) && e.valid;
    }
    const bool add=salu==0x100 || salu==0x104;
    const auto addressOperand=[&](UINT src) {
        return src<106 && e.state.s[src]==(salu==0x100 ? compute_detail::rdna::CodeLow :
                                                       compute_detail::rdna::CodeHigh);
    };
    // Mesh and vertex use the same SALU for ordinary pointer-offset
    // math. In PS keep a selected numeric addition on its scoped path.
    if (!ps && add) return (salu!=0x104 || e.state.uniformScc) && e.Instruction(op) && !e.reduces;
    if (getPc || (add && (addressOperand(op&255) || addressOperand((op>>8)&255)))) {
        const UINT dst=(op>>16)&127;
        if (!e.schedule.tableStart || dst>=106 ||
            (getPc && ((dst&1) || dst>=105)) || (salu==0x104 && !e.state.uniformScc)) return false;
        if (getPc) {
            const UINT next=e.schedule.CodeAddress(e.pc-1);
            UINT original=0;
            if (!next || !ReadPod(e.program.code,next-4,original) || original!=op) return false;
        }
        if (ps) {
            // GETPC writes a lane-uniform code address. Inside an
            // EXECZ selection it belongs to temporary words on this
            // side only; both halves die at the join like SelectedWord.
            if ((getPc || add) && ps->scope==PixelExecution::Scope::Selected && ps->join &&
                e.masked && !ps->Live() && !ps->flow.Open()) {
                if (!ps->TemporaryWord(e,dst) || (getPc && !ps->TemporaryWord(e,dst+1))) return false;
                e.body+="if(active){\n";
                if (!e.Instruction(op) || !e.valid) return false;
                e.body+="}\n";
                ps->uniformEnd=e.pc;
                return true;
            }
            if (ps->join || ps->flow.Open() || (e.masked && !ps->Live())) return false;
            for (UINT i=dst;i<=dst+UINT(getPc);++i) {
                const UINT pair=e.waveSize==64 ? i&~1u : i;
                if (pair==ps->survivors || pair==ps->expanded || pair==ps->localSave) return false;
                ps->saved[pair]=PixelExecution::Scope::Unknown;
                ps->liveParents.reset(pair);
                ps->flow.uniform.reset(pair);
            }
        }
        return e.Instruction(op) && !e.reduces;
    }
    if (ps && (salu==0x100 || salu==0x101 || salu==0x104 || salu==0x105)) {
        // Unsigned ADD/SUB and their carry/borrow forms also compute
        // ordinary SMEM offsets outside EXEC selections. A code address,
        // descriptor or saved ballot is not an integer offset.
        const UINT dst=(op>>16)&127, pair=e.waveSize==64 ? dst&~1u : dst;
        const bool carry=salu>=0x104;
        if (dst>=106 || e.state.pendingScalar[dst] || !numeric(op&255) || !numeric((op>>8)&255))
            return false;
        if (e.masked && !ps->Live())
            return (!carry || ps->SelectedScc(e)) && ps->SelectedWord(e,op,true);
        if (pair==ps->survivors && ps->CanReacquireCoverage()) {
            // The live EXEC itself is the complete surviving coverage,
            // so overwriting the retired pair cannot lose a restore
            // that a later save cannot reconstruct from EXEC.
            if (!e.Instruction(op) || !e.valid) return false;
            ps->saved[pair]=PixelExecution::Scope::Unknown;
            ps->liveParents.reset(pair);
            ps->flow.uniform.reset(pair);
            ps->flow.liveVotes.reset(pair);
            ps->retiredSurvivors=true;
            return true;
        }
        if ((carry && (!e.state.scc || !e.state.uniformScc)) ||
            pair==ps->survivors || pair==ps->expanded || pair==ps->localSave) return false;
        ps->saved[pair]=PixelExecution::Scope::Unknown;
        ps->liveParents.reset(pair);
        ps->flow.uniform.reset(pair);
        return e.Instruction(op) && e.valid;
    }
    if (op>>23==0x124) {
        // BFM takes numeric shift counts. A lane predicate must never
        // be materialized as an integer through a host wave ballot.
        const UINT dst=(op>>16)&127;
        if (dst>=106 || e.state.pendingScalar[dst] || !numeric(op&255) ||
            !numeric((op>>8)&255)) return false;
        if (ps && (!e.masked || ps->Live())) {
            const UINT pair=e.waveSize==64 ? dst&~1u : dst;
            if (pair==ps->survivors || pair==ps->expanded || pair==ps->localSave) return false;
            ps->saved[pair]=PixelExecution::Scope::Unknown;
            ps->flow.uniform.reset(pair);
            ps->liveParents.reset(pair);
        }
    }
    if (ps) {
        const bool wide=e.waveSize==64;
        const UINT scalar=(op>>23)&127, kind=scalar|1u;
        // Numeric S_BITSET{0,1} reads its destination and preserves SCC.
        // Keep the high word of a root descriptor on its own ABI path.
        if ((op&0xff80ff00)==0xbe801b00 || (op&0xff80ff00)==0xbe801d00) {
            const UINT dst=(op>>16)&127, pair=wide ? dst&~1u : dst;
            if (dst<106 && numeric(dst) && numeric(op&255)) {
                if (e.masked && !ps->Live()) return ps->SelectedWord(e,op);
                if (pair==ps->survivors || pair==ps->localSave || pair==ps->expanded) return false;
                ps->saved[pair]=PixelExecution::Scope::Unknown;
                ps->liveParents.reset(pair);
                ps->flow.uniform.reset(pair);
                ps->flow.liveVotes.reset(pair);
                return e.Instruction(op) && e.valid;
            }
        }
        // XOR, ANDN2 and arithmetic shift have numeric DWORD forms.
        // Dispatch before the Wave32 coverage path, but only for real
        // scalar operands. In particular a saved EXEC is not a number.
        if ((op>>23==0x112 || op>>23==0x114 || op>>23==0x122) &&
            numeric(op&255) && numeric((op>>8)&255)) {
            const UINT dst=(op>>16)&127, pair=wide ? dst&~1u : dst;
            if (dst>=106 || e.state.pendingScalar[dst]) return false;
            if (e.masked && !ps->Live()) return ps->SelectedWord(e,op,true);
            if (pair==ps->survivors || pair==ps->localSave || pair==ps->expanded) return false;
            ps->saved[pair]=PixelExecution::Scope::Unknown;
            ps->liveParents.reset(pair);
            ps->flow.uniform.reset(pair);
            return e.Instruction(op);
        }
        // Numeric CSELECT is distinct from a mask select, even when
        // the wave is 64 lanes wide. Never ballot a varying SCC here.
        if (op>>23==0x10a && ((op>>16)&127)<106 && (op&255)!=126 && ((op>>8)&255)!=126 &&
            !e.IsPredicate(op&255) && !e.IsPredicate((op>>8)&255)) {
            if (!e.state.scc || !e.state.uniformScc) return false;
            if (e.masked && !ps->Live()) return ps->SelectedScc(e) && ps->SelectedWord(e,op);
            return !e.state.pendingScalar[(op>>16)&127] && e.Instruction(op);
        }
        if ((op>>30)==2 && (scalar&1)==UINT(wide) &&
            (kind==11 || kind==15 || kind==17 || kind==19 || kind==21) &&
            ((op>>16)&127)<=106 && (!(e.masked && kind==21) ||
            // EXEC & ~mask in a temporary SGPR describes inactive or
            // helper lanes. It changes neither EXEC nor survivor coverage.
            (ps->join && ((op>>16)&127)==106 && (op&255)==126) ||
            (ps->Live() && (op&255)==126 && ((op>>16)&127)!=ps->survivors &&
             ((op>>16)&127)!=ps->localSave && ((op>>16)&127)!=ps->expanded))) {
            const UINT dst=(op>>16)&127,a=op&255,b=(op>>8)&255;
            if (wide || dst==106 || a==126 || b==126 || e.IsPredicate(a) || e.IsPredicate(b)) {
                if (!ps->flow.loops.empty() && dst!=106 &&
                    (dst==ps->localSave || dst==ps->survivors || dst==ps->expanded ||
                     ps->Mask(e,dst)!=PixelExecution::Scope::Unknown)) return false;
                if (e.masked && !ps->Live()) {
                    if (!ps->join && !ps->InlineMask(e,op)) return false;
                    ps->selectedPredicates.set(dst);
                    // A selected SCC choosing EXEC or zero sets every
                    // participating bit or none. Empty EXEC yields zero
                    // on both paths. WQM helpers retain their own bits.
                    // XOR/OR can also set bits on unselected lanes.
                    if (dst==106) ps->selectedVote=(kind==15 && (a==126 || b==126)) ||
                        (kind==21 && a==126) || (kind==11 && ps->SelectedScc(e) &&
                        ((a==126 && b==128) || (a==128 && b==126)));
                }
                ps->saved[dst]=PixelExecution::Scope::Unknown;
                ps->selectedCopies.reset(dst);
                if (!ps->flow.MaskOperation(e,op,!e.masked && ps->WholeQuads())) return false;
                // Neither operand changes the current EXEC or a VGPR.
                if (ps->join) ps->uniformEnd=e.pc;
                return true;
            }
        }
        if ((op&0xff80ff00)==(wide ? 0xbe802400u : 0xbe803c00u))
            return ps->Select(e,op,true);
        // SOPK compares read the encoded SGPR. They only write SCC and
        // must share SOPC's EXECZ lifetime, including signed immediates.
        if (((op>>16)>=0xbf00 && (op>>16)<=0xbf0b) || (op>>16)==0xbf12 || (op>>16)==0xbf13 ||
            ((op>>23)>=0x163 && (op>>23)<=0x16e))
            return ps->CompareScalar(e,op);
        if ((op>>8)==(wide ? 0xbeea04u : 0xbeea03u)) {
            ps->saved[106]=PixelExecution::Scope::Unknown;
            // A selected MOV to VCC defines only this side's lanes.
            // Keep it a temporary word: no wave vote or execution
            // ballot may claim the copied predicate after the join.
            if (e.masked && !ps->Live() && ps->join &&
                ps->scope==PixelExecution::Scope::Selected) {
                const UINT src=op&255;
                if (!e.IsPredicate(src) || e.state.pendingScalar[src] ||
                    (wide && e.state.pendingScalar[src+1]) ||
                    !ps->TemporaryWord(e,106,true) ||
                    (wide && !ps->TemporaryWord(e,107,true))) return false;
                ps->flow.execVote=false;
                ps->selectedVote=false;
                e.DefinePredicate(106);
                e.body+="if(active){\nmask[106]="+e.Mask(src)+";\n}\n";
                ps->uniformEnd=e.pc;
                return e.valid;
            }
            return ps->flow.MoveVcc(e,op&255);
        }
        if (ps->join && (op>>18)==(0xbf84u>>2)) return ps->SelectedBranch(e,op);
        if ((op>>16)==0xbf82 && (ps->join || (ps->Live() && e.pc==ps->emptyPath)))
            return ps->Alternate(e,op);
        if ((op>>16)==0xbf82 || (op>>18)==(0xbf84u>>2))
            return ps->UniformBranch(e,op);
        if (op>>23==0x17d && ((op>>8)&255)>=0x0d && ((op>>8)&255)<=0x18) {
            // BCNT, FF and FLBIT share the compute SALU decoder. Only
            // numeric words have a raster-independent bit pattern. Never
            // form a host ballot for EXEC, VCC or a saved predicate.
            const UINT sub=(op>>8)&255, src=op&255, dst=(op>>16)&127;
            if (dst>=106 || !numeric(src)) return false;
            if (!(sub&1) && src<106 && ((src&1) || !numeric(src+1))) return false;
            if (e.masked && !ps->Live()) return ps->SelectedWord(e,op,sub<=0x10);
            const UINT pair=wide ? dst&~1u : dst;
            if (pair==ps->survivors || pair==ps->localSave || pair==ps->expanded) return false;
            ps->saved[pair]=PixelExecution::Scope::Unknown;
            ps->liveParents.reset(pair);
            ps->flow.uniform.reset(pair);
            return e.Instruction(op);
        }
        if ((op&0xff80ff00)==0xbe800300) {
            const UINT src=op&255, dst=(op>>16)&127;
            const UINT pair=wide ? dst&~1u : dst;
            // After the final coverage intersection, EXEC itself holds
            // every surviving lane. A literal can reuse either half of
            // the obsolete save. Never let that SGPR restore EXEC or
            // guard another kill unless Move explicitly reacquires it.
            if (scalarConstant && pair==ps->survivors && ps->CanReacquireCoverage()) {
                if (e.state.pendingScalar[dst] || !e.Instruction(op) || !e.valid) return false;
                ps->saved[pair]=PixelExecution::Scope::Unknown;
                ps->liveParents.reset(pair);
                ps->flow.uniform.reset(pair);
                ps->flow.liveVotes.reset(pair);
                ps->retiredSurvivors=true;
                return true;
            }
            // Only the selected literal path below visits TemporaryWord
            // and invalidates the old mask identity before the write.
            if (dst==ps->survivors && src!=126 &&
                !(scalarConstant && ps->HasSurvivorRestore(e))) return false;
            if (!wide && src!=126 && dst<106 && e.IsPredicate(src)) {
                ps->flow.uniform.set(dst,ps->flow.uniform[src]);
                ps->saved[dst]=PixelExecution::Scope::Unknown;
            }
            if (ps->LoadParameter(e,src))
                return dst<106 && !e.state.pendingScalar[dst] && e.Instruction(op);
            // A literal MOV after CMPX is wave-wide even on empty EXEC.
            // Only an actual EXECZ bypass makes its definition local.
            if (ps->scope==PixelExecution::Scope::Selected && scalarConstant) {
                if (!ps->TemporaryWord(e,dst) || !e.Instruction(op)) return false;
                if (!ps->join) ps->temporaryScalars.reset(dst);
                else ps->uniformEnd=e.pc;
                return true;
            }
            // NULL has no destination that can escape an EXECZ bypass.
            // The shared decoder must still read and validate SRC0,
            // including a trailing literal and pending SGPR hazards.
            if (dst==125) return (!e.masked || ps->Live() || ps->join) && e.Instruction(op);
        }
        const bool allowScopeChange=!ps->flow.Open();
        // Each loop pass begins without DS ages and UniformBranch
        // requires retirement before the latch. Swizzle reconverges
        // selected scalar arms before reading a neighbor.
        if ((op>>16)==0xd8d4) return ps->Swizzle(e,op);
        // A selected scalar arm has its own saved EXEC. BranchEmpty
        // checks that its restore dominates both enclosing joins.
        if ((op>>16)==0xbf88) return (allowScopeChange || ps->localSave!=UINT_MAX || ps->flow.Selected()) &&
                                     ps->BranchEmpty(e,op);
        if ((op>>8)==(wide ? 0x8afe7eu : 0x8a7e7eu)) return ps->Complement(e,op);
        if ((op>>23)==(wide ? 0x115u : 0x114u)) return ps->Exclude(e,op);
        if ((op&0xff80ff00)==(wide ? 0xbe800400u : 0xbe800300u) &&
            ((op&255)==126 || ((op>>16)&127)==126)) return ps->Move(e,op);
        // A Wave64 predicate pair copied to an ordinary SGPR pair is a
        // mask copy, not a numeric pair. Keep the masked selection
        // below first: SelectedMaskCopy owns that scope, while Move
        // registers the copy in the enclosing scope here.
        if (wide && (op&0xff80ff00)==0xbe800400u && e.IsPredicate(op&255) &&
            ((op>>16)&127)<106 && ps->Mask(e,op&255)!=PixelExecution::Scope::Unknown &&
            !(e.masked && !ps->Live())) return ps->Move(e,op);
        if (op==(wide ? 0xbefe0a7eu : 0xbefe097eu)) return allowScopeChange && ps->Expand(e);
        if ((op>>16)==(wide ? 0x87feu : 0x877eu))
            return (allowScopeChange || ps->survivors==UINT_MAX ||
                    ps->scope==PixelExecution::Scope::LiveQuad) && ps->Intersect(e,op);
        if (e.masked && (!ps->Live() || family==0x3c) && (op>>16)!=0xbf8c && (op>>16)!=0xbf80) {
            // Copies and carry chains may consume a selected numeric
            // result. Keep descriptor identities and mask words out of
            // this path, including the high half of a Wave64 predicate.
            if ((op&0xff80ff00)==0xbe800300 && numeric(op&255)) return ps->SelectedWord(e,op);
            if (wide && (op&0xff80ff00u)==0xbe800400u) return ps->SelectedMaskCopy(e,op);
            if ((op&0xff80ff00u)==(wide ? 0xbe800800u : 0xbe800700u) && e.IsPredicate(op&255))
                return ps->SelectedMaskNot(e,op);
            const auto effect=ScalarWordEffect(op);
            if (effect==ScalarEffect::None) return ps->SelectedLoad(e,op);
            return ps->SelectedWord(e,op,effect==ScalarEffect::WordAndScc);
        }
        // An unmasked B64 move in covered or quad scope copies a whole
        // pair. Admit only the tag pairs the shared decoder preserves
        // without scalarizing a descriptor or ballot. Conflict slots
        // keep every enclosing save intact; an active arm alone does
        // not reject, because the shared decoder joins its state.
        if (!e.masked && !ps->join &&
            (ps->scope==PixelExecution::Scope::Covered || ps->scope==PixelExecution::Scope::Quad) &&
            (op&0xff80ff00)==0xbe800400) {
            const UINT src=op&255, dst=(op>>16)&127;
            if (src<105 && !(src&1) && dst<106 && !(dst&1) &&
                !e.state.pendingScalar[src] && !e.state.pendingScalar[src+1] &&
                !e.state.pendingScalar[dst] && !e.state.pendingScalar[dst+1]) {
                const UINT pair=wide ? dst&~1u : dst;
                const int loTag=e.state.s[src], hiTag=e.state.s[src+1];
                const auto numericTag=[](int tag) {
                    return tag==compute_detail::rdna::Data || tag==compute_detail::rdna::Aligned16 ||
                           tag==compute_detail::rdna::BoundedOffset ||
                           tag==compute_detail::rdna::LoopInput || tag==compute_detail::rdna::Zero ||
                           tag==compute_detail::rdna::Immediate;
                };
                const bool conflict=pair==ps->expanded || dst+1==ps->expanded ||
                    pair==ps->subset || dst+1==ps->subset ||
                    pair==ps->armPartition || dst+1==ps->armPartition ||
                    std::any_of(ps->parents.begin(),ps->parents.end(),
                        [&](const auto& p){return p.mask==pair || p.mask==dst+1;});
                const bool tablePair=loTag<=compute_detail::rdna::Table &&
                    hiTag==compute_detail::rdna::Zero;
                const bool bufferPair=loTag>=0 && loTag<compute_detail::rdna::HeapBuffer &&
                    hiTag==loTag+1 && (loTag%8==0 || loTag%8==2) &&
                    UINT(loTag)/8<e.out.views.size() &&
                    compute_detail::rdna::IsBufferDescriptor(e.out.views[UINT(loTag)/8].kind);
                const bool rootSrvPair=(e.RootWordAt(src,0) || e.RootWordAt(src,2)) &&
                    hiTag==loTag+1;
                const bool rootConstPair=loTag>=compute_detail::rdna::RootWord &&
                    loTag<compute_detail::rdna::RootSampler && hiTag==loTag+1 &&
                    hiTag<compute_detail::rdna::RootSampler;
                const bool numericPair=numericTag(loTag) && numericTag(hiTag);
                if (!conflict && (tablePair || bufferPair || rootSrvPair || rootConstPair ||
                    numericPair)) {
                    if ((pair==ps->survivors || dst+1==ps->survivors) &&
                        ps->CanReacquireCoverage()) {
                        if (!e.Instruction(op) || !e.valid) return false;
                        ps->saved[pair]=PixelExecution::Scope::Unknown;
                        ps->liveParents.reset(pair);
                        ps->flow.uniform.reset(pair);
                        ps->flow.liveVotes.reset(pair);
                        ps->retiredSurvivors=true;
                        return true;
                    }
                    if (pair!=ps->survivors && dst+1!=ps->survivors) {
                        if (!e.Instruction(op) || !e.valid) return false;
                        ps->saved[pair]=PixelExecution::Scope::Unknown;
                        ps->liveParents.reset(pair);
                        ps->flow.uniform.reset(pair);
                        ps->selectedCopies.reset(dst);
                        return true;
                    }
                }
            }
        }
        // A WQM expansion in Quad scope produces a whole-quad predicate
        // in the destination pair. The shared decoder emits the ballot
        // expansion; register the result in this scope for Intersect.
        if (!e.masked && !ps->join && wide &&
            ps->scope==PixelExecution::Scope::Quad &&
            (op&0xff80ff00)==0xbe800a00u) {
            const UINT dst=(op>>16)&127;
            if (dst>=106 || (dst&1) || e.state.pendingScalar[dst] ||
                e.state.pendingScalar[dst+1]) return false;
            if (!e.Instruction(op) || !e.valid) return false;
            ps->saved[dst]=PixelExecution::Scope::Quad;
            ps->liveParents.reset(dst);
            ps->flow.uniform.reset(dst);
            ps->selectedCopies.reset(dst);
            return true;
        }
        if (ps->outstanding.any() && family==0x3d) ps->mixedLgkm=true;
    }
    // SampleImage validates explicit LOD and gradient forms for VS/MS.
    // SelectedLoad above owns the separate pixel-quad execution rules.
    // The producer flow invalidates GLOBAL_LOAD destinations by their
    // actual DWORD width. The shared load checks the pointer pair,
    // alignment, complete range and vmcnt before exposing a result.
    if (!ps && (op&~0x000c0fffu)==0xdc308000) return e.GlobalCodeLoad(op);
    if (family==0x3d || family==0x38 || family==0x3a ||
        (!ps && ((op>>8)==0xbefd03 || e.GraphicsVccBinary(op))) || ScalarWordEffect(op)!=ScalarEffect::None ||
        ((op&0xff80ff00)==0xbe800400 && e.RootWordAt(op&255,0)) ||
        ((op&0xff80ff00)==0xbe801d00 && e.RootWordAt((op>>16)&127,1)) ||
        (family==0x3c && ((op&0x1000) || !ps || !e.masked)) ||
        (op>>16)==0xbf8c || (op>>16)==0xbfa0 || (op>>16)==0xbf80 ||
        ((op&0xff80ff00)==0xbe800300 && ((op>>16)&127)<106 && (op&255)!=126) ||
        (op>>23)==0x175)
        return e.Instruction(op) && (!ps || !e.hasStore ||
            (ps->scope==PixelExecution::Scope::Covered && !e.masked && !ps->join && !ps->nullPath));
    return false;
}

// The shared waterfall proof substitutes each lane's own key only when
// equality partitions the incoming EXEC and the sole effect is a read.
// Pixel execution additionally owns the whole-quad and discard masks.
bool PixelPartition(Emitter& e, PixelExecution& ps, GraphicsWaveFlow& wave, size_t edge, UINT op)
{
    using Scope=PixelExecution::Scope;
    const bool wide=e.waveSize==64;
    const UINT saveExec=wide ? 0xbe80047eu : 0xbe80037eu;
    const UINT moveExec=wide ? 0xbefe04u : 0xbefe03u;
    if ((!wide && e.waveSize!=32) || !ps.flow.loops.empty() || ps.outstanding.any() ||
        ps.expanded!=UINT_MAX || ps.nullPath || ps.inlineRestore ||
        // Alternate may already have decoded a complete EXP_NULL
        // terminal laid out before this live arm. A pending empty
        // edge still bounds both the latch and the restore.
        (ps.emptyPath && !ps.nullExport && edge+1>=ps.emptyPath)) return false;
    const bool masked=e.masked, nonempty=e.state.nonemptyExec;
    const bool selected=ps.scope==Scope::Selected;
    if (selected) {
        // The EXECNZ latch and its restore both belong to the current
        // EXECZ arm. A bypass must never observe the private SGPRs.
        // A uniform arm can enclose the selection only when its own
        // saved EXEC survives until after the inner restore and join.
        // Inside a selected arm the parent copies are the canonical
        // subset and its aliases: the arm-local save that the uniform
        // arm rule consults is only established outside the arm, so
        // the restore point itself must stay inside the arm instead.
        const bool armSelected=ps.flow.Selected();
        size_t restorePC=SIZE_MAX;
        if (armSelected) {
            UINT rw=0;
            size_t rp=edge+1;
            while (rp<e.code.size()/4 && compute_detail::ReadPod(e.code,rp*4,rw) &&
                   (rw>>16)==0xbf80) ++rp;
            restorePC=rp;
        }
        auto parentSet=ps.selectedCopies|ps.subsetCopies;
        if (ps.subset<106) parentSet.set(ps.subset);
        if (!masked || !ps.CanNest(armSelected) || edge+1>=ps.join ||
            (ps.flow.Open() && (armSelected ? !ps.flow.Contains(restorePC) :
                (ps.localSave==UINT_MAX || !ps.flow.Contains(ps.join+1)))) ||
            !ps.bypass || parentSet.count()<2) return false;
    } else if (ps.join || !ps.parents.empty() || !ps.quadInputs || ps.flow.Selected() ||
               (ps.flow.Open() && (ps.localSave==UINT_MAX || !ps.flow.Contains(edge+1))) ||
               !(ps.scope==Scope::Quad || (ps.scope==Scope::LiveQuad && ps.Live()))) return false;
    const auto quadOperands=selected && !ps.WholeQuads() ? ps.QuadOperands(e) : e.state.v;
    const auto parent=[&](UINT reg) {
        if (reg>=106 || !e.IsPredicate(reg) || e.state.pendingScalar[reg] ||
            (wide && e.state.pendingScalar[reg+1])) return false;
        if (selected) return (ps.selectedCopies.test(reg) || ps.subsetCopies.test(reg) ||
                              reg==ps.subset) && ps.selectedPredicates.test(reg);
        if (ps.flow.Open() && reg!=ps.localSave && !ps.localCopies[reg]) return false;
        return ps.Mask(e,reg)==ps.scope && (!masked || ps.liveParents[reg]);
    };
    wave.partition=GraphicsWaveFlow::Partition{edge};
    auto& group=*wave.partition;
    PixelFlow::Predicates innerCopies;
    size_t innerEdge=SIZE_MAX;
    UINT consumed=UINT_MAX;
    // Keep the key, descriptor snapshot and dimensions query inside
    // EXEC. For a sub-quad mask only the image decoder may guard the
    // sample, after it has evaluated the gradients on all four lanes.
    if (masked) e.body+="if(active){\n";
    while (e.pc<=edge) {
        // The outer class can select either the sampler or the SRV.
        // Enter only at a decoded latch target with two copies of the
        // exact EXEC selected by the first key.
        if (const auto it=wave.partitions.find(e.pc-1);it!=wave.partitions.end() && it->second!=edge) {
            if (it->second>=edge || innerCopies.count()!=2 || !group.SplitKey()) return false;
            innerEdge=it->second;
        }
        if (innerEdge!=SIZE_MAX && e.pc>innerEdge) {
            if (e.pc!=innerEdge+1 || op>>16!=0xbf89 || !group.drained || !group.read) return false;
            do {
                op=e.Next();
                if (!e.valid || e.pc>edge) return false;
                if (op>>16!=0xbf80) break;
                if (!e.Instruction(op)) return false;
            } while (true);
            const UINT src=op&255;
            if (op>>8!=moveExec || src>=106 || !innerCopies[src] || !e.IsPredicate(src) ||
                !e.Instruction(op)) return false;
            innerCopies.reset();
            innerEdge=SIZE_MAX;
            group.drained=false;
            op=e.Next();
            continue;
        }
        if ((op&0xff80ffff)==saveExec) {
            const UINT dst=(op>>16)&127;
            const auto occupied=[&](UINT reg) {
                return group.writes[reg] && (reg!=group.scalar || !group.CapturedOffset(e,reg));
            };
            if (!group.selected || group.samplerKey!=UINT_MAX || group.read ||
                !ps.CanSave(e,dst) || occupied(dst) || (wide && occupied(dst+1)) ||
                innerCopies.count()>=2 || !e.Instruction(op)) return false;
            innerCopies.set(dst);
            group.writes.set(dst);
            if (wide) group.writes.set(dst+1);
            ps.saved[dst]=Scope::Unknown;
            ps.selectedCopies.reset(dst);
            op=e.Next();
            continue;
        }
        if (op>>16==0xd54e) {
            if (!group.ReadImageExtent(e,op)) return false;
            op=e.Next();
            continue;
        }
        if (GraphicsWaveFlow::Partition::Drains(e,op)) {
            const UINT remaining=(op>>16)&127;
            if (innerEdge!=SIZE_MAX) {
                if (remaining>=106 || !innerCopies[remaining]) return false;
                innerCopies.reset(remaining);
            } else {
                if (!parent(remaining)) return false;
                consumed=remaining;
            }
            wave.masks[remaining]=wave.exec;
            ps.saved[remaining]=Scope::Unknown;
            ps.liveParents.reset(remaining);
            ps.selectedCopies.reset(remaining);
            ps.subsetCopies.reset(remaining);
            if (remaining==ps.subset) ps.subset=UINT_MAX;
            ps.flow.uniform.reset(remaining);
        }
        const bool quadRead=selected && op>>26==0x3c;
        if (quadRead) e.body+="}\n";
        if (!wave.PartitionInstruction(e,op,&quadOperands) || !e.valid || e.pc>edge) return false;
        if (quadRead) e.body+="if(active){\n";
        op=e.Next();
    }
    if (innerEdge!=SIZE_MAX || innerCopies.any() ||
        (group.sampler!=UINT_MAX && group.samplerKey==UINT_MAX)) return false;
    // The last class's SGPR values cannot escape this lowering. Also
    // forget the PS-specific tags for either half of an overwritten pair.
    const auto& writes=wave.partition->writes;
    for (UINT i=0;i<106;++i) if (writes[i]) {
        const UINT pair=wide ? i&~1u : i;
        if (pair==ps.survivors || pair==ps.localSave || (selected && !ps.TemporaryWord(e,i))) return false;
        ps.saved[pair]=Scope::Unknown;
        ps.liveParents.reset(pair);
        ps.flow.uniform.reset(pair);
    }
    if (!wave.PartitionInstruction(e,op) || !e.valid || !wave.restore) return false;
    UINT restore=e.Next();
    while (e.valid && (restore>>16)==0xbf80) {
        if (!e.Instruction(restore)) return false;
        restore=e.Next();
    }
    if (!selected && !ps.flow.arms.empty()) {
        auto& arm=ps.flow.arms.back();
        // A scalar diamond can jump directly to the other waterfall's
        // restore. Lower the same MOV on each incoming edge while its
        // saved mask still has a unique owner. Both edges must prove it.
        if (restore>>16==0xbf82) {
            const size_t target=e.pc+(restore&65535);
            if (wave.pixelRestore || arm.alternate || e.pc!=arm.end ||
                (restore&0x8000) || target<=e.pc ||
                (ps.flow.arms.size()>1 && target>=ps.flow.arms[ps.flow.arms.size()-2].end) ||
                !ReadPod(e.code,target*4,restore)) return false;
            wave.pixelRestore=target;
            --e.pc; // The ordinary branch decoder owns the alternate arm.
        } else if (wave.pixelRestore && *wave.pixelRestore==e.pc-1) {
            if (!arm.alternate || arm.end!=e.pc-1) return false;
            arm.end=e.pc;
            wave.pixelRestore.reset();
        } else if (e.pc>arm.end) return false;
    } else if (selected && e.pc>ps.join) return false;
    if (!e.valid || (restore>>8)!=moveExec || !parent(restore&255) ||
        !e.Instruction(restore)) return false;
    wave.restore.reset();
    if (!selected && ps.flow.Open()) {
        // A scalar arm owns the original EXEC copy and its duplicates.
        // Either can be the draining mask, but both identities must be
        // consumed before PixelExecution merges with another arm.
        if (consumed!=ps.localSave && (restore&255)!=ps.localSave) return false;
        ps.localCopies.set(ps.localSave);
        ps.localSave=UINT_MAX;
    }
    if (selected) ps.localCompare=true; // SCC is undefined on the bypass
    e.masked=masked;
    e.state.nonemptyExec=nonempty;
    if (masked) e.body+="}scc=false;\n"; // empty EXEC at the final latch
    return e.valid;
}

// DXC builds a branch and a merge for each masked assignment. Coalesce
// adjacent single-statement VGPR writes after all split insertions and
// loop retries, when no live offsets into the body can be invalidated.
// Every other line terminates the run, including an EXEC change, a
// declaration or a derivative. No expression moves outside its guard.
void AppendPixelBody(std::string& source, std::string_view body)
{
    constexpr std::string_view guard="if(active) ";
    bool open=false;
    while (!body.empty()) {
        const auto end=body.find('\n');
        const auto line=body.substr(0,end==body.npos ? body.size() : end+1);
        body.remove_prefix(line.size());
        const bool write=line.starts_with("if(active) v[") && line.ends_with(";\n") &&
            line.find_first_of(";{}")==line.size()-2;
        if (write!=open) {
            source+=write ? "if(active){\n" : "}\n";
            open=write;
        }
        source+=write ? line.substr(guard.size()) : line;
    }
    if (open) source+="}\n";
}

bool Lower(Program& program, Stage stage, Bytes container, Bytes psv, std::string& source,
           UINT& varyingRows, GraphicsSignature& signature, UINT consumerFlatRows)
{
    if (stage==Stage::Amplification) {
        varyingRows=0;
        return LowerAmplification(program,psv,source,signature);
    }
    const bool mesh=stage==Stage::Mesh, vertex=stage==Stage::Vertex, pixel=stage==Stage::Pixel;
    GraphicsLinkage link;
    PixelExports outputs;
    PixelExecution execution;
    MeshExports geometry;
    MeshPayload payload;
    GraphicsWaveFlow waveFlow{stage};
    compute_detail::ImageProgram resources;
    Emitter e{program,resources};
    if (!link.Read(program.io,stage,container) || (pixel && !outputs.Prepare(program,container)) ||
        !e.schedule.GraphicsTable(e.code) ||
        (pixel && !execution.flow.Prepare(e,waveFlow.partitions))) return false;
    if (e.schedule.tableStart) e.state.codeFacts=std::make_shared<compute_detail::rdna::CodeFacts>();
    // Keep the producer's guest export mapping independent of the PS.
    // Only the host declaration uses the consumer interpolation mode.
    signature.flatRows=pixel ? (link.flat & ~link.halfRows) : consumerFlatRows;
    link.outputFlat=consumerFlatRows;
    e.graphicsStage=true;
    e.pixelShader=pixel;
    UINT flags=0;
    source=registerHelpers;
    if (!ReadPod(program.payload,program.record+20,flags) ||
        !GraphicsBindings(e,psv,stage,source,signature,container))
        return false;
    e.waveSize=(flags&32) ? 32 : 64;
    std::string args;
    if (vertex) {
        args="uint id:SV_VertexID,uint instance:SV_InstanceID";
        // A failed read has already published a queue error. Terminate
        // before dereferencing it, poison every output and cull the
        // primitive with a NaN position. Never substitute a guest value.
        e.vertexFaultExit="pos=asfloat(0x7fc00000u);";
        for (UINT rows=link.rows;rows;rows&=rows-1) {
            const UINT row=std::countr_zero(rows);
            e.vertexFaultExit+="attr"+to_string(row)+
                ((link.halfRows&(1u<<row)) ? "=~0u;" : "=asfloat(0x7fc00000u);");
        }
        if (link.clipMask) e.vertexFaultExit+="clipValue=-1.0f;";
        e.vertexFaultExit+="return;";
        e.Put(0,"id");
        e.Put(3,"instance");
        // Both system values are integer DWORDs. Their ranges still
        // depend on the draw, so they provide no static address bound.
        if (e.state.codeFacts) e.state.EditCodeFacts().origins.integer.set(0).set(3);
    } else if (mesh) {
        if (!geometry.Prepare(e,psv) || !payload.Prepare(e,psv,source,signature.payloadBytes)) return false;
    } else {
        if (link.rows && !execution.InitParameter(e,flags)) return false;
        args=link.PixelInputs(e,outputs.depthKind==67 || outputs.depthKind==68);
        if (link.barycentrics) execution.profile=PixelProfile::Barycentrics;
    }
    using HalfMode=GraphicsLinkage::HalfMode;
    size_t parameterEnd=0, modeEnd=0;
    bool ended=false, dummy=false, position=false, distance=false, fetched=false;
    std::array<UINT,256> partial{};
    const auto partialPair=[&]() {
        return std::any_of(partial.begin(),partial.end(),[](UINT i){return i!=0;});
    };
    UINT written=0;
    // An EXP inside a duplicated arm copy assigns the hoisted
    // declaration inserted after decoding instead of declaring a
    // block-local copy that later arms cannot reach.
    bool armExport=false;
    while (e.pc<e.code.size()/4) {
        // A bypass cannot inherit a partial pair or the M0 loaded by
        // its sibling. Check before Begin consumes the join information.
        if (pixel && (execution.join==e.pc || execution.flow.latches.contains(e.pc) || (!execution.flow.arms.empty() &&
            execution.flow.arms.back().end==e.pc)) && partialPair()) return false;
        // Expire a local M0 proof before a latch can rewind the PC.
        // A dominating load outside this loop retains its wider scope.
        if (pixel && e.pc>=parameterEnd) parameterEnd=0;
        if (pixel && !execution.flow.loops.empty()) {
            const bool writes=partial[0] || partial[1] || e.state.v[0] || e.state.v[1] ||
                              e.state.PendingVector(0) || e.state.PendingVector(1);
            for (auto& loop:execution.flow.loops) {
                loop.writesBary|=writes;
                if (loop.readsBary && loop.writesBary) return false;
            }
        }
        // MODE is wave-wide. An EXECZ bypass may have kept the old
        // rounding direction. Require an explicit reset before using
        // another rounded half result after the first such join.
        if (modeEnd && e.pc>=modeEnd) {
            execution.flow.rounding=HalfMode::Ambiguous;
            modeEnd=0;
        }
        if (pixel && !execution.Begin(e)) return false;
        if (pixel) link.halfMode=execution.flow.rounding;
        if (!pixel && !waveFlow.Begin(e)) return false;
        if (mesh && !geometry.Observe(e,waveFlow)) return false;
        const UINT op=e.Next();
        if (!e.valid || e.body.size()>compute_detail::rdna::kMaxNativeSourceBytes) return false;
        // READLANE and WRITELANE ignore EXEC. A scalar spill before WQM
        // does not restrict unrelated inputs to covered lanes. DefineVector
        // still removes the entire sparse VGPR from the numeric read set.
        if (pixel && execution.scope==PixelExecution::Scope::Covered &&
            (op>>30)!=2 && (op>>26)!=0x3d && (op>>16)!=0xd580 && op!=0x7e000000 &&
            (op>>17)!=(0xd760u>>1))
            execution.coveredWrites=true;
        // A partition entry is owned by PixelPartition and its own
        // Open-arm checks below; the blanket rejection applies only
        // to non-partition terminators inside an open arm. An EXP or
        // END that is the remaining suffix of the innermost arm is
        // the copied epilogue of a duplicated region: it terminates
        // only this arm copy, so later copies still decode.
        bool armEpilogue=false;
        if (pixel && execution.flow.Open() && !execution.flow.arms.empty() &&
            (op==0xbf810000 || (op>>26)==0x3e)) {
            const size_t armEnd=execution.flow.arms.back().end;
            bool suffix=true;
            for (size_t pc2=e.pc-1;pc2<armEnd;) {
                UINT w=0;
                if (!ReadPod(e.code,pc2*4,w)) { suffix=false; break; }
                if (w==0xbf810000) break;
                if (w==0xbf800000) { ++pc2; continue; }
                if ((w>>26)==0x3e) { pc2+=2; continue; }
                suffix=false;
                break;
            }
            armEpilogue=suffix && e.pc-1<armEnd;
        }
        execution.epilogueExport=armEpilogue && (op>>26)==0x3e;
        if (execution.flow.Open() && (op==0xbf810000 || (op>>26)==0x3e) &&
            !(pixel && waveFlow.partitions.contains(e.pc-1)) && !armEpilogue) return false;
        if (pixel && !execution.flow.loops.empty() && (op>>8)==0xbefc03 &&
            (!link.rows || (op&255)>=106)) return false;
        if (pixel && ((op>>16)==0xbf82 || (op>>18)==(0xbf84u>>2)) && partialPair()) return false;
        if (ended) {
            if (op!=0xbf9f0000) return false;
            continue;
        }
        if (pixel && !waveFlow.partitions.empty()) {
            const auto it=waveFlow.partitions.find(e.pc-1);
            if (it!=waveFlow.partitions.end()) {
                if (partialPair() || !PixelPartition(e,execution,waveFlow,it->second,op)) return false;
                continue;
            }
        }
        if (!pixel) {
            bool handled=false;
            if (mesh && (op&0xff80ffffu)==0xbe8025c1u) {
                LaneReduction<64> reduction;
                if (!geometry.Reduce(e,waveFlow,(op>>16)&127,reduction)) return false;
                continue;
            }
            if (vertex && e.waveSize==64 && (op&0xff80ffffu)==0xbe8025c1u) {
                LaneReduction<64> reduction;
                if (!LowerVertexReduction(e,waveFlow,(op>>16)&127,reduction)) return false;
                continue;
            }
            if (!waveFlow.Instruction(e,op,handled) || !e.valid) return false;
            if (handled) continue;
            if (mesh && (!payload.Instruction(e,op,handled) || !e.valid)) return false;
            if (handled) continue;
            if (mesh && (op==0xbf900009 || (op>>8)==0xbefc03 || (op>>23)==0x175 || (op>>26)==0x36 ||
                (op&0xff80ff00)==0xbe801000 ||
                (op>>16)==0xd765 || (op>>16)==0xd766 || (op&0xff80ffff)==0x9380ff03 ||
                ((op&0xfe01ff00)==0x7e000500 && (e.state.v[op&255] ||
                 ((op&255)==5 && !e.state.payloadLow[5] && !e.state.payloadHigh[5]))))) {
                if (!geometry.Instruction(e,op,waveFlow) || !e.valid) return false;
                continue;
            }
        }
        if (op==0xbf810000) {
            if (armEpilogue) {
                // This copy terminates its own arm; later copies in
                // the duplicated layout still decode normally.
                e.body+="return;\n";
                continue;
            }
            // A final vertex prefix may leave EXEC narrowed. The Mesh
            // flow and export checks own its reconvergence and coverage.
            if (mesh) ended=true;
            else if (!execution.End(e,ended)) return false;
            continue;
        }
        if ((op&0xffffe000)==0xf8000000) {
            const UINT extra=e.Next(), slot=(op>>4)&63, mask=op&15;
            if (mesh) {
                if (!e.valid || !geometry.Export(e,link,op,extra,waveFlow)) return false;
                continue;
            }
            const UINT width=std::popcount(mask);
            if (!e.valid || (op&0x400) || !execution.Export(e,op)) return false;
            if (execution.nullPath) {
                if (extra) return false;
                continue;
            }
            if (execution.epilogueExport && op==0xf8001890) {
                outputs.nullExport=true;
                e.body+="return;\n";
                continue;
            }
            if (pixel && op==0xf8001890) {
                // Require an observable operation on the live edge.
                // The empty-wave kill terminal was handled above.
                const bool kill=outputs.coverageOnly && execution.discarded;
                const bool store=outputs.storeOnly && outputs.writesUav && !execution.discarded;
                UINT end=0;
                if ((!kill && !store) || outputs.nullExport || extra ||
                    !ReadPod(e.code,e.pc*4,end) || end!=0xbf810000) return false;
                outputs.nullExport=true;
                continue;
            }
            if (!width || mask!=(1u<<width)-1) return false;
            if (vertex && (slot==13 || slot>=32)) {
                if (slot==32 && mask==15 && !link.rows && !dummy) {
                    dummy=true;
                    for (UINT i=0;i<4;++i) e.Read(256+((extra>>(8*i))&255),0);
                    if (!e.valid) return false;
                } else if (!link.ExportParameters(e,slot,mask,extra,written,distance,false)) return false;
                continue;
            }
            std::string value="uint"+to_string(width)+"(";
            for (UINT i=0;i<width;++i) {
                if (i) value+=",";
                value+=e.Read(256+((extra>>(8*i))&255),0);
            }
            if (!e.valid) return false;
            value+=")";
            // Snapshot at EXP, before subsequent register writes.
            if (!pixel && slot==12 && width==4 && !position) {
                position=true;
                e.body+="pos=asfloat("+value+");\n";
            } else if (pixel && slot<8 && execution.epilogueExport) {
                if (!outputs.widths[slot]) {
                    outputs.widths[slot]=width;
                    outputs.slots|=1u<<slot;
                    armExport=true;
                }
                e.body+="exported"+std::to_string(slot)+"="+value+";\n";
            } else if (pixel && slot<8 && !outputs.widths[slot]) {
                outputs.slots|=1u<<slot;
                outputs.widths[slot]=width;
                e.body+="uint"+to_string(width)+" exported"+to_string(slot)+"="+value+";\n";
            } else if (pixel && slot==8 && width==1 && execution.epilogueExport) {
                outputs.depth=true;
                e.body+="depth=asfloat("+value+");\n";
            } else if (pixel && slot==8 && width==1 && !outputs.depth) {
                outputs.depth=true;
                e.body+="depth=asfloat("+value+");\n";
            } else return false;
            continue;
        }
        if (vertex && op==0xbe842104) {
            // S_SWAPPC_B64 s[4:5],s[4:5] calls the input fetch program.
            if (fetched || !link.Fetch(program.io,container,e,args,signature)) return false;
            fetched=true;
            continue;
        }
        if (pixel && link.rows && (op&0xffffff00)==0xbefc0300 && (op&255)<106) {
            if (!execution.LoadParameter(e,op&255,true)) return false;
            // Every proven primitive mask denotes the same input. A
            // reload never invalidates an earlier dominating definition.
            size_t end=execution.join ? execution.join : std::string::npos;
            if (!execution.flow.arms.empty()) end=std::min(end,execution.flow.arms.back().end);
            if (!execution.flow.loops.empty()) end=std::min(end,execution.flow.loops.back().end);
            parameterEnd=std::max(parameterEnd,end);
            continue;
        }
        if (pixel && link.halfSlots && (op==0xba800881 || op==0xbfa40000)) {
            const bool local=execution.scope==PixelExecution::Scope::Selected && execution.join;
            if (!execution.flow.loops.empty() || execution.flow.Selected() ||
                (local && !execution.flow.Contains(execution.join)) ||
                (!local && (execution.join || !execution.parents.empty() ||
                (e.masked && !execution.Live())))) return false;
            // S_ROUND_MODE 0 also resets the half mode after a MODE write.
            const UINT mode=op==0xba800881 ? e.Next() : 0;
            if (!e.valid || (mode!=0 && mode!=3)) return false;
            const auto next=mode==3 ? HalfMode::TowardZero : HalfMode::NearestEven;
            if (local && next!=link.halfMode)
                modeEnd=modeEnd ? std::min(modeEnd,execution.join) : execution.join;
            execution.flow.rounding=next;
            e.usesTruncation|=next==HalfMode::TowardZero;
            continue;
        }
        if (pixel && ((op>>26)==0x32 || (op>>16)==0xd742 || (op>>16)==0xd75a)) {
            // Interpolate uses Put for the completed value, preserving
            // inactive pixels. Only a bounded EXECZ region can use it.
            const bool local=execution.scope==PixelExecution::Scope::Selected && execution.join;
            // A complete P1/P2 pair can execute on every iteration
            // using the same primitive mask and untouched barycentrics.
            if ((op>>26)!=0x32 || ((op>>16)&3)!=2) {
                for (auto& loop:execution.flow.loops) {
                    if (loop.writesBary) return false;
                    loop.readsBary=true;
                }
            }
            if ((e.masked && !execution.Live() && !local) ||
                e.pc>parameterEnd || !link.Interpolate(e,op,partial)) return false;
            // Interpolate has checked MOV(P0) against the flat signature.
            if (op>>26==0x32 && ((op>>16)&3)==2 && execution.WholeQuads())
                e.state.quadUniform.set((op>>18)&255);
            continue;
        }
        // Inspect each pixel write in its own EXEC scope. A prior covered
        // write must not turn a later quad load into a side effect. Mesh
        // keeps the cumulative bit for its group-barrier validation.
        if (pixel) e.hasStore=false;
        bool quadOnly=false;
        UINT uniformWidth=1;
        const UINT uniformWrite=pixel ? execution.UniformWrite(e,op,uniformWidth,quadOnly) : UINT_MAX;
        if (!link.AllowsRounding(op) ||
            !RegisterInstruction(e,op,pixel ? &execution : nullptr,partial)) return false;
        // A decoded SMEM operation updates only the scalar scoreboard.
        // A VGPR already holding a uniform value keeps it across the load.
        if (pixel && (op>>26)==0x3d && execution.selectedUniform.any())
            execution.uniformEnd=e.pc;
        if (pixel && e.hasStore) outputs.writesUav=true;
        if (uniformWrite!=UINT_MAX) {
            auto& agreement=quadOnly ? e.state.quadUniform : e.state.uniform;
            for (UINT i=0;i<uniformWidth;++i) agreement.set(uniformWrite+i);
        }
        if (!e.valid) return false;
        // P1 values are deliberately absent from the definite-assignment
        // set. A write to any such register breaks the pair.
        for (UINT i=0;i<partial.size();++i) if (partial[i] && e.state.v[i]) return false;
    }
    if (!ended || execution.flow.Open() || waveFlow.Open() || partialPair()) return false;
    if (e.accessed.count()!=resources.views.size()) {
        // Missing accesses require a complete physical dictionary and an
        // untouched read-only table entry. Never infer a dead root VA or UAV.
        if ((!mesh && !pixel) || !ProveGraphicsDictionary(e,container,flags>>16,signature,mesh)) return false;
    } else if (!mesh && (vertex || !resources.views.empty())) {
        // VS packs fetch metadata above its user SGPR count. A partial
        // dictionary permits exact RTS0 matching, never table expansion.
        ProveGraphicsDictionary(e,container,(flags>>16)&255u,signature,false);
    }
    // Validate the capabilities actually required by the lowered operations.
    // A typed 64-bit atomic requires both Int64Ops and AtomicInt64OnTypedResource.
    const bool directResources=resources.directBufferRead || resources.directTextureRead;
    UINT required=(!resources.directSamplerSlots.empty() || resources.dynamicSampler ? 0x04000000u : 0u) |
                  (directResources ? 0x02000000u : 0u);
    for (const auto& view:resources.views) if (view.atomic64) required|=0x00408000u;
    if (required) {
        Bytes sfi;
        UINT features=0;
        if (!translated_shader_cache::detail::FindDxbcChunk(container,"SFI0",sfi) ||
            !ReadPod(sfi,0,features) || (features&required)!=required) return false;
    }
    if (resources.dynamicSampler) {
        if (!pixel) return false;
        signature.dynamicSampler=true;
    }
    if (vertex && resources.registerFaults) signature.vertexFaults=true;
    // Validation declarations must precede the heap helpers, whose
    // checkImage definition already references registerFaults.
    if (resources.dynamicSampler || signature.vertexFaults) {
        compute_detail::rdna::AppendValidationHelpers(resources,source,translated_shader_cache::kNativeRootBoundSpace);
    }
    // Heap bases can be carried by shared stage prologues. A direct
    // resource access additionally needs a validated runtime heap lease.
    if (directResources) {
        signature.directBufferRead=resources.directBufferRead;
        signature.directTextureRead=resources.directTextureRead;
        compute_detail::rdna::AppendHeapHelpers(resources,source,translated_shader_cache::kNativeRootBoundSpace);
        e.body.insert(0,"uint heapOffset[26];\n");
    }
    if (armExport) {
        std::string decl;
        for (UINT slot=0;slot<8;++slot)
            if (outputs.slots&(1u<<slot))
                decl+="uint"+std::to_string(outputs.widths[slot])+" exported"+std::to_string(slot)+";\n";
        e.body.insert(0,decl);
    }
    if (!e.AppendCodeTable(source) || !FinishGraphicsBindings(e,source,signature)) return false;
    signature.layout.views=std::move(resources.views);
    signature.layout.samplers=std::move(resources.directSamplerSlots);
    if (vertex) link.PackOutputs(e.body,false);
    if (vertex) {
        if (!position || written!=link.slots || fetched!=bool(link.fetchCount) ||
            distance!=bool(link.clipMask)) return false;
        args+=",out float4 pos:SV_Position";
        if (link.rows) args+=","+link.Parameters(true);
        if (link.clipMask) args+=",out "+link.ClipDeclaration();
    } else if (mesh) {
        if (!geometry.Finish(e,link)) return false;
        signature.meshExportFaults=geometry.checkExports;
    } else if (!outputs.Finish(args,e.body,signature)) return false;
    varyingRows=link.Key();
    signature.varyingMasks=link.channels;
    signature.clipRows=link.clipRows;
    signature.cullRows=link.cullRows;
    signature.compactClip=link.compactClip;
    signature.halfRows=link.halfRows;
    if (e.usesTruncation) source+=truncateHelper;
    signature.pixelProfile=execution.profile;
    const bool includeHelpers=execution.profile==PixelProfile::HelperWaves;
    if (includeHelpers) source+="[WaveOpsIncludeHelperLanes]\n";
    if (execution.coveredCollective)
        e.body.insert(0,includeHelpers ? "bool rasterLane=!IsHelperLane();\n" : "bool rasterLane=true;\n");
    if (execution.prefixHigh!=SIZE_MAX) return false;
    if (execution.usesQuadPrefix) {
        // Resolve corner identity before divergence, including helpers.
        // Hardware wave numbering need not follow screen-space order.
        e.body.insert(0,"uint pixelId=WaveGetLaneIndex();\n"
                        "uint corner0=QuadReadLaneAt(pixelId,0),corner1=QuadReadLaneAt(pixelId,1),"
                        "corner2=QuadReadLaneAt(pixelId,2);\n"
                        "uint pixelCorner=pixelId==corner0?0u:pixelId==corner1?1u:pixelId==corner2?2u:3u;\n");
    }
    if (pixel && outputs.earlyDepth) source+="[earlydepthstencil]\n";
    source+=mesh ? geometry.Entry(link,signature.payloadBytes!=0) : "void main("+args+")";
    const std::string_view opening=e.usesVccWords ?
        "{uint s[108],v[256],m0;bool mask[108],active=true,scc;\n" :
        "{uint s[106],v[256],m0;bool mask[108],active=true,scc;\n";
    const auto bytes=source.size()+opening.size()+e.body.size()+1;
    if (bytes>compute_detail::rdna::kMaxNativeSourceBytes) return false;
    source.reserve(bytes);
    source+=opening;
    // Small programs do not warrant a second pass over the body.
    if (pixel && e.body.size()>=128*1024) AppendPixelBody(source,e.body);
    else source+=e.body;
    source+='}';
    return true;
}

} // namespace

HRESULT GraphicsStageBucket::Entry::Resolve(HostCode& out) const noexcept
try {
    out.reset();
    std::lock_guard lock(compileMutex);
    if (!code) {
        if (source.empty()) return DXGI_ERROR_UNSUPPORTED;
        HostCode candidate;
        // Retain the input until validation succeeds, including failures
        // that a later request can retry after memory pressure subsides.
        const HRESULT hr=Compile(source,stage,needs66,candidate,signature.pixelProfile);
        if (FAILED(hr)) return hr;
        if (!candidate || candidate->empty()) return E_FAIL;
        code=std::move(candidate);
        std::string{}.swap(source);
        if (bucket) bucket->ReplaceSourceCost(*this,code->size());
    }
    out=code;
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

GraphicsStageBucket::Hit PrepareGraphics(const D3D12_SHADER_BYTECODE& bc, Stage stage,
                                         UINT consumerFlatRows) noexcept
try {
    if (!bc.pShaderBytecode || (stage!=Stage::Vertex && stage!=Stage::Pixel &&
                               stage!=Stage::Mesh && stage!=Stage::Amplification))
        return {};
    if (consumerFlatRows && stage!=Stage::Vertex && stage!=Stage::Mesh) return {};
    // Different streams routinely share a stage. A hash chooses a bucket,
    // but reuse requires equal stage, consumer packing and guest bytes.
    // No caller pointer, root, PSO or device is retained by this cache.
    static std::array<GraphicsStageBucket, GraphicsStageBucket::bucketCount> buckets;
    const std::string_view bytes(static_cast<const char*>(bc.pShaderBytecode), bc.BytecodeLength);
    auto& bucket = buckets[std::hash<std::string_view>{}(bytes) % buckets.size()];
    const auto hit=bucket.GetOrBuild(stage,bytes,consumerFlatRows,[&](GraphicsStageBucket::Entry& entry) {
        const Bytes container{static_cast<const uint8_t*>(bc.pShaderBytecode), bc.BytecodeLength};
        const auto chunks = compute_detail::ParseDxbcContainer(container);
        Program program{};
        if (!chunks.valid) return false;
        const HRESULT hr = Unpack(chunks.dxilChunk, stage, program);
        if (FAILED(hr) && hr != DXGI_ERROR_UNSUPPORTED) return false;
        std::string source;
        auto& rows=entry.rows;
        auto& io=entry.signature;
        const bool supported = SUCCEEDED(hr) && Lower(program,stage,container,chunks.psv0Chunk,source,rows,io,consumerFlatRows);
        // Cache deterministic rejections, never compiler or allocation failures.
        // Typed 64-bit texture atomics need SM 6.6 even on an ordinary
        // descriptor table. Keep root heap flags independent of the target.
        const bool needs66=io.dynamicSampler || !io.layout.samplers.empty() || io.directBufferRead || io.directTextureRead ||
            std::any_of(io.layout.views.begin(),io.layout.views.end(),[](const auto& v){return v.atomic64;});
        if (supported) {
            entry.source=std::move(source);
            entry.needs66=needs66;
        }
        return true;
    });
    return hit && hit->sourceBytes ? hit : nullptr;
} catch (...) {
    return {};
}

bool TranslateGraphics(const D3D12_SHADER_BYTECODE& bc, Stage stage, HostCode& out, UINT& varyingRows,
                       GraphicsSignature* signature, UINT consumerFlatRows) noexcept
try {
    out.reset();
    varyingRows=UINT_MAX;
    if (signature) *signature={};
    const auto hit=PrepareGraphics(bc,stage,consumerFlatRows);
    if (!hit || FAILED(hit->Resolve(out))) return false;
    varyingRows=hit->rows;
    if (signature) *signature=hit->signature;
    return true;
} catch (...) {
    return false;
}

} // namespace pc_compat::native_shader
