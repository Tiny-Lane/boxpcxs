#pragma once

#include "native_control_flow.h"

#include <algorithm>
#include <bitset>
#include <map>
#include <cstring>
#include <vector>

namespace pc_compat::compute_detail {

// After two consecutive S_ENDPGMs an optional counted data record
// ends with its own S_ENDPGM. Payload words are not instructions.
inline bool CountedTrailer(native_shader::Bytes code, size_t countWord, size_t& after)
{
    UINT count=0, end=0;
    if (!ReadPod(code,countWord*4,count) || !count || count>=code.size()/4-countWord ||
        !ReadPod(code,(countWord+1+count)*4,end) || end!=0xbf810000) return false;
    after=countWord+2+count;
    return true;
}

// A native loop can start halfway through its physical encoding and
// return through several edges. Schedule each single-entry component
// contiguously, with one latch. No edge may name an operand or literal.
class ComputeSchedule {
    using Index = size_t;
    struct Block {
        Index begin, last, end;
        std::vector<Index> next, prev;
        bool reachable = false;
    };
    struct Step { Index id; bool latch; };
    std::vector<Block> blocks;
    std::vector<Step> order;
    std::vector<UINT> words, output;
    std::vector<bool> decoded;
    // Guest byte addresses survive block reordering. A scheduled edge
    // can also span more than the signed SOPP displacement permits.
    struct Location { UINT guest=0; Index target=SIZE_MAX; };
    std::map<Index,Location> locations;
    Index blockBudget=0, wordBudget=0;
    bool getPc=false, relative=false, reverse=false, onlyScc=true;
    bool widensExec=false, laneExchange=false;

    static bool Branch(UINT op)
    {
        const UINT tag=op>>16;
        // Only actual branches carry a signed displacement.
        return tag==0xbf82 || (tag>=0xbf84 && tag<=0xbf89);
    }

    static bool SetPc(UINT op) { return (op&0xffffff00u)==0xbe802000u; }

    // Discover a candidate CFG edge from a PC-relative scalar value.
    // Track only the low word needed to find a possible block start.
    // Lowering still executes every SALU instruction and must prove
    // both halves (including carry) on every path reaching SETPC.
    struct PcValue {
        Index origin=0;
        UINT pair=UINT_MAX, low=0;
        void Update(Index i,UINT op,UINT literal)
        {
            const UINT dst=(op>>16)&127;
            if ((op&0xff80ffffu)==0xbe801f00u && dst<105 && !(dst&1)) {
                origin=i;
                pair=dst;
                low=static_cast<UINT>((i+1)*4);
                return;
            }
            if (pair==UINT_MAX || op>>16==0xbf80 || FallthroughSopp(op)) return;
            const UINT kind=op>>23, a=op&255, b=(op>>8)&255;
            if ((kind==0x104 || kind==0x105) && dst==pair+1) return;
            if ((kind==0x100 || kind==0x101) && dst==pair &&
                (a==pair || (kind==0x100 && b==pair))) {
                const UINT src=a==pair ? b : a;
                UINT delta=literal;
                if (src==255 || native_shader::InlineBits(src,delta)) {
                    low=kind==0x100 ? low+delta : low-delta;
                    return;
                }
            }
            pair=UINT_MAX;
        }
    };

    using PcEdges=std::map<Index,Index>;
    bool Decode(bool waveLds,PcEdges& edges)
    {
        Index n=words.size();
        std::map<Index,Index> starts{{0,0}};
        std::vector<Index> ends(n);
        std::bitset<256> laneWrites;
        decoded.resize(n);
        PcValue value;
        for (Index i=0;i<n;) {
            const UINT op=words[i];
            const auto length=InstructionLength(words,i);
            if (!length || length>n-i) return false;
            const Index end=i+length;
            decoded[i]=true;
            // Only a VGPR used by both WRITELANE and an indexed READLANE
            // can need per-lane initialization checks. Ignore literal words.
            if (op>>16==0xd761) laneWrites.set(op&255);
            if (op>>16==0xd760 && ((words[i+1]>>9)&511)<106)
                indexedLanes.set(words[i+1]&255);
            // A short group can explicitly enable the unused lanes of
            // its last wave before a shuffle. Inspect decoded opcodes
            // only, never a literal or a counted table entry.
            widensExec|=(op&0xff80ffffu)==0xbe8025c1u || (op&0xff80ffffu)==0xbe803dc1u;
            laneExchange|=(!(op>>31) && ((op&511)==233 || (op&511)==234 || (op&511)==250)) ||
                          (op>>16)==0xd760 || (op>>16)==0xd777 || (op>>16)==0xd778;
            getPc|=(op&0xff80ffffu)==0xbe801f00u;
            if (SetPc(op)) {
                // Like gfx10::far_jump, allow either sign of the PC
                // delta. A target inside its own address calculation
                // cannot establish a fresh PC on the next iteration.
                // ends[] below also rejects literal and operand words.
                const Index dest=value.low/4;
                if ((op&255)!=value.pair || value.low%4 || dest>=n ||
                    (dest>=value.origin && dest<end)) return false;
                if (dest<end) {
                    reverse=true;
                    onlyScc=false;
                }
                edges.emplace(value.origin,dest);
                edges.emplace(i,dest);
                starts.emplace(dest,0);
                value={};
            } else if (getPc) value.Update(i,op,length>1 ? words[i+1] : 0);
            relative|=RelativeVector(op);
            ends[i]=end;
            if (op==0xbf810000 && end+1<n && words[end]==0xbf810000) {
                Index after=0;
                const native_shader::Bytes bytes{reinterpret_cast<const uint8_t*>(words.data()),n*4};
                if (CountedTrailer(bytes,end+1,after)) {
                    // No branch may enter the trailer, including its
                    // second end marker. Only alignment padding can follow.
                    if (starts.rbegin()->first>=end) return false;
                    for (Index k=after;k<n;++k) if (words[k]!=0xbf9f0000) return false;
                    tableStart=end+2;
                    n=end;
                    break;
                }
            }
            if (Branch(op)) {
                const auto dest=static_cast<int64_t>(end)+static_cast<int16_t>(op);
                if (dest<0 || dest>=static_cast<int64_t>(n)) return false;
                if (dest<static_cast<int64_t>(end)) {
                    reverse=true;
                    onlyScc&=(op>>16)==0xbf84 || (op>>16)==0xbf85;
                }
                starts.emplace(static_cast<Index>(dest),0);
            }
            if ((Branch(op) || SetPc(op) || op==0xbf810000) && end<n) starts.emplace(end,0);
            i=end;
        }
        indexedLanes&=laneWrites;
        if (starts.size()>16384) return false;
        for (auto& [i,id]:starts) {
            if (!ends[i]) return false;
            id=blocks.size();
            Index last=i;
            while (ends[last]!=n && !starts.contains(ends[last])) last=ends[last];
            blocks.push_back({i,last,ends[last]});
        }
        std::vector<Index> visit{0};
        while (!visit.empty()) {
            const Index i=visit.back();
            visit.pop_back();
            auto& block=blocks[i];
            if (block.reachable) continue;
            block.reachable=true;
            const UINT op=words[block.last];
            const auto link=[&](Index dest) {
                const Index j=starts.at(dest);
                block.next.push_back(j);
                blocks[j].prev.push_back(i);
                visit.push_back(j);
            };
            if (op==0xbf810000) continue;
            if (SetPc(op)) {
                link(edges.at(block.last));
                continue;
            }
            if (Branch(op)) link(block.end+static_cast<int16_t>(op));
            if (op>>16!=0xbf82) {
                if (block.end==n) return false;
                link(block.end);
            }
        }
        // Dead padding is allowed, but it must not hide executable code.
        for (const auto& b:blocks) if (!b.reachable)
            for (Index i=b.begin;i<b.end;++i)
                if (words[i]!=0xbf800000 && words[i]!=0xbf810000 && words[i]!=0xbf9f0000)
                    return false;
        if (waveLds && reverse) {
            // An outlined arm after END can publish LDS to the other
            // host half. Its backward exit must name the actual common
            // entry, not an instruction partway through that prologue.
            Index terminal=0;
            for (const auto& b:blocks) {
                if (!b.reachable) continue;
                if (words[b.last]==0xbf810000) terminal=b.end;
                if (!terminal || (words[b.last]>>16!=0xbf82 && !SetPc(words[b.last]))) continue;
                const auto& join=blocks[b.next.front()];
                if (join.begin>=terminal) continue;
                for (const auto pred:join.prev) {
                    const auto& arm=blocks[pred];
                    if (arm.end!=join.begin) continue;
                    // A fall-through from arbitrary arithmetic is a
                    // normal join. An EXECZ destination restoring EXEC
                    // is the start of a reconvergence region, though:
                    // jumping past that restore loses the writers in
                    // the nonempty arm before the shared LDS read.
                    const UINT restore=words[arm.last]&0xffffff00u;
                    if (restore!=0xbefe0300 && restore!=0xbefe0400) continue;
                    for (const auto source:arm.prev) {
                        const auto& entry=blocks[source];
                        if (words[entry.last]>>16==0xbf88 && entry.next.front()==pred) return false;
                    }
                }
            }
        }
        return true;
    }

    // As in LARP's split_irreducible, the second entry needs a private
    // path only until it reaches the loop header. Copies refer to the
    // original validated instructions. No executable or exit is removed.
    void SplitEntry(const std::vector<bool>& member, Index header, Index entry)
    {
        const Index initial=blocks.size();
        std::vector<Index> copies(initial,SIZE_MAX), pending{entry}, originals;
        Index cost=0;
        while (!pending.empty()) {
            const Index id=pending.back();
            pending.pop_back();
            if (copies[id]!=SIZE_MAX) continue;
            cost+=blocks[id].end-blocks[id].begin;
            if (cost>wordBudget || initial+originals.size()>=blockBudget) return;
            copies[id]=initial+originals.size();
            originals.push_back(id);
            for (const Index next:blocks[id].next)
                if (member[next] && next!=header) pending.push_back(next);
        }
        wordBudget-=cost;
        for (const Index id:originals) {
            Block clone=blocks[id];
            for (auto& next:clone.next)
                if (copies[next]!=SIZE_MAX) next=copies[next];
            blocks.push_back(std::move(clone));
        }
        for (const Index prev:blocks[entry].prev) {
            if (member[prev]) continue;
            for (auto& next:blocks[prev].next) if (next==entry) next=copies[entry];
        }
        // Rebuild predecessor edges once, including cloned exits.
        for (auto& b:blocks) b.prev.clear();
        for (Index id=0;id<blocks.size();++id)
            for (const Index next:blocks[id].next) blocks[next].prev.push_back(id);
    }

    bool Schedule(const std::vector<Index>& region, unsigned depth)
    {
        if (depth>8) return false;
        std::vector<bool> pending(blocks.size());
        for (auto i:region) pending[i]=true;
        std::vector<Index> finish;
        // Worklists keep long chains of conditionals off the compiler
        // thread's call stack. Only actual loop nesting uses recursion.
        std::vector<Index> work;
        const auto visit=[&](Index i) {
            if (pending[i]) {
                work.push_back(i);
                pending[i]=false;
            }
        };
        for (const auto root:region) {
            visit(root);
            while (!work.empty()) {
                const auto i=work.back();
                const auto& next=blocks[i].next;
                const auto it=std::find_if(next.begin(),next.end(),[&](Index j){return pending[j];});
                if (it!=next.end()) visit(*it);
                else {
                    finish.push_back(i);
                    work.pop_back();
                }
            }
        }
        for (auto i:region) pending[i]=true;
        std::vector<bool> member(blocks.size());
        std::vector<Index> component;
        for (auto it=finish.rbegin();it!=finish.rend();++it) {
            if (!pending[*it]) continue;
            component.clear();
            visit(*it);
            while (!work.empty()) {
                const auto i=work.back();
                work.pop_back();
                member[i]=true;
                component.push_back(i);
                for (auto j:blocks[i].prev) visit(j);
            }
            const auto& edges=blocks[*it].next;
            if (component.size()==1 && std::find(edges.begin(),edges.end(),*it)==edges.end()) {
                order.push_back({*it,false});
            } else {
                Index header=SIZE_MAX;
                for (auto i:component) {
                    if (i && std::all_of(blocks[i].prev.begin(),blocks[i].prev.end(),
                                         [&](Index j){return member[j];})) continue;
                    if (header!=SIZE_MAX) {
                        SplitEntry(member,header,i);
                        return false;
                    }
                    header=i;
                }
                if (header==SIZE_MAX) return false;
                order.push_back({header,false});
                std::vector<Index> nested;
                for (auto i:component) if (i!=header) nested.push_back(i);
                if (!nested.empty() && !Schedule(nested,depth+1)) return false;
                order.push_back({header,true});
            }
            for (auto i:component) member[i]=false;
        }
        return true;
    }

    bool Emit(const PcEdges& edges)
    {
        decoded.clear();
        // Backedges address a synthetic latch rather than jumping over
        // barriers in the emitted HLSL. Exits retain their own destination.
        struct Fixup { Index word, dest; };
        std::vector<Fixup> fixups;
        std::vector<Index> address(blocks.size(),SIZE_MAX), latch(blocks.size(),SIZE_MAX);
        const auto branch=[&](UINT op,Index dest) {
            fixups.push_back({output.size(),dest});
            output.push_back(op&0xffff0000u);
            decoded.push_back(true);
        };
        for (Index k=0;k<order.size();++k) {
            const auto [id,back]=order[k];
            if (back) {
                const auto here=output.size();
                if (here<=address[id]) return false;
                latch[id]=here;
                loops.emplace(address[id],here);
                // Synthetic latches share the relocation map with long
                // forward edges. Never truncate an out-of-range delta.
                output.push_back(0xbf820000u);
                if (here+1-address[id]>32768) locations[here].target=address[id];
                else output.back()|=static_cast<uint16_t>(address[id]-here-1);
                decoded.push_back(true);
                continue;
            }
            const auto& b=blocks[id];
            address[id]=output.size();
            const auto op=words[b.last];
            const bool jump=Branch(op) || SetPc(op);
            for (Index i=b.begin;i<(jump ? b.last : b.end);) {
                const Index length=InstructionLength(words,i);
                if ((words[i]&0xff80ffffu)==0xbe801f00u && (tableStart || edges.contains(i)))
                    locations[output.size()].guest=static_cast<UINT>((i+1)*4);
                decoded.push_back(true);
                decoded.insert(decoded.end(),length-1,false);
                output.insert(output.end(),words.begin()+i,words.begin()+i+length);
                i+=length;
            }
            // A single-block scalar cycle can be constant-folded by
            // the same SALU implementation as ordinary instructions.
            if (jump && (op>>16==0xbf84 || op>>16==0xbf85) && b.next.front()==id &&
                k+2<order.size() && order[k+1].latch && order[k+1].id==id &&
                !order[k+2].latch && order[k+2].id==b.next.back())
                scalarEdges.emplace(address[id],output.size());
            if (SetPc(op)) {
                // Preserve the source pair so lowering can recheck the
                // actual register state against the guest target.
                locations[output.size()].guest=static_cast<UINT>(edges.at(b.last)*4);
                fixups.push_back({output.size(),b.next.front()});
                output.push_back(op);
                decoded.push_back(true);
                continue;
            }
            if (jump) branch(op,b.next.front());
            if (!b.next.empty() && op>>16!=0xbf82 &&
                (k+1==order.size() || order[k+1].latch || order[k+1].id!=b.next.back()))
                branch(0xbf820000,b.next.back());
        }
        for (auto [at,id]:fixups) {
            const Index dest=address[id]<=at ? latch[id] : address[id];
            if (dest==SIZE_MAX || dest<=at) return false;
            if (SetPc(output[at]) || dest-at>32768) locations[at].target=dest;
            else output[at]|=static_cast<UINT>(dest-at-1);
        }
        return !output.empty();
    }

    using Scalars=std::bitset<108>;
    struct LiveIn { Scalars inputs; bool backedge=false; };
    std::map<Index,LiveIn> liveInputs;

public:
    // Report scalar definitions first, then uses, so a backward walk
    // sees an aliased source before the instruction replaces its value.
    // VCC is implicit in many encodings and is never a candidate here.
    template<class Write,class Read>
    static void ScalarOperands(std::span<const UINT> stream,Index i,UINT waveSize,
                               Write write,Read read)
    {
        const UINT op=stream[i], tag=op>>26, maskWords=waveSize/32;
        if (op>>30==2) {
            const UINT kind=op>>23, dst=(op>>16)&127, a=op&255, b=(op>>8)&255;
            if (kind==0x17f) return;
            if (kind==0x17d) {
                const bool pair=b==4 || b==6 || b==8 || b==10 || b==12 || b==28 || b==30 ||
                                b==31 || (b>=0x24 && b<=0x2b) || b==0x2d || (b>=0x37 && b<=0x3a);
                if (!SetPc(op)) write(dst,pair ? 2 : 1);
                if (b!=31) {
                    read(a);
                    if (pair || (b>=14 && b<=24 && !(b&1))) read(a+1);
                }
                if (b==5 || b==6 || (b>=27 && b<=30)) read(dst);
            } else if (kind!=0x17e && op>>28==11) {
                if (kind==0x160 || kind==0x16f || kind==0x170) write(dst,1);
                if (kind!=0x160 && kind!=0x175) read(dst);
            } else {
                const UINT fn=kind&127;
                const bool pair=fn==11 || (fn>=15 && fn<=35 && (fn&1));
                if (kind!=0x17e) write(dst,pair ? 2 : 1);
                read(a);
                read(b);
                if (pair || (op>>16==0xbf12 || op>>16==0xbf13)) {
                    read(a+1);
                    read(b+1);
                }
            }
        } else if (tag==0x3d) {
            const UINT kind=(op>>18)&255;
            if (kind<=12 && (kind&7)<=4) write((op>>6)&127,1u<<(kind&7));
            read((op&63)*2);
            read(stream[i+1]>>25);
        } else if (tag==0x35 || tag==0x33) {
            const UINT kind=(op>>16)&1023, arg=stream[i+1];
            const bool carry=kind>=0x128 && kind<=0x12a;
            if (tag==0x35) {
                if (kind<0x100 && !(kind&16)) write(op&255,maskWords);
                else if (kind==0x182 || kind==0x360) write(op&255,1);
                else if (carry || kind==0x30f || kind==0x310 || kind==0x319)
                    write((op>>8)&127,maskWords);
            }
            read(arg&511);
            if (tag==0x35 && kind>=0x180 && kind<0x200) return;
            read((arg>>9)&511);
            // VOP3 also encodes ternary arithmetic (including MAD,
            // cube coordinates and MED3) with a real scalar SRC2.
            if (tag==0x33 || kind==0x101 || carry || (kind>=0x140 && kind<=0x159) ||
                (kind>=0x200 && kind<0x360) || (kind>=0x36d && kind<=0x378))
                read((arg>>18)&511);
        } else if (!(op>>31)) {
            if (op>>25==0x3f) {
                const UINT unary=(op>>9)&255;
                if (!unary || unary==0x1b || unary==0x41) return;
                if (unary==2) write((op>>17)&255,1);
            }
            if ((op&511)==249) {
                const auto extra=stream[i+1];
                if (op>>25==0x3e && (extra&0x8000)) write((extra>>8)&127,maskWords);
                if (extra&0x800000) read(extra&255);
                if (extra>>31) read((op>>9)&255);
            } else read(op&511);
        } else if (tag==0x38 || tag==0x3a) read(stream[i+1]>>24);
    }

    std::map<Index,Index> loops, scalarEdges;
    std::bitset<256> indexedLanes;
    Index tableStart=0;
    // Include nested loops and every backedge. Skip operands and literals.
    Scalars WrittenScalars(Index header,UINT waveSize) const
    {
        Scalars written;
        const auto mark=[&](UINT reg,UINT count) {
            for (UINT k=0;k<count && reg+k<written.size();++k) written.set(reg+k);
        };
        mark(106,2);
        const auto end=loops.at(header);
        for (Index i=header;i<end;++i)
            if (decoded[i]) ScalarOperands(output,i,waveSize,mark,[](UINT){});
        return written;
    }

    // Only a join between unlike mask representations needs liveness.
    // Store results at jump targets, propagate across both successors
    // and revisit backedges until the incoming sets stop growing.
    bool UsesMask(Index target,UINT reg,UINT waveSize)
    {
        if (liveInputs.empty()) {
            const auto& stream=Active() ? output : words;
            for (Index i=0;i<stream.size();++i) {
                if (!decoded[i]) continue;
                const UINT op=stream[i];
                if (!Branch(op) && !SetPc(op)) continue;
                const auto dest=BranchTarget(i,op);
                liveInputs[dest].backedge|=dest<=i;
            }
            bool changed=false;
            do {
                changed=false;
                Scalars live;
                auto next=liveInputs.rbegin();
                const auto kill=[&](UINT dst,UINT count) {
                    for (UINT k=0;k<count && dst+k<106;++k) live.reset(dst+k);
                };
                const auto use=[&](UINT src) { if (src<106) live.set(src); };
                for (Index i=stream.size();i-- && next!=liveInputs.rend();) {
                    if (!decoded[i]) continue;
                    const UINT op=stream[i];
                    if (op==0xbf810000) live.reset();
                    else if (Branch(op) || SetPc(op)) {
                        if (op>>16==0xbf82 || SetPc(op)) live.reset();
                        live|=liveInputs.at(BranchTarget(i,op)).inputs;
                        if (SetPc(op)) use(op&255);
                    } else ScalarOperands(stream,i,waveSize,kill,use);
                    if (i==next->first) {
                        // A forward edge always sees this pass's new
                        // value. Only changed loop headers need a retry.
                        changed|=next->second.backedge && next->second.inputs!=live;
                        next->second.inputs=live;
                        ++next;
                    }
                }
            } while (changed);
        }
        const auto& live=liveInputs.at(target).inputs;
        return live[reg] || (waveSize==64 && live[reg+1]);
    }
    // Find a counted trailer before graphics CFG normalization. Retain
    // the original storage in Program for all table loads.
    bool GraphicsTable(native_shader::Bytes& code)
    {
        if (code.size()%4) return false;
        Index end=code.size()/4;
        UINT last=0;
        while (end && ReadPod(code,(end-1)*4,last) && last==0xbf9f0000) --end;
        if (end<5 || last!=0xbf810000) return true;
        // Avoid a second pass over ordinary shaders without a trailer.
        Index candidate=end;
        for (Index i=end-3;i>=2;--i) {
            UINT count=0, marker=0;
            if (ReadPod(code,i*4,count) && count==end-i-2 &&
                ReadPod(code,(i-1)*4,marker) && marker==0xbf810000 &&
                ReadPod(code,(i-2)*4,marker) && marker==0xbf810000) candidate=i;
        }
        if (candidate==end) return true;
        std::vector<UINT> stream(candidate);
        std::memcpy(stream.data(),code.data(),candidate*4);
        for (Index i=0;i<candidate;) {
            const auto length=InstructionLength(stream,i);
            if (!length || length>candidate-i) return false;
            if (i+length>=candidate-1 && length!=1) return false;
            const UINT op=stream[i];
            if (Branch(op) && static_cast<int64_t>(i+length)+static_cast<int16_t>(op)>=
                static_cast<int64_t>(candidate-1)) return false;
            if ((op&0xff80ffffu)==0xbe801f00u) locations[i].guest=static_cast<UINT>((i+1)*4);
            i+=length;
        }
        if (locations.empty()) return true;
        tableStart=candidate+1;
        code=code.first((candidate-1)*4);
        return true;
    }
    // Replace [first,end) with length words. Only original GETPC sites
    // carry a guest address. A duplicated range copies those identities
    // too, while synthesized branches have no guest address of their own.
    struct GraphicsCopy { Index begin, end, offset; };
    void RelocateGraphics(Index first,Index end,Index length,std::span<const GraphicsCopy> copies)
    {
        if (!tableStart) return;
        decltype(locations) moved;
        for (const auto& [pc,value]:locations) {
            if (pc<first) moved.emplace(pc,value);
            else if (pc>=end) moved.emplace(pc-(end-first)+length,value);
        }
        for (const auto& range:copies) {
            for (auto it=locations.lower_bound(range.begin);it!=locations.end() && it->first<range.end;++it)
                moved.emplace(first+range.offset+(it->first-range.begin),it->second);
        }
        locations.swap(moved);
    }
    UINT CodeAddress(Index start) const
    {
        const auto it=locations.find(start);
        return it==locations.end() ? 0 : it->second.guest;
    }
    Index BranchTarget(Index start,UINT op) const
    {
        const auto it=locations.find(start);
        if (it!=locations.end() && it->second.target!=SIZE_MAX) return it->second.target;
        return start+1+static_cast<int16_t>(op);
    }
    bool Active() const { return !output.empty(); }
    // Collect dense, forward-only runs in the validated schedule. Neither
    // an enclosing loop nor a nested loop may cross a run boundary. Keep
    // the header, latch and any LDS/barrier or write outside shared scopes.
    struct ForwardRun { Index first, end, depth; };
    std::vector<ForwardRun> ForwardRuns() const
    {
        const auto& stream=Active() ? output : words;
        std::vector<ForwardRun> runs;
        Index begin=SIZE_MAX, branches=0, depth=0;
        for (Index i=0;i<stream.size();++i) {
            if (!decoded[i]) continue;
            const UINT op=stream[i], tag=op>>26, kind=op>>16;
            const bool edge=Branch(op) || SetPc(op);
            const bool latch=edge && BranchTarget(i,op)<=i;
            // An unscheduled scalar loop can replay a PC, and a folded
            // unconditional jump can advance past a region boundary.
            if (!Active() && (latch || kind==0xbf82)) return {};
            const UINT mem=(op>>18)&255;
            const bool eligible=edge ? !latch :
                op>>23==0x17f ? kind==0xbf8c || kind==0xbf80 :
                tag<0x30 || tag==0x35 || (tag==0x38 && (mem<4 || (mem>=12 && mem<=15))) ||
                (depth && tag==0x3d && mem<=12);
            const bool header=loops.contains(i);
            if (!header && eligible) {
                if (begin==SIZE_MAX) begin=i;
                if (edge) ++branches;
                continue;
            }
            if (branches>=2048) runs.push_back({begin,i,depth});
            if (op==0xbf810000) break;
            if (header) ++depth;
            if (latch) {
                if (!depth) return {};
                --depth;
            }
            begin=SIZE_MAX;
            branches=0;
        }
        return runs;
    }
    bool NeedsWaveStorage() const { return widensExec && laneExchange; }
    bool RelativeAccess(Index first,Index edge) const
    {
        if (!relative) return false;
        for (Index i=first;i<edge;++i)
            if (decoded[i] && RelativeVector(output[i])) return true;
        return false;
    }
    bool Consumed(Index start,Index end) const
    {
        // Constant-folded M0 loops change PC during lowering. Their
        // original one-word branch was checked against the decoded CFG.
        if (!Active() && Branch(words[start])) return end<decoded.size() && decoded[end];
        if (end<=start || end>decoded.size() || !decoded[start] ||
            (end<decoded.size() && !decoded[end])) return false;
        for (Index i=start+1;i<end;++i) if (decoded[i]) return false;
        return true;
    }

    bool Arrange(native_shader::Bytes& code, bool waveLds)
    {
        if (code.empty() || code.size()%4) return false;
        words.resize(code.size()/4);
        std::memcpy(words.data(),code.data(),code.size());
        PcEdges edges;
        if (!Decode(waveLds,edges)) return false;
        // Only M0-relative addressing requires a distinct static register
        // index on each pass. All other backedges use the same scheduler.
        if (!getPc && (!reverse || (relative && onlyScc))) return true;
        blockBudget=(std::min)(Index{16384},blocks.size()*4+64);
        wordBudget=words.size()*3;
        for (;;) {
            const Index before=blocks.size();
            std::vector<Index> region;
            for (Index i=0;i<before;++i) if (blocks[i].reachable) region.push_back(i);
            order.clear();
            if (Schedule(region,0)) break;
            // A split invalidates all previous component membership.
            // Depth, budget or structural failures cannot trigger a retry.
            if (blocks.size()==before) return false;
        }
        if (!Emit(edges)) return false;
        code={reinterpret_cast<const uint8_t*>(output.data()),output.size()*sizeof(UINT)};
        return true;
    }
};
} // namespace pc_compat::compute_detail
