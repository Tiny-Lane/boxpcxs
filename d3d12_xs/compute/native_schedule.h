#pragma once

#include "native_control_flow.h"

#include <algorithm>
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
    // Preserve the guest byte address after GETPC even if a loop body
    // moves or gets cloned. Only GETPC needs an origin lookup.
    std::map<Index,UINT> nextPc;
    Index blockBudget=0, wordBudget=0;
    bool getPc=false, relative=false, reverse=false, onlyScc=true;

    static bool Branch(UINT op)
    {
        const UINT tag=op>>16;
        // Only actual branches carry a signed displacement.
        return tag==0xbf82 || (tag>=0xbf84 && tag<=0xbf89);
    }

    bool Decode(bool waveLds)
    {
        Index n=words.size();
        std::map<Index,Index> starts{{0,0}};
        std::vector<Index> ends(n);
        decoded.resize(n);
        for (Index i=0;i<n;) {
            const UINT op=words[i];
            const auto length=InstructionLength(words,i);
            if (!length || length>n-i) return false;
            const Index end=i+length;
            decoded[i]=true;
            getPc|=(op&0xff80ffffu)==0xbe801f00u;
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
            if ((Branch(op) || op==0xbf810000) && end<n) starts.emplace(end,0);
            i=end;
        }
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
                if (!terminal || words[b.last]>>16!=0xbf82) continue;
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

    bool Emit()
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
                if (here<=address[id] || here+1-address[id]>32768) return false;
                latch[id]=here;
                loops.emplace(address[id],here);
                output.push_back(0xbf820000u|static_cast<uint16_t>(address[id]-here-1));
                decoded.push_back(true);
                continue;
            }
            const auto& b=blocks[id];
            address[id]=output.size();
            const auto op=words[b.last];
            const bool jump=Branch(op);
            for (Index i=b.begin;i<(jump ? b.last : b.end);) {
                const Index length=InstructionLength(words,i);
                if ((words[i]&0xff80ffffu)==0xbe801f00u)
                    nextPc.emplace(output.size(),static_cast<UINT>((i+1)*4));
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
            if (jump) branch(op,b.next.front());
            if (!b.next.empty() && op>>16!=0xbf82 &&
                (k+1==order.size() || order[k+1].latch || order[k+1].id!=b.next.back()))
                branch(0xbf820000,b.next.back());
        }
        for (auto [at,id]:fixups) {
            const Index dest=address[id]<=at ? latch[id] : address[id];
            if (dest==SIZE_MAX || dest<=at || dest-at>32768) return false;
            output[at]|=static_cast<UINT>(dest-at-1);
        }
        return !output.empty();
    }

public:
    std::map<Index,Index> loops, scalarEdges;
    Index tableStart=0;
    // Graphics keeps its original instruction order. Find a counted
    // trailer only on decoded boundaries and retain the full storage in
    // Program for loads. Pixel shaders may have several real exits.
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
            if ((op&0xff80ffffu)==0xbe801f00u) nextPc.emplace(i,static_cast<UINT>((i+1)*4));
            i+=length;
        }
        if (nextPc.empty()) return true;
        tableStart=candidate+1;
        code=code.first((candidate-1)*4);
        return true;
    }
    UINT CodeAddress(Index start) const
    {
        const auto it=nextPc.find(start);
        return it==nextPc.end() ? 0 : it->second;
    }
    bool Active() const { return !output.empty(); }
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
        if (!Decode(waveLds)) return false;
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
        if (!Emit()) return false;
        code={reinterpret_cast<const uint8_t*>(output.data()),output.size()*sizeof(UINT)};
        return true;
    }
};
} // namespace pc_compat::compute_detail
