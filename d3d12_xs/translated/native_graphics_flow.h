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
    enum class Kind { Unknown, All, Uniform, First, Prefix, ValidFirst, Subset, ActiveMask };
    struct Scope {
        Kind kind=Kind::Unknown;
        UINT lane=UINT_MAX, count=UINT_MAX, filter=UINT_MAX;
        size_t definition=0;
        bool operator==(const Scope&) const = default;
        bool Scalar() const { return kind==Kind::All || kind==Kind::Uniform; }
    };
    using Masks=std::array<Scope,107>;
    enum class Branch { Scalar, Else, Exit, Exec, Null, Subset, Complement, Predicated };
    struct Arm {
        size_t end;
        Branch branch;
        State incoming;
        Masks masks;
        Scope parent{};
        std::bitset<108> scalarWrites{};
        bool writesM0=false;
        std::string continuation;
        bool inverse=false;
        std::bitset<256> uniformAtSplit{};
    };
    Scope exec{Kind::All};
    Masks masks{};
    std::vector<Arm> arms;
    std::optional<Scope> narrowing, restore;
    std::unique_ptr<Arm> alternate;
    // A narrowed vertex/primitive producer can be consumed under the
    // same upper bound (including a further whole-wave restriction).
    struct Definition { UINT lane, count; std::bitset<256> words; };
    std::vector<Definition> definitions;
    UINT nullMask=UINT_MAX;
    bool deferredBarrier=false;
    // MeshExports supplies the source version before each instruction.
    // A generic compare with an immediate need not compare a lane ID.
    bool laneCompare=false;
    // Full-wave facts live on State. These facts hold on this EXEC
    // only, and intersect across edges selected by a uniform vote.
    std::bitset<256> localUniform;

    bool Full() const { return exec.kind==Kind::All; }
    bool First(UINT lane) const
    {
        return arms.size()==1 && (arms.front().branch==Branch::Exec ||
               arms.front().branch==Branch::Predicated) &&
               exec.kind==Kind::First && exec.lane==lane;
    }
    bool Prefix(UINT lane, UINT count) const
    {
        return exec.kind==Kind::Prefix && exec.lane==lane && exec.count==count;
    }
    UINT Filter() const { return exec.filter; }
    UINT NullMask() const { return nullMask; }
    bool NullPath() const { return nullMask!=UINT_MAX; }
    bool Open() const { return !arms.empty() || deferredBarrier || narrowing || restore || alternate; }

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
        if (arm.branch==Branch::Scalar || arm.branch==Branch::Else || arm.branch==Branch::Exit)
            localUniform=(localUniform|e.state.uniform) &
                         (arm.uniformAtSplit|arm.incoming.uniform);
        else localUniform.reset();
        e.state.Merge(arm.incoming);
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

    bool Begin(Emitter& e)
    {
        laneCompare=false;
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
                } else arms.push_back({limit,Branch::Predicated,e.state,masks,*narrowing});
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
                if ((next&0xffffff00)==0xbefe0400 || (next&0xffffff00)==0x8afe7e00)
                    arms.back().end=e.pc;
                else if (e.pc>=arms.back().end || ((next>>31) && next>>26!=0x35 &&
                         next>>26!=0x33 && next>>16!=0xbf80 && !move && !combine &&
                         !(next>>26==0x36 && !vertex && exec.kind==Kind::First))) return false;
            }
        }
        while (!arms.empty() && e.pc>=arms.back().end) {
            auto& arm=arms.back();
            if (e.pc!=arm.end) return false; // target in an extension word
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
                    // EXEC partitions lanes, not the wave's scalar scoreboard.
                    // A sibling must still wait before overwriting an SMEM result.
                    e.state.pendingScalar |= alternate->incoming.pendingScalar;
                    DiscardWrites(*alternate,e);
                    arms.pop_back();
                    e.body+="}\n";
                    break;
                }
                if ((next&0xffffff00)!=0xbefe0400) return false;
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
                if (domain.kind==Kind::Prefix && domain.filter==UINT_MAX)
                    definitions.push_back({domain.lane,domain.count,e.state.v & ~arm.incoming.v});
                if (restore) restore=Scope{Kind::All};
            } else if (restore) return false;
            if (arm.branch==Branch::Null) nullMask=UINT_MAX;
            Join(arm,e);
            if (!arm.continuation.empty()) {
                // Finish the guarded part of the else arm. The first arm
                // always reaches the shared tail. The second may bypass it.
                e.body+="}\n}\nif("+arm.continuation+"){\n";
            } else e.body+="}\n";
            arms.pop_back();
        }
        e.guarded=!arms.empty();
        // A singleton allocation fallback may rendezvous before exporting
        // a null primitive. Its exports are staged privately until Finish.
        // Move the rendezvous past private work only, to converged control.
        if (deferredBarrier && Full() && arms.empty()) {
            e.body+="GroupMemoryBarrierWithGroupSync();\n";
            deferredBarrier=false;
        }
        return true;
    }

    bool Jump(Emitter& e, UINT op)
    {
        const UINT kind=op>>16, delta=op&65535;
        if (delta>=32768 || e.pc+delta>=e.code.size()/4) return false;
        const size_t target=e.pc+delta;
        if (kind==0xbf82) {
            // A fallthrough edge can have alignment NOPs before the
            // target. Preserve the current facts and let Begin close the
            // join at the destination. Never cross an earlier edge.
            if (arms.empty() || target<=arms.back().end) {
                for (size_t pc=e.pc;pc<target;++pc) {
                    UINT pad=0;
                    if (!compute_detail::ReadPod(e.code,pc*4,pad) || pad>>16!=0xbf80) return false;
                }
                e.pc=target;
                return true;
            }
            // An unconditional edge may close the first arm of a diamond.
            // The second arm starts from the state before the split.
            if (arms.empty() || arms.back().branch!=Branch::Scalar ||
                arms.back().end!=e.pc || (arms.size()>1 && target>arms[arms.size()-2].end)) return false;
            auto& arm=arms.back();
            std::swap(arm.incoming,e.state);
            std::swap(arm.masks,masks);
            std::swap(arm.uniformAtSplit,localUniform);
            arm.end=target;
            arm.branch=Branch::Else;
            e.body+="}else{\n";
            return true;
        }
        if (!delta || arms.size()>=16) return false;
        if (!arms.empty() && target>arms.back().end) {
            // A scalar exit can bypass the shared tail of a diamond.
            // Keep its state separate until the actual destination. In
            // particular, a skipped descriptor load cannot reach the tail.
            if ((kind!=0xbf84 && kind!=0xbf85) || !e.state.scc || !e.state.uniformScc ||
                arms.back().branch!=Branch::Else || !arms.back().continuation.empty() ||
                arms.size()<2 || arms[arms.size()-2].end!=target ||
                arms[arms.size()-2].branch!=Branch::Scalar) return false;
            const auto name="reachTail"+std::to_string(e.temp++);
            e.body.insert(0,"bool "+name+"=true;\n");
            e.body+=name+(kind==0xbf84 ? "=scc;" : "=!scc;")+"if("+name+"){\n";
            arms.back().continuation=name;
            auto exit=arms.insert(arms.end()-1,Arm{target,Branch::Exit,e.state,masks});
            exit->uniformAtSplit=localUniform;
            return true;
        }
        if ((kind==0xbf86 || kind==0xbf87) && e.IsPredicate(106) &&
            ((Full() && masks[106].Scalar()) ||
             (Selected() && ActiveUniform(masks[106])))) {
            // A uniform VCC under full EXEC, or a scalar condition ANDed
            // with this exact EXEC, gives the whole-wave vote to every
            // participating lane. Empty waves bypass the enclosing arm.
            arms.push_back({target,Branch::Scalar,e.state,masks});
            arms.back().uniformAtSplit=localUniform;
            e.body+=kind==0xbf86 ? "if(mask[106]){\n" : "if(!mask[106]){\n";
        } else if (kind==0xbf84 || kind==0xbf85) {
            if (!e.state.scc || !e.state.uniformScc || NullPath() ||
                exec.kind==Kind::First || Filter()!=UINT_MAX) return false;
            arms.push_back({target,Branch::Scalar,e.state,masks});
            arms.back().uniformAtSplit=localUniform;
            e.body+=kind==0xbf84 ? "if(scc){\n" : "if(!scc){\n";
        } else if (kind==0xbf88) {
            if (narrowing) {
                if (exec.kind!=Kind::Subset) return false;
                if (alternate) {
                    alternate->branch=Branch::Complement;
                    alternate->end=target;
                    arms.push_back(std::move(*alternate));
                    alternate.reset();
                } else arms.push_back({target,Branch::Subset,e.state,masks,*narrowing});
                narrowing.reset();
            } else {
                if (!arms.empty() || Full() || exec.kind==Kind::Unknown) return false;
                arms.push_back({target,Branch::Exec,e.state,masks});
            }
            if (exec.kind==Kind::Prefix)
                for (const auto& d:definitions)
                    if (Prefix(d.lane,d.count)) e.state.v|=d.words;
            e.body+="if(active){\n";
        } else if (kind==0xbf87) {
            // EXEC is a singleton. VCC = EXEC & ~invalid, so the active
            // lane itself determines the whole-wave nonzero bit.
            if (arms.size()!=1 || arms.back().branch!=Branch::Exec ||
                exec.kind!=Kind::First || !e.IsPredicate(106) ||
                masks[106].kind!=Kind::ValidFirst || masks[106].lane!=exec.lane) return false;
            nullMask=masks[106].filter;
            arms.push_back({target,Branch::Null,e.state,masks});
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

    bool ActiveUniform(const Scope& mask) const
    {
        if (mask.kind!=Kind::ActiveMask) return false;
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
            for (auto& arm:arms) {
                if (arm.branch==Branch::Exec || arm.branch==Branch::Subset ||
                    arm.branch==Branch::Complement || arm.branch==Branch::Predicated) {
                    if (first==124) arm.writesM0=true;
                    for (UINT i=first;i<first+width && i<108;++i) arm.scalarWrites.set(i);
                }
            }
        }
        // MeshExports verifies the group-lane operand at comparison time.
        // Changing the VGPR afterwards does not change the saved mask.
        // A scalar bound, however, is compared with its later value at EXP.
        if (!scalar) {
            for (UINT i=first;i<first+width && i<256;++i) localUniform.reset(i);
            return;
        }
        const auto hit=[&](UINT word){return word>=first && word-first<width;};
        const auto clobber=[&](Scope& s) {
            if (s.kind==Kind::Prefix && s.count<106 && hit(s.count)) s={};
        };
        clobber(exec);
        for (auto& s:masks) clobber(s);
        std::erase_if(definitions,[&](const Definition& d){return d.count<106 && hit(d.count);});
    }

    bool ObserveWrites(Emitter& e, UINT op)
    {
        const UINT family=op>>26, tag=op>>23;
        if (family==0x3d) Invalidate((op>>6)&127,1u<<((op>>18)&7),true);
        else if (family==0x36) {
            const UINT kind=(op>>18)&255;
            if (kind>=54 && kind<=56) {
                UINT arg=0;
                if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
                Invalidate(arg>>24,kind==54 ? 1u : 2u,false);
            }
        }
        else if ((op&~0x000c0fffu)==0xdc308000) {
            UINT arg=0;
            constexpr UINT widths[]{1,2,4,3};
            if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
            Invalidate(arg>>24,widths[(op>>18)&3],false);
        }
        else if (family==0x38 || family==0x3a || family==0x3c) {
            UINT arg=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
            Invalidate((arg>>8)&255,4,false);
        } else if (op>>30==2) {
            if (tag!=0x17e && tag!=0x17f && !(tag>=0x163 && tag<=0x16e) && tag!=0x175) {
                const bool pair=tag==0x10b || tag==0x10f || tag==0x111 || tag==0x113 ||
                                tag==0x115 || tag==0x11f ||
                                (tag==0x17d && (((op>>8)&255)==4 || ((op>>8)&255)==0x24));
                Invalidate((op>>16)&127,pair ? 2u : 1u,true);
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
                Invalidate(ext ? op&255 : (op>>17)&255,1,kind==0x182);
            }
        }
        return true;
    }

    bool UniformAlu(const Emitter& e, UINT op) const
    {
        if (!Selected() || op>>31) return false;
        const UINT tag=op>>25, a=op&511;
        if (a==233 || a==234 || a==249 || a==250 || !UniformWord(e,a)) return false;
        if (tag==63) {
            // Numeric moves, conversions and reciprocal/rsqrt operate
            // on one DWORD. No SDWA partial writes or lane operations.
            const UINT unary=(op>>9)&255;
            return unary==1 || (unary>=5 && unary<=8) || (unary>=17 && unary<=20) ||
                   unary==42 || unary==43 || unary==46;
        }
        // Exclude accumulators, carry inputs and CNDMASK predicates.
        return ((tag>=3 && tag<=5) || (tag>=7 && tag<=12) ||
                (tag>=15 && tag<=30) || (tag>=37 && tag<=39)) &&
               UniformWord(e,256+((op>>9)&255));
    }

    bool Instruction(Emitter& e, UINT op, bool& handled)
    {
        const UINT head=op>>16, tag=op>>23, family=op>>26;
        const UINT dst=head&127, a=op&255, b=(op>>8)&255;
        handled=true;
        if (narrowing && head!=0xbf88) return false;
        if (alternate && !narrowing) {
            localUniform.reset();
            if ((op&0xffffff00)!=0x8afe7e00 || !e.IsPredicate(a) ||
                !e.Instruction(op)) return false;
            narrowing=alternate->parent;
            exec={Kind::Subset,UINT_MAX,UINT_MAX,UINT_MAX,e.pc};
            return true;
        }
        if (restore) {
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
        if (head>=0xbf82 && head<=0xbf89) return Jump(e,op);
        if (op==0xbf8a0000) {
            if (e.hasStore || deferredBarrier) return false;
            if (Full() && arms.empty()) e.body+="GroupMemoryBarrierWithGroupSync();\n";
            else if (NullPath()) deferredBarrier=true;
            else return false;
            return true;
        }
        if (deferredBarrier && family>=0x36 && family!=0x3e) return false;
        if (op==0xbf810000 && Open()) return false;
        if (e.waveSize!=64) { handled=false; return true; }
        // Scalar and descriptor writes made by a subset are local to
        // this guard. Join kills them before other lanes can read them.
        if (exec.kind==Kind::Subset && (family==0x3e || head==0xbf90)) return false;
        if ((head==0xbf90 || family==0x3e) && !arms.empty() &&
            (arms.back().branch==Branch::Scalar || arms.back().branch==Branch::Else ||
             arms.back().branch==Branch::Exit)) return false;
        const bool uniformResult=UniformAlu(e,op);
        if (!ObserveWrites(e,op)) return false;
        if (uniformResult) localUniform.set((op>>17)&255);
        // A VS has no group lane input. Never interpret raw SGPR pairs
        // as per-lane masks, or convert a predicate to ballot DWORDs.
        const auto predicate=[&](UINT src) {
            return src==126 || src==128 || src==193 || e.IsPredicate(src);
        };
        if ((op&0xff80ff00)==0xbe800400 || (op&0xff80ff00)==0xbe802400) {
            const bool save=b==0x24;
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
                    return s.Scalar() || ActiveUniform(s);
                };
                const bool select=tag==0x10b && ((a==126 && b==128) || (b==126 && a==128));
                const bool intersect=tag==0x10f && ((a==126 && same(y)) || (b==126 && same(x)));
                const bool exclude=tag==0x115 && a==126 && same(y);
                if (select || intersect || exclude)
                    result={Kind::ActiveMask,UINT_MAX,UINT_MAX,UINT_MAX,exec.definition};
            }
            if (tag==0x10f && Full() && x.kind==Kind::Prefix && y.Scalar() && b<106)
                result={Kind::Prefix,x.lane,x.count,b,e.pc};
            if (tag==0x10f && Full() && x.kind==Kind::First && y.Scalar() && b<106)
                result={Kind::Prefix,x.lane,129,b,e.pc}; // lane == 0 iff lane < inline 1
            if (tag==0x115 && a==126 && exec.kind==Kind::First && b<106 && y.Scalar())
                result={Kind::ValidFirst,exec.lane,UINT_MAX,b};
            if (!e.Instruction(op)) return false;
            masks[dst]=result;
            return true;
        }
        if (vertex && tag==0x17d && (b==0x0f || b==0x13 || b==0x15 || b==0x17)) {
            if (dst>=106 || e.state.pendingScalar[dst] || (a&~1u)==126 ||
                e.IsPredicate(a&~1u)) return false;
            return e.Instruction(op) && !e.ballots;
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
        if (vertex && ((op&0xffffff00)==0xbefd0300 || tag==0x100 || tag==0x104 ||
                       (op&0xff80ff00)==0xbe800b00)) {
            if ((tag==0x104 && !e.state.uniformScc) || (dst<106 && e.state.pendingScalar[dst]))
                return false;
            return e.Instruction(op) && !e.reduces;
        }
        if ((head>=0xbf00 && head<=0xbf0b) || (tag>=0x163 && tag<=0x16e) ||
            tag==0x10a || (tag==0x127 && (vertex || (op&0xff80ffff)!=0x9380ff03)) || tag==0x128) {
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
                if (!sdwa && !vertex && Full() && laneCompare) {
                    const UINT lane=(arg>>9)&255, count=arg&511;
                    if (!ext || (!(op&0xff00) && !(arg>>18) && (arg&0x20000))) {
                        if ((kind==0xd2 || kind==0xc2) && count==128)
                            scope={Kind::First,lane};
                        if ((kind==0xd4 || kind==0xc4) &&
                            (count<106 || (count>=129 && count<=192)))
                            scope={Kind::Prefix,lane,count,UINT_MAX,e.pc};
                    }
                }
                if (kind&16) {
                    if (vertex || !arms.empty() || scope.kind==Kind::Unknown) {
                        if (!Full() && ((exec.kind!=Kind::Prefix && exec.kind!=Kind::Subset) ||
                            Filter()!=UINT_MAX)) return false;
                        narrowing=exec;
                        scope={Kind::Subset,UINT_MAX,UINT_MAX,UINT_MAX,e.pc};
                    }
                    if (scope.kind==Kind::Unknown || !e.Vector(op)) return false;
                    exec=scope;
                } else {
                    if (pred>106 || e.state.pendingScalar[pred] || e.state.pendingScalar[pred+1] ||
                        !e.Vector(op)) return false;
                    Invalidate(pred,2,true);
                    masks[pred]=scope;
                }
                return e.valid;
            }
            if (kind==0x101 && Full()) {
                UINT arg=0;
                if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
                const auto same=[&](UINT reg){return reg<256 || e.state.uniform[reg-256];};
                const bool uniform=Source(e,(arg>>18)&511).Scalar() &&
                                   same(arg&511) && same((arg>>9)&511);
                if (!e.Vector(op)) return false;
                e.state.uniform.set(op&255,uniform);
                return true;
            }
        }
        handled=false;
        return true;
    }
};

} // namespace pc_compat::native_shader
