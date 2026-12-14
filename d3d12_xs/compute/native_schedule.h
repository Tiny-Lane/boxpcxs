#pragma once

#include "../translated/native_program.h"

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

    // This reads instruction lengths only. The emitter checks the actual
    // opcode and operands and verifies that it consumed exactly this span.
    Index Length(Index i) const
    {
        const UINT op=words[i], tag=op>>26, a=op&255, b=(op>>8)&255;
        // GFX10 SOPK S_SETREG_IMM32_B32 always consumes a literal,
        // even when the write has no observable host effect.
        if ((op>>23)==0x175) return 2;
        if (tag==0x35 || op>>16==0xcc20) {
            if (i+1>=words.size()) return 0;
            const UINT arg=words[i+1];
            return 2+((arg&511)==255 || ((arg>>9)&511)==255 || ((arg>>18)&511)==255);
        }
        if (tag==0x3c) return 2+((op>>1)&3);
        if (tag==0x38 || tag==0x36 || tag==0x3d) return 2;
        if (!(op>>31)) {
            const UINT src=op&511;
            return 1+(src==233 || src==234 || src==255 || src==249 || src==250 || op>>25==0x2d);
        }
        if ((op>>23)==0x17d) return 1+(a==255);
        if ((op>>23)==0x17e || (op>>30==2 && op>>28!=11)) return 1+(a==255 || b==255);
        return 1;
    }

    static bool Branch(UINT op)
    {
        const UINT tag=op>>16;
        return tag==0xbf82 || (tag>=0xbf84 && tag<=0xbf89);
    }

    bool Decode()
    {
        Index n=words.size();
        std::map<Index,Index> starts{{0,0}};
        std::vector<Index> ends(n);
        for (Index i=0;i<n;) {
            const UINT op=words[i];
            const auto length=Length(i);
            if (!length || length>n-i) return false;
            const Index end=i+length;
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
                starts.emplace(static_cast<Index>(dest),0);
            }
            if ((Branch(op) || op==0xbf810000) && end<n) starts.emplace(end,0);
            i=end;
        }
        if (starts.size()>1024) return false;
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
        // Successors in reverse order keep fall-through next when possible.
        const auto walk=[&](auto&& self,Index i)->void {
            if (!pending[i]) return;
            pending[i]=false;
            for (auto j:blocks[i].next) self(self,j);
            finish.push_back(i);
        };
        for (auto i:region) walk(walk,i);
        for (auto i:region) pending[i]=true;
        std::vector<bool> member(blocks.size());
        std::vector<Index> component;
        const auto collect=[&](auto&& self,Index i)->void {
            if (!pending[i]) return;
            pending[i]=false;
            member[i]=true;
            component.push_back(i);
            for (auto j:blocks[i].prev) self(self,j);
        };
        for (auto it=finish.rbegin();it!=finish.rend();++it) {
            if (!pending[*it]) continue;
            component.clear();
            collect(collect,*it);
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
                const Index length=Length(i);
                if ((words[i]&0xff80ffffu)==0xbe801f00u)
                    nextPc.emplace(output.size(),static_cast<UINT>((i+1)*4));
                decoded.push_back(true);
                decoded.insert(decoded.end(),length-1,false);
                output.insert(output.end(),words.begin()+i,words.begin()+i+length);
                i+=length;
            }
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
    std::map<Index,Index> loops;
    Index tableStart=0;
    UINT CodeAddress(Index start) const
    {
        const auto it=nextPc.find(start);
        return it==nextPc.end() ? 0 : it->second;
    }
    bool Active() const { return !output.empty(); }
    bool Consumed(Index start,Index end) const
    {
        if (!Active()) return true;
        if (end<=start || end>decoded.size() || !decoded[start] ||
            (end<decoded.size() && !decoded[end])) return false;
        for (Index i=start+1;i<end;++i) if (decoded[i]) return false;
        return true;
    }

    bool Arrange(native_shader::Bytes& code)
    {
        // Simple fall-through programs and static M0 loops need no layout
        // change. This scan only selects candidates, never validates edges.
        unsigned reverse=0, unconditional=0;
        bool getPc=false;
        for (Index i=0;i<code.size()/4;++i) {
            UINT op=0;
            if (!ReadPod(code,i*4,op)) return false;
            getPc|=(op&0xff80ffffu)==0xbe801f00u;
            if (Branch(op) && (op&0x8000u)) {
                ++reverse;
                if (op>>16==0xbf82) ++unconditional;
            }
        }
        // A conditional latch and an unconditional latch can share
        // the same header. A lone reverse jump can be an outlined
        // epilogue, which requires separate LDS barrier handling.
        if (!getPc && (!unconditional || reverse<2)) return true;
        if (code.size()%4) return false;
        words.resize(code.size()/4);
        std::memcpy(words.data(),code.data(),code.size());
        if (!Decode()) return false;
        blockBudget=(std::min)(Index{1024},blocks.size()*4+64);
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
