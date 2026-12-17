#pragma once

#include "native_graphics_flow.h"

namespace pc_compat::native_shader {

// An acyclic region can have physical back edges: a compiler can place
// a second predecessor after the common tail. Lay out both arms up to
// their nearest common postdominator. Each copy then sees only its own
// incoming definitions, and PixelFlow merges both states at the join.
struct PixelRegion {
    using Schedule=compute_detail::ComputeSchedule;
    struct Block {
        size_t end=0, next=0, taken=0, parent=SIZE_MAX;
        UINT branch=0;
        bool busy=false;
    };
    const std::vector<UINT>& words;
    std::map<size_t,Block> blocks;
    std::vector<UINT> result;
    size_t limit;
    bool trackPc;
    std::vector<Schedule::GraphicsCopy> copies;
    // A loop exit and its fallthrough can share a jump to a distant
    // successor. Aim each copied exit at the end of its own loop.
    std::map<size_t,size_t> localExits;
    // Bound the per-entry DFS exploration. Both arms duplicate the
    // shared tail, so an unbounded region can spend exponential time
    // in EmitDfs without growing the result past its limit. Exceeding
    // the budget fails this region only; Prepare keeps the original
    // layout for the remaining passes.
    size_t dfsWork=0;

    // Iterative postdominator DFS: a long block chain would overflow the
    // worker-thread stack with native recursion. Semantics match the
    // recursive form exactly (already-visited shortcut, busy = cycle).
    bool Visit(size_t root)
    {
        struct Frame { size_t pc; uint8_t stage; size_t common; };
        std::vector<Frame> stack;
        stack.push_back({root,0,0});
        while (!stack.empty()) {
            Frame& frame=stack.back();
            auto& block=blocks.at(frame.pc);
            if (frame.stage==0) {
                if (block.parent!=SIZE_MAX) { stack.pop_back(); continue; }
                // A real cycle belongs to the loop lowerer, never to
                // tail duplication.
                if (block.busy) return false;
                block.busy=true;
                frame.stage=1;
                stack.push_back({block.next,0,0});
                continue;
            }
            if (frame.stage==1) {
                frame.common=block.next;
                if (!block.branch) {
                    block.parent=frame.common;
                    stack.pop_back();
                    continue;
                }
                frame.stage=2;
                stack.push_back({block.taken,0,0});
                continue;
            }
            size_t common=frame.common;
            // Both postdominator chains terminate at the sole exit.
            for (;;) {
                size_t ancestor=block.taken;
                while (ancestor!=common && blocks.at(ancestor).parent!=ancestor)
                    ancestor=blocks.at(ancestor).parent;
                if (ancestor==common) break;
                common=blocks.at(common).parent;
            }
            block.parent=common;
            stack.pop_back();
        }
        return true;
    }

    bool Emit(size_t pc,size_t exit,UINT depth)
    {
        if (depth>8) return false;
        while (pc!=exit) {
            const auto& b=blocks.at(pc);
            if (result.size()+b.end-pc>limit || b.parent==pc) return false;
            if (trackPc && b.end>pc) copies.push_back({pc,b.end,result.size()});
            const auto base=result.size();
            result.insert(result.end(),words.begin()+pc,words.begin()+b.end);
            for (auto it=localExits.lower_bound(pc);it!=localExits.end() && it->first<b.end;++it) {
                const auto [from,to]=*it;
                if (to>b.end || to<=from || to-from>32768) return false;
                result[base+from-pc]=(words[from]&0xffff0000u)|UINT(to-from-1);
            }
            if (b.branch) {
                // EXECZ must still bypass exactly its selected interval.
                // Inverting it or moving the restore changes helper lanes.
                const bool two=b.taken!=b.parent;
                if (two && (b.branch>>16)>=0xbf88) return false;
                // Two arms can select disjoint EXEC subsets and share
                // one MOV EXEC. Keep each save, its EXECZ bypass and its
                // matching restore on the same edge. Each reaching save
                // is then validated independently by PixelExecution.
                const bool restore=two && !depth && b.parent+1==exit &&
                    (words[b.parent]>>8==0xbefe03 || words[b.parent]>>8==0xbefe04);
                const auto join=restore ? exit : b.parent;
                const auto split=result.size();
                result.push_back(b.branch&0xffff0000u);
                if (!Emit(b.next,join,depth+1)) return false;
                if (two) result.push_back(0xbf820000);
                if (result.size()-split>32768) return false;
                result[split]|=static_cast<UINT>(result.size()-split-1);
                if (two) {
                    const auto other=result.size();
                    if (!Emit(b.taken,join,depth+1) || result.size()-other>32767) return false;
                    result[other-1]|=static_cast<UINT>(result.size()-other);
                }
                if (restore) return true;
            }
            pc=b.parent;
        }
        return true;
    }

    using Edges=std::map<size_t,size_t>;
    // Place the taken arm [start,last) beside its guard, inverting
    // the guard to skip it. A cold arm ends with a return jump that
    // is replaced here. A private tail falls through at last==after.
    // Preserve both the actual branch targets and original GETPC sites.
    static bool MoveArm(std::vector<UINT>& code,const Edges& edges,const std::vector<bool>& boundary,
                        size_t split,size_t start,size_t last,size_t after,size_t join,Schedule& schedule)
    {
        const bool alternate=join!=split+1;
        const size_t count=last-start+unsigned(alternate);
        if (!count || count>32767 || join-split-1>32767) return false;
        for (size_t i=start;i<last;++i)
            if (boundary[i] && (code[i]==0xbf810000 || code[i]>>26==0x3e)) return false;
        const auto relocate=[&](size_t pc) {
            if (pc<=split) return pc;
            if (pc>=start && pc<last) return split+1+(pc-start);
            return pc<start ? pc+count : pc-(after-start)+count;
        };
        const auto replaced=[&](size_t pc){return pc==split || (last<after && pc==last);};
        for (const auto& [from,to]:edges) {
            if (replaced(from)) continue;
            if (to>=start && to<after) return false;
            const auto delta=int64_t(relocate(to))-int64_t(relocate(from))-1;
            if (delta<-32768 || delta>32767) return false;
        }
        for (const auto& [from,to]:edges) if (!replaced(from)) {
            const auto delta=int64_t(relocate(to))-int64_t(relocate(from))-1;
            code[from]=(code[from]&0xffff0000u)|static_cast<uint16_t>(delta);
        }
        std::vector<UINT> arm(code.begin()+start,code.begin()+last);
        if (alternate) arm.push_back(0xbf820000u|UINT(join-split-1));
        code[split]=(((code[split]>>16)^1u)<<16)|UINT(count);
        const Schedule::GraphicsCopy ranges[]{{start,last,0},{split+1,start,count}};
        schedule.RelocateGraphics(split+1,after,count+(start-split-1),ranges);
        code.erase(code.begin()+start,code.begin()+after);
        code.insert(code.begin()+split+1,arm.begin(),arm.end());
        return true;
    }

    // Acyclic cold arms can be laid out beyond the normal and null
    // exports. Move a single-entry cold arm beside its split
    // and invert the conditional. Its backward S_BRANCH then becomes
    // a fallthrough or a forward jump over the other arm. Do this before
    // discovering loop latches and EXECZ join offsets.
    static bool FoldColdArm(std::vector<UINT>& code,const Edges& edges,
                            const std::vector<bool>& boundary,size_t firstEnd,Schedule& schedule)
    {
        // An early EXP_NULL can terminate the empty coverage arm before
        // a live arm. The latter has its own terminal. Walk the ordered
        // split points once and never move a return across its local END.
        size_t terminal=firstEnd;
        for (const auto& [split,start]:edges) {
            const UINT head=code[split]>>16;
            while (terminal<=split) {
                do { ++terminal; } while (terminal<code.size() &&
                    (!boundary[terminal] || code[terminal]!=0xbf810000));
            }
            if (start<=terminal || head<0xbf84 || head>0xbf87 ||
                !boundary[start-1] || (code[start-1]!=0xbf810000 && code[start-1]>>16!=0xbf82))
                continue;
            // A cold predecessor can skip a shared predicated tail on
            // EXECZ, or enter it through the final S_BRANCH. Keep both
            // targets in the hot interval. The next CFG pass duplicates
            // that tail and checks each save against its MOV EXEC.
            auto jump=edges.lower_bound(start);
            while (jump!=edges.end() && code[jump->first]>>16!=0xbf82 &&
                   code[jump->first]>>16<=0xbf88 && jump->second>split && jump->second<=terminal)
                ++jump;
            if (jump==edges.end() || code[jump->first]>>16!=0xbf82 ||
                jump->second<=split || jump->second>terminal) continue;
            const auto [last,join]=*jump;
            // The final guard END after an unconditional return has
            // no fallthrough predecessor. Retire it only if it too has
            // no incoming edge and only alignment words follow it.
            size_t after=last+1;
            if (after<code.size() && code[after]==0xbf810000 &&
                std::all_of(code.begin()+after+1,code.end(),[](UINT op){return op==0xbf9f0000;}))
                ++after;
            if (MoveArm(code,edges,boundary,split,start,last,after,join,schedule)) return true;
        }
        return false;
    }

    // A guard skips a straight-line suffix shared by two arms (for
    // example MOV EXEC after two different loops). Give the first arm
    // its own suffix before S_BRANCH. A branch into the suffix keeps
    // its exact entry, including a bypass landing on S_BRANCH itself.
    static bool CopyExit(std::vector<UINT>& code,const Edges& edges,const std::vector<bool>& boundary,
                         size_t split,size_t branch,size_t join,size_t target,size_t budget,Schedule& schedule)
    {
        const size_t count=target-join;
        if (count>budget-code.size() || target-branch>32768) return false;
        const auto next=edges.lower_bound(join);
        if (next!=edges.end() && next->first<target) return false;
        for (size_t pc=join;pc<target;++pc)
            if (boundary[pc] && (code[pc]==0xbf810000 || code[pc]>>26==0x3e)) return false;
        // Incoming edges to the old S_BRANCH must execute the suffix.
        // All original addresses after it, including the other arm's
        // copy of the suffix, move by the insertion length.
        const auto delta=[&](size_t from,size_t to) {
            // The jump itself and its new target both move by count.
            if (from==branch) return int64_t(target-branch-1);
            const auto move=[&](size_t pc){return pc<=branch ? pc : pc+count;};
            const bool local=from>=split && from<branch && to>=join && to<=target;
            const size_t dest=local ? branch+(to-join) : move(to);
            return int64_t(dest)-int64_t(move(from))-1;
        };
        for (const auto& [from,to]:edges) {
            const auto distance=delta(from,to);
            if (distance<-32768 || distance>32767) return false;
        }
        for (const auto& [from,to]:edges)
            code[from]=(code[from]&0xffff0000u)|static_cast<uint16_t>(delta(from,to));
        const Schedule::GraphicsCopy ranges[]{{join,target,0}};
        schedule.RelocateGraphics(branch,branch+1,count+1,ranges);
        const std::vector<UINT> copy(code.begin()+join,code.begin()+target);
        code.insert(code.begin()+branch,copy.begin(),copy.end());
        return true;
    }

    // An inner scalar guard crosses the enclosing ELSE to reach J.
    // A preceding S_BRANCH to J is an equivalent local target even
    // when an empty-wave terminal lies between the two arms. If the
    // taken edge has private work before J, keep it on that edge only.
    static bool FoldExit(std::vector<UINT>& code,const Edges& edges,const std::vector<bool>& boundary,
                         size_t split,size_t target,size_t budget,Schedule& schedule)
    {
        const UINT head=code[split]>>16;
        if (head<0xbf84 || head>0xbf87) return false;
        for (auto it=edges.lower_bound(split);it!=edges.begin();) {
            const auto [guard,other]=*--it;
            const UINT outer=code[guard]>>16;
            if (outer<0xbf84 || outer>0xbf87 || other<=split+2 || other>=target) continue;
            // An EXP_NULL terminal may separate the first arm's jump
            // from the ELSE. Leave it in place for EmptyTerminal to
            // verify, including the survivor mask and the exact END.
            const auto [branch,join]=*std::prev(edges.lower_bound(other));
            if (branch<=split || code[branch]>>16!=0xbf82 ||
                (branch+1!=other && (!boundary[other-1] || code[other-1]!=0xbf810000))) continue;
            // An empty-coverage branch also lands just after S_BRANCH.
            // Its block terminates with EXP_NULL/END instead of entering
            // a sibling of this split. Let EmptyTerminal keep that edge.
            const auto sibling=edges.lower_bound(other);
            const size_t stop=sibling==edges.end() ? target : (std::min)(target,sibling->first);
            bool terminal=false;
            for (size_t pc=other;pc<stop;++pc)
                if (boundary[pc] && (code[pc]>>26==0x3e || code[pc]==0xbf810000)) {
                    terminal=true;
                    break;
                }
            if (terminal) continue;
            if (join==target) {
                code[split]=(head<<16)|UINT(branch-split-1);
                return true;
            }
            if (join<target) {
                if (join>other && CopyExit(code,edges,boundary,split,branch,join,target,budget,schedule))
                    return true;
                continue;
            }
            // No fallthrough, extra predecessor or side exit may be
            // lost. MoveArm checks all incoming edges before mutation.
            if (code.size()>=budget || !boundary[target-1] ||
                code[target-1]>>16!=0xbf82) continue;
            const auto next=edges.lower_bound(target);
            if (next!=edges.end() && next->first<join) continue;
            if (MoveArm(code,edges,boundary,split,target,join,join,branch,schedule)) return true;
        }
        return false;
    }

    // Continuations of two scalar arms can alternate several times
    // before a common exit. Assign each reachable instruction to its
    // unique incoming arm. Sorting whole runs then preserves fallthrough
    // and never duplicates a descriptor load, ballot or register write.
    static bool GroupContinuations(std::vector<UINT>& code,const Edges& edges,
                                   const std::vector<bool>& boundary,size_t start,
                                   size_t second,size_t target,Schedule& schedule)
    {
        size_t exit=target;
        for (auto it=edges.lower_bound(start);it!=edges.end() && it->first<exit;++it)
            exit=(std::max)(exit,it->second);
        // A short diamond with one continuation uses RotateAlternate.
        // With this bound every internal signed branch still fits.
        if (exit==target || exit-start>32767) return false;
        for (const auto& [from,to]:edges) {
            if (from>=start && from<exit) {
                if (to<start) return false;
            } else if (from!=start-1 && to>=start && to<exit) return false;
        }
        std::vector<uint8_t> owners(exit-start);
        std::vector<size_t> work;
        for (const auto root:{start,second}) {
            const uint8_t arm=root==start ? 1 : 2;
            work.push_back(root);
            while (!work.empty()) {
                size_t pc=work.back();
                work.pop_back();
                while (pc<exit) {
                    if (owners[pc-start]) {
                        if (owners[pc-start]!=arm) return false;
                        break;
                    }
                    const UINT op=code[pc];
                    if (op==0xbf810000 || op>>26==0x3e) return false;
                    const auto edge=edges.find(pc);
                    if (edge!=edges.end()) work.push_back(edge->second);
                    do { owners[pc++-start]=arm; } while (pc<exit && !boundary[pc]);
                    if (op>>16==0xbf82) break;
                }
            }
        }
        // A possible fallthrough to exit must stay last. Only decoded
        // unreachable padding may accompany the preceding transfer.
        for (size_t i=0;i<owners.size();++i) if (!owners[i]) {
            if (!i || !boundary[start+i] || code[start+i]!=0xbf800000) return false;
            owners[i]=owners[i-1];
        }
        if (owners.back()!=2) return false;
        std::vector<Schedule::GraphicsCopy> runs;
        std::vector<UINT> ordered;
        std::vector<size_t> offset(owners.size()+1);
        offset.back()=owners.size();
        ordered.reserve(owners.size());
        for (UINT arm=1;arm<=2;++arm) {
            for (size_t i=0;i<owners.size();++i) if (owners[i]==arm) {
                offset[i]=ordered.size();
                if (!i || owners[i-1]!=arm) runs.push_back({start+i,start+i,ordered.size()});
                ++runs.back().end;
                ordered.push_back(code[start+i]);
            }
        }
        if (runs.size()<=2) return false;
        for (auto it=edges.lower_bound(start);it!=edges.end() && it->first<exit;++it) {
            const size_t from=offset[it->first-start], to=offset[it->second-start];
            ordered[from]=(code[it->first]&0xffff0000u)|static_cast<uint16_t>(int64_t(to)-int64_t(from)-1);
        }
        code[start-1]=(code[start-1]&0xffff0000u)|UINT(offset[second-start]);
        schedule.RelocateGraphics(start,exit,ordered.size(),runs);
        std::copy(ordered.begin(),ordered.end(),code.begin()+start);
        return true;
    }

    // A second arm can itself jump over the continuation of the first:
    //   if P goto B; A; jump J; B: ... if Q goto Y; ... jump Y; J: ...
    // Put B first so J follows A, without copying or entering either arm.
    // Require each arm to be closed apart from its own forward exit.
    static bool RotateAlternate(std::vector<UINT>& code,const Edges& edges,
                                const std::vector<bool>& boundary,size_t split,size_t target,
                                Schedule& schedule)
    {
        const UINT head=code[split]>>16;
        if (head<0xbf84 || head>0xbf87) return false;
        for (auto it=edges.lower_bound(split);it!=edges.begin();) {
            const auto [jump,join]=*--it;
            if (code[jump]>>16!=0xbf82 || join<=split+2 || join>=target ||
                !boundary[join-1] || code[join-1]>>16!=0xbf82 || edges.at(join-1)!=target) continue;
            const auto guard=std::find_if(edges.begin(),it,[&](const auto& edge) {
                const UINT kind=code[edge.first]>>16;
                return edge.second==jump+1 && kind>=0xbf84 && kind<=0xbf87;
            });
            if (guard==it) continue;
            const auto start=guard->first+1, second=jump+1, span=join-second;
            if (span>32767 || target-start-span>32767) continue;
            bool closed=true;
            for (const auto& [from,to]:edges) {
                if (from==start-1 || from==jump || from==join-1 || from==split) continue;
                if (from<start || from>=join) {
                    if (to>=start && to<join) closed=false;
                } else if (from<second ? to<start || to>=second : to<second || to>=join)
                    closed=false;
                if (!closed) break;
            }
            if (!closed) continue;
            for (size_t i=start;i<join;++i)
                if (boundary[i] && (code[i]==0xbf810000 || code[i]>>26==0x3e)) {
                    closed=false;
                    break;
                }
            if (!closed) continue;
            if (GroupContinuations(code,edges,boundary,start,second,target,schedule)) return true;
            // Q now reaches the same exit through B's final jump. All
            // interior branches keep both endpoints in their own block.
            code[split]=(head<<16)|UINT(join-2-split);
            code[start-1]=(((code[start-1]>>16)^1u)<<16)|UINT(span);
            code[join-1]=0xbf820000u|UINT(target-start-span);
            code[jump]=0xbf820000u;
            const Schedule::GraphicsCopy ranges[]{{second,join,0},{start,second,span}};
            schedule.RelocateGraphics(start,join,join-start,ranges);
            std::rotate(code.begin()+start,code.begin()+second,code.begin()+join);
            return true;
        }
        return false;
    }

    // A shared continuation can precede its callers or follow its exits:
    // jump H; C: ... jump J; H: ... if P goto C; ... jump C+N; ... J:
    // H: ... if P goto C; ... jump C+N; ... J: ... jump X; C: ... jump J; X:
    // Place C after the last caller. Neither block falls through to the
    // other. The initial jump becomes a fallthrough, including on reentry
    // through an enclosing loop latch targeting H.
    static bool MoveContinuation(std::vector<UINT>& code,const Edges& edges,
                                 const std::vector<bool>& boundary,Schedule& schedule)
    {
        for (const auto& [last,entry]:edges) {
            if (entry==last || code[last]>>16!=0xbf82) continue;
            const auto before=edges.lower_bound(entry);
            if (before==edges.begin()) continue;
            const auto [skip,body]=*std::prev(before);
            if (code[skip]>>16!=0xbf82 || body<=entry || (last>=skip && last<body)) continue;
            const bool late=last<skip;
            const auto [tail,exit]=*std::prev(edges.lower_bound(body));
            if (tail<=entry || code[tail]>>16!=0xbf82 || exit<=last || (late && exit>=skip)) continue;
            size_t first=entry;
            bool closed=true;
            for (const auto& [from,to]:edges) {
                if (from==skip) continue;
                if (from>skip && from<body) {
                    // Every exit runs beyond the callers. In particular
                    // a real cycle through H must stay with the loop pass.
                    if (to>skip && to<body) {
                        if (to<=from || to>tail) { closed=false; break; }
                    } else if (to<=last || (late && to>=skip)) { closed=false; break; }
                } else if (to>skip && to<body) {
                    if ((!late && from<body) || from>last || to>tail) { closed=false; break; }
                    first=(std::min)(first,to);
                }
            }
            if (!closed || first==entry) continue;
            const auto start=late ? last+1 : skip, end=late ? body : last+1;
            // Drop only unreferenced S_NOP alignment after either jump.
            for (size_t i=start;i<end;++i) if (boundary[i]) {
                if (code[i]==0xbf810000 || code[i]>>26==0x3e ||
                    (((i>skip && i<first) || (i>tail && i<body)) && code[i]!=0xbf800000)) {
                    closed=false;
                    break;
                }
            }
            if (!closed) continue;
            // Map *all* incoming edges to both runs, including external
            // targets inside the intervening run and the removed jump.
            const auto cold=tail+1-first, hot=late ? skip-start : end-body;
            const auto length=hot+cold;
            const Schedule::GraphicsCopy ranges[]{
                {first,tail+1,late ? 0 : hot},
                {late ? start : body,late ? skip : end,late ? cold : 0}};
            const auto move=[&](size_t pc) {
                if (pc<start) return pc;
                if (pc>=end) return pc-(end-start)+length;
                if (pc==skip) return late ? start+length : start;
                const auto& run=ranges[pc>skip && pc<body ? 0 : 1];
                return start+run.offset+(pc-run.begin);
            };
            for (const auto& [from,to]:edges) if (from!=skip) {
                const auto delta=int64_t(move(to))-int64_t(move(from))-1;
                if (delta<-32768 || delta>32767) { closed=false; break; }
            }
            if (!closed) continue;
            for (const auto& [from,to]:edges) if (from!=skip) {
                const auto delta=int64_t(move(to))-int64_t(move(from))-1;
                code[from]=(code[from]&0xffff0000u)|static_cast<uint16_t>(delta);
            }
            schedule.RelocateGraphics(start,end,length,ranges);
            code.erase(code.begin()+tail+1,code.begin()+body);
            code.erase(code.begin()+skip,code.begin()+first);
            std::rotate(code.begin()+start,code.begin()+start+(late ? hot : cold),
                        code.begin()+start+length);
            return true;
        }
        return false;
    }

    // S_BRANCH can enter a loop below its update block. Peel the first
    // body so that its definitions reach the update on the back edge.
    // The inverted latch bypasses the entire natural loop on early exit.
    static bool PeelLoop(std::vector<UINT>& code,const Edges& edges,
                         const std::vector<bool>& boundary,size_t budget,Schedule& schedule)
    {
        for (const auto& [at,body]:edges) {
            if (code[at]>>16!=0xbf82 || body<=at+1) continue;
            for (auto it=edges.lower_bound(body);it!=edges.end();++it) {
                const auto [last,header]=*it;
                const UINT head=code[last]>>16;
                if (header<=at || header>=body || head<0xbf84 || head>0xbf87 ||
                    last+1-header>32767 || last+1>=code.size()) continue;
                const size_t count=last+1-body;
                if (code.size()-(header-at)+count>budget) continue;
                bool valid=true;
                for (size_t i=at+1;i<header;++i)
                    if (code[i]!=0xbf800000) valid=false;
                // A preceding EXP_NULL and END can belong to a different
                // edge. Only the actual loop must be free of terminals.
                for (size_t i=header;i<last;++i)
                    if (boundary[i] && (code[i]>>26==0x3e || code[i]==0xbf810000)) valid=false;
                // Require a unique entry and latch. Every branch in
                // the duplicated body keeps its original relative offset.
                const auto relocate=[&](size_t pc) {
                    return pc<=at ? pc : pc-(header-at)+count;
                };
                for (const auto& [from,to]:edges) {
                    if (from==at || from==last) continue;
                    if (from>at && from<last) {
                        if (from<body || to<body || to>last) { valid=false; break; }
                    } else if (to>at && to<=last) { valid=false; break; }
                    const auto delta=int64_t(relocate(to))-int64_t(relocate(from))-1;
                    if (delta<-32768 || delta>32767) { valid=false; break; }
                }
                if (!valid) continue;
                std::vector<UINT> copy(code.begin()+body,code.begin()+last);
                copy.push_back(((head^1u)<<16)|UINT(last+1-header));
                for (const auto& [from,to]:edges) if (from<at || from>last) {
                    const auto delta=int64_t(relocate(to))-int64_t(relocate(from))-1;
                    code[from]=(code[from]&0xffff0000u)|static_cast<uint16_t>(delta);
                }
                const Schedule::GraphicsCopy ranges[]{{body,last,0}};
                schedule.RelocateGraphics(at,header,copy.size(),ranges);
                code.erase(code.begin()+at,code.begin()+header);
                code.insert(code.begin()+at,copy.begin(),copy.end());
                return true;
            }
        }
        return false;
    }

    // Normalize a loop whose condition is above an unconditional latch.
    // Some entries bypass a restore/update block on the first trip. Copy
    // only the test region, keeping the bypass and every continue edge:
    //
    //   jump test; update: U; test: T; if exit; B; jump update
    //   T; if exit; body: B; U; T; if !exit jump body
    //
    // Without a bypass U is empty. T can itself contain a closed loop.
    static bool RotateTest(std::vector<UINT>& code,const Edges& edges,
                           const std::vector<bool>& boundary,size_t limit,size_t budget,Schedule& schedule)
    {
        for (const auto& [check,exit]:edges) {
            const UINT head=code[check]>>16;
            if ((head!=0xbf84 && head!=0xbf85) || exit<=check+1 || exit>limit) continue;
            // check itself is an edge strictly below exit. This lookup
            // cannot step before begin, even for the first branch.
            const auto [latch,update]=*std::prev(edges.lower_bound(exit));
            if (latch<=check+1 || code[latch]>>16!=0xbf82 || update>=check) continue;
            size_t start=update, test=update;
            auto before=edges.lower_bound(update);
            if (before!=edges.begin()) {
                const auto [jump,to]=*std::prev(before);
                if (code[jump]>>16==0xbf82 && update<to && to<=check) {
                    start=jump;
                    test=to;
                }
            }
            const auto padding=[&](size_t from,size_t to) {
                for (size_t i=from;i<to;++i) if (code[i]!=0xbf800000) return false;
                return true;
            };
            if (test>=check || !padding(latch+1,exit) ||
                (start!=update && !padding(start+1,update))) continue;
            const size_t body=check+1, length=body-test, advance=test-update;
            const size_t span=latch-body+advance+length;
            if (span>32767 || code.size()-(exit-start)+length+span>budget) continue;
            const auto relocate=[&](size_t i) {
                if (i>=exit) return i-(exit-start)+length+span;
                return i==test ? start : i;
            };
            bool valid=true;
            // An earlier EXP_NULL may have finished a different path.
            // The copied test, update and body must still be terminal-free.
            for (size_t i=start;i<exit;++i)
                if (boundary[i] && (code[i]>>26==0x3e || code[i]==0xbf810000)) valid=false;
            for (const auto& [from,to]:edges) {
                if (from==check || from==latch || (start<update && from==start)) continue;
                if (from<start || from>=exit) {
                    // Both entries execute T first. No original edge
                    // outside the region may enter a later copy of U.
                    if (to>start && to<exit && to!=test) {valid=false;break;}
                    const auto delta=int64_t(relocate(to))-int64_t(relocate(from))-1;
                    if (delta<-32768 || delta>32767) {valid=false;break;}
                } else if (from>=test && from<check) {
                    // Rotate an inner unconditional latch first. Never
                    // duplicate a second unnormalized loop in the test.
                    if (to<test || to>check || (to<=from && code[from]>>16==0xbf82)) {
                        valid=false;
                        break;
                    }
                } else if (from>=body && from<latch) {
                    if (to!=update && (to<body || to>latch)) {valid=false;break;}
                } else {valid=false;break;}
            }
            if (!valid) continue;
            std::vector<UINT> copy(code.begin()+test,code.begin()+body);
            copy.back()=(head<<16)|UINT(span);
            copy.insert(copy.end(),code.begin()+body,code.begin()+latch);
            copy.insert(copy.end(),code.begin()+update,code.begin()+test);
            copy.insert(copy.end(),code.begin()+test,code.begin()+check);
            copy.push_back(((head^1u)<<16)|UINT(65536-span));
            for (const auto& [from,to]:edges) {
                if (from<start || from>=exit) {
                    const auto delta=int64_t(relocate(to))-int64_t(relocate(from))-1;
                    code[from]=(code[from]&0xffff0000u)|static_cast<uint16_t>(delta);
                } else if (from>=body && from<latch && to==update) {
                    // The restore now follows the body, including the
                    // EXECZ path that bypasses its final predicated writes.
                    copy[length+from-body]=(code[from]&0xffff0000u)|UINT(latch-from-1);
                }
            }
            const Schedule::GraphicsCopy ranges[]{{test,latch,0},{update,check,latch-test}};
            schedule.RelocateGraphics(start,exit,copy.size(),ranges);
            code.erase(code.begin()+start,code.begin()+exit);
            code.insert(code.begin()+start,copy.begin(),copy.end());
            return true;
        }
        return false;
    }

    bool Build(const Edges& edges,size_t start,size_t exit)
    {
        blocks[start];
        blocks[exit].parent=exit;
        // Contract a single-entry natural loop while computing the
        // surrounding acyclic postdominators. Copy its complete body,
        // including nested branches. PixelFlow re-discovers the original
        // latch and validates the back-edge meet on each emitted path.
        std::optional<Edges> contracted;
        for (const auto& [at,target]:edges) {
            const UINT kind=words[at]>>16;
            if (at<start || at>=exit || target<start || target>=at ||
                kind<0xbf84 || kind>0xbf87) continue;
            const size_t after=at+1;
            const auto next=edges.find(after);
            const bool jump=after<exit && next!=edges.end() &&
                            words[after]>>16==0xbf82 && next->second>after;
            bool closed=true;
            for (const auto& [from,to]:edges) {
                if (from<target || from>=after) {
                    if (to>target && to<after) { closed=false; break; }
                } else if (to<target || to>after) {
                    if (!jump || to!=next->second) { closed=false; break; }
                }
            }
            if (!closed) continue;
            if (!contracted) contracted.emplace(edges);
            for (auto it=edges.lower_bound(target);it!=edges.end() && it->first<after;++it) {
                if (it->second>after) localExits[it->first]=after;
                contracted->erase(it->first);
            }
        }
        const auto& outer=contracted ? *contracted : edges;
        for (const auto& [at,target]:outer) {
            if (at<start || at>=exit) {
                if (target>start && target<exit) return false; // second entry
                continue;
            }
            if (target<start || target>exit) return false;
            // A closed EXECNZ waterfall is one indivisible fallthrough
            // for the surrounding scalar diamond. Keep its original
            // displacement and instructions. The final scan rediscovers
            // every latch, and PixelPartition still checks the complete
            // body and matching restore on each incoming path.
            if (words[at]>>16==0xbf89 && target<at) {
                for (const auto& [from,to]:outer) {
                    if (from==at) continue;
                    // A second descriptor key can drain an inner
                    // partition. It must be strictly contained and
                    // pass this same single-entry check on its turn.
                    if (from<at && to>target && to<from && words[from]>>16==0xbf89) continue;
                    if ((from>=target && from<at) || (to>target && to<=at)) return false;
                }
                continue;
            }
            blocks[at+1];
            blocks[target];
            if (blocks.size()>96) return false;
        }
        for (auto it=blocks.begin();it->first!=exit;++it) {
            auto& b=it->second;
            b.next=b.end=std::next(it)->first;
            const auto edge=outer.find(b.end-1);
            if (edge==outer.end()) continue;
            // Another branch may enter immediately after the latch.
            if (words[edge->first]>>16==0xbf89 && edge->second<edge->first) continue;
            const UINT op=words[--b.end];
            if (op>>16==0xbf82) b.next=edge->second;
            else {
                b.branch=op;
                b.taken=edge->second;
            }
        }
        if (!Visit(start)) return false;
        for (const auto& [at,b]:blocks) {
            if (b.parent!=SIZE_MAX) continue;
            // The only unreachable words permitted here are padding.
            if (b.branch || outer.contains(b.end)) return false;
            for (auto i=at;i<b.end;++i) if (words[i]!=0xbf800000) return false;
        }
        return Emit(start,exit,0);
    }

    struct DfsFixup {
        size_t at;
        size_t target;
        std::map<size_t,size_t> path;
        bool takenSide=false;
    };
    struct DfsOutcome {
        bool ok=false;
        bool reachedExit=false;
        bool unconditional=false;
        size_t backedge=SIZE_MAX;
        std::map<size_t,size_t> emitted;
    };

    // Per-entry tail duplication for regions the postdominator emit
    // rejects: multi-entry loops and extra incoming edges. Each DFS
    // arm carries the copy positions of its own ancestors, so a
    // back edge retargets to the copy emitted on that same path
    // while shared tails are duplicated per arm. EXECZ intervals
    // are duplicated only when their bypass lands on the region
    // exit or on an ancestor copy.
    DfsOutcome EmitDfs(size_t pc,size_t exit,std::map<size_t,size_t> path,
                       std::vector<DfsFixup>& fixups,bool takenSide=false,int depth=0)
    {
        DfsOutcome out;
        if (path.size()>128 || depth>48 || ++dfsWork>200000) return out;
        const auto patch=[&](size_t at,size_t targetPos) {
            const int64_t delta=int64_t(targetPos)-int64_t(at)-1;
            if (delta<-32768 || delta>32767) return false;
            result[at]=(result[at]&0xffff0000u)|static_cast<UINT>(static_cast<uint16_t>(delta));
            return true;
        };
        while (pc!=exit) {
            if (path.count(pc)) {
                out.ok=true;
                out.backedge=pc;
                return out;
            }
            const auto bit=blocks.find(pc);
            if (bit==blocks.end()) return out;
            const Block& b=bit->second;
            if (result.size()+(b.end-pc)>limit) return out;
            path[pc]=result.size();
            out.emitted[pc]=result.size();
            size_t emitEnd=(std::min)(b.end,exit);
            // An END word terminates this arm copy. Emit through it
            // and stop the arm there, retaining the complete
            // EXP/END epilogue in this copy only.
            bool truncated=false;
            for (size_t i=pc;i<emitEnd;++i)
                if (words[i]==0xbf810000) { emitEnd=i+1; truncated=true; break; }
            if (trackPc && emitEnd>pc) copies.push_back({pc,emitEnd,result.size()});
            result.insert(result.end(),words.begin()+pc,words.begin()+emitEnd);
            if (truncated || emitEnd==exit) {
                out.ok=true;
                out.reachedExit=true;
                return out;
            }
            if (b.branch) {
                // EXECZ intervals duplicate like other guards here:
                // each copy keeps its own bypass to the copy of its
                // join emitted on the same path.
                const size_t branchPos=result.size();
                result.push_back(b.branch&0xffff0000u);
                const size_t fixupMark=fixups.size();
                DfsOutcome fall=EmitDfs(b.next,exit,path,fixups,false,depth+1);
                if (!fall.ok) return out;
                // The synthetic join jump exists only when the
                // fallthrough arm can actually reach it.
                const size_t synthPos=result.size();
                if (fall.reachedExit && !fall.unconditional) result.push_back(0xbf820000u);
                DfsOutcome taken;
                size_t takenPos=0;
                if (path.count(b.taken)) {
                    takenPos=path[b.taken];
                    taken.ok=true;
                    taken.backedge=b.taken;
                } else {
                    takenPos=result.size();
                    taken=EmitDfs(b.taken,exit,path,fixups,true,depth+1);
                    if (!taken.ok) return out;
                }
                if (!patch(branchPos,takenPos)) return out;
                if (fall.reachedExit && !fall.unconditional) {
                    size_t synthTarget=result.size();
                    if (!patch(synthPos,synthTarget)) return out;
                }
                for (size_t i=fixupMark;i<fixups.size();) {
                    auto& fix=fixups[i];
                    std::optional<size_t> dest;
                    // A back edge belongs to the arm that emitted it:
                    // prefer that arm's copy of its header, then an
                    // ancestor copy on the same path.
                    if (fix.takenSide) {
                        if (taken.emitted.count(fix.target)) dest=taken.emitted[fix.target];
                        else if (fix.path.count(fix.target)) dest=fix.path.at(fix.target);
                        else if (fall.emitted.count(fix.target)) dest=fall.emitted[fix.target];
                    } else {
                        if (fall.emitted.count(fix.target)) dest=fall.emitted[fix.target];
                        else if (fix.path.count(fix.target)) dest=fix.path.at(fix.target);
                        else if (taken.emitted.count(fix.target)) dest=taken.emitted[fix.target];
                    }
                    if (!dest) { ++i; continue; }
                    if (!patch(fix.at,*dest)) return out;
                    fixups.erase(fixups.begin()+static_cast<std::ptrdiff_t>(i));
                }
                for (const auto& [k,v]:fall.emitted) out.emitted[k]=v;
                for (const auto& [k,v]:taken.emitted) out.emitted[k]=v;
                out.ok=true;
                out.reachedExit=fall.reachedExit || taken.reachedExit;
                if (!out.reachedExit)
                    out.backedge=fall.reachedExit ? taken.backedge : fall.backedge;
                return out;
            }
            const size_t sequential=std::next(bit)->first;
            if (!b.branch && b.end<words.size() && (words[b.end]>>16)==0xbf82 &&
                b.next!=sequential) {
                const size_t synthPos=result.size();
                result.push_back(0xbf820000u);
                if (path.count(b.next)) {
                    if (!patch(synthPos,path[b.next])) return out;
                } else {
                    fixups.push_back({synthPos,b.next,path,takenSide});
                }
                out.ok=true;
                out.unconditional=true;
                out.reachedExit=b.next==exit;
                if (!out.reachedExit && path.count(b.next)) out.backedge=b.next;
                return out;
            }
            pc=b.next;
        }
        out.ok=true;
        out.reachedExit=true;
        return out;
    }

    bool BuildDfs(const Edges& edges,size_t start,size_t exit)
    {
        blocks.clear();
        result.clear();
        copies.clear();
        localExits.clear();
        dfsWork=0;
        blocks[start];
        blocks[exit];
        for (const auto& [at,target]:edges) {
            if (at<start || at>=exit) {
                if (target>start && target<exit) return false;
                continue;
            }
            // Targets inside the trimmed terminal suffix (at most
            // the EXP_NULL and END words after the restore) land on
            // the region exit copy.
            if (target<start || target>exit+2) return false;
            if ((words[at]>>16)==0xbf89) return false;
            blocks[at+1];
            blocks[std::min(target,exit)];
            if (blocks.size()>96) return false;
        }
        for (auto it=blocks.begin();it->first!=exit;++it) {
            auto& b=it->second;
            b.next=b.end=std::next(it)->first;
            const auto edge=edges.find(b.end-1);
            if (edge==edges.end()) continue;
            if ((words[edge->first]>>16)==0xbf89) return false;
            const UINT op=words[--b.end];
            if ((op>>16)==0xbf82) b.next=(std::min)(edge->second,exit);
            else {
                b.branch=op;
                b.taken=(std::min)(edge->second,exit);
            }
        }
        std::vector<DfsFixup> fixups;
        DfsOutcome root=EmitDfs(start,exit,{},fixups);
        if (!root.ok) return false;
        // Words no copied path reaches may only be alignment padding.
        // A real instruction there could be a misdecoded extension
        // word, so it keeps the region on the rejecting path.
        for (const auto& [at,b]:blocks) {
            if (at>=exit || root.emitted.count(at)) continue;
            for (size_t i=at;i<b.end && i<exit;++i)
                if (words[i]!=0xbf800000) return false;
        }
        for (const auto& fix:fixups) {
            std::optional<size_t> dest;
            if (fix.target==exit) dest=result.size();
            else if (fix.path.count(fix.target)) dest=fix.path.at(fix.target);
            else if (root.emitted.count(fix.target)) dest=root.emitted[fix.target];
            if (!dest) return false;
            const int64_t delta=int64_t(*dest)-int64_t(fix.at)-1;
            if (delta<-32768 || delta>32767) return false;
            result[fix.at]=(result[fix.at]&0xffff0000u)|static_cast<UINT>(static_cast<uint16_t>(delta));
        }
        return true;
    }
};

// A predicate computed from uniform words under full EXEC is either
// empty or contains every active lane. Its nonzero test is therefore a
// scalar on every host invocation, including the helper lanes of a quad.
// Varying comparisons still require a real guest-wave reduction.
struct PixelFlow {
    using Emitter=compute_detail::rdna::Emitter;
    using State=compute_detail::rdna::State;
    using Predicates=std::bitset<107>;
    using HalfMode=GraphicsLinkage::HalfMode;
    HalfMode rounding=HalfMode::NearestEven;
    struct Arm {
        size_t end;
        State incoming;
        Predicates conditions;
        bool alternate=false, selected=false, localCompare=false;
        HalfMode rounding=HalfMode::NearestEven;
        // A converged diamond may restore coverage on each arm. Keep
        // the incoming helper-domain proof for the not-yet-emitted arm.
        bool restored=false, otherRestored=false, quadInputs=false;
        size_t split=std::string::npos;
        // A nested uniform branch can leave an outer EXEC save live.
        // Both edges must return the same pair before its owner narrows.
        UINT inheritedSave=UINT_MAX;
        size_t selectedStart=SIZE_MAX;
        // Agreement restricted to the selected EXEC. These VGPRs may
        // vary outside the selection and never belong to State::uniform.
        std::bitset<256> selectedWords;
        // The saved edge's VCC is zero outside the selection ending
        // here. Alternate swaps this proof along with the register file.
        size_t voteJoin=0;
        // Whole-quad definitions on the completed edge before dropping
        // its helpers. State::v also contains later covered-only writes.
        std::bitset<256> helperInputs;
        // A sentinel can be reset after its comparison on both edges.
        // Keep the bypass write inside the original scalar decision.
        std::string bypassMoves;
    };
    std::vector<Arm> arms;
    std::map<size_t,size_t> latches;
    std::vector<size_t> destinations;
    Predicates uniform;
    // This proof belongs to the current VCC and EXEC definitions.
    // Independent ALU, SMEM and waits may separate AND from CBRANCH.
    bool execVote=false;
    // A scheduled MOV to VCC may read the result of an earlier EXEC
    // intersection. Keep that proof only within a straight-line interval.
    Predicates liveVotes;
    struct Loop {
        size_t start, end, body;
        bool scalar, masked;
        State entry;
        Predicates conditions;
        // The host barycentrics stand in for guest v0:v1 only until
        // overwritten. A latch meet can drop a body-only definition,
        // but must never turn those VGPRs back into pristine inputs.
        bool readsBary=false, writesBary=false;
        // A child selection must return to this exact EXECZ interval
        // and scalar arm before the next trip starts.
        size_t selectedJoin=0, parentDepth=0, armDepth=0;
        std::bitset<256> vmGuard{};
    };
    std::vector<Loop> loops;
    UINT retries=0;

    bool Open() const { return !loops.empty() || !arms.empty(); }
    bool Selected() const { return !arms.empty() && arms.back().selected; }
    bool Contains(size_t target) const
    {
        return (arms.empty() || target<=arms.back().end) &&
               (loops.empty() || target<=loops.back().end);
    }

    // Restoring covered EXEC for the export needs no explicit helper
    // test: rasterization already suppresses those writes. If a saved
    // mask is ever read as data, materialize its exact bits on entering
    // WQM. A use on either arm is sufficient, even across a back edge.
    Predicates maskInputs;
    void ObserveMaskInputs(UINT op,UINT arg)
    {
        const auto input=[&](UINT reg){if (reg<106) maskInputs.set(reg);};
        const UINT dst=(op>>16)&127, a=op&255, b=(op>>8)&255;
        if (op>>23==0x17d) {
            // SOP1 includes AND_SAVEEXEC and scalar copies of masks.
            if (dst!=126 || (b!=3 && b!=4)) input(a);
        } else if ((op>>30==2 && op>>28!=11) || op>>23==0x17e) {
            // SOP2 and SOPC. Only AND into EXEC is a coverage restore.
            if (dst!=126 || ((op>>23)|1u)!=0x10f) {
                input(a);
                input(b);
            }
        } else if (op>>26==0x35) {
            // Compact CNDMASK/ADDC/SUBB consume VCC implicitly. VOP3
            // may name an arbitrary saved predicate in SRC2.
            const UINT kind=(op>>16)&1023;
            if (kind==0x101 || (kind>=0x128 && kind<=0x12a)) input((arg>>18)&511);
        }
    }

    size_t scalarHeader=SIZE_MAX, scalarEdge=SIZE_MAX;
    std::vector<UINT> ordered;
    bool Prepare(Emitter& e, std::map<size_t,size_t>& partitions)
    {
        auto& code=e.code;
        // Scan only instruction boundaries. An immediate may have the
        // exact bit pattern of a backwards VCC branch.
        std::vector<UINT> words(code.size()/4);
        if (code.size()%4 || words.empty()) return false;
        std::memcpy(words.data(),code.data(),code.size());
        const size_t budget=words.size()*3;
        // Peeling duplicates diamonds as well as arithmetic. Bound total
        // expansion by words and bound repeated CFG walks separately.
        constexpr UINT maxPasses=24;
        for (UINT pass=0;;++pass) {
            PixelRegion::Edges edges;
            std::vector<bool> boundary(words.size());
            size_t firstEnd=words.size();
            for (size_t i=0;i<words.size();) {
                const size_t n=compute_detail::InstructionLength(words,i);
                if (!n || n>words.size()-i) return false;
                boundary[i]=true;
                const UINT op=words[i], head=op>>16;
                if (!pass) ObserveMaskInputs(op,n>1 ? words[i+1] : 0);
                if (op==0xbf810000) firstEnd=(std::min)(i,firstEnd);
                if (head==0xbf82 || (head>=0xbf84 && head<=0xbf89)) {
                    const size_t target=i+1+static_cast<int16_t>(op);
                    if (target>=words.size() || edges.size()>=16384) return false;
                    edges.emplace(i,target);
                }
                i+=n;
            }
            for (const auto& [at,target]:edges) if (!boundary[target]) return false;
            // The empty coverage arm can terminate before the surviving
            // arm. Its END is a branch-local exit, not a global code limit.
            // EmptyTerminal still verifies coverage and the exact bypass.
            const bool earlyNull=firstEnd<words.size() && firstEnd>=2 &&
                boundary[firstEnd-2] && words[firstEnd-2]==0xf8001890 && !words[firstEnd-1];
            if (pass<maxPasses && edges.size()<=512 &&
                (PixelRegion::FoldColdArm(words,edges,boundary,firstEnd,e.schedule) ||
                 PixelRegion::MoveContinuation(words,edges,boundary,e.schedule) ||
                 PixelRegion::PeelLoop(words,edges,boundary,budget,e.schedule) ||
                 PixelRegion::RotateTest(words,edges,boundary,earlyNull ? words.size() : firstEnd,
                                         budget,e.schedule))) continue;
            bool changed=false;
            // Only normalize crossing intervals. Straight diamonds and
            // natural loops retain their original offsets and lowering.
            if (pass<maxPasses && edges.size()<=512) for (const auto& [at,target]:edges) {
                const UINT branch=words[at]>>16;
                // Two conditional intervals may cross without any S_BRANCH.
                // The shared suffix is then reached by both a fallthrough
                // and an earlier taken edge. Preserve the EXECZ restore
                // boundary and let the region builder prove a single exit.
                const bool execJoin=branch==0xbf88;
                if (branch>0xbf88 || target<=at+1) continue;
                // EXECZ may cross a scalar diamond only when it jumps
                // directly to a decoded MOV EXEC, never to a literal.
                if (execJoin && words[target]>>8!=0xbefe03 && words[target]>>8!=0xbefe04) continue;
                size_t start=at, exit=target;
                bool shared=false;
                for (const auto& [from,to]:edges) {
                    if (from>=at) break;
                    const UINT head=words[from]>>16;
                    if (head<0xbf84 || head>0xbf87 || to<=at || to>=target) continue;
                    // A single edge to the word after S_BRANCH is an
                    // ordinary else. Multiple guards can share that same
                    // else. Give each guard its own incoming register state
                    // by emitting the common tail up to its postdominator.
                    shared=start!=at || branch!=0xbf82 || to!=at+1;
                    if (start==at) start=from;
                    if (shared) break;
                }
                if (!shared) {
                    changed=PixelRegion::RotateAlternate(words,edges,boundary,at,target,e.schedule);
                    if (changed) break;
                    continue;
                }
                const auto foldExit=[&] {
                    return PixelRegion::FoldExit(words,edges,boundary,at,target,budget,e.schedule);
                };
                for (auto it=edges.lower_bound(start);it!=edges.end() && it->first<exit;++it)
                    exit=(std::max)(exit,it->second);
                if (!execJoin) {
                    // Additional guards may enter the shared suffix or
                    // leave it for a farther exit. Grow the region to
                    // include every such edge before building, so the
                    // builder sees one closed interval instead of
                    // rejecting the first extra entry or exit it meets.
                    bool extended=true;
                    while (extended) {
                        extended=false;
                        for (const auto& [from,to]:edges) {
                            if (from<start && to>start && to<exit) {
                                start=from;
                                extended=true;
                            } else if (from>=start && from<exit && to>exit) {
                                exit=to;
                                extended=true;
                            } else if (from>=exit && to>=start && to<exit) {
                                // The block at the exit may branch back
                                // into the region. Include that block
                                // when an internal edge reaches it, so
                                // the builder sees no external entry.
                                bool hit=false;
                                for (const auto& [innerFrom,innerTo]:edges)
                                    if (innerFrom>=start && innerFrom<exit && innerTo==exit) {
                                        hit=true;
                                        break;
                                    }
                                if (hit) {
                                    exit=from+1;
                                    extended=true;
                                }
                            }
                        }
                    }
                }
                // A MOV EXEC restore immediately before the terminal
                // suffix ends the duplicated region: each copy keeps
                // its own restore, and the suffix itself stays shared.
                bool trimmedRestore=false;
                if (!execJoin && exit>target+1 && boundary[target] &&
                    (words[target]>>8==0xbefe03 || words[target]>>8==0xbefe04)) {
                    bool innerTerminal=false;
                    for (size_t pc=start;pc<=target;++pc)
                        if (boundary[pc] && (words[pc]==0xbf810000 || words[pc]>>26==0x3e)) {
                            innerTerminal=true;
                            break;
                        }
                    if (!innerTerminal) {
                        exit=target+1;
                        trimmedRestore=true;
                    }
                }
                if (execJoin) {
                    // A scalar bypass may already target the word after
                    // the restore. A prior EXP_NULL terminal can precede
                    // this live region, but must never be copied into it.
                    if (exit>target+1) continue;
                    exit=target+1;
                }
                bool terminalRegion=false;
                bool loopRegion=false;
                for (const auto& [from,to]:edges)
                    if (from>=start && from<exit && to<from) loopRegion=true;
                const bool dfsTerminal=!execJoin && branch==0xbf82 && loopRegion;
                if (execJoin || exit>firstEnd) {
                    if (!execJoin && (!earlyNull || start<=firstEnd)) {
                        // A shared exit does not copy the EXP_NULL arm.
                        changed=foldExit();
                        if (changed) break;
                        if (!trimmedRestore && !dfsTerminal) continue;
                    }
                    for (size_t pc=start;pc<exit;++pc)
                        if (boundary[pc] && (words[pc]==0xbf810000 || words[pc]>>26==0x3e)) {
                            terminalRegion=true;
                            break;
                        }
                    if (terminalRegion && !dfsTerminal) continue;
                }
                PixelRegion region{words,{}, {},(std::min)(4*(exit-start),budget-words.size()+exit-start),
                                   e.schedule.tableStart!=0,{}};
                // Terminal regions keep their epilogue in each copy
                // through the DFS builder only; the postdominator
                // emit would drop or misplace the EXP/END suffix.
                if (!terminalRegion && !region.Build(edges,start,exit)) {
                    changed=foldExit();
                    if (changed) break;
                    // The postdominator emit cannot represent
                    // multi-entry loops. Duplicate per entry path
                    // instead, with back edges retargeted to the
                    // copy emitted on their own path.
                    region.limit=budget-words.size()+exit-start;
                    if (!region.BuildDfs(edges,start,exit)) continue;
                } else if (terminalRegion) {
                    changed=foldExit();
                    if (changed) break;
                    region.limit=budget-words.size()+exit-start;
                    if (!region.BuildDfs(edges,start,exit)) continue;
                }
                const auto& copy=region.result;
                if (words.size()-(exit-start)+copy.size()>budget) return false;
                if (copy.size()==exit-start && std::equal(copy.begin(),copy.end(),words.begin()+start))
                    continue;
                // External branches, including the shared empty-wave
                // terminal, keep both endpoints in original coordinates.
                const auto relocate=[&](size_t pc) {
                    return pc<exit ? pc : pc-(exit-start)+copy.size();
                };
                for (const auto& [from,to]:edges) if (from<start || from>=exit) {
                    const auto delta=int64_t(relocate(to))-int64_t(relocate(from))-1;
                    if (delta<-32768 || delta>32767) return false;
                    words[from]=(words[from]&0xffff0000u)|static_cast<uint16_t>(delta);
                }
                e.schedule.RelocateGraphics(start,exit,copy.size(),region.copies);
                words.erase(words.begin()+start,words.begin()+exit);
                words.insert(words.begin()+start,copy.begin(),copy.end());
                changed=true;
                break;
            }
            if (changed) continue;
            for (const auto& [at,target]:edges) {
                destinations.push_back(target);
                // One straight-line SCC0 cycle has no alternate entry.
                // Its induction and memory operands are re-read on each
                // trip; never synthesize a host loop for an unknown vote.
                if (edges.size()==1 && words[at]>>16==0xbf84 && target<at && at<firstEnd) {
                    scalarHeader=target;
                    scalarEdge=at;
                }
                // Natural scalar loops inside a branch need an actual
                // back-edge meet. Static single-edge loops keep their
                // bounded evaluation, including the endless-loop check.
                const auto kind=words[at]&0xfffe8000u;
                if ((kind==0xbf868000u || (kind==0xbf848000u && at!=scalarEdge)) &&
                    !latches.emplace(target,at).second)
                    return false;
                // Only a decoded backward EXECNZ can delimit a descriptor
                // partition. Use the final layout after tail duplication.
                if ((words[at]&0xffff8000u)==0xbf898000u && !partitions.emplace(target,at).second)
                    return false;
            }
            if (pass) {
                ordered=std::move(words);
                code={reinterpret_cast<const uint8_t*>(ordered.data()),ordered.size()*sizeof(UINT)};
            }
            return true;
        }
    }

    // A bypass may leave a scalar load undefined but establish a
    // vector guard that forces the following vote. Evaluate only the
    // pure predicate region on this edge, with unknown SCC as both
    // possibilities. Keep the ordinary decoder on the loaded edge.
    bool ExtendGuard(Emitter& e,Arm& arm)
    {
        if (arm.selected || arm.alternate || arm.inheritedSave!=UINT_MAX ||
            !loops.empty() || arms.size()>=8) return false;
        auto& bypass=arm.incoming;
        enum Truth { Either, Clear, Set };
        std::array<Truth,107> masks{};
        Predicates written;
        std::bitset<106> laneWords;
        std::bitset<256> moved;
        std::array<UINT,16> moves;
        size_t moveCount=0;
        bool missing=false, scoped=false, knownCompare=false;
        const bool wide=e.waveSize==64;
        const auto read=[&](UINT r) {
            if (r==126 || r==193) return Set;
            if (r==128) return Clear;
            return r<=106 && written[r] ? masks[r] : Either;
        };
        const auto invert=[](Truth x){return x==Either ? Either : x==Set ? Clear : Set;};
        // Never move a wait, memory access, EXEC change or export.
        for (size_t pc=e.pc;pc<e.pc+moves.size();++pc) {
            UINT op=0;
            if (!compute_detail::ReadPod(e.code,pc*4,op)) return false;
            const UINT head=op>>16, a=op&255, b=(op>>8)&255;
            if (head==0xbf86 || head==0xbf87) {
                const auto end=pc+1+(op&65535);
                // A zero sentinel may guard the first scalar use *after*
                // the vote as well. Only extend a real forward region
                // when this predecessor provably takes that edge.
                if ((!missing && !knownCompare) || (op&0x8000) || !written[106] ||
                    masks[106]!=(head==0xbf87 ? Set : Clear) || (e.masked && !scoped) ||
                    end>=e.code.size()/4 || (arms.size()>1 && end>arms[arms.size()-2].end))
                    return false;
                // Only now is the bypass known to take the branch.
                // Replay the single-word inline writes with the normal
                // VALU decoder so their bits and all VGPR facts agree.
                // The loaded predecessor still executes the entire region.
                if (moveCount) {
                    std::swap(e.state,bypass);
                    e.body.swap(arm.bypassMoves);
                    for (size_t i=0;i<moveCount;++i)
                        if (!e.Vector(moves[i])) { e.valid=false; break; }
                    e.body.swap(arm.bypassMoves);
                    std::swap(e.state,bypass);
                    if (!e.valid) return false;
                }
                // This path goes directly to the vote target. Its
                // temporary masks and SCC cannot be read after the join.
                for (UINT reg=0;reg<=106;++reg) if (written[reg]) {
                    arm.conditions.reset(reg);
                    for (UINT i=reg;i<=reg+UINT(wide);++i) {
                        bypass.s[i]=compute_detail::rdna::Unknown;
                        bypass.wordWhen[i]=bypass.wholeMask[i]=0;
                    }
                }
                for (UINT i=0;i<laneWords.size();++i) if (laneWords[i]) {
                    // No reaching definition on this incoming edge. Do
                    // not reuse the destination's pre-branch value either.
                    arm.conditions.reset(wide ? i&~1u : i);
                    bypass.s[i]=compute_detail::rdna::Unknown;
                    bypass.wordWhen[i]=bypass.wholeMask[i]=0;
                }
                bypass.scc=bypass.uniformScc=false;
                bypass.knownScc=-1;
                arm.end=end;
                return true;
            }
            if ((op&0xfe01fe00u)==0x7e000200u) {
                // A full inline MOV can replace the sentinel after CMP.
                // It cannot supply a later vote from the old definition.
                const UINT reg=(op>>17)&255;
                UINT bits=0;
                if (e.masked || !knownCompare || !InlineBits(op&511,bits) ||
                    bypass.PendingVector(reg) || bypass.HasSpill(reg) ||
                    bypass.opaque[reg] || e.PartialSource(256+reg)) return false;
                moves[moveCount++]=op;
                moved.set(reg);
                continue;
            }
            if ((op&0xfe01ff00u)==0x7e000500u) {
                // READFIRSTLANE is an arbitrary word on this edge. The
                // vote below must hold for *every* possible first lane.
                // Its only permitted consumer here is a scalar compare,
                // and the other edge still needs an actual uniform VGPR.
                const UINT dst=(op>>17)&255, src=op&255;
                if (!knownCompare || moved[src] || dst>=106 || bypass.pendingScalar[dst] ||
                    !bypass.v[src] || bypass.PendingVector(src) || !e.state.v[src] ||
                    !e.state.uniform[src] || e.state.PendingVector(src) ||
                    written[wide ? dst&~1u : dst]) return false;
                laneWords.set(dst);
                continue;
            }
            if (head>=0xbf00 && head<=0xbf0b) {
                // SCC is unknown even if the bypass has a numeric word.
                // A later CSELECT must prove the vote for both choices.
                // Keep numeric compares alone on the ordinary decoder.
                UINT ignored=0;
                if (a>=106 || b<128 || b>208 || bypass.pendingScalar[a]) return false;
                const bool numeric=!laneWords[a] && (bypass.s[a]==compute_detail::rdna::Data ||
                                                     bypass.Constant(a,0,ignored));
                if (numeric && !knownCompare) return false;
                missing|=!numeric;
                continue;
            }
            UINT dst=(op>>16)&127;
            Truth value=Either;
            if ((op&0xfffe0000u)==0x7d840000u || (op&0xfffe0000u)==0x7d8a0000u) {
                const UINT src=(op>>9)&255;
                UINT bits=0;
                if (moved[src] || !bypass.v[src] || !bypass.zero[src] || bypass.PendingVector(src) ||
                    !InlineBits(op&511,bits)) return false;
                value=(!bits)==((op&0xfffe0000u)==0x7d840000u) ? Set : Clear;
                knownCompare=true;
                dst=106;
                scoped=true;
            } else {
                if (op>>30!=2 || ((op>>23)&1)!=UINT(wide)) return false;
                const UINT kind=((op>>23)&127)|1u;
                // Do not erase a dependency on a bypass-only load.
                // All mask inputs must be constants, EXEC, or values
                // established by this same pure region.
                const auto ready=[&](UINT r) {
                    return r==126 || r==128 || r==193 || (r<=106 && written[r]);
                };
                if (!ready(a) || !ready(b)) return false;
                const auto x=read(a), y=read(b);
                if (kind==11) value=x==y ? x : Either;
                else if (kind==15 || kind==21) {
                    const auto rhs=kind==21 ? invert(y) : y;
                    value=x==Clear || rhs==Clear ? Clear : x==Set ? rhs : Either;
                } else if (kind==17) value=x==Set || y==Set ? Set : x==Clear ? y : Either;
                else if (kind==19) value=x==Set ? invert(y) : x==Clear ? y : Either;
                else return false;
                if (dst==106) scoped=(kind==15 && (a==126 || b==126)) || (kind==21 && a==126);
            }
            if (dst>106 || bypass.pendingScalar[dst] ||
                (wide && ((dst&1) || bypass.pendingScalar[dst+1]))) return false;
            if (dst<106 && (laneWords[dst] || (wide && laneWords[dst+1]))) return false;
            written.set(dst);
            masks[dst]=value;
        }
        return false;
    }

    bool MergeArms(Emitter& e,std::bitset<256>* selected=nullptr,bool liveQuads=false)
    {
        while (!arms.empty() && Selected()==(selected!=nullptr) && e.pc>=arms.back().end) {
            if (e.pc!=arms.back().end || !Contains(e.pc)) return false;
            execVote=false;
            const auto& arm=arms.back();
            if (arm.restored!=arm.otherRestored) return false;
            if (!selected && !arm.restored && ExtendGuard(e,arms.back())) break;
            // An unchanged WQM survivor mask includes all helpers in
            // each live quad, even though e.masked is set. A wave
            // constant on one scalar edge and a flat value on the other
            // still agree within a quad. Coverage restores end the proof.
            const auto mixed=(e.state.quadUniform & arm.incoming.uniform) |
                             (e.state.uniform & arm.incoming.quadUniform);
            e.state.Merge(arm.incoming);
            if (!selected && (!e.masked || liveQuads) && !arm.restored && loops.empty())
                e.state.quadUniform|=mixed & e.state.v;
            // MODE is wave-wide. Only agreeing predecessors can
            // authorize a rounded half operation after reconvergence.
            if (rounding!=arms.back().rounding) rounding=HalfMode::Ambiguous;
            // A definition on just the executed arm is unavailable to
            // a later pixel predicate, regardless of its EXEC mask.
            e.state.conditional.reset();
            uniform&=arms.back().conditions;
            if (selected) {
                // A proven scalar decision sends the entire selected
                // wave down one edge. Values may differ between edges,
                // but each must agree across all participating lanes.
                *selected&=arm.selectedWords & e.state.v;
                e.pixelPaths.pop_back();
            }
            if (!arm.bypassMoves.empty()) e.body+="}else{\n"+arm.bypassMoves;
            arms.pop_back();
            e.body+="}\n";
        }
        return true;
    }

    static void ProtectPendingWrites(Emitter& e,const State& incoming)
    {
        // A preheader issue can alias the first VALU write even when
        // the latch needs no replay. DefineVector consults the live age
        // as well, so a real VM wait still releases the destination.
        for (UINT i=0;i<256;++i)
            if (incoming.pendingBuffer[i]) e.pixelLoopPending.set(i);
    }

    bool Begin(Emitter& e, bool stableLive, size_t selectedJoin=0, size_t parentDepth=0,
               bool liveQuads=false)
    {
        if (!MergeArms(e,nullptr,liveQuads)) return false;
        const auto it=latches.find(e.pc);
        if (it==latches.end()) return Contains(e.pc);
        if (!Contains(it->second+1) || loops.size()>=8) return false;
        e.state.zero.reset();
        e.state.packed.reset();
        e.state.s[106]=e.state.s[107]=compute_detail::rdna::Unknown;
        execVote=false;
        uniform.reset(106);
        UINT edge=0;
        if (!compute_detail::ReadPod(e.code,it->second*4,edge)) return false;
        const bool scalar=(edge>>17)==(0xbf84u>>1);
        // A scalar latch is independent of guest lane packing. It may
        // iterate with the same post-kill EXEC, including a live quad,
        // but a lane vote or a selected subset requires a separate proof.
        if (e.masked && (!stableLive || (!scalar && !selectedJoin))) return false;
        // Both kinds of latch can execute scalar instructions. Start
        // every pass without assumptions about a previous SCC or PC.
        e.state.scc=e.state.uniformScc=false;
        e.state.knownScc=-1;
        e.state.conditional.reset();
        e.state.aligned16.reset();
        e.ResetVectorFacts();
        loops.push_back({e.pc,it->second,e.body.size(),scalar,e.masked,e.state,uniform});
        // A dynamic loop can also be nested inside a statically
        // expanded selection. Restore the enclosing guard on every
        // exit, including a retry with a weaker entry state.
        loops.back().vmGuard=e.pixelLoopPending;
        ProtectPendingWrites(e,e.state);
        if (selectedJoin) {
            auto& loop=loops.back();
            loop.selectedJoin=selectedJoin;
            loop.parentDepth=parentDepth;
            loop.armDepth=arms.size();
            // A child EXECZ can be narrower than its enclosing scalar
            // branch. Inactive invocations must never run the latch.
            e.body+="if(active){\n";
        }
        e.body+="[loop]do{\n";
        return true;
    }

    // VCMP and CMPX share operand encoding. Only the agreement domain
    // differs: a wave vote needs every lane, derivatives need each quad.
    template<class Same>
    static bool CompareAgrees(const Emitter& e, UINT op, UINT kind, Same same)
    {
        if (kind>=256) return false;
        UINT arg=op;
        const bool extended=op>>26==0x35;
        if (extended && !compute_detail::ReadPod(e.code,e.pc*4,arg)) return false;
        UINT left=arg&511, right=extended ? (arg>>9)&511 : 256+((arg>>9)&255);
        if (!extended && left==249) {
            // SDWA VOPC selects the register bank independently on each
            // side. Lane-invariant field extraction cannot change the
            // agreement of those inputs or an unrelated saved predicate.
            UINT extra=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,extra)) return false;
            left=(extra&255)+((extra&0x800000u) ? 0u : 256u);
            if (extra>>31) right-=256;
        }
        // Only the integer 64-bit banks read register pairs. Inline
        // constants and literals supply both halves from one operand.
        // ReadPair in the VALU decoder still checks widths and waits.
        const bool pair=(kind&0xa8)==0xa0;
        const auto agrees=[&](UINT src) {
            if (!same(src)) return false;
            if (!pair || (src>=106 && src<256)) return true;
            return (src<105 || (src>=256 && src<511)) && same(src+1);
        };
        return agrees(left) && agrees(right);
    }

    void Compare(const Emitter& e, UINT op, UINT kind, UINT dst)
    {
        if (dst>=uniform.size()) return;
        if (dst==106) execVote=false;
        liveVotes.reset(dst);
        const auto same=[&](UINT word){return word<256 || e.state.uniform[word-256];};
        uniform.set(dst,CompareAgrees(e,op,kind,same));
        // VOPC and VOP3 comparisons write EXEC & comparison. The shared
        // decoder emits that intersection even without a following SALU
        // AND. Only the stable live scope can reuse it as a nonempty vote.
        if (dst==106 && e.pixelUniformScope) execVote=true;
    }

    bool MaskOperation(Emitter& e, UINT op, bool whole)
    {
        const UINT a=op&255, b=(op>>8)&255, dst=(op>>16)&127, kind=(op>>23)&127;
        // A bitwise combination of lane predicates need not be uniform.
        // Scalar consumers such as CBRANCH_VCCZ still require that proof.
        // Never reinterpret an arbitrary SGPR by host wave lane number.
        const auto mask=[&](UINT word){return word==126 || word==128 || word==193 || e.IsPredicate(word);};
        if (!mask(a) || !mask(b) || dst>106 ||
            e.state.pendingScalar[dst] || (e.waveSize==64 && e.state.pendingScalar[dst+1])) return false;
        // The header invalidates SCC and the latch meets all predicate
        // pairs, including temporaries that do not alias VCC.
        if ((kind|1u)==11 && (!e.state.scc || !e.state.uniformScc)) return false;
        const bool same=(a>=126 || uniform[a]) && (b>=126 || uniform[b]);
        // Boolean operations on two quad-constant masks preserve quad
        // agreement, even when the result varies between primitives.
        // Snapshot both sources before an aliased VCC/SGPR write.
        const auto flat=[&](UINT src) {
            return src>=126 || uniform[src] || e.state.quadPredicates[src];
        };
        const bool quad=whole && !same && (kind|1u)!=11 && flat(a) && flat(b);
        if (!e.Instruction(op) || !e.IsPredicate(dst)) return false;
        uniform.set(dst,same);
        if (quad) e.state.quadPredicates.set(dst);
        // Restriction to this EXEC and agreement on that EXEC are
        // independent. A nonuniform restricted VCC needs a real ballot.
        const bool qualified=((kind|1u)==15 && (a==126 || b==126)) ||
                             ((kind|1u)==21 && a==126);
        if (dst==106) execVote=qualified;
        else liveVotes.set(dst,same && qualified && e.pixelUniformScope);
        return true;
    }

    bool MoveVcc(Emitter& e, UINT src)
    {
        if (!e.IsPredicate(src) || !uniform[src] || e.state.pendingScalar[src] ||
            (e.waveSize==64 && e.state.pendingScalar[src+1])) return false;
        if (e.masked && (!e.pixelUniformScope || !liveVotes[src])) return false;
        e.DefinePredicate(106);
        execVote=e.masked;
        e.body+="mask[106]="+e.Mask(src)+";\n";
        uniform.set(106);
        return true;
    }

    void EnterPath(Emitter& e)
    {
        // The branch may overwrite SCC/VCC before its sample. Remember
        // the edge actually taken, never re-evaluate its predicate.
        const auto id=e.temp++;
        const auto name="pixelPath"+std::to_string(id);
        const auto decl="bool "+name+"=false;\n";
        e.body.insert(e.quadSplit,decl);
        // Hoisting a nested path flag before a loop shifts the source
        // checkpoint used when the latch requests another dataflow pass.
        for (auto& loop:loops) if (e.quadSplit<=loop.body) loop.body+=decl.size();
        e.quadSplit+=decl.size();
        e.body+=name+"=true;\n";
        e.pixelPaths.push_back(id);
    }

    // Lower the other edge with the original incoming definitions.
    // Retain the completed edge for the meet at the common target.
    bool Alternate(Emitter& e, size_t target)
    {
        // Several uniform guards can have a common ELSE. In particular,
        // extending a proven bypass to its vote target exposes such a
        // join after CFG layout. Only the path reaching S_BRANCH skips
        // ELSE. Remember that edge before closing the nested conditions,
        // and meet all bypass states before lowering the shared block.
        while (arms.size()>1 && arms.back().end==e.pc && arms[arms.size()-2].end==e.pc &&
               target>e.pc) {
            auto& inner=arms.back();
            auto& outer=arms[arms.size()-2];
            if (inner.alternate || outer.alternate || inner.selected || outer.selected ||
                outer.restored || inner.restored || outer.split>e.body.size() ||
                inner.rounding!=outer.rounding) return false;
            const auto flag="reached"+std::to_string(e.temp++);
            e.body.insert(outer.split,"bool "+flag+"=false;\n");
            // The two bypasses can perform different register writes
            // before reaching the common ELSE. Emit each on its own
            // incoming edge, before merging their register definitions.
            e.body+=flag+"=true;\n";
            if (!inner.bypassMoves.empty()) e.body+="}else{\n"+inner.bypassMoves;
            e.body+="}\n";
            if (!outer.bypassMoves.empty()) {
                e.body+="}else{\n"+outer.bypassMoves;
                outer.bypassMoves.clear();
            }
            e.body+="}\nif("+flag+"){\n";
            outer.incoming.Merge(inner.incoming);
            outer.incoming.conditional.reset();
            outer.conditions&=inner.conditions;
            arms.pop_back();
        }
        if (arms.empty() || arms.back().alternate ||
            arms.back().end!=e.pc ||
            target<=e.pc || target>=e.code.size()/4 ||
            (arms.size()>1 && target>arms[arms.size()-2].end) ||
            (!loops.empty() && target>loops.back().end)) return false;
        auto& arm=arms.back();
        // Padding and counter waits define no registers. Apply waits to
        // the bypass alone so a later guard can still reason about the
        // two predecessors separately. Never retire a load on the arm
        // that jumped over the wait, or cross an independent loop header.
        if (!arm.selected) {
            size_t i=e.pc;
            UINT pad=0;
            while (i<target && !latches.contains(i) && i!=scalarHeader &&
                   compute_detail::ReadPod(e.code,i*4,pad) &&
                   (pad==0xbf800000 || pad>>16==0xbf8c)) ++i;
            if (i==target) {
                while (e.pc<target) {
                    const UINT op=e.Next();
                    if (op>>16==0xbf8c) arm.incoming.WaitCounters(op);
                }
                arm.end=target;
                return e.valid;
            }
        }
        std::swap(arm.incoming,e.state);
        std::swap(arm.conditions,uniform);
        std::swap(arm.rounding,rounding);
        std::swap(arm.restored,arm.otherRestored);
        arm.end=target;
        arm.alternate=true;
        execVote=false;
        // Inactive lanes took neither guest edge. Ordinary else would
        // run scalar loads and publish definitions on those lanes.
        e.body+=arm.selected ? "}else if(active){\n" : "}else{\n";
        e.body+=arm.bypassMoves;
        arm.bypassMoves.clear();
        if (arm.selected) {
            e.pixelPaths.pop_back();
            EnterPath(e);
        }
        if (arm.selected && !arm.localCompare) {
            e.state.scc=e.state.uniformScc=false;
            e.state.knownScc=-1;
        }
        return true;
    }

    bool Branch(Emitter& e, UINT op, bool live, const std::string& ballot={})
    {
        const UINT kind=op>>16;
        const bool nonzero=kind&1, scalar=kind==0xbf84 || kind==0xbf85;
        // After a kill the predicate must be restricted to the same
        // nonempty EXEC, either by the compare itself or by a mask ALU.
        const bool votedLatch=kind==0xbf86 && (op&0x8000) && !ballot.empty() &&
                              !loops.empty() && loops.back().selectedJoin;
        if (e.masked && (!live || (!scalar && kind!=0xbf82 && !votedLatch &&
            (!execVote || (op&0x8000))))) return false;
        execVote=false;
        if (kind==0xbf82) return !(op&0x8000) && Alternate(e,e.pc+(op&65535));
        if (scalar) {
            // A ballot over the participating lanes proves the same
            // whole-wave agreement as uniformScc for a forward edge.
            // Backward latches never receive one (see UniformBranch).
            if (!e.state.scc || (!e.state.uniformScc && ballot.empty())) return false;
            if ((op&0x8000) && loops.empty()) {
                // Branch already limits both trips and total emitted words.
                if (e.pc-1!=scalarEdge || e.state.knownScc<0 || e.state.pendingScalar.any()) return false;
                for (UINT i=0;i<256;++i) if (e.state.PendingVector(i)) return false;
                return e.Branch(op);
            }
        } else if ((!uniform[106] && ballot.empty()) || !e.IsPredicate(106)) return false;
        if (!(op&0x8000)) {
            const auto target=e.pc+(op&65535);
            if (arms.size()>=8 || target>=e.code.size()/4 || !Contains(target)) return false;
            arms.push_back({target,e.state,uniform,false,false,false,rounding});
            arms.back().split=e.body.size();
            if (scalar && ballot.empty()) e.body+=nonzero ? "if(!scc){\n" : "if(scc){\n";
            else if (!ballot.empty()) e.body+=(nonzero ? "if(!" : "if(")+ballot+"){\n";
            else e.body+=nonzero ? "if(!mask[106]){\n" : "if(mask[106]){\n";
            return true;
        }
        if (loops.empty() || e.pc-1!=loops.back().end ||
            (!arms.empty() && arms.back().end<e.pc)) return false;
        auto& loop=loops.back();
        auto& entry=loop.entry;
        if (loop.scalar!=scalar || loop.start+65536u-(op&65535u)!=e.pc) return false;
        // Match both incoming states, including changed literal
        // values, descriptor choices and partially-defined vectors.
        // A loop may not manufacture an SGPR or a sampler on entry.
        if (e.masked!=loop.masked || e.state.spills!=entry.spills ||
            (e.state.pendingScalar&~entry.pendingScalar).any()) return false;
        // Take the youngest VM issue age on either path. The wait can
        // be scheduled after unrelated work. Replaying from the joined
        // entry checks every read and overwrite before that wait, and
        // leaves the exit's own pending results intact.
        auto joined=entry;
        joined.Merge(e.state);
        joined.conditional.reset();
        if (joined.s!=entry.s || joined.literals!=entry.literals ||
            joined.pendingBuffer!=entry.pendingBuffer ||
            joined.images!=entry.images || joined.samplers!=entry.samplers ||
            joined.v!=entry.v || joined.uniform!=entry.uniform || joined.quadUniform!=entry.quadUniform ||
            joined.hasM0!=entry.hasM0 || joined.m0!=entry.m0 ||
            joined.nonemptyExec!=entry.nonemptyExec || (loop.conditions&~uniform).any()) {
            if (++retries>32) return false;
            e.state=std::move(joined);
            uniform&=loop.conditions;
            e.pc=loop.start;
            e.body.resize(loop.body);
        } else {
            if (scalar && e.state.knownScc==int(nonzero)) return false;
            if (scalar) e.body+=nonzero ? "}while(scc);\n" : "}while(!scc);\n";
            // The ballot is local to the loop body. Consume it before
            // closing the scope and preserve the lane predicate in VCC.
            else if (!ballot.empty()) e.body+=(nonzero ? "if(!" : "if(")+ballot+")break;\n}while(true);\n";
            else e.body+=nonzero ? "}while(mask[106]);\n" : "}while(!mask[106]);\n";
            if (loop.selectedJoin) e.body+="}\n";
        }
        e.pixelLoopPending=loop.vmGuard;
        loops.pop_back();
        return true;
    }
};

enum class ScalarEffect { None, Word, WordAndScc };
struct PixelExecution;
inline bool PixelCollectiveRegion(const PixelFlow::Emitter&,const PixelExecution&,bool,bool);

// Pixel waves execute on a host that can partition guest lanes differently.
// Keep EXEC symbolic: a saved starting mask contains covered samples, WQM
// also contains their helper lanes. Scalar branches on varying VCC
// additionally require a ballot over the participating guest lanes.
struct PixelExecution {
    using Emitter=compute_detail::rdna::Emitter;
    PixelFlow flow;
    PixelProfile profile=PixelProfile::Default;
    bool coveredCollective=false;
    // The EXP being decoded terminates the innermost arm copy. Its
    // assignment stays inside that arm's generated block.
    bool epilogueExport=false;
    // Only a lane chosen from this EXEC may index a register containing
    // values for the currently participating quads. A subset suffices
    // for counting, but FF1 also needs a nonempty set for READLANE.
    struct LaneFacts {
        std::bitset<106> subset, nonempty, first;
        // In selected WQM the intersection with raster coverage can be
        // empty. A value elected from it is defined only for that same
        // domain. Ordinary SGPR/VCC reads must not see a wider definition.
        std::bitset<106> covered, firstCovered, coveredWord;
        bool coveredVcc=false;
        size_t end=0;
    } lanes;
    enum class Scope : uint8_t { Unknown, Covered, Quad, Selected, Surviving, LiveQuad,
                                 Empty, ParentCoverage, SurvivingSubset };
    Scope scope=Scope::Covered, beforeSelect=Scope::Unknown;
    struct ParkedWord {
        size_t pc;
        UINT source;
        Scope scope;
        int identity;
        size_t issue=0;
    };
    std::vector<ParkedWord> parkedWords;
    size_t prefixHigh=SIZE_MAX; // Only this HI can finish the proven LO.
    bool usesQuadPrefix=false;
    std::array<Scope,107> saved{};
    std::bitset<256> incoming, outstanding, firstArm, survivorInputs;
    std::bitset<256> incomingPacked, incomingZero, incomingQuad;
    // A series of EXECZ edges can share a restore. Its first bypass
    // owns definite assignment at the join, but the last complete
    // quad before divergence owns the inactive corners' VGPR values.
    std::bitset<256> quadEntry;
    // Numeric VCC halves obey the same EXECZ lifetime as SGPR data.
    // Keep both bits in every nested bypass snapshot.
    using ScalarWrites=std::bitset<108>;
    ScalarWrites temporaryScalars;
    // A uniform value on selected pixels is not uniform on their parent.
    // Only proven arithmetic and scalar scheduling instructions with
    // unchanged EXEC can extend this interval.
    std::bitset<256> selectedUniform, oppositeUniform;
    size_t uniformEnd=0;
    // An unsigned bound established under EXEC applies only to this
    // straight-line selection, including closed, EXEC-restoring reductions.
    std::bitset<256> selectedU16;
    size_t boundEnd=0;
    UINT inlineRestore=0;
    // A chain of CMPX without EXECZ only removes lanes. All intermediate
    // copies are predicates, never a second parent at reconvergence.
    bool inlineNarrow=false;
    std::array<uint8_t,256> age{};
    size_t join=0;
    std::unique_ptr<compute_detail::rdna::State> bypass;
    PixelFlow::Predicates selectedPredicates, liveParents;
    // Duplicate saves of the canonical selected subset. They restore
    // through the inline path without replacing that subset.
    PixelFlow::Predicates subsetCopies;
    // Several SGPR pairs can copy the same selected EXEC before a
    // descriptor waterfall. A narrower EXEC, a sibling arm, or even a
    // partial SGPR overwrite invalidates that equality.
    PixelFlow::Predicates selectedCopies;
    bool selectedVote=false;
    // A selected EXEC can exclude helpers by intersecting either the
    // original coverage before a kill, or the current survivors after it.
    // Further narrowing preserves this fact; restores and siblings do not.
    bool selectedCoverage=false;
    // Nested EXECZ regions have independent bypass states. While the
    // inner lanes run, the parent's definite assignments stay frozen.
    struct Parent {
        UINT mask;
        size_t join;
        std::unique_ptr<PixelFlow::State> bypass;
        std::bitset<256> incoming,packed,zero,first;
        ScalarWrites scalars;
        PixelFlow::Predicates predicates;
        bool compare;
        bool sharedRestore=false;
        std::bitset<256> partition;
        bool wholeQuads=false;
        std::bitset<256> quad;
        std::bitset<256> quadEntry;
        PixelFlow::Predicates copies;
    };
    std::vector<Parent> parents;
    PixelFlow::Predicates restCopies;
    UINT subset=UINT_MAX;
    // MOV EXEC does not destroy its source. Keep that mask readable,
    // but permit its next full predicate definition to retire the alias.
    UINT releasedSave=UINT_MAX;

    bool ReleasedPredicate(const Emitter& e,UINT dst) const
    {
        return dst<106 && dst==releasedSave && !join && !flow.Open() && parents.empty() &&
               !inlineRestore && !drain && !repeat && survivors==UINT_MAX &&
               scope==Scope::Selected && Mask(e,dst)==beforeSelect;
    }
    size_t narrowedAt=0, armSaveEnd=0;
    UINT narrowing=0;
    UINT armPartition=UINT_MAX;
    std::bitset<256> restFirst,restIncoming,restPacked,restZero,restPartition,restQuad;
    // Branchless CMPX chains may return directly to an older EXEC.
    // Keep that split's incoming facts until a scalar clobber, edge,
    // or other instruction that can move values across lanes.
    struct InlineParent {
        UINT mask;
        size_t split;
        std::bitset<256> first,incoming,packed,zero,partition,quad;
        bool wholeQuads;
    };
    std::vector<InlineParent> inlineParents;
    // Nesting consumes one heap-allocated state per unresolved bypass,
    // not recursion. Long chains of dependent texture samples routinely
    // exceed the depth of the scalar control-flow stack.
    static constexpr size_t maxParents=32;
    // A scalar nonzero test of surviving lanes is wave-wide. An empty
    // branch is equivalent to per-lane discard only if its entire path
    // is side-effect free and the other arm exports under that same mask.
    UINT survivors=UINT_MAX;
    // After EXEC has been intersected with the survivor mask, the live
    // path may recycle its SGPR. The empty-wave edge still owns the
    // earlier definition from the exclusion that produced SCC.
    bool retiredSurvivors=false;
    UINT savedSubset=UINT_MAX;
    bool excluded=false;
    UINT expanded=UINT_MAX;
    UINT localSave=UINT_MAX;
    // An arm-local EXEC copy can outlive a complete SAVEEXEC/EXECZ
    // pair. Keep its identity separate from the child's restore.
    UINT outerSave=UINT_MAX;
    PixelFlow::Predicates localCopies;
    bool quadInputs=false, coveredWrites=false, mixedLgkm=false;
    // CVT_F16_F32 preserves the old high word. A low-half comparison
    // can agree inside a quad even when the whole VGPR does not.
    std::bitset<256> quadLow;
    size_t quadLowEnd=0;
    // A selected EXEC may contain complete quads without being a wave
    // vote. A saved parent can restore that property after a local split.
    bool selectedQuads=false, restQuads=false;
    bool WholeQuads(bool inlineAlu=false) const
    {
        if (!quadInputs || flow.Selected()) return false;
        // A scalar loop condition is wave-uniform, so every corner runs
        // the same trips and the same dominating definitions. Varying
        // counted loops (including selected-join loops, which also
        // imply Selected above) keep their corners on different trips.
        for (const auto& loop:flow.loops) if (!loop.scalar) return false;
        if (scope==Scope::Quad) return true;
        // ExpandSurvivors takes the OR of all four corners. Intersect
        // admits LiveQuad only after AND with the saved whole-quad EXEC.
        // Until discard this keeps the helpers in every surviving quad.
        const bool live=survivors<106 && !retiredSurvivors && !discarded &&
                        !testSurvivors && expanded==UINT_MAX && !drain;
        if (scope==Scope::LiveQuad) return live && Live();
        if (scope!=Scope::Selected || !selectedQuads || excluded) return false;
        // A single CMPX can predicate straight-line ALU without an
        // EXECZ edge. Keep that proof local to register writes. Loads,
        // votes and nested control still require the bounded interval.
        if (!join && (!inlineAlu || inlineRestore || inlineNarrow || !parents.empty() ||
                      firstArm.any() || repeat || drain)) return false;
        return (beforeSelect==Scope::Quad && survivors==UINT_MAX) ||
               (live && LiveSelection());
    }
    size_t emptyPath=0;
    bool nullPath=false, nullExport=false, discarded=false, testSurvivors=false;

    // The replacement for a wave-wide early out is valid only while
    // the same shrinking set of lanes reaches every visible export.
    bool Live() const
    {
        return (scope==Scope::Surviving || scope==Scope::LiveQuad) && !nullPath && emptyPath;
    }

    // On the straight live edge EXEC itself is the complete surviving
    // coverage. Saving it again reconstructs the original identity even
    // after the SGPR pair temporarily held unrelated data. Never infer
    // this equality from a helper mask, a selection or just one arm.
    bool CanReacquireCoverage() const
    {
        return scope==Scope::Surviving && Live() && !flow.Open() && !join && parents.empty() &&
               !testSurvivors && !discarded && expanded==UINT_MAX && localSave==UINT_MAX &&
               !drain && !repeat && !inlineRestore;
    }

    bool SurvivorParent(const Emitter& e, UINT src) const
    {
        return src<106 && src!=survivors && liveParents[src] &&
               Mask(e,src)==Scope::Surviving && !e.state.pendingScalar[src] &&
               (e.waveSize==32 || !e.state.pendingScalar[src+1]);
    }

    // After the original SGPR has been reused, the live EXEC can still
    // be copied inside a uniform arm. Its bypass never defined that copy.
    // Begin requires it to be consumed before the scalar join.
    bool LocalSurvivorParent(const Emitter& e) const
    {
        return !flow.arms.empty() && !flow.Selected() && flow.loops.empty() &&
               flow.arms.back().inheritedSave==UINT_MAX && e.pc<=flow.arms.back().end &&
               SurvivorParent(e,localSave);
    }

    // An EXECZ arm can recycle the old survivor slot if its outermost
    // join still restores the exact live EXEC from a different pair.
    // Recheck the reaching definition on every instruction: a descriptor
    // load or a child predication can clobber the restore mid-arm.
    bool HasSurvivorRestore(const Emitter& e) const
    {
        if (scope!=Scope::Selected || beforeSelect!=Scope::Surviving ||
            excluded || discarded || savedSubset!=UINT_MAX || drain) return false;
        if (flow.Open() && !LocalSurvivorParent(e)) return false;
        size_t end=parents.empty() ? join : parents.front().join;
        UINT op=0;
        if (!end) {
            // SAVEEXEC can predicate straight-line arithmetic without
            // EXECZ. Its saved parent stays usable until a write to either
            // half. Begin checks it after every decoded instruction, and
            // Move still requires a fresh full parent before widening.
            // If an EXECZ follows, its join takes over the proof below.
            if (flow.Open()) return parents.empty();
            if (parents.empty() && savedAt<=e.pc && SurvivorParent(e,savedParent)) return true;
            // The first instruction after a new narrowing has not yet
            // registered its bypass. BranchEmpty will validate the edge.
            if (!compute_detail::ReadPod(e.code,e.pc*4,op) || op>>16!=0xbf88 ||
                static_cast<int16_t>(op)<=0) return false;
            end=e.pc+1+(op&65535);
        }
        if (end<e.pc || end>=emptyPath || !compute_detail::ReadPod(e.code,end*4,op) ||
            op>>8!=(e.waveSize==64 ? 0xbefe04u : 0xbefe03u)) return false;
        // A local save has only one valid consumer. The scalar bypass
        // must not reach an EXECZ restore belonging to the taken arm.
        if (flow.Open() && (end>=flow.arms.back().end || (op&255)!=localSave)) return false;
        return SurvivorParent(e,op&255);
    }

    // The PS primitive mask follows the FSSM user-data SGPRs. VINTRP
    // consumes it via M0, sometimes after the scheduler moves it through
    // a temporary. It is not a numeric root constant or a descriptor.
    bool InitParameter(Emitter& e, UINT flags)
    {
        const UINT reg=flags>>16;
        if (reg>32 || e.state.s[reg]!=compute_detail::rdna::Unknown) return false;
        e.state.s[reg]=compute_detail::rdna::PixelParameter;
        return true;
    }

    bool LoadParameter(const Emitter& e, UINT src, bool localM0=false) const
    {
        return (!e.masked || Live() || (localM0 && scope==Scope::Selected && join)) && src<106 && !e.state.pendingScalar[src] &&
               e.state.s[src]==compute_detail::rdna::PixelParameter;
    }

    // A constant SCC latch inside an EXECZ interval can be unfolded
    // without forming a host loop. The enclosing selection must still
    // own EXEC after every nested restore on every pass.
    struct SelectedRepeat {
        size_t header, edge, exit, depth;
        std::bitset<108> pendingScalar;
        size_t start=0, trip=0;
        UINT serial=0, count=0;
        PixelFlow::Predicates copies;
        ScalarWrites writes;
        size_t leaveAt=SIZE_MAX, restoreAt=SIZE_MAX;
        // A jump over the induction update enters the body on trip
        // zero. Later trips return to the update on remaining != 0.
        size_t entry=0, test=SIZE_MAX, exhausted=SIZE_MAX;
        UINT remaining=UINT_MAX;
        std::unique_ptr<PixelFlow::State> retired;

        // A bounded scalar latch can also remove finished lanes on each
        // trip. Both the initial remaining mask and the final restore
        // must be copies of this selection. Neither may be borrowed as
        // a scalar temporary, including the high half of a wave64 save.
        bool CheckMasks(const Emitter& e,size_t leave,UINT mask,size_t target)
        {
            UINT restore=0;
            if (target<=edge || target>=exit || !compute_detail::ReadPod(e.code,target*4,restore) ||
                restore>>8!=(e.waveSize==64 ? 0xbefe04u : 0xbefe03u)) return false;
            const UINT parent=restore&255;
            if (parent>=106 || mask==parent || !copies[parent] || !copies[mask] ||
                !e.IsPredicate(parent) || !e.IsPredicate(mask)) return false;
            std::vector<UINT> code(target-header);
            std::memcpy(code.data(),e.code.data()+header*4,code.size()*4);
            // Compact vector comparisons and carry-outs are recorded
            // at decode time. CMPX writes EXEC alone on GFX10 and must
            // not destroy a still-live VCC from before the loop.
            bool intersected=false;
            for (size_t i=0;i<code.size();) {
                const auto n=compute_detail::InstructionLength(code,i);
                if (!n || i+n>code.size()) return false;
                const UINT op=code[i], tag=op>>26;
                const auto pc=header+i;
                const bool latchExit=entry && pc+1==edge;
                if (latchExit && op!=code[leave-header]) return false;
                if (pc!=leave && !latchExit) compute_detail::ComputeSchedule::ScalarOperands(code,i,e.waveSize,
                    [&](UINT reg,UINT width) {
                        for (UINT j=0;j<width && reg+j<writes.size();++j) writes.set(reg+j);
                    },[](UINT){});
                // Retired lanes cannot participate in another lane's
                // reads, votes or implicit derivatives. Ordinary VALU,
                // SMEM and explicit-level samples are lane-local here.
                const bool move=(op&0xfe01fe00u)==0x7e000200u && (op&511)!=250 &&
                    (op&511)!=233 && (op&511)!=234;
                if (entry && pc>edge) {
                    if (op>>16!=0xbf80) return false;
                } else if (pc>edge || (pc>test && pc<exhausted)) {
                    // Only lane-local copies may supply the exhausted
                    // partition's results before restoring the parent.
                    if (!move) return false;
                } else if (pc==exhausted) {
                    if (op>>16!=0xbf82 || pc+1+(op&65535)!=target) return false;
                } else if (pc==test) {
                    if ((op>>17)!=(0xbf84u>>1) || pc+(op&65535)!=exhausted) return false;
                } else if (entry && pc>leave+1 && test==SIZE_MAX &&
                           (op>>17)==(0xbf84u>>1)) {
                    // The scalar limit bypasses the rest of this trip.
                    // Its short arm must jump to the same EXEC restore.
                    test=pc;
                    exhausted=pc+(op&65535);
                    if (exhausted<=pc || exhausted+1>=edge) return false;
                } else if ((entry && pc<entry) ||
                           (pc>leave+1 && pc<edge && test==SIZE_MAX)) {
                    // A null remaining mask bypasses this entire tail.
                    // No memory, divergent votes or other side effects
                    // are allowed between the intersection and latch.
                    if (op>>16==(e.waveSize==64 ? 0x87feu : 0x877eu)) {
                        if (pc>=entry) {
                            if (intersected) return false;
                            intersected=true;
                        } else if (pc!=header) return false;
                        else if (leave+1==edge) intersected=true;
                    } else if (!(pc<entry && move) && op>>16!=0xbf80 && op>>23!=0x17e &&
                               op>>23!=0x102 && op>>23!=0x100) return false;
                } else if (op>>31==0) {
                    if ((op&511)==250 || (op&511)==233 || (op&511)==234 ||
                        (op>>25==63 && ((op>>9)&255)==2)) return false;
                } else if (tag==0x35) {
                    const UINT kind=(op>>16)&1023;
                    if (kind==0x182 || kind>=0x360) return false;
                } else if (op>>23==0x17f) {
                    if (op>>16!=0xbf80 && op>>16!=0xbf8c && pc!=leave+1 && pc!=edge &&
                        ((op>>17)!=(0xbf84u>>1) || pc+1+(op&65535)>leave)) return false;
                } else if (op>>30!=2 && tag!=0x3d && (op&~0xf3eu)!=0xf09c0000u) return false;
                i+=n;
            }
            if (!intersected || (entry && test==SIZE_MAX) || writes[mask] || writes[parent] ||
                (e.waveSize==64 && (writes[mask+1] || writes[parent+1]))) return false;
            writes.set(mask).set(parent);
            if (e.waveSize==64) writes.set(mask+1).set(parent+1);
            leaveAt=leave;
            restoreAt=target;
            remaining=mask;
            return true;
        }

        bool CloseActiveTrip(Emitter& e,bool last)
        {
            if (!e.pixelRepeat || e.state.spills || !e.pixelPaths.empty() ||
                e.quadSplit!=std::string::npos || e.snapshots) return false;
            e.body.insert(trip,"if(active){\n");
            e.body+="}\n";
            FinishTrip(e,last);
            return true;
        }

        // Every trip is still lowered and checked. Only adjacent,
        // byte-identical bodies with no escaping locals share HLSL.
        // Different M0 indices or descriptor choices split the run.
        void FinishTrip(Emitter& e,bool last)
        {
            if (!e.pixelRepeat) return;
            const bool closed=!e.state.spills && e.pixelPaths.empty() &&
                e.quadSplit==std::string::npos && !e.snapshots;
            auto& code=e.body;
            if (count && closed && code.size()-trip==trip-start &&
                !code.compare(start,trip-start,code,trip,trip-start)) {
                code.resize(trip);
                ++count;
            } else {
                if (count) Flush(code);
                if (!closed) {
                    e.pixelRepeat=false;
                    return;
                }
                start=trip;
                trip=code.size();
                count=1;
            }
            if (last) {
                Flush(code);
                e.pixelRepeat=false;
            } else e.temp=serial;
        }

        void Flush(std::string& code)
        {
            const auto open=count==1 ? std::string("{\n") :
                "[loop]for(uint iteration=0u;iteration<"+std::to_string(count)+"u;++iteration){\n";
            code.insert(trip,"}\n");
            code.insert(start,open);
            trip+=open.size()+2;
        }
    };
    std::optional<SelectedRepeat> repeat;

    // The enclosing scalar guard and its bypass may remain open while
    // a static loop runs entirely inside a local EXECZ selection. Its
    // owner must consume the exact save before the scalar arm can end.
    bool RepeatScope(const Emitter& e) const
    {
        if (!flow.Open()) return true;
        if (!flow.loops.empty() || flow.Selected() || !join || !flow.Contains(join+1) ||
            !parents.empty() || outerSave!=UINT_MAX || localSave>=106 ||
            Mask(e,localSave)!=beforeSelect || e.state.pendingScalar[localSave] ||
            (e.waveSize==64 && e.state.pendingScalar[localSave+1])) return false;
        UINT restore=0;
        return compute_detail::ReadPod(e.code,join*4,restore) &&
               restore==((e.waveSize==64 ? 0xbefe0400u : 0xbefe0300u)|localSave);
    }

    bool SelectedCounter(Emitter& e,size_t edge) const;
    bool SelectedBallot(Emitter& e,std::string& condition);
    void EmitBallot(Emitter& e,bool quad,std::string& condition,const char* predicate="mask[106]");

    bool InlineMask(const Emitter& e, UINT op) const
    {
        // Without EXECZ the scalar logic executes even for empty EXEC.
        // Only combine defined predicate words. The destination is local
        // to this selection and cannot replace an enclosing EXEC restore.
        const bool wide=e.waveSize==64;
        const UINT kind=op>>23, dst=(op>>16)&127;
        if ((kind&1)!=UINT(wide) || ((kind|1u)!=0x10f && (kind|1u)!=0x111 && (kind|1u)!=0x113) ||
            scope!=Scope::Selected || join || !parents.empty() || dst>106 ||
            dst==survivors || dst==subset || dst==localSave || dst==outerSave ||
            dst==expanded || Mask(e,dst)!=Scope::Unknown)
            return false;
        if (survivors!=UINT_MAX) {
            // The original coverage and the live quad save both remain
            // owned by the enclosing selection. Boolean logic may touch
            // only ordinary mask temporaries until EXEC is restored.
            if ((!LiveSelection() && !HasSurvivorRestore(e)) || retiredSurvivors ||
                Mask(e,survivors)!=Scope::Surviving)
                return false;
        } else if (!inlineRestore && !CanNarrowInline()) return false;
        const auto ready=[&](UINT src) {
            return src==128 || src==193 || (e.IsPredicate(src) && !e.state.pendingScalar[src] &&
                   (!wide || !e.state.pendingScalar[src+1]));
        };
        const UINT a=op&255, b=(op>>8)&255;
        return (e.IsPredicate(a) || e.IsPredicate(b)) && ready(a) && ready(b);
    }

    // A predicated vector arm does not suppress independent SALU writes.
    // These single-DWORD operations consume no carry or predicate. Check
    // the actual sources again in the shared scalar decoder before use.
    static ScalarEffect InlineArithmeticEffect(UINT op)
    {
        if (((op>>16)&127)>=106) return ScalarEffect::None;
        switch (op>>23) {
        case 0x102: case 0x103: // add, subtract
        case 0x106: case 0x107: case 0x108: case 0x109: // min, max
        case 0x11e: case 0x120: // shifts
        case 0x127: case 0x128: // BFE
            return ScalarEffect::WordAndScc;
        case 0x124: case 0x126: case 0x135: // BFM, multiply
            return ScalarEffect::Word;
        default: return ScalarEffect::None;
        }
    }
    static bool InlineArithmetic(UINT op) { return InlineArithmeticEffect(op)!=ScalarEffect::None; }

    static bool InlineLiteral(UINT op)
    {
        UINT bits=0;
        return (op&0xff80ff00)==0xbe800300 && ((op>>16)&127)<106 &&
               ((op&255)==255 || native_shader::InlineBits(op&255,bits));
    }

    // CMPX and AND_SAVEEXEC without an EXECZ edge only predicate VALU.
    // A straight SALU cycle must execute even if no lane is active. Keep
    // decoding through the normal graphics loop so interpolation pairs,
    // source limits and SGPR lifetimes are still checked on each trip.
    size_t inlineScalarEdge=SIZE_MAX;
    bool InlineScalarStep(Emitter& e, UINT op)
    {
        if (e.pc-1==inlineScalarEdge) {
            // Branch uses the shared expansion budget and the actual SCC
            // from this trip. No runtime backedge is synthesized.
            inlineScalarEdge=SIZE_MAX;
            return e.state.scc && e.state.uniformScc && e.state.knownScc>=0 && e.Branch(op);
        }
        if (op>>16==0xbf80) return e.Instruction(op);
        const auto constant=[&](UINT src) {
            UINT value=0;
            return src==255 || native_shader::InlineBits(src,value) ||
                   (src<106 && !e.state.pendingScalar[src] && e.state.Constant(src,0,value));
        };
        if (!constant(op&255) || !constant((op>>8)&255)) return false;
        if (op>>16>=0xbf00 && op>>16<=0xbf0b) return e.Instruction(op);
        const UINT dst=(op>>16)&127;
        if (!TemporaryWord(e,dst)) return false;
        temporaryScalars.reset(dst);
        return e.Instruction(op);
    }

    bool BeginInlineScalar(Emitter& e, size_t edge)
    {
        if (!e.masked || !flow.loops.empty() || !flow.Contains(edge+1) || !parents.empty() ||
            flow.Selected() || repeat || drain || outstanding.any() || e.schedule.Active() ||
            (!CanNarrowInline() && !HasSurvivorRestore(e))) return false;
        // Only the header can have an incoming edge. Validate every
        // instruction before dispatch, including those normally handled
        // outside RegisterInstruction (e.g. exports and interpolation).
        for (auto target:flow.destinations) if (target>e.pc && target<=edge) return false;
        UINT op=0;
        if (!compute_detail::ReadPod(e.code,edge*4,op) || (op>>17)!=(0xbf84u>>1) ||
            e.schedule.BranchTarget(edge,op)!=e.pc) return false;
        for (size_t pc=e.pc;pc<edge;) {
            if (!compute_detail::ReadPod(e.code,pc*4,op)) return false;
            const UINT tag=op>>23, head=op>>16;
            if (head==0xbf80) { ++pc; continue; }
            // Scalar ADD_I32 and signed/unsigned MIN/MAX, or SOPC.
            // Every source must be a constant again on each revisit.
            if (tag!=0x102 && (tag<0x106 || tag>0x109) &&
                (head<0xbf00 || head>0xbf0b)) return false;
            pc+=1+UINT((op&255)==255 || ((op>>8)&255)==255);
            if (pc>edge) return false;
        }
        lanes={};
        selectedU16.reset();
        selectedUniform.reset();
        flow.execVote=localCompare=e.state.scc=e.state.uniformScc=false;
        e.state.knownScc=-1;
        inlineScalarEdge=edge;
        return true;
    }

    bool Begin(Emitter& e)
    {
        if (selectedU16.any() && (e.pc!=boundEnd || e.pc==join ||
            std::find(flow.destinations.begin(),flow.destinations.end(),e.pc)!=flow.destinations.end()))
            selectedU16.reset();
        if (outerSave!=UINT_MAX && (flow.arms.empty() || (MaskedLoop() && !SelectedLoop()) ||
            scope!=Scope::Selected || localSave>=106 || Mask(e,outerSave)!=beforeSelect ||
            e.state.pendingScalar[outerSave] || (e.waveSize==64 && e.state.pendingScalar[outerSave+1])))
            return false;
        if (repeat && (e.pc<repeat->header ||
            e.pc>(repeat->retired ? repeat->restoreAt : repeat->edge))) return false;
        if (!inlineParents.empty()) {
            UINT op=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,op)) return false;
            const bool save=(op&0xff80ffffu)==(e.waveSize==64 ? 0xbe80047eu : 0xbe80037eu);
            const bool restore=op>>8==(e.waveSize==64 ? 0xbefe04u : 0xbefe03u);
            const UINT kind=op>>26==0x35 ? (op>>16)&1023 :
                op>>25==62 ? (op>>17)&255 : op>>25==63 ? 384+((op>>9)&255) : 256+(op>>25);
            const bool laneLocal=(!(op>>31) || op>>26==0x35) &&
                ((kind<256 && (kind&16)) || (kind>=256 && kind<0x360 && kind!=0x182 &&
                 (kind<0x128 || kind>0x12a) && kind!=0x30f && kind!=0x310 && kind!=0x319)) &&
                (op>>26==0x35 || ((op&511)!=250 && (op&511)!=233 && (op&511)!=234));
            const bool aliases=save && std::any_of(inlineParents.begin(),inlineParents.end(),
                [&](const auto& p){return p.mask==((op>>16)&127);});
            if (aliases || e.pc>=join || flow.latches.contains(e.pc) ||
                (!save && !restore && !laneLocal && op>>16!=0xbf80)) inlineParents.clear();
        }
        if (flow.liveVotes.any()) {
            // VALU predicate definitions are invalidated by Compare. No
            // other SGPR write, EXEC change or bypass can carry the proof
            // across this interval, including a join from a skipped arm.
            UINT op=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,op)) return false;
            const bool move=op>>8==(e.waveSize==64 ? 0xbeea04u : 0xbeea03u);
            const bool vector=!(op>>31) || op>>26==0x35 || op>>26==0x33 || op>>26==0x32;
            if (!Live() || (!flow.arms.empty() && e.pc>=flow.arms.back().end) ||
                (!move && !vector && op>>16!=0xbf80 && op>>16!=0xbf8c))
                flow.liveVotes.reset();
        }
        if (e.pc>=flow.scalarHeader && e.pc<=flow.scalarEdge &&
            !(scope==Scope::Selected && !join && (e.pc==flow.scalarHeader || inlineScalarEdge!=SIZE_MAX))) {
            if (scope!=Scope::Covered || e.masked || e.hasStore || outstanding.any()) return false;
            // The latch must not inherit a known SCC from the preheader.
            if (e.pc==flow.scalarHeader) {
                e.state.scc=e.state.uniformScc=false;
                e.state.knownScc=-1;
            }
        }
        // Scalar diamonds meet the two selected proofs below. At the
        // enclosing EXECZ join a bypass can expose unrelated values.
        if (e.pc!=uniformEnd || e.pc==join || flow.latches.contains(e.pc))
            selectedUniform.reset();
        else if (selectedUniform.any() && e.pc<join && !flow.latches.contains(e.pc)) {
            // Keep the selected VGPR proof across scalar scheduling
            // gaps. The regular decoder still executes waits and checks
            // the NULL source; a literal is never a second instruction.
            UINT op=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,op)) return false;
            if (op>>16==0xbf80 || op>>16==0xbf8c ||
                (op>>8==0xbefd03 && (op&255)!=255)) uniformEnd=e.pc+1;
        }
        // A local EXEC copy must be consumed and paired before its
        // scalar arm ends. The bypass never ran the corresponding MOV.
        if (armSaveEnd && e.pc>=armSaveEnd) return false;
        if (armPartition!=UINT_MAX) {
            // A predicated ALU partition with no EXECZ has no scalar
            // bypass. Neither half may leave this enclosing vote before
            // the exact saved EXEC is restored. Decode one instruction at
            // a time so a literal never acts as a complement or restore.
            UINT op=0;
            if (!flow.Selected() || e.pc>=flow.arms.back().end ||
                !compute_detail::ReadPod(e.code,e.pc*4,op)) return false;
            const bool wide=e.waveSize==64;
            const UINT restore=(wide ? 0xbefe0400u : 0xbefe0300u)|armPartition;
            const UINT opposite=(wide ? 0x8afe7e00u : 0x8a7e7e00u)|armPartition;
            // A branchless split may end at the enclosing EXECZ
            // restore, with or without an opposite half. Select has
            // intersected the partition's definitions before narrowing.
            // Resume retires the child save; only the immediate parent
            // mask is defined on the bypass and can supply this MOV.
            const bool narrowed=subset==armPartition && narrowedAt && subset<106 &&
                                selectedPredicates[subset] && Mask(e,subset)==Scope::Selected;
            if (e.pc==join && !parents.empty() && (subset==UINT_MAX || narrowed) &&
                parents.back().mask!=armPartition && !parents.back().sharedRestore &&
                op==((wide ? 0xbefe0400u : 0xbefe0300u)|parents.back().mask) &&
                Mask(e,parents.back().mask)==Scope::Selected)
                armPartition=UINT_MAX;
            // A NOP or wait changes neither partition. The regular
            // decoder still validates counters and retires any reads.
            else if (!InlineLiteral(op) && !InlineArithmetic(op) &&
                     (op>>31) && op>>26!=0x33 && op>>26!=0x35 && op!=restore && op!=opposite &&
                     op>>16!=0xbf80 && op>>16!=0xbf8c) return false;
        }
        // Duplicate saves are valid only inside their owning scalar
        // arm. Do not let a sibling inherit these temporary identities.
        if ((localSave==UINT_MAX ||
             (!flow.arms.empty() && e.pc>=flow.arms.back().end) ||
             (!flow.loops.empty() && e.pc>=flow.loops.back().end)) && localCopies.any()) {
            for (UINT i=0;i<106;++i) if (localCopies[i]) {
                if (Mask(e,i)!=Scope::Unknown) {
                    e.state.s[i]=compute_detail::rdna::Unknown;
                    if (e.waveSize==64) e.state.s[i+1]=compute_detail::rdna::Unknown;
                }
                saved[i]=Scope::Unknown;
                liveParents.reset(i);
                flow.uniform.reset(i);
            }
            localCopies.reset();
        }
        if ((join && e.pc>join) || (emptyPath && !nullPath && !nullExport && e.pc>=emptyPath)) return false;
        // A selected vote may share the EXECZ join. Merge its two
        // active edges first, then the outer bypass which ran neither.
        if (flow.Selected() && e.pc>=flow.arms.back().end) {
            // All closing arms must agree on restriction to this exact
            // selection. The per-lane predicate itself merges in State.
            for (auto it=flow.arms.rbegin();it!=flow.arms.rend() && it->selected &&
                 it->end==e.pc;++it) selectedVote&=join && it->voteJoin==join;
            if (outstanding.any() || !flow.MergeArms(e,&selectedUniform)) return false;
            if (!flow.Selected()) e.quadSplit=std::string::npos;
            selectedVote=selectedVote && selectedPredicates[106] && e.IsPredicate(106);
        }
        // Swizzle ages are local to an arm. An outstanding read cannot
        // escape through a join whose bypass never issued it.
        if (!flow.arms.empty()) {
            const auto& arm=flow.arms.back();
            if (arm.inheritedSave!=UINT_MAX &&
                (localSave!=arm.inheritedSave || e.masked || Mask(e,localSave)!=scope ||
                 e.state.pendingScalar[localSave] || (e.waveSize==64 && e.state.pendingScalar[localSave+1]) ||
                 flow.latches.contains(e.pc))) return false;
            if (e.pc==arm.end && (outstanding.any() || localSave!=arm.inheritedSave)) return false;
            // Only the outermost diamond can narrow a whole live quad.
            // A gradient after the join needs all four coordinates on
            // BOTH paths, even if a later covered write defined the VGPR.
            const auto& outer=flow.arms.front();
            if (e.pc==outer.end && outer.otherRestored && survivors!=UINT_MAX) {
                if (!outer.restored || scope!=Scope::Surviving || !Live() || retiredSurvivors ||
                    Mask(e,survivors)!=Scope::Surviving || localSave!=UINT_MAX || join) return false;
                survivorInputs&=outer.helperInputs & outer.incoming.v & e.state.v;
            }
        }
        if (survivors!=UINT_MAX) {
            if (!e.masked) return false;
            if (retiredSurvivors || Mask(e,survivors)!=Scope::Surviving) {
                // A surviving EXEC or its still-live saved parent can
                // stand in for the dead SGPR. Never use a helper mask.
                const bool stable=scope==Scope::Surviving && !join && parents.empty();
                if (!emptyPath || testSurvivors || nullPath || expanded!=UINT_MAX ||
                    !flow.loops.empty() ||
                    (localSave!=UINT_MAX && !LocalSurvivorParent(e)) ||
                    (!stable && !HasSurvivorRestore(e))) return false;
                retiredSurvivors=true;
                // A new selected copy in the same slot is strictly local.
                // It must never regain the old survivor identity.
                if (saved[survivors]!=Scope::Selected || !selectedPredicates[survivors])
                    saved[survivors]=Scope::Unknown;
                liveParents.reset(survivors);
            }
        }
        if (inlineNarrow) {
            // An earlier write can reach lanes excluded by a later CMPX.
            // Neither a complement nor an EXECZ bypass may reinterpret
            // the outer incoming facts as those lanes' current values.
            UINT op=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,op)) return false;
            const bool move=(op&0xff80ff00u)==(e.waveSize==64 ? 0xbe800400u : 0xbe800300u) &&
                            ((op&255)==126 || ((op>>16)&127)==126);
            if (!move && !InlineMask(e,op) && !InlineArithmetic(op) && !InlineLiteral(op) &&
                (op>>31) && op>>26!=0x33 && op>>26!=0x35 && op>>16!=0xbf80 &&
                op>>16!=0xbf8c) return false;
        }
        bool restoring=false;
        if (inlineRestore) {
            // A short opposite arm may omit EXECZ entirely. Match the
            // restore at an instruction boundary, never inside a literal.
            UINT op=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,op)) return false;
            restoring=op==inlineRestore;
            // A literal SGPR initialization executes even with empty
            // EXEC. TemporaryWord protects the enclosing restore. Never
            // interpret the literal itself as a branch or a MOV EXEC.
            // NOP and WAITCNT do not modify the saved EXEC. The normal
            // decoder still processes the wait on the current path.
            if (!restoring && !InlineLiteral(op) && !InlineArithmetic(op) &&
                !InlineMask(e,op) && (op>>31) && op>>26!=0x33 && op>>26!=0x35 &&
                op>>16!=0xbf80 && op>>16!=0xbf8c) return false;
        }
        while (restoring || (join && e.pc==join)) {
            // EXECZ may have bypassed every scalar descriptor write.
            // No such identity can escape the arm on its own.
            // EXEC & P and EXEC & ~P partition the saved lanes. A new
            // VGPR is defined at reconvergence only if both arms wrote it.
            const auto common=firstArm & e.state.v;
            // An EXECZ bypass has no lanes in the first partition.
            // Capture its actual writes before merging scalar states.
            if (!parents.empty()) parents.back().partition&=e.state.v;
            const auto commonPacked=common & incomingPacked & e.state.packed;
            const auto commonZero=common & incomingZero & e.state.zero;
            if (!restoring) {
                // EXECZ has no active lanes to contribute to the first
                // partition. Keep its vector definitions for Complement,
                // which intersects them with the opposite partition at
                // restore. Scalar identities and wait ages still merge.
                const auto selected=e.state.v;
                // A narrowing cannot change a predicate untouched on
                // both edges. Every predicate definition invalidates
                // the old proof before publishing a new one.
                const auto predicates=e.state.quadPredicates & bypass->quadPredicates;
                // A whole quad may keep a wave constant or replace it
                // with a quad-constant value. Both edges must define
                // the register. Merge still owns all pending VM ages.
                const auto mixed=WholeQuads() && parents.empty() && firstArm.none() ?
                    (e.state.quadUniform & bypass->uniform & incoming) : std::bitset<256>{};
                e.state.Merge(*bypass);
                e.state.quadPredicates|=predicates;
                e.state.quadUniform|=mixed & e.state.v;
                incomingQuad|=mixed & e.state.v;
                UINT next=0;
                if (parents.empty() && firstArm.none() && scope==Scope::Selected &&
                    compute_detail::ReadPod(e.code,e.pc*4,next) &&
                    (next>>8)==(e.waveSize==64 ? 0x8afe7eu : 0x8a7e7eu) &&
                    Mask(e,next&255)==beforeSelect)
                    e.state.v=selected;
                // A scalar comparison executed only for this EXECZ
                // region cannot define SCC on the skipped edge.
                if (localCompare) {
                    e.state.scc=e.state.uniformScc=false;
                    e.state.knownScc=-1;
                    localCompare=false;
                }
            }
            inlineRestore=0;
            e.state.v|=common;
            e.state.packed|=commonPacked;
            e.state.zero|=commonZero;
            incoming|=common;
            firstArm.reset();
            for (UINT i=0;i<temporaryScalars.size();++i) if (temporaryScalars[i]) {
                e.state.s[i]=compute_detail::rdna::Unknown;
                e.state.wordWhen[i]=0;
            }
            temporaryScalars.reset();
            e.state.conditional.reset();
            bypass.reset();
            join=0;
            if (parents.empty()) break;
            // A complementary partition may end directly at its
            // ancestor's restore. Join every bypass at this PC before
            // the restore executes, without reviving the inner mask.
            auto& parent=parents.back();
            if (!parent.sharedRestore) {
                firstArm=parent.partition;
                parent.partition.reset();
                break;
            }
            if (parent.join!=e.pc || !Resume(e)) return false;
        }
        // DS ages live outside the register meet. A back edge or first
        // entry with a pending exchange cannot replay the same header.
        if (outstanding.any() && flow.latches.contains(e.pc)) return false;
        if (scope==Scope::Selected && !join) {
            if (e.pc==flow.scalarHeader) return BeginInlineScalar(e,flow.scalarEdge);
            if (const auto it=flow.latches.find(e.pc); it!=flow.latches.end())
                return BeginInlineScalar(e,it->second);
        }
        if (const auto it=flow.latches.find(e.pc); it!=flow.latches.end() &&
            scope==Scope::Selected && join) {
            UINT latch=0;
            if (drain || !e.masked || it->second>=join ||
                !compute_detail::ReadPod(e.code,it->second*4,latch) ||
                ((latch>>17)!=(0xbf84u>>1) && (RepeatScope(e) || latch>>16!=0xbf86))) return false;
            if (!RepeatScope(e)) {
                // The outer static expansion owns its own latch. A
                // contained scalar loop must close before that latch.
                // The preheader and latch meet before each retry. The
                // body must retire each pending load before its first use.
                if ((repeat && it->second>=repeat->edge) || !flow.Selected() ||
                    (latch>>16!=0xbf84 && latch>>16!=0xbf86) || !flow.Contains(it->second+1))
                    return false;
                if (!flow.loops.empty() && !SelectedLoop()) {
                    // A full-EXEC scalar loop can contain a local EXECZ
                    // interval. Its selected counter runs only on active
                    // lanes and must rejoin the very same saved parent
                    // before any enclosing latch, including on replay.
                    // Apply the same saved-mask and path checks as a
                    // ballot at the header, including every parent EXECZ.
                    if (latch>>16!=0xbf84 || repeat || !bypass ||
                        (beforeSelect!=Scope::Covered && beforeSelect!=Scope::Quad) ||
                        survivors!=UINT_MAX || outerSave!=UINT_MAX ||
                        !PixelCollectiveRegion(e,*this,beforeSelect==Scope::Quad,true)) return false;
                    for (const auto& parent:flow.loops)
                        if (parent.masked || !parent.scalar || parent.selectedJoin ||
                            parent.start>=e.pc || parent.end<=join) return false;
                }
                selectedUniform.reset();
                selectedVote=localCompare=false;
                // Begin installs the VM write guard for this iteration,
                // including destinations newly pending on a replay.
                // Check progress against that guard, not the enclosing
                // loop's guard restored when the previous pass ended.
                return flow.Begin(e,true,join,parents.size()) && SelectedCounter(e,it->second);
            }
            // The expansion re-decodes every trip with the actual
            // scoreboard, including a pending load on an inner bypass.
            // Keep the original bound separate: a back edge cannot
            // introduce additional pending SGPRs into the next trip.
            if (repeat) {
                if (repeat->header!=e.pc || repeat->depth!=parents.size() ||
                    repeat->exit!=join || repeat->edge!=it->second) return false;
            } else {
                repeat=SelectedRepeat{e.pc,it->second,join,parents.size(),e.state.pendingScalar};
                repeat->copies=selectedCopies;
                repeat->trip=e.body.size();
                repeat->serial=e.temp;
                e.pixelRepeat=!e.state.codeFacts && !e.state.spills && !e.snapshots &&
                    e.pixelPaths.empty() && e.quadSplit==std::string::npos;
            }
            // This path expands each actual iteration, so the live
            // scoreboard already holds the previous trip's VM ages.
            PixelFlow::ProtectPendingWrites(e,e.state);
            localCompare=false;
            e.state.scc=e.state.uniformScc=false;
            e.state.knownScc=-1;
            return true;
        }
        // Alternate may have consumed a verified EXP_NULL before the
        // live arm. Live() excludes the terminal itself. The same stable
        // survivor domain must hold independently at entry and latch.
        const bool stableLive=Live() && !join && parents.empty() && !testSurvivors &&
                              !retiredSurvivors && localSave==UINT_MAX && expanded==UINT_MAX &&
                              outstanding.none() && !discarded;
        // A masked scalar loop may keep the arm's local EXEC save at
        // its header: the body takes its own copies beside it and
        // restores EXEC by identity intersects, so the participating
        // set and the HLSL guard stay unchanged across trips.
        const bool loopStable=Live() && !join && parents.empty() && !testSurvivors &&
                              !retiredSurvivors && expanded==UINT_MAX &&
                              outstanding.none() && !discarded;
        // A masked latch must return to its original live domain or
        // remain inside the same scalar arm as its selected counter.
        if (MaskedLoop() && e.pc==flow.loops.back().end && !loopStable &&
            !(flow.Selected() && scope==Scope::Selected && e.pc<join &&
              e.pc<flow.arms.back().end)) return false;
        const bool liveQuads=stableLive && scope==Scope::LiveQuad && WholeQuads();
        return (outstanding&e.state.v).none() && flow.Begin(e,loopStable,0,0,liveQuads);
    }

    bool CanNest(bool paired=false) const
    {
        // A pre-existing kill is harmless only while the selected
        // interval cannot add lanes to the surviving parent.
        return scope==Scope::Selected && join && (!flow.Selected() || paired) &&
               (survivors==UINT_MAX || (emptyPath && !excluded && !nullPath &&
                !testSurvivors && expanded==UINT_MAX && savedSubset==UINT_MAX &&
                (beforeSelect==Scope::LiveQuad || beforeSelect==Scope::Surviving)));
    }

    bool CanNarrowInline() const
    {
        return scope==Scope::Selected && !join && !inlineRestore && parents.empty() &&
               !flow.Selected() && !drain && firstArm.none() &&
               (survivors==UINT_MAX || (LiveSelection() && !retiredSurvivors && flow.loops.empty())) &&
               (!flow.Open() || localSave<106);
    }

    bool CanSave(const Emitter& e,UINT dst,bool oddHalf=false) const
    {
        // A dead copy can be reused as long as it is not the restore
        // of a still-open region. Replacing it destroys the old scope.
        // oddHalf writes only the high word of this pair; a pending
        // load to the low word does not alias that destination.
        if (dst>=106 || (dst==survivors && !HasSurvivorRestore(e)) ||
            dst==localSave || dst==outerSave || dst==expanded || dst==savedSubset ||
            (!oddHalf && e.state.pendingScalar[dst]) ||
            (e.waveSize==64 && ((dst&1) || e.state.pendingScalar[dst+1]))) return false;
        for (const auto& parent:parents) if (parent.mask==dst) return false;
        return true;
    }

    bool RestoresInArm(const Emitter& e,UINT mask,size_t branch) const
    {
        // A scalar split retains its own EXEC on the untaken path.
        // The taken edge must restore EXEC inside that arm or converge
        // directly on the enclosing selection's parent restore.
        UINT op=0;
        if (!flow.Selected() || mask>=106 || !compute_detail::ReadPod(e.code,branch*4,op) ||
            op>>16!=0xbf88 || static_cast<int16_t>(op)<=0) return false;
        const size_t target=branch+1+(op&65535);
        const size_t end=flow.arms.back().end;
        const bool wide=e.waveSize==64;
        const UINT move=wide ? 0xbefe0400u : 0xbefe0300u;
        if (target>join || target>end || !compute_detail::ReadPod(e.code,target*4,op)) return false;
        if (target==join && target==end) {
            // The scalar bypass and both EXECZ bypasses converge at
            // this instruction. The inner save cannot supply that MOV:
            // the scalar bypass never initialized it. Begin merges all
            // three states and Move rechecks the parent's identity.
            const UINT src=op&255;
            if (op!=(move|src) || src>=106 || src==mask) return false;
            if (!parents.empty())
                return parents.back().mask==src && Mask(e,src)==Scope::Selected;
            return Mask(e,src)==beforeSelect && (survivors==UINT_MAX ||
                   src==survivors || liveParents[src]);
        }
        if (target==join) {
            // Several inner EXECZ exits can share a restore inside
            // one scalar arm. The MOV consumes the immediate parent's
            // save. Every enclosing partition must have a distinct
            // later join and a live predicate up to the scalar bypass.
            if (parents.empty() || parents.back().mask==mask ||
                op!=(move|parents.back().mask)) return false;
            size_t inner=join;
            for (auto it=parents.rbegin();it!=parents.rend();++it) {
                if (it->sharedRestore || it->join<=inner || it->mask>=106 ||
                    !it->predicates[it->mask] || Mask(e,it->mask)!=Scope::Selected) return false;
                if (it->join>=end) return true;
                inner=it->join;
            }
            return false;
        }
        if (target==end) return false;
        if (op==(move|mask)) return true;

        // An EXECZ edge can enter the complement of precisely this
        // partition. BranchEmpty snapshots its bypass and Complement
        // lowers the ANDN2. Both partitions must still reach a restore
        // inside this scalar arm, either their own or their parent's.
        if (op!=((wide ? 0x8afe7e00u : 0x8a7e7e00u)|mask) ||
            !compute_detail::ReadPod(e.code,(target+1)*4,op)) return false;
        if (op>>16!=0xbf88) {
            // A branchless sibling still has to restore its own saved
            // mask before either outer join. Use the same decoded
            // interval that Complement will check on the taken edge.
            size_t sibling=0;
            const size_t limit=(std::min)(join,end);
            return SiblingEnd(e,mask,target+1,limit,sibling) && sibling<limit;
        }
        if (static_cast<int16_t>(op)<=0) return false;
        const size_t restore=target+2+(op&65535);
        if (restore>join || restore>=end || !compute_detail::ReadPod(e.code,restore*4,op)) return false;
        if (restore<join) return op==(move|mask);
        // Begin/Resume merge the two bypass states at a shared join
        // and recheck the saved mask identity after all intervening writes.
        return !parents.empty() && op==(move|parents.back().mask) &&
               Mask(e,parents.back().mask)==Scope::Selected;
    }

    bool MaskedLoop() const { return !flow.loops.empty() && flow.loops.back().masked; }
    bool SelectedLoop() const { return MaskedLoop() && flow.loops.back().selectedJoin!=0; }

    bool LoopParent(const Emitter& e) const
    {
        const auto parent=scope==Scope::Selected ? beforeSelect : scope;
        return localSave<106 && liveParents[localSave] && Mask(e,localSave)==parent &&
               (parent==Scope::Surviving || parent==Scope::LiveQuad);
    }

    bool CoverageSource(const Emitter& e, UINT src) const
    {
        if (src>=106 || e.state.pendingScalar[src] ||
            (e.waveSize==64 && e.state.pendingScalar[src+1])) return false;
        if (survivors!=UINT_MAX) return src==survivors && Mask(e,src)==Scope::Surviving;
        // Expand materializes !IsHelperLane() only for a saved mask
        // observed as data. A later WQM copy has a different identity.
        return beforeSelect==Scope::Quad && flow.maskInputs[src] && Mask(e,src)==Scope::Covered;
    }

    // MOV/CMPX and AND_SAVEEXEC both narrow a saved parent. Classify
    // the next instruction only after consuming all compare operands.
    // Without EXECZ every vector write stays predicated and Begin must
    // see this exact partition's complement or restore inside the arm.
    bool StartArmPartition(const Emitter& e,UINT mask)
    {
        UINT next=0;
        if (mask>=106 || armPartition!=UINT_MAX || e.pc>=flow.arms.back().end ||
            !compute_detail::ReadPod(e.code,e.pc*4,next)) return false;
        if (next>>16==0xbf88) return RestoresInArm(e,mask,e.pc);
        armPartition=mask;
        return true;
    }

    // A sum of a value and its XOR-permuted copy agrees across that
    // exchange. Two independent exchanges generate all four corners.
    // This is numeric agreement for float comparisons only: operand
    // order may still change a NaN payload, and no wave vote follows.
    struct QuadSums {
        struct Word { UINT reg, origin, permutation, symmetry; };
        std::vector<Word> words;
        size_t next=0;
        UINT serial=256;
        Word Get(UINT reg) const
        {
            for (auto w:words) if (w.reg==reg) return w;
            return {reg,reg,0,0};
        }
        void Set(UINT reg,Word value)
        {
            value.reg=reg;
            for (auto& w:words) if (w.reg==reg) { w=value; return; }
            words.push_back(value);
        }
        void Observe(const Emitter& e,UINT op,bool complete)
        {
            // Unknown effects, gaps and control edges end this proof.
            if (!complete || next!=e.pc-1) words.clear();
            next=e.pc;
            if (!complete) return;
            const UINT dst=(op>>17)&255, src=op&511;
            if ((op&0xfe01ffffu)==0x7e0002fau) {
                UINT ext=0;
                if (compute_detail::ReadPod(e.code,e.pc*4,ext) &&
                    (ext&0xfff30000u)==0xff000000u) {
                    const UINT delta=(ext>>8)&3;
                    if (((ext>>8)&255)==(0xe4u^(delta*0x55u))) {
                        auto w=Get(ext&255);
                        w.permutation^=delta;
                        Set(dst,w);
                        ++next;
                        return;
                    }
                }
            }
            if (words.empty()) return;
            // A wait can retire an existing load, and SMEM only writes
            // scalar words. Neither can replace a participating VGPR or
            // change EXEC. RegisterInstruction still validates both.
            if (op>>16==0xbf8c) return;
            if (op>>26==0x3d) { ++next; return; }
            if (op>>25==62 && ((op>>17)&255)<32 && src!=249) return;
            if ((op&0xff80ffffu)==0xbe80037eu && ((op>>16)&127)<106) return;
            if ((op&0xfe01fe00u)==0x7e000200u && (src>=256 || (src>=128 && src<=208))) {
                Set(dst,src>=256 ? Get(src-256) : Word{dst,serial++,0,0});
                return;
            }
            if (op>>25==3 && src>=256) {
                const auto a=Get(src-256), b=Get((op>>9)&255);
                UINT symmetry=0;
                if (a.origin==b.origin) {
                    const UINT delta=a.permutation^b.permutation;
                    symmetry=a.symmetry;
                    if (delta && delta!=symmetry) symmetry=symmetry ? 4 : delta;
                }
                Set(dst,{dst,serial++,0,symmetry});
                return;
            }
            words.clear();
        }
    } quadSums;

    bool QuadCompareSource(const Emitter& e,UINT op,UINT kind,UINT reg) const
    {
        if (!e.state.v[reg] || e.state.PendingVector(reg)) return false;
        if (e.state.uniform[reg] || e.state.quadUniform[reg]) return true;
        if (kind<32 && op>>25==62 && (op&511)!=249 && quadSums.next==e.pc &&
            quadSums.Get(reg).symmetry==4) return true;
        // Both compact VOPC and VOP3 with OP_SEL=00 read the two low
        // halves. A high-half selector or SDWA needs a separate proof.
        const bool low=op>>26==0x35 ? !(op&0x1800) : op>>25==62 && (op&511)!=249;
        return quadLow[reg] && low &&
            ((kind&0xc8)==0xc8 || ((kind&0xc8)==0x88 && (kind&7)>0 && (kind&7)<7));
    }

    bool Select(Emitter& e, UINT op, bool save=false)
    {
        if (save && ((op>>16)&127)==releasedSave) releasedSave=UINT_MAX;
        // An EXEC split inside a live scalar loop is temporary. Either
        // save the whole parent now or narrow a freshly saved parent.
        // Move validates the exact pair and retires it before the latch.
        if (MaskedLoop() && !SelectedLoop() && (Live() && save ? !CanSave(e,(op>>16)&127) :
                             !LoopParent(e))) return false;
        // The first split leaves the opposite lanes' VGPRs untouched.
        // Narrowing again can put lanes that already ran part of the
        // first arm into the complement. A kill can do the same, so
        // keep this proof local to a single split with stable coverage.
        oppositeUniform.reset();
        // A loop replay recomputes this snapshot after intersecting
        // uniform inputs with the latch, before either partition writes.
        if (scope!=Scope::Selected && survivors==UINT_MAX)
            oppositeUniform=e.state.uniform & e.state.v;
        // A uniform value also agrees within each quad. A comparison
        // of two such words preserves whole quads even when its result
        // differs between quads. Do not infer a wave vote from it.
        const bool complete=WholeQuads();
        const UINT kind=op>>26==0x35 ? (op>>16)&1023 : (op>>17)&255;
        const auto sameQuad=[&](UINT word) {
            if (word>=256) return QuadCompareSource(e,op,kind,word-256);
            UINT bits=0;
            return word==255 || native_shader::InlineBits(word,bits) ||
                   (word<106 && (e.state.s[word]==compute_detail::rdna::Data ||
                                 e.state.Constant(word,0,bits)));
        };
        // A VCMP followed by AND_SAVEEXEC can retain whole quads just
        // like CMPX. Read agreement before writing the saved parent,
        // since the destination may alias the tested predicate. Only
        // agreement in the original WQM domain covers all helpers.
        const UINT predicate=op&255;
        const bool agree=scope==Scope::Quad && !e.masked && predicate<flow.uniform.size() &&
                         (flow.uniform[predicate] || e.state.quadPredicates[predicate]) &&
                         e.IsPredicate(predicate);
        selectedQuads=complete && (save ? agree : PixelFlow::CompareAgrees(e,op,kind,sameQuad));
        if (scope==Scope::Selected && complete && !selectedQuads) {
            // All four corners in each still participating quad ran
            // these definitions. Do not make a new pending value a
            // gradient source or promote any definition to the bypass.
            auto ready=e.state.v;
            for (UINT i=0;i<256;++i)
                if (e.state.PendingVector(i)) ready.reset(i);
            quadEntry|=ready;
        }
        const auto priorCopies=selectedCopies;
        narrowing=0;
        selectedCopies.reset();
        flow.execVote=false;
        if (outstanding.any() || discarded) return false;
        if (flow.Selected()) {
            if (save) {
                if (armSaveEnd || !StartArmPartition(e,(op>>16)&127)) return false;
            } else if (armSaveEnd!=flow.arms.back().end || narrowedAt ||
                       Mask(e,subset)!=Scope::Selected) return false;
        }
        if (scope==Scope::Selected) {
            UINT next=0;
            if (save && firstArm.none() && compute_detail::ReadPod(e.code,e.pc*4,next) &&
                next>>23==(e.waveSize==64 ? 0x115u : 0x114u) &&
                ((next>>16)&127)!=126 && ((next>>8)&255)==126 && !drain &&
                !flow.latches.contains(e.pc+2)) {
                // An ANDN2 followed by the header of a shrinking loop
                // removes finished lanes temporarily, not from coverage.
                return NestedKill(e,op);
            }
            // Inline CMPX also has to intersect the incoming packed
            // and zero facts before losing the newly inactive lanes.
            if (!save && CanNarrowInline()) inlineNarrow=true;
            else if (!CanNest(save || armSaveEnd)) return false;
            // The saved parent survives independent ALU and waits.
            // Consume it at the next narrowing, never at a later CMPX.
            if (Mask(e,subset)!=Scope::Selected || narrowedAt || save) {
                if (Mask(e,subset)==Scope::Selected) saved[subset]=Scope::Unknown;
                subset=UINT_MAX;
                subsetCopies.reset();
            }
            if (save || subset<106) {
                // A following ANDN2 may partition the entire remaining
                // mask again. Save its definitions before the CMPX.
                restFirst=firstArm;
                restCopies=priorCopies;
                restQuads=complete;
                restIncoming=e.state.v;
                restQuad=e.state.quadUniform;
                restPacked=e.state.packed;
                restZero=e.state.zero;
                if (!parents.empty()) restPartition=parents.back().partition;
            }
            // CMPX and AND_SAVEEXEC only remove lanes. The opposite
            // partition must already have assigned every value intended
            // for reconvergence before it narrows again. A later write
            // can still lose packed/zero facts, never recover them.
            firstArm&=e.state.v;
            if (!parents.empty()) parents.back().partition&=e.state.v;
            incomingPacked&=e.state.packed;
            incomingZero&=e.state.zero;
            // Restricting EXEC preserves agreement on every smaller
            // subset. The old vote still needs a fresh EXEC intersection.
            selectedVote=false;
            if (save) {
                const UINT dst=(op>>16)&127, src=op&255;
                // A reaching parent predicate may also select a subset.
                // The emitter snapshots SRC before defining an aliasing
                // destination and checks both halves for pending reads.
                const bool coverage=CoverageSource(e,src);
                if (!CanSave(e,dst) || !e.IsPredicate(src) || !e.Instruction(op)) return false;
                // AND_SAVEEXEC also saves its immediate parent when
                // there is no EXECZ before the complementary arm.
                selectedCoverage|=coverage;
                flow.uniform.reset(dst);
                saved[dst]=Scope::Selected;
                liveParents.reset(dst);
                selectedPredicates.set(dst);
                subset=dst;
                narrowedAt=e.pc;
                return e.valid && e.masked;
            }
            if (!e.Vector(op) || !e.valid || !e.masked) return false;
            if (armSaveEnd) {
                if (!StartArmPartition(e,subset)) return false;
                armSaveEnd=0;
            }
            narrowing=op;
            narrowedAt=e.pc;
            return true;
        }
        // A uniform arm may save the exact post-kill EXEC and shrink
        // it again. Its bypass still owns the unmodified survivor pair.
        // Intersect must consume this local save before the scalar join.
        if ((survivors!=UINT_MAX && !Live()) || (flow.Open() && !save && localSave==UINT_MAX))
            return false;
        if (save && flow.Open() && localSave!=UINT_MAX) {
            // A scalar bypass cannot lend a saved mask to its sibling.
            // Require a second, independent copy in this arm, and
            // protect the first copy from both halves of any rewrite.
            if (outerSave!=UINT_MAX || flow.arms.empty() || (MaskedLoop() && !SelectedLoop()) ||
                flow.Selected() || drain || localCopies.none() ||
                (scope!=Scope::Quad && scope!=Scope::LiveQuad) || Mask(e,localSave)!=scope ||
                (scope==Scope::LiveQuad && !liveParents[localSave]) ||
                !CanSave(e,(op>>16)&127)) return false;
            // Prove dst is restored before any latch, join or rewrite
            // of dst; no branch may skip that restore. A rewrite of
            // localSave is the kill that consumes it and is guarded
            // by the outerSave validity check in Begin.
            {
                const UINT dst=(op>>16)&127;
                const UINT restore=(e.waveSize==64 ? 0xbefe0400u : 0xbefe0300u)|dst;
                size_t limit=flow.arms.back().end;
                if (!flow.loops.empty())
                    limit=(std::min)(limit,flow.loops.back().end);
                const UINT width=e.waveSize==64 ? 2u : 1u;
                const UINT dstPair=e.waveSize==64 ? dst&~1u : dst;
                size_t restoreAt=SIZE_MAX;
                std::vector<int64_t> branchTargets;
                for (size_t pc=e.pc;pc<limit;) {
                    UINT words[5]{};
                    const auto count=(std::min)(size_t(5),limit-pc);
                    std::memcpy(words,e.code.data()+pc*4,count*4);
                    const auto n=compute_detail::InstructionLength({words,count},0);
                    if (!n || n>count) return false;
                    const UINT instr=words[0];
                    // EXEC may return through an intersect with the
                    // saved pair instead of a direct MOV restore.
                    const bool intersectRestore=(instr>>16)==(e.waveSize==64 ? 0x87feu : 0x877eu) &&
                        ((instr&255)==dst || ((instr>>8)&255)==dst);
                    if (instr==restore || intersectRestore) { restoreAt=pc; break; }
                    if (flow.latches.contains(pc) ||
                        std::find(flow.destinations.begin(),flow.destinations.end(),pc)!=flow.destinations.end())
                        return false;
                    bool overwritten=false;
                    compute_detail::ComputeSchedule::ScalarOperands({words,n},0,e.waveSize,
                        [&](UINT reg,UINT writeWidth) {
                            if (dstPair<reg+writeWidth && reg<dstPair+width)
                                overwritten=true;
                        },[](UINT){});
                    if (overwritten) return false;
                    // Offset branches only: tag 0x17f also covers
                    // bf80/bf8c, whose low bits are not an offset.
                    if ((instr>>16)==0xbf82 || ((instr>>16)>=0xbf84 && (instr>>16)<=0xbf89))
                        branchTargets.push_back(static_cast<int64_t>(pc+1)+static_cast<int16_t>(instr));
                    pc+=n;
                }
                if (restoreAt==SIZE_MAX) return false;
                for (const int64_t target:branchTargets)
                    if (target<static_cast<int64_t>(restoreAt)) return false;
            }
            outerSave=localSave;
        }
        if (save && flow.Open() && survivors!=UINT_MAX && scope==Scope::Surviving &&
            (flow.arms.empty() || !flow.loops.empty() || flow.Selected() || discarded ||
             (!retiredSurvivors && Mask(e,survivors)!=Scope::Surviving) ||
             !CanSave(e,(op>>16)&127))) return false;
        // CMPX only clears bits in EXEC. Keep predicates that agreed
        // on the parent for subsequent EXEC-qualified scalar branches.
        e.pixelParentPredicates=flow.uniform;
        const bool fullCoverage=save && CanReacquireCoverage();
        // VGPRs written on the selected edge become available to that
        // edge only. Restore the intersection once the old EXEC returns.
        incoming=e.state.v;
        quadEntry=incoming;
        incomingQuad=e.state.quadUniform;
        // A full-quad selection may replace a wave constant on some
        // quads. FinishSelection intersects this snapshot with the
        // actual result, so an overwritten varying word cannot escape.
        if (selectedQuads) incomingQuad|=e.state.uniform & incoming;
        incomingPacked=e.state.packed;
        incomingZero=e.state.zero;
        excluded=false;
        beforeSelect=scope;
        scope=Scope::Selected;
        selectedCoverage=save && CoverageSource(e,op&255);
        if (!save) return e.Vector(op) && e.valid && e.masked;
        // AND_SAVEEXEC may use the same SGPR pair as source and
        // destination. The shared emitter snapshots SRC0 first.
        const UINT dst=(op>>16)&127;
        // Unmasked quad: guest EXEC is the full quad set, so the
        // AND_SAVEEXEC result needs no masked-active precondition.
        const bool unmaskedQuad=!e.masked && beforeSelect==Scope::Quad && survivors==UINT_MAX && !flow.Open() && !join;
        if (dst>=106 || (dst==survivors && !fullCoverage) || e.state.pendingScalar[dst] ||
            (e.waveSize==64 && e.state.pendingScalar[dst+1]) ||
            !e.IsPredicate(op&255) || !e.Instruction(op) || (!e.masked && !unmaskedQuad) || !e.valid) return false;
        if (dst==survivors) retiredSurvivors=false;
        flow.uniform.reset(dst);
        saved[dst]=beforeSelect;
        savedAt=e.pc;
        savedParent=dst;
        liveParents.set(dst,beforeSelect==Scope::Surviving || beforeSelect==Scope::LiveQuad);
        if (flow.Open()) localSave=dst;
        return e.valid;
    }

    Scope Mask(const Emitter& e, UINT src) const
    {
        if (src==126) return scope;
        return src<saved.size() && e.IsPredicate(src) ? saved[src] : Scope::Unknown;
    }

    bool TemporaryWord(const Emitter& e, UINT reg, bool numericVcc=false)
    {
        if (reg>=106 && (!numericVcc || (reg!=106 && !(e.waveSize==64 && reg==107)))) return false;
        if (e.state.pendingScalar[reg]) return false;
        const UINT pair=e.waveSize==64 ? reg&~1u : reg;
        // An SGPR may hold a dead EXEC copy. Keep every enclosing
        // restore protected, and kill the entire saved identity on a
        // partial overwrite. A later attempt to restore it must fail
        // even when the other half still holds a predicate.
        if (pair==localSave || pair==outerSave || pair==expanded ||
            (pair==survivors && !HasSurvivorRestore(e))) return false;
        for (const auto& parent:parents) if (pair==parent.mask) return false;
        if (pair==subset) {
            subset=UINT_MAX;
            subsetCopies.reset();
        } else if (pair<106) subsetCopies.reset(pair);
        selectedCopies.reset(pair);
        liveParents.reset(pair);
        saved[pair]=Scope::Unknown;
        flow.uniform.reset(pair);
        temporaryScalars.set(reg);
        return true;
    }

    // A selected SMEM value may exist only on this side of EXECZ.
    // Keep scalar reads and writes in that domain, including a numeric
    // CSELECT that reads its destination before overwriting it.
    bool SelectedWord(Emitter& e, UINT op, bool writesScc=false, bool numericVcc=false)
    {
        const UINT dst=(op>>16)&127;
        if (!join || scope!=Scope::Selected || !TemporaryWord(e,dst,numericVcc)) return false;
        if (writesScc) {
            if (!CompareScalar(e,op)) return false;
        } else {
            e.body+="if(active){\n";
            if (!e.Instruction(op)) return false;
            e.body+="}\n";
            // A numeric CSELECT is bounded regardless of SCC if both
            // choices fit. Do not give predicates a numeric range.
            UINT left=0,right=0;
            if (op>>23==0x10a && dst<106 && e.state.s[dst]==compute_detail::rdna::Data &&
                native_shader::InlineBits(op&255,left) && native_shader::InlineBits((op>>8)&255,right) &&
                (left|right)<=65535) e.state.s[dst]=compute_detail::rdna::Unsigned16;
        }
        uniformEnd=e.pc;
        return true;
    }

    // MOV_B64 copies a Wave64 predicate as a pair, not two numeric
    // SGPRs. The copy belongs only to this EXECZ arm. It cannot stand
    // in for a saved EXEC at a wider join or prove a fresh VCC vote.
    bool SelectedMaskCopy(Emitter& e,UINT op)
    {
        const UINT dst=(op>>16)&127,src=op&255;
        if (!join || scope!=Scope::Selected) return false;
        // A selected arm can relocate a static descriptor pair. Keep
        // the view tag opaque so Buffer/Image validation still sees the
        // complete tuple; scalarizing it would lose the descriptor
        // identity. Parent restore slots remain protected by CanSave.
        if (src<105 && !(src&1) && !e.state.pendingScalar[src] && !e.state.pendingScalar[src+1] &&
            e.state.s[src]>=0 && e.state.s[src]<compute_detail::rdna::HeapBuffer &&
            dst<105 && !(dst&1) && e.state.s[src+1]==e.state.s[src]+1) {
            const UINT tag=UINT(e.state.s[src]),index=tag/8;
            if (!(tag&1) && index<e.out.views.size() &&
                e.out.views[index].kind!=compute_detail::rdna::Kind::None) {
                if (!CanSave(e,dst) || !TemporaryWord(e,dst) || !TemporaryWord(e,dst+1)) return false;
                e.RequireIdentity(src,2);
                if (tag%8==0) e.BufferSelector(dst,index);
                e.state.s[dst]=int(tag);
                e.state.s[dst+1]=int(tag+1);
                e.state.descriptorDefined[dst]=e.state.descriptorDefined[dst+1]=e.pc;
                flow.uniform.reset(dst);
                flow.uniform.reset(dst+1);
                flow.liveVotes.reset(dst);
                flow.liveVotes.reset(dst+1);
                selectedPredicates.reset(dst);
                selectedPredicates.reset(dst+1);
                e.pixelParentPredicates.reset(dst);
                e.pixelParentPredicates.reset(dst+1);
                e.state.quadPredicates.reset(dst);
                e.state.quadPredicates.reset(dst+1);
                selectedU16.reset(dst);
                selectedU16.reset(dst+1);
                uniformEnd=e.pc;
                return e.valid;
            }
        }
        const bool constant=src==128 || src==193;
        const auto numericTag=[](int tag) {
            return tag==compute_detail::rdna::Data || tag==compute_detail::rdna::Unsigned16 ||
                   tag==compute_detail::rdna::Aligned16 || tag==compute_detail::rdna::BoundedOffset ||
                   tag==compute_detail::rdna::LoopInput || tag==compute_detail::rdna::Zero ||
                   tag==compute_detail::rdna::Immediate;
        };
        if (!constant && src<105 && !(src&1) && dst<105 && !(dst&1) && CanSave(e,dst) &&
            numericTag(e.state.s[src]) && numericTag(e.state.s[src+1]) &&
            !e.state.pendingScalar[src] && !e.state.pendingScalar[src+1]) {
            // A numeric pair copy is an ordinary B64 move on this side
            // of the selection. It establishes no predicate identity.
            if (!TemporaryWord(e,dst) || !TemporaryWord(e,dst+1)) return false;
            e.body+="if(active){\n";
            if (!e.Instruction(op)) return false;
            e.body+="}\n";
            selectedPredicates.reset(dst);
            selectedPredicates.reset(dst+1);
            selectedU16.reset(dst);
            selectedU16.reset(dst+1);
            if (e.state.s[dst]==compute_detail::rdna::Unsigned16) selectedU16.set(dst);
            if (e.state.s[dst+1]==compute_detail::rdna::Unsigned16) selectedU16.set(dst+1);
            uniformEnd=e.pc;
            return e.valid;
        }
        if (!CanSave(e,dst) || (!constant && !e.IsPredicate(src))) return false;
        const bool uniform=constant || flow.uniform[src];
        if (!TemporaryWord(e,dst) || !TemporaryWord(e,dst+1) ||
            !e.Instruction(op) || !e.IsPredicate(dst)) return false;
        selectedPredicates.set(dst);
        flow.uniform.set(dst,uniform);
        flow.liveVotes.reset(dst);
        uniformEnd=e.pc;
        return true;
    }

    // A saved predicate is a lane bit, including when SRC aliases DST.
    // The nonzero test of the whole inverted guest wave cannot be read
    // back from this bit. A subsequent SCC consumer needs a new compare.
    bool SelectedMaskNot(Emitter& e,UINT op)
    {
        const UINT dst=(op>>16)&127, src=op&255;
        if (!join || scope!=Scope::Selected || !CanSave(e,dst) || !e.IsPredicate(src) ||
            e.state.pendingScalar[src] || (e.waveSize==64 && e.state.pendingScalar[src+1])) return false;
        const bool same=flow.uniform[src];
        if (!TemporaryWord(e,dst) || (e.waveSize==64 && !TemporaryWord(e,dst+1))) return false;
        e.body+=e.Mask(dst)+"=!"+e.Mask(src)+";\n";
        e.DefinePredicate(dst);
        selectedPredicates.set(dst);
        flow.uniform.set(dst,same);
        flow.liveVotes.reset(dst);
        localCompare=e.state.scc=e.state.uniformScc=false;
        e.state.knownScc=-1;
        return e.valid;
    }

    bool SelectedScc(const Emitter& e) const
    {
        return scope==Scope::Selected && localCompare && e.state.scc && e.state.uniformScc;
    }

    // Every nested partition stays inside the original selection's
    // parent EXEC. Only predicates unchanged since that split retain
    // agreement when returning from a child or entering its sibling.
    void RestoreParentVotes(const Emitter& e)
    {
        flow.uniform=e.pixelParentPredicates;
        for (UINT i=0;i<flow.uniform.size();++i)
            if (flow.uniform[i] && !e.IsPredicate(i)) flow.uniform.reset(i);
    }

    void FinishSelection(Emitter& e, bool opposite=false)
    {
        // A sibling can include quads skipped by a preceding CMPX.
        // Only definitions predating the entire interval reach it.
        quadEntry=incoming;
        selectedQuads=false;
        selectedCoverage=false;
        inlineNarrow=false;
        selectedCopies.reset();
        e.state.v&=incoming;
        e.state.uniform&=incoming;
        e.state.quadUniform&=incomingQuad & incoming;
        // A subsequent image store uses these facts for its typed view.
        // The opposite arm starts with the parent's facts, then meets
        // the first arm's results when both partitions return.
        if (opposite) {
            std::swap(e.state.packed,incomingPacked);
            std::swap(e.state.zero,incomingZero);
        } else {
            e.state.packed&=incomingPacked;
            e.state.zero&=incomingZero;
        }
        // A skipped EXECZ arm does not define a predicate for sibling
        // lanes, even when both paths had a mask in the same SGPR pair.
        for (UINT i=0;i<selectedPredicates.size();++i) if (selectedPredicates[i]) {
            saved[i]=Scope::Unknown;
            e.state.s[i]=compute_detail::rdna::Unknown;
            if (e.waveSize==64) e.state.s[i+1]=compute_detail::rdna::Unknown;
            e.state.quadPredicates.reset(i);
            flow.uniform.reset(i);
        }
        selectedPredicates.reset();
        RestoreParentVotes(e);
        if (!opposite && parents.empty()) e.pixelParentPredicates.reset();
        subset=UINT_MAX;
        subsetCopies.reset();
        selectedVote=false;
    }

    bool Resume(Emitter& e)
    {
        auto& parent=parents.back();
        if (outstanding.any() || Mask(e,parent.mask)!=Scope::Selected || !e.masked) return false;
        FinishSelection(e);
        saved[parent.mask]=Scope::Unknown;
        join=parent.join;
        bypass=std::move(parent.bypass);
        incoming=parent.incoming;
        quadEntry=parent.quadEntry;
        incomingQuad=parent.quad;
        incomingPacked=parent.packed;
        incomingZero=parent.zero;
        firstArm=parent.first;
        temporaryScalars=parent.scalars;
        selectedPredicates=parent.predicates;
        localCompare=parent.compare;
        selectedQuads=parent.wholeQuads;
        // The child can overwrite an old EXEC alias, even with another
        // predicate. FinishSelection retires those definitions and Begin
        // retires temporary scalar words before we test both halves here.
        selectedCopies=parent.copies & selectedPredicates;
        for (UINT i=0;i<106;++i)
            if (selectedCopies[i] && !e.IsPredicate(i)) selectedCopies.reset(i);
        parents.pop_back();
        return true;
    }

    // Inline CMPX can reuse one EXEC save many times before a later
    // loop consumes a separate copy. Recover only copies that survived
    // the entire predicated interval, including explicit predicate and
    // carry destinations. EXECZ children have their own snapshots.
    PixelFlow::Predicates RestoredCopies(const Emitter& e) const
    {
        auto copies=restCopies & selectedPredicates;
        if (!narrowedAt || !join || flow.Selected() || subset>=106 || narrowedAt>=e.pc) return {};
        copies.reset(subset);
        for (size_t pc=narrowedAt;copies.any() && pc<e.pc-1;) {
            UINT words[5]{};
            const auto count=(std::min)(e.pc-1-pc,std::size(words));
            std::memcpy(words,e.code.data()+pc*4,count*4);
            const auto n=compute_detail::InstructionLength({words,count},0);
            const UINT op=words[0];
            if (!n || n>count || ((op>>31) && op>>26!=0x35 && op>>16!=0xbf80 &&
                                   op>>16!=0xbf8c)) return {};
            compute_detail::ComputeSchedule::ScalarOperands({words,n},0,e.waveSize,
                [&](UINT dst,UINT width) {
                    for (UINT i=dst;i<dst+width && i<106;++i) copies.reset(e.waveSize==64 ? i&~1u : i);
                },[](UINT){});
            pc+=n;
        }
        return copies;
    }

    bool Move(Emitter& e, UINT op)
    {
        const UINT src=op&255, dst=(op>>16)&127;
        // An inherited arm may take a second copy of the current EXEC
        // beside the inherited save. It stays a local copy: it never
        // replaces localSave, outerSave or EXEC itself.
        const bool inheritedCopy=src==126 && dst!=126 && dst!=localSave &&
            !flow.arms.empty() && flow.arms.back().inheritedSave!=UINT_MAX &&
            localSave==flow.arms.back().inheritedSave && Mask(e,localSave)==scope &&
            scope!=Scope::Selected && !join && parents.empty() && CanSave(e,dst) &&
            dst<106 && (e.waveSize!=64 || !(dst&1)) && !e.state.pendingScalar[dst] &&
            (e.waveSize!=64 || !e.state.pendingScalar[dst+1]) &&
            (Mask(e,dst)==Scope::Unknown || Mask(e,dst)==scope) &&
            (flow.loops.empty() || e.pc<flow.loops.back().end);
        // A dead slot identity can be reused for a second copy even
        // when its stale saved scope has not been cleared yet.
        const bool deadCopy=dst<106 && CanSave(e,dst) && !selectedPredicates[dst] &&
            !liveParents[dst] && dst!=subset && dst!=armPartition && dst!=survivors &&
            dst!=expanded && dst!=savedSubset && dst!=outerSave &&
            std::none_of(parents.begin(),parents.end(),[&](const auto& p){return p.mask==dst;}) &&
            (dst!=savedParent || Mask(e,savedParent)!=beforeSelect);
        // A masked live loop may take a second EXEC copy beside the
        // arm's local save. It registers as a local copy only; the
        // canonical save keeps its identity for the latch checks.
        const bool loopCopy=MaskedLoop() && Live() && src==126 && dst!=126 && dst!=localSave &&
            !flow.arms.empty() && flow.arms.back().inheritedSave==UINT_MAX && !flow.arms.back().alternate &&
            Mask(e,localSave)==scope && liveParents[localSave] && !join && parents.empty() &&
            expanded==UINT_MAX && outerSave==UINT_MAX && CanSave(e,dst) &&
            (Mask(e,dst)==Scope::Unknown || deadCopy || (localCopies[dst] && Mask(e,dst)==scope));
        if (!flow.arms.empty() && flow.arms.back().inheritedSave!=UINT_MAX && !inheritedCopy) return false;
        if (dst==releasedSave) releasedSave=UINT_MAX;
        if (repeat && repeat->retired && e.pc-1==repeat->restoreAt) {
            if (dst!=126 || src>=106 || !repeat->copies[src] || !e.IsPredicate(src) ||
                !RepeatScope(e) || outstanding.any() || e.state.pendingScalar.any() ||
                e.pixelRepeat || join!=repeat->exit || parents.size()!=repeat->depth) return false;
            e.body+="active="+e.Mask(src)+";\n";
            // Only values available at every early exit and at trip
            // exhaustion are defined on the restored EXEC. A scalar
            // seen by a retired lane is not the final wave's scalar.
            e.state.Merge(*repeat->retired);
            e.state.uniform.reset();
            e.state.quadUniform.reset();
            for (UINT i=0;i<repeat->writes.size();++i) if (repeat->writes[i]) {
                e.state.s[i]=compute_detail::rdna::Unknown;
                e.state.wordWhen[i]=e.state.wholeMask[i]=0;
                const UINT pair=e.waveSize==64 ? i&~1u : i;
                if (pair>=saved.size()) continue;
                saved[pair]=Scope::Unknown;
                liveParents.reset(pair);
                selectedPredicates.reset(pair);
                flow.uniform.reset(pair);
                e.pixelParentPredicates.reset(pair);
                e.state.quadPredicates.reset(pair);
            }
            e.state.scc=e.state.uniformScc=false;
            e.state.knownScc=-1;
            e.state.conditional.reset();
            repeat.reset();
            return true;
        }
        if (SelectedLoop()) {
            const auto& loop=flow.loops.back();
            // A save may narrow the current selection, but the restore
            // must consume a child opened during this very iteration.
            const bool child=!join && parents.size()>loop.parentDepth;
            const bool inlineChild=join && src==armPartition && src==subset && narrowedAt &&
                                   Mask(e,src)==Scope::Selected;
            if (!flow.Selected() || scope!=Scope::Selected ||
                (src!=126 && (dst!=126 || (!child && !inlineChild)))) return false;
        } else if (MaskedLoop() && (Live() ? src!=126 || (localSave!=UINT_MAX && !inheritedCopy && !loopCopy) || !CanSave(e,dst) :
                             scope!=Scope::Selected || !LoopParent(e))) return false;
        if (dst==126 && src!=subset && !inlineParents.empty()) {
            const auto it=std::find_if(inlineParents.begin(),inlineParents.end(),
                [&](const auto& p){return p.mask==src;});
            if (it==inlineParents.end() || !e.IsPredicate(src) || !selectedPredicates[src] ||
                e.state.pendingScalar[src] || (e.waveSize==64 && e.state.pendingScalar[src+1])) return false;
            if (subset<106) saved[subset]=Scope::Unknown;
            subset=src;
            subsetCopies.reset();
            saved[src]=Scope::Selected;
            narrowedAt=it->split;
            restFirst=it->first;
            restIncoming=it->incoming;
            restPacked=it->packed;
            restZero=it->zero;
            restPartition=it->partition;
            restQuad=it->quad;
            restQuads=it->wholeQuads;
            inlineParents.erase(it,inlineParents.end());
        }
        const auto contents=Mask(e,src);
        if (dst==126 && !join && !parents.empty()) {
            if (src!=parents.back().mask || !Resume(e)) return false;
            armPartition=UINT_MAX;
            e.body+="active="+e.Mask(src)+";\n";
            return true;
        }
        // A branchless child may also be inside a live quad. Restore
        // only the EXEC copied at that split, preserving the outer save
        // for the subsequent complement and final coverage intersection.
        const bool inlineChild=inlineNarrow && LiveSelection() && CanNarrowInline();
        if (dst==126 && (CanNest(src==armPartition) || inlineChild) &&
            (src==subset || (src<106 && subsetCopies[src])) && narrowedAt &&
            contents==Scope::Selected && e.IsPredicate(src) &&
            !e.state.pendingScalar[src] &&
            (e.waveSize!=64 || !e.state.pendingScalar[src+1])) {
            armPartition=UINT_MAX;
            // With no EXECZ the scalar instructions ran unconditionally,
            // but newly written VGPRs belong only to the narrowed set.
            if (outstanding.any()) return false;
            e.state.v&=restIncoming;
            e.state.uniform&=restIncoming;
            e.state.quadUniform&=restQuad & restIncoming;
            selectedQuads=restQuads;
            if (inlineChild) inlineNarrow=false;
            e.state.packed&=restPacked;
            e.state.zero&=restZero;
            firstArm=restFirst;
            if (!parents.empty()) parents.back().partition=restPartition;
            selectedCoverage=false;
            e.body+="active="+e.Mask(src)+";\n";
            selectedCopies=RestoredCopies(e);
            if (src==subset) {
                subset=UINT_MAX;
                subsetCopies.reset();
            } else {
                subsetCopies.reset(src);
                selectedPredicates.reset(src);
            }
            saved[src]=Scope::Unknown;
            selectedVote=false;
            RestoreParentVotes(e);
            return true;
        }
        if (src==126 && (CanNest(true) || CanNarrowInline()) && CanSave(e,dst)) {
            if (join && subset<106 && dst!=subset && narrowedAt && narrowing &&
                Mask(e,subset)==Scope::Selected && !flow.Open() && !drain && !repeat &&
                survivors==UINT_MAX && outstanding.none() && inlineParents.size()<maxParents)
                inlineParents.push_back({subset,narrowedAt,restFirst,restIncoming,
                    restPacked,restZero,restPartition,restQuad,restQuads});
            if (!join) inlineNarrow=true;
            if (flow.Selected()) {
                // A repeated selected save aliases the canonical subset
                // instead of replacing it. The alias carries only this
                // registration; subset and the narrowing state stay put.
                if (flow.loops.empty() && subset<106 && Mask(e,subset)==Scope::Selected &&
                    selectedPredicates[subset] && e.IsPredicate(subset) &&
                    !e.state.pendingScalar[subset] &&
                    (e.waveSize!=64 || !e.state.pendingScalar[subset+1]) &&
                    (narrowedAt==0 || !narrowing) &&
                    (armSaveEnd==0 || armSaveEnd==flow.arms.back().end) &&
                    dst!=subset && dst!=armPartition && CanSave(e,dst) &&
                    Mask(e,dst)==Scope::Unknown &&
                    (dst!=savedParent || savedParent==subset || Mask(e,savedParent)!=beforeSelect)) {
                    saved[dst]=Scope::Selected;
                    selectedPredicates.set(dst);
                    subsetCopies.set(dst);
                    liveParents.reset(dst);
                    flow.uniform.reset(dst);
                    e.DefinePredicate(dst);
                    e.body+=e.Mask(dst)+"=active;\n";
                    if (selectedUniform.any()) uniformEnd=e.pc;
                    return true;
                }
                if (armSaveEnd || subset!=UINT_MAX) return false;
                armSaveEnd=flow.arms.back().end;
            }
            // Saving EXEC writes no VGPR and selects no new lane.
            if (selectedUniform.any()) uniformEnd=e.pc;
            // This narrowed mask is a local predicate, not a parent
            // that can widen EXEC. FinishSelection invalidates it.
            selectedPredicates.set(dst);
            liveParents.reset(dst);
            // Within an enclosing full-EXEC scalar loop these aliases
            // are valid only until this selection returns to its parent.
            selectedCopies.set(dst,!flow.Selected() && (flow.loops.empty() ||
                (join && !MaskedLoop() && flow.loops.back().scalar && join<flow.loops.back().end)));
            flow.uniform.reset(dst);
            e.DefinePredicate(dst);
            e.body+=e.Mask(dst)+"=active;\n";
            if (Mask(e,subset)==Scope::Selected) saved[subset]=Scope::Unknown;
            subsetCopies.reset();
            subset=dst;
            narrowedAt=0;
            saved[dst]=Scope::Selected;
            return true;
        }
        if (join || contents==Scope::Unknown || contents==Scope::Selected ||
            (dst!=126 && (dst>=106 || (e.waveSize==64 && (dst&1))))) return false;
        // A second MOV from the unchanged EXEC may feed an inner
        // waterfall. The first save remains the only legal arm restore.
        if (src==126 && flow.Open() && localSave!=UINT_MAX &&
            Mask(e,localSave)==scope && (!e.masked || Live()) && CanSave(e,dst) &&
            (flow.loops.empty() || inheritedCopy || loopCopy) &&
            (Mask(e,dst)==Scope::Unknown || deadCopy ||
             (inheritedCopy && Mask(e,dst)==scope) || (loopCopy && Mask(e,dst)==scope))) {
            e.DefinePredicate(dst);
            saved[dst]=scope;
            localCopies.set(dst);
            flow.uniform.reset(dst);
            liveParents.set(dst,Live());
            e.body+=e.Mask(dst)+"=active;\n";
            return true;
        }
        // An EXEC save within a uniform branch must be paired entirely
        // within that same arm. Neither the save nor a new mask identity
        // may flow through a sibling arm or across a loop latch.
        // Nested EXEC can return to a saved live parent only until a
        // discard changes coverage. A matching scope alone is not enough.
        const bool fresh=dst==126 && src<liveParents.size() && liveParents[src] &&
                         scope==Scope::Selected && beforeSelect==contents && !nullPath;
        // A previously restored mask may occupy the register again.
        // A local save overwrites the whole pair. CanSave excludes every
        // pending read and active restore, and Move retires the new copy
        // before the bypass merges with this arm.
        if (flow.Open() && ((survivors!=UINT_MAX && !Live() && !fresh) ||
            (dst==126 ? (src!=localSave || scope!=Scope::Selected) :
             (src!=126 || localSave!=UINT_MAX || !CanSave(e,dst))))) return false;
        const auto value=src==126 ? std::string("active") : e.Mask(src);
        if (dst==126) {
            flow.execVote=false;
            if (survivors!=UINT_MAX && ((src!=survivors && !fresh) || !emptyPath || testSurvivors))
                return false;
            if (scope==Scope::Selected) {
                if (beforeSelect!=contents || outstanding.any()) return false;
                if (!flow.Open() && survivors==UINT_MAX) releasedSave=src;
                FinishSelection(e);
                e.masked=contents==Scope::Surviving || contents==Scope::LiveQuad;
            }
            e.body+="active="+value+";\n";
            if (flow.Open()) {
                saved[src]=Scope::Unknown;
                e.state.s[src]=compute_detail::rdna::Unknown;
                if (e.waveSize==64) e.state.s[src+1]=compute_detail::rdna::Unknown;
                localSave=outerSave;
                outerSave=UINT_MAX;
            }
            scope=contents;
            if (scope==Scope::Covered) quadInputs=false;
        } else {
            // Re-saving the exact surviving EXEC into its own slot
            // preserves the kill identity. A whole quad or a selected
            // subset could respectively add or lose covered samples.
            const bool same=src==126 && CanReacquireCoverage();
            if ((dst==survivors && !same) || (survivors!=UINT_MAX && !Live()) ||
                e.state.pendingScalar[dst] || (e.waveSize==64 && e.state.pendingScalar[dst+1]))
                return false;
            e.DefinePredicate(dst);
            if (dst==survivors) retiredSurvivors=false;
            flow.uniform.reset(dst);
            saved[dst]=contents;
            liveParents.set(dst,src==126 && Live());
            if (flow.Open()) localSave=dst;
            e.body+=e.Mask(dst)+"="+value+";\n";
        }
        return true;
    }

    // Between a kill and the next full survivor mask, EXEC can be an
    // empty set or a strict subset. Vector arithmetic stays predicated.
    // Never let a temporary parent mask reach a store or an export.
    bool CoverageInstruction(Emitter& e, UINT op)
    {
        const bool wide=e.waveSize==64;
        if (scope==Scope::ParentCoverage || nullPath || flow.Open() || !parents.empty()) return false;
        if (scope==Scope::Empty && (op>>8)==(wide ? 0x8afe7eu : 0x8a7e7eu)) {
            const auto source=Mask(e,op&255);
            if ((source!=Scope::Covered && source!=Scope::Surviving) || !e.Instruction(op)) return false;
            scope=Scope::ParentCoverage;
            return true;
        }
        // A post-kill CMPX can run straight-line arithmetic without
        // EXECZ. A child save instead belongs to the kill path below.
        const bool inlineLive=scope==Scope::Selected && beforeSelect==Scope::Surviving &&
            savedSubset==UINT_MAX && emptyPath && !excluded && !testSurvivors && !discarded &&
            !join && localSave==UINT_MAX && !drain && (!(op>>31) || op>>26==0x35);
        if (scope==Scope::Empty || scope==Scope::SurvivingSubset || inlineLive) {
            // Plain arithmetic and moves do not touch scalar identities.
            // FinishSelection intersects these writes with the parent's
            // definitions when EXEC widens again.
            const UINT tag=op>>25;
            const UINT kind=op>>26==0x35 ? (op>>16)&1023 :
                tag==63 ? 0x180+((op>>9)&255) : 0x100+tag;
            return (kind==0x181 || kind==0x12b || (kind>=0x101 && kind<=0x127) ||
                    (inlineLive && kind>=0x1a0 && kind<=0x1bb)) &&
                e.Vector(op) && e.valid && e.masked && !e.exchange && !e.firstActive && !e.snapshots;
        }
        if (scope!=Scope::Selected || beforeSelect!=Scope::Surviving || excluded ||
            testSurvivors || !emptyPath || localSave!=UINT_MAX) return false;
        if ((op&0xff80ffffu)==(wide ? 0xbe80047eu : 0xbe80037eu)) {
            const UINT dst=(op>>16)&127;
            if (savedSubset!=UINT_MAX || dst>=106 || Mask(e,dst)!=Scope::Unknown ||
                e.state.pendingScalar[dst] || (wide && ((dst&1) || e.state.pendingScalar[dst+1])))
                return false;
            e.DefinePredicate(dst);
            e.body+=e.Mask(dst)+"=active;\n";
            flow.uniform.reset(dst);
            savedSubset=dst;
            saved[dst]=Scope::Selected;
            return true;
        }
        // CMPX removes lanes from the saved subset. No other predicate
        // is defined, so the saved outer and inner masks remain intact.
        return savedSubset!=UINT_MAX && (op>>25)==62 && (op&0x200000u) &&
            e.Vector(op) && e.valid && e.masked;
    }

    // Alternate has swapped the scalar and vector state. Its unvisited
    // path still runs the original helper lanes, including after a kill.
    bool ResumeAlternate(const Emitter& e)
    {
        if (flow.arms.empty() || !flow.arms.back().otherRestored) return true;
        auto& arm=flow.arms.back();
        if (survivors!=UINT_MAX) {
            if (!arm.alternate || scope!=Scope::Surviving || !Live() || retiredSurvivors ||
                Mask(e,survivors)!=Scope::Surviving || !arm.quadInputs) return false;
            arm.helperInputs=survivorInputs;
            survivorInputs.reset();
            scope=Scope::LiveQuad;
        } else scope=Scope::Quad;
        quadInputs=arm.quadInputs;
        return true;
    }

    bool UniformBranch(Emitter& e, UINT op)
    {
        if (outstanding.any()) return false;
        if (localSave!=UINT_MAX) {
            // The save dominates both edges. Guards inheriting this same
            // save may share an end. The owning arm itself must still
            // restore EXEC before its bypass reaches the join.
            const auto offset=static_cast<int16_t>(op);
            const auto target=e.pc+offset;
            if ((op>>16)==0xbf82) {
                // A formatted copy places this S_BRANCH exactly at
                // the innermost arm end, with the same inherited
                // save. Only then can Alternate close the arm here
                // without crossing a restore or a loop latch.
                if (e.masked || join || flow.arms.empty() || flow.Selected() ||
                    flow.arms.back().alternate ||
                    flow.arms.back().inheritedSave!=localSave ||
                    flow.arms.back().end!=e.pc || offset<=0 || target<=e.pc ||
                    target>=e.code.size()/4 || Mask(e,localSave)!=scope ||
                    e.state.pendingScalar[localSave] ||
                    (e.waveSize==64 && e.state.pendingScalar[localSave+1]) ||
                    (flow.arms.size()>1 && target>flow.arms[flow.arms.size()-2].end) ||
                    (!flow.loops.empty() && target>flow.loops.back().end) ||
                    (!parents.empty() && target>parents.back().join)) return false;
                return flow.Branch(e,op,false) && ResumeAlternate(e);
            }
            if (e.masked || join || op>>16==0xbf82 || offset<=0 || Mask(e,localSave)!=scope ||
                (!flow.arms.empty() && target==flow.arms.back().end &&
                 flow.arms.back().inheritedSave!=localSave) ||
                (!flow.loops.empty() && target>=flow.loops.back().end) ||
                !flow.Branch(e,op,false)) return false;
            flow.arms.back().inheritedSave=localSave;
            return true;
        }
        std::string ballot;
        if ((op&0xfffe8000u)==0xbf860000u && !flow.uniform[106]) {
            // WQM votes include helper corners. After the final coverage
            // intersection only surviving raster lanes may contribute.
            // Reject a VCC written against a different, wider EXEC.
            const bool quad=scope==Scope::Quad || scope==Scope::LiveQuad;
            if (join || !parents.empty() || (e.masked && !flow.execVote) ||
                !e.IsPredicate(106)) return false;
            if (quad ? !WholeQuads() :
                scope!=Scope::Surviving || !Live() || !e.masked || flow.Selected() ||
                !flow.loops.empty() || drain || testSurvivors || discarded || expanded!=UINT_MAX)
                return false;
            EmitBallot(e,quad,ballot);
        } else if ((op>>16)==0xbf84 || (op>>16)==0xbf85) {
            // A 64-bit mask ALU leaves SCC as a per-lane predicate. The
            // guest SCC is the nonzero test of the whole result, so a
            // ballot over the participating lanes (the same gates as
            // the VCC vote above) proves forward-edge agreement.
            if (!(op&0x8000) && flow.loops.empty() && e.state.scc && !e.state.uniformScc) {
                const bool quad=scope==Scope::Quad || scope==Scope::LiveQuad;
                if (join || !parents.empty() || (e.masked && !flow.execVote)) return false;
                if (quad ? !WholeQuads() :
                    scope!=Scope::Surviving || !Live() || !e.masked || flow.Selected() ||
                    !flow.loops.empty() || drain || testSurvivors || discarded || expanded!=UINT_MAX)
                    return false;
                EmitBallot(e,quad,ballot,"scc");
            }
        }
        if (!flow.Branch(e,op,Live(),ballot)) return false;
        return op>>16!=0xbf82 || ResumeAlternate(e);
    }

    bool Intersect(Emitter& e, UINT op)
    {
        selectedCopies.reset();
        flow.execVote=false;
        const UINT src=op&255, other=(op>>8)&255;
        const auto a=Mask(e,src), b=Mask(e,other);
        // Intersecting EXEC with a copy taken from the same live EXEC
        // inside this loop is an identity: intervening narrowing only
        // removed lanes, and every wider restore is gated elsewhere.
        if (MaskedLoop() && Live() && scope==Scope::LiveQuad && !join && parents.empty() &&
            expanded==UINT_MAX && survivors==UINT_MAX && !outstanding.any()) {
            const UINT peer=src==126 ? other : (other==126 ? src : UINT_MAX);
            if (peer<106 && (peer==localSave || localCopies[peer]) &&
                Mask(e,peer)==Scope::LiveQuad && liveParents[peer] && e.IsPredicate(peer) &&
                !e.state.pendingScalar[peer] && (e.waveSize!=64 || !e.state.pendingScalar[peer+1]))
                return e.Instruction(op);
        }
        if (flow.Open() && (survivors==UINT_MAX || scope==Scope::LiveQuad)) {
            // A bypass retaining helpers must never join a covered-only
            // edge. Both sides must intersect the same parent coverage.
            // After a kill only the current, unchanged survivor pair can
            // replace it, never a stale copy from a preceding exclusion.
            if (!flow.loops.empty() || flow.arms.size()!=1 || flow.Selected() ||
                localSave!=UINT_MAX || outstanding.any() || join || !parents.empty()) return false;
            if (survivors!=UINT_MAX) {
                if (!WholeQuads() || Mask(e,survivors)!=Scope::Surviving ||
                    !((src==126 && other==survivors) || (other==126 && src==survivors)))
                    return false;
            } else if (scope!=Scope::Quad ||
                       !((src==126 && b==Scope::Covered) || (other==126 && a==Scope::Covered)))
                return false;
            auto& arm=flow.arms.back();
            arm.restored=true;
            arm.quadInputs=quadInputs;
        }
        if (survivors!=UINT_MAX && (src==survivors || other==survivors) &&
            emptyPath && !testSurvivors && !nullPath && !join && expanded==UINT_MAX &&
            !flow.Open() && parents.empty() && !outstanding.any()) {
            const UINT peer=src==survivors ? other : src;
            const auto kind=Mask(e,peer);
            // S &= ~EXEC proves EXEC & S empty, independently of its
            // original predicate. Keep the actual instructions so that
            // a later complement still observes the correct EXEC.
            if (scope==Scope::Selected && excluded && peer==126 && savedSubset==UINT_MAX &&
                (beforeSelect==Scope::Covered || beforeSelect==Scope::Surviving)) {
                if (!e.Instruction(op)) return false;
                scope=Scope::Empty;
                return true;
            }
            if (scope==Scope::Selected && excluded && peer==savedSubset && kind==Scope::Selected) {
                if (!e.Instruction(op)) return false;
                saved[peer]=Scope::Unknown;
                savedSubset=UINT_MAX;
                scope=Scope::SurvivingSubset;
                return true;
            }
            if (scope==Scope::ParentCoverage || scope==Scope::SurvivingSubset || scope==Scope::Surviving) {
                // Every surviving lane belongs to any prior full
                // coverage or survivor mask, never to an arbitrary arm.
                if ((kind!=Scope::Covered && kind!=Scope::Surviving &&
                    !(peer==126 && scope==Scope::ParentCoverage)) || !e.Instruction(op)) return false;
                if (scope!=Scope::Surviving) FinishSelection(e);
                scope=Scope::Surviving;
                excluded=false;
                return true;
            }
        }
        if (join || a==Scope::Unknown || b==Scope::Unknown ||
            ((a==Scope::Selected || b==Scope::Selected) && expanded==UINT_MAX) ||
            !e.Instruction(op)) return false;
        if (expanded!=UINT_MAX) {
            // The selected lanes can be narrowed by WQM once more
            // before a second WQM restores the saved parent mask.
            if ((src==126 && other==expanded) || (other==126 && src==expanded)) {
                saved[expanded]=Scope::Unknown;
                expanded=UINT_MAX;
                return true;
            }
            if (localSave!=UINT_MAX) {
                if (src!=localSave && other!=localSave) return false;
                saved[localSave]=Scope::Unknown;
                saved[expanded]=Scope::Unknown;
                localSave=UINT_MAX;
            }
            // Only the fresh WQM result, intersected with the saved
            // whole-quad scope, may resume helper execution.
            if (!((src==expanded && b==beforeSelect) || (other==expanded && a==beforeSelect)) ||
                src==other) return false;
            expanded=UINT_MAX;
            FinishSelection(e);
            scope=Scope::LiveQuad;
            return true;
        }
        if (survivors!=UINT_MAX) {
            if (scope==Scope::LiveQuad || nullPath) {
                if (!((src==126 && other==survivors) || (other==126 && src==survivors))) return false;
                // Narrowing EXEC does not erase VGPRs on the other
                // three corners. A later implicit sample can still use
                // those coordinates for its quad gradients. Definitions
                // made only after narrowing cannot establish this fact.
                survivorInputs.reset();
                if (quadInputs && !nullPath) {
                    survivorInputs=e.state.v & ~outstanding;
                    for (UINT i=0;i<survivorInputs.size();++i)
                        if (e.state.PendingVector(i)) survivorInputs.reset(i);
                }
                scope=Scope::Surviving;
                return true;
            }
            if (!emptyPath || nullPath || testSurvivors || (src!=survivors && other!=survivors) ||
                scope!=Scope::Selected) return false;
            if (localSave!=UINT_MAX) {
                if ((src!=localSave && other!=localSave) ||
                    (beforeSelect!=Scope::Covered && beforeSelect!=Scope::Surviving)) return false;
                saved[localSave]=Scope::Unknown;
                localSave=UINT_MAX;
            }
            // The remaining lanes did not run the CMPX-selected arm.
            FinishSelection(e);
            if (beforeSelect!=Scope::Surviving) survivorInputs.reset();
            scope=Scope::Surviving;
            return true;
        }
        const auto restored=(a==Scope::Covered || b==Scope::Covered) ? Scope::Covered : Scope::Quad;
        if (scope==Scope::Selected) {
            if (beforeSelect!=restored || outstanding.any()) return false;
            FinishSelection(e);
        }
        scope=restored;
        if (scope==Scope::Covered) quadInputs=false;
        e.masked=false;
        return e.valid;
    }

    bool Expand(Emitter& e)
    {
        flow.execVote=false;
        // Every quad reaching this unguarded site contains at least one
        // covered lane. Pixel-shader QuadRead* includes its helper lanes.
        if (join || scope==Scope::Selected || survivors!=UINT_MAX) return false;
        // Rasterizer-provided SV_Position and SV_IsFrontFace are also
        // defined for helpers. A guest VGPR write before WQM, including
        // an overwrite of one of these inputs, is covered lanes only.
        if (scope==Scope::Covered) {
            quadInputs=!coveredWrites;
            // Before WQM host helpers also execute straight-line code.
            // A saved coverage mask must distinguish them when a later
            // ALU operation uses that mask as data inside a full quad.
            for (UINT i=0;i<106;++i) if (flow.maskInputs[i] && Mask(e,i)==Scope::Covered) {
                profile=(std::max)(profile,PixelProfile::Helpers);
                e.body+=e.Mask(i)+"="+e.Mask(i)+"&&!IsHelperLane();\n";
                flow.uniform.reset(i);
            }
        }
        scope=Scope::Quad;
        // S_WQM also replaces SCC with a nonzero test. An entering
        // covered quad is nonempty, regardless of any prior comparison.
        e.state.scc=e.state.uniformScc=true;
        e.state.knownScc=1;
        e.body+="active=true;scc=true;\n";
        return true;
    }

    bool ExpandSurvivors(Emitter& e, UINT op)
    {
        const UINT dst=(op>>16)&127;
        if (expanded!=UINT_MAX || dst==localSave || testSurvivors || !emptyPath || nullPath ||
            scope!=Scope::Selected || (beforeSelect!=Scope::Quad && beforeSelect!=Scope::LiveQuad) ||
            (op&255)!=survivors || dst==survivors || dst>=106 || e.state.pendingScalar[dst] ||
            (e.waveSize==64 && ((dst&1) || e.state.pendingScalar[dst+1]))) return false;
        if (!quadInputs) {
            // Pre-WQM writes need not define helper VGPRs for mask-only
            // execution. Require the expanded set to be intersected with
            // the saved quad and immediately narrowed to survivors, with
            // no helper VGPR consumer or alternate entry between them.
            // Intersect still lowers both instructions and keeps the
            // whole-quad coordinate proof unavailable after narrowing.
            UINT expand=0,narrow=0;
            const UINT andExec=e.waveSize==64 ? 0x87feu : 0x877eu;
            if (join || flow.Open() || !parents.empty() || e.pc+1>=emptyPath ||
                flow.latches.contains(e.pc) || flow.latches.contains(e.pc+1) ||
                !compute_detail::ReadPod(e.code,e.pc*4,expand) ||
                !compute_detail::ReadPod(e.code,(e.pc+1)*4,narrow) ||
                expand>>16!=andExec || narrow>>16!=andExec) return false;
            const UINT a=expand&255,b=(expand>>8)&255;
            const UINT parent=a==dst ? b : b==dst ? a : UINT_MAX;
            if (parent==dst || Mask(e,parent)!=beforeSelect ||
                ((narrow&65535)!=((survivors<<8)|126u) &&
                 (narrow&65535)!=((126u<<8)|survivors))) return false;
        }
        // As in LARP quad_live, ask both axes before a host discard.
        // Helpers can contribute derivatives but never keep a quad alive.
        const auto live=e.Mask(survivors);
        profile=(std::max)(profile,PixelProfile::Helpers);
        e.body+="{"+live+"="+live+"&&!IsHelperLane();uint own=uint("+live+");"
                "uint xy=own|QuadReadAcrossX(own);"+e.Mask(dst)+"=(xy|QuadReadAcrossY(xy))!=0u;}\n";
        e.DefinePredicate(dst);
        flow.uniform.reset(dst);
        saved[dst]=Scope::LiveQuad;
        expanded=dst;
        return true;
    }

    // Scalar address arithmetic and loads may be scheduled between
    // ANDN2 and EXECZ. Keep those instructions on the common path.
    // The first matching restore closes the sibling, even across an
    // inner selection using a different saved register. Never interpret
    // a literal or the payload of a multiword instruction as a restore.
    bool SiblingEnd(const Emitter& e,UINT src,size_t start,size_t stop,size_t& end) const
    {
        const auto restore=(e.waveSize==64 ? 0xbefe0400u : 0xbefe0300u)|src;
        end=stop;
        for (size_t pc=start;pc<stop;) {
            UINT pair[2]{};
            const auto words=(std::min)(size_t(2),stop-pc);
            std::memcpy(pair,e.code.data()+pc*4,words*4);
            const UINT op=pair[0];
            if (op==restore) {
                end=pc;
                return true;
            }
            const UINT head=op>>16;
            if (head==0xbf88) {
                const auto distance=static_cast<int16_t>(op);
                if (distance<=0 || pc+1+distance>stop) return false;
                const size_t target=pc+1+distance;
                if (target==stop) return true;
                UINT word=0;
                if (!compute_detail::ReadPod(e.code,target*4,word)) return false;
                if (word==restore) {
                    end=target;
                    return true;
                }
                // An immediate bypass belongs to this sibling and must
                // have an exact destination. A later nested branch is
                // checked independently by BranchEmpty when reached.
                if (pc==start) return false;
            }
            if (head==0xbf81 || head==0xbf82 || (head>=0xbf84 && head<=0xbf87) ||
                head==0xbf89 || op>>26==0x3e) break;
            const auto n=compute_detail::InstructionLength({pair,words},0);
            if (!n || n>stop-pc) return false;
            pc+=n;
        }
        return true;
    }

    // An ordinary selection inside a live quad has not discarded
    // another lane. Its vector writes stay predicated until the
    // matching restore; a helper is still not allowed to store.
    bool LiveSelection() const
    {
        // A uniform scalar arm can also own a live partition. Its
        // fresh EXEC save must be restored inside that same arm. Move
        // checks the register identity and Begin rejects an escaping save.
        const bool local=localSave<106 && liveParents[localSave] &&
                         flow.loops.empty() && !flow.Selected();
        return scope==Scope::Selected && beforeSelect==Scope::LiveQuad && quadInputs && emptyPath &&
               !excluded && !testSurvivors && !nullPath && !discarded && (!flow.Open() || local) &&
               expanded==UINT_MAX && savedSubset==UINT_MAX;
    }

    bool Complement(Emitter& e, UINT op)
    {
        selectedQuads=false;
        selectedCoverage=false;
        selectedCopies.reset();
        // ANDN2 EXEC, saved, EXEC begins the opposite arm. Both direct
        // fallthrough and EXECZ must restore the exact saved parent.
        const UINT src=op&255;
        if (CanNest(src==armPartition) && src==subset && narrowedAt && Mask(e,src)==Scope::Selected &&
            !outstanding.any()) {
            UINT next=0;
            size_t end=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,next) || !SiblingEnd(e,src,e.pc,join,end)) return false;
            // SiblingEnd proves an immediate EXECZ reaches this very
            // partition's restore. It must not bypass into a shared
            // parent restore or cross the enclosing scalar join.
            if (src==armPartition && ((end==join && (parents.empty() || next>>16==0xbf88)) ||
                end>=flow.arms.back().end)) return false;
            if (end<join) {
                // Preserve the parent while proving the two arms'
                // VGPR intersection. Only the sibling can be bypassed.
                if (parents.size()>=maxParents || !e.Instruction(op)) return false;
                if (!parents.empty()) parents.back().partition=restPartition;
                parents.push_back({src,join,std::move(bypass),incoming,incomingPacked,incomingZero,
                                   restFirst,temporaryScalars,selectedPredicates,localCompare});
                parents.back().copies=RestoredCopies(e);
                parents.back().wholeQuads=restQuads;
                parents.back().quad=incomingQuad;
                parents.back().quadEntry=quadEntry;
                firstArm=e.state.v;
                incoming=restIncoming;
                quadEntry=incoming;
                incomingQuad=restQuad;
                incomingPacked=e.state.packed;
                incomingZero=e.state.zero;
                e.state.v&=incoming;
                e.state.uniform&=incoming;
                // A newly flat value in the first arm proves nothing
                // about the old value retained on the opposite arm.
                e.state.quadUniform&=incomingQuad & incoming;
                e.state.packed=restPacked;
                e.state.zero=restZero;
                temporaryScalars.reset();
                selectedPredicates.reset();
                localCompare=false;
                selectedVote=false;
                RestoreParentVotes(e);
                subset=UINT_MAX;
                subsetCopies.reset();
                join=end;
                if (next>>16==0xbf88) ++e.pc;
                bypass=std::make_unique<PixelFlow::State>(e.state);
                return true;
            }
            // Each saved remainder is split into disjoint EXEC and
            // saved & ~EXEC. With no earlier opposite partition there
            // is no definition to promote beyond the enclosing EXECZ.
            if (!e.Instruction(op)) return false;
            firstArm=restFirst&e.state.v;
            incomingPacked&=e.state.packed;
            incomingZero&=e.state.zero;
            e.state.v&=restIncoming;
            e.state.uniform&=restIncoming;
            e.state.quadUniform&=restQuad & restIncoming;
            e.state.packed=restPacked;
            e.state.zero=restZero;
            saved[src]=Scope::Unknown;
            subset=UINT_MAX;
            subsetCopies.reset();
            RestoreParentVotes(e);
            selectedVote=false;
            return true;
        }
        if (!parents.empty() && !join) {
            auto& parent=parents.back();
            if (src!=parent.mask || Mask(e,src)!=Scope::Selected || outstanding.any() ||
                !e.Instruction(op)) return false;
            // An opposite arm can restore this exact saved subset or
            // end at the enclosing restore shared by both partitions.
            FinishSelection(e,true);
            UINT next=0;
            if (!compute_detail::ReadPod(e.code,e.pc*4,next) ||
                !SiblingEnd(e,src,e.pc,parent.join,join)) return false;
            if (next>>16==0xbf88) ++e.pc;
            parent.sharedRestore=join==parent.join;
            bypass=std::make_unique<PixelFlow::State>(e.state);
            return true;
        }
        // After a kill, a branchless CMPX may select one side of the
        // surviving coverage. The opposite arm is the complement of
        // that EXEC within the recorded survivor mask, with no helpers
        // to preserve and no enclosing join to close.
        const bool survivorArm=beforeSelect==Scope::Surviving && survivors!=UINT_MAX &&
            src==survivors && liveParents[src] && Mask(e,src)==Scope::Surviving &&
            emptyPath && !excluded && !testSurvivors && !nullPath && !discarded &&
            !drain && !repeat && !inlineRestore && !retiredSurvivors &&
            !flow.Open() && expanded==UINT_MAX && savedSubset==UINT_MAX &&
            localSave==UINT_MAX && !inlineNarrow &&
            (subset==UINT_MAX || subset==src) &&
            !e.state.pendingScalar[src] &&
            (e.waveSize==32 || !e.state.pendingScalar[src+1]);
        if (scope!=Scope::Selected || join || (flow.Open() && src!=localSave) ||
            (survivors!=UINT_MAX && !survivorArm &&
             (!LiveSelection() || src>=106 || !liveParents[src])) ||
            outstanding.any() || Mask(e,src)!=beforeSelect || !e.Instruction(op)) return false;
        firstArm=e.state.v;
        FinishSelection(e,true);
        const UINT expected=(e.waveSize==64 ? 0xbefe0400u : 0xbefe0300u)|src;
        UINT next=0;
        if (!compute_detail::ReadPod(e.code,e.pc*4,next)) return false;
        if (next>>16!=0xbf88) {
            inlineRestore=expected;
            return true;
        }
        ++e.pc;
        UINT restore=0;
        if (!BranchEmpty(e,next) || !compute_detail::ReadPod(e.code,join*4,restore) || restore!=expected)
            return false;
        // ANDN2 selects precisely the untouched lanes. Only the local
        // arithmetic interval may use their entry values. The EXECZ
        // bypass and the restored parent retain the merged facts.
        selectedUniform=oppositeUniform & e.state.v;
        oppositeUniform.reset();
        uniformEnd=e.pc;
        return true;
    }

    // A shrinking EXEC loop is not a kill. Each lane leaves when its
    // own bit is cleared and retains its last VGPRs until reconvergence.
    // Scalar temporaries, in contrast, belong to the last guest trip
    // and cannot be published as individual lane results.
    struct Drain {
        size_t edge, outerJoin;
        size_t armEnd=0;
        UINT remaining, restore, parent;
        bool laneCounter=false;
        std::bitset<108> writes, induction;
        std::bitset<256> vectorWrites;
        PixelFlow::State entry;
    };
    std::unique_ptr<Drain> drain;
    size_t savedAt=SIZE_MAX;
    UINT savedParent=UINT_MAX;

    bool DrainBody(Emitter& e, Drain& loop)
    {
        using namespace compute_detail::rdna;
        const bool wide=e.waveSize==64;
        // Prove progress by evaluating the exit predicate on the trip
        // where an unconditional unit counter reaches UINT_MAX. Even an
        // unknown unsigned bound must fail a strict greater-than there.
        // Predicated moves keep facts common to both incoming lanes.
        std::bitset<256> zero, limit;
        std::bitset<108> zeroWord, clearMask, setMask;
        bool falseScc=false, trueScc=false, terminal=false;
        UINT inner=UINT_MAX;
        size_t restoreAt=0;
        for (size_t pc=e.pc;pc<loop.edge-1;) {
            UINT words[2]{};
            const auto count=(std::min)(size_t(2),loop.edge-1-pc);
            std::memcpy(words,e.code.data()+pc*4,count*4);
            const auto n=compute_detail::InstructionLength({words,count},0);
            if (!n || n>loop.edge-1-pc) return false;
            pc+=n;
            const UINT op=words[0], head=op>>16, tag=op>>23;
            const UINT a=op&255, b=(op>>8)&255;
            UINT dst=head&127, width=1;
            bool isZero=false, clear=false, set=false, increment=false, save=false;
            if (head==0xbf80 || head==0xbf8c || op>>8==0xbefd03) continue;
            if (head>=0xbf00 && head<=0xbf0b) {
                falseScc=head==0xbf08 && b<106 && loop.induction[b];
                // On the final possible trip UINT_MAX is at least as
                // large as any unsigned operand. Strict LT lacks that
                // guarantee when the other operand is also UINT_MAX.
                trueScc=(head==0xbf0b && b<106 && loop.induction[b]) ||
                        (head==0xbf09 && a<106 && loop.induction[a]);
                continue;
            }
            if (op>>8==(wide ? 0xbefe04u : 0xbefe03u)) {
                if (inner==UINT_MAX || a!=inner || (restoreAt && restoreAt!=pc-1)) return false;
                inner=UINT_MAX;
                restoreAt=0;
                falseScc=trueScc=false;
                zeroWord.reset();
                clearMask.reset();
                setMask.reset();
                continue;
            }
            if (head==0xbf88) {
                if (inner==UINT_MAX || restoreAt || (op&0x8000)) return false;
                restoreAt=pc+(op&65535);
                continue;
            }
            if (op>>26==0x3d) {
                const UINT kind=(op>>18)&255;
                if (kind==2 || kind==3) {
                    // A fixed descriptor table can be reloaded each trip.
                    // ScalarLoad still verifies the full binding and wait
                    // lifetime. Never propagate the temporary to the exit.
                    const UINT base=(op&63)*2;
                    if (base>=105 || e.state.s[base]>Table || words[1]>>25!=125) return false;
                    width=1u<<kind;
                } else {
                    if (kind<8 || kind>12) return false;
                    width=1u<<(kind-8);
                }
                dst=(op>>6)&127;
                if (dst+width>106) return false;
            } else if (op>>25==62 || op>>26==0x35) {
                // An older VM read may still be in flight across the
                // loop. Carry it to the exit, never overwrite its result.
                if (head==0xd54b || head==0xd501) {
                    if (e.state.PendingVector(a)) return false;
                    zero.reset(a);
                    limit.reset(a);
                    continue;
                }
                // CMPX changes EXEC without a saved parent.
                const UINT kind=op>>25==62 ? (op>>17)&255 : head&1023;
                if (kind>=256 || (kind&16) || (op>>25==62 &&
                    ((op&511)==249 || (op&511)==250))) return false;
                dst=op>>25==62 ? 106 : a;
                width=1+UINT(wide);
                if (op>>25==62) {
                    const UINT v=(op>>9)&255;
                    UINT bits=0;
                    if (native_shader::InlineBits(op&511,bits)) {
                        clear=kind==0xc2 && bits!=0 && zero[v];
                        set=kind==0xc3 && limit[v];
                    }
                } else if (kind==0xc2 && !(op&0xff00) && !(words[1]>>18)) {
                    // VOP3 EQ_U32 can write an arbitrary predicate,
                    // including the pair consumed by XOR and SAVEEXEC.
                    // Require an unmodified comparison with a nonzero
                    // inline word, in either operand order.
                    const UINT x=words[1]&511, y=(words[1]>>9)&511;
                    UINT bits=0;
                    clear=(x>=256 && zero[x-256] && native_shader::InlineBits(y,bits) && bits) ||
                          (y>=256 && zero[y-256] && native_shader::InlineBits(x,bits) && bits);
                }
            } else if (((op&0xfe01fe00)==0x7e000200 || op>>25==27 ||
                        op>>25==3 || op>>25==7) && (op&511)!=250 && (op&511)!=249) {
                const UINT v=(op>>17)&255, src=op&511;
                if (e.state.PendingVector(v)) return false;
                const bool move=(op&0xfe01fe00)==0x7e000200;
                zero.set(v,move && (src==128 || (src<106 && zeroWord[src])) &&
                         (inner==UINT_MAX || zero[v]));
                limit.set(v,move && src<106 && loop.induction[src] &&
                          (inner==UINT_MAX || limit[v]));
                continue;
            } else if (tag==0x102 && a==dst && b==129 && dst<106 &&
                       !loop.writes[dst] && inner==UINT_MAX) {
                increment=true;
            } else if (tag==0x102 || tag==0x103 || tag==0x11e || tag==0x10a || tag==0x16f ||
                      (wide && tag==0x10b) ||
                      (op&0xff80ff00u)==0xbe800300u) {
                // ADDK can update an address temporary. Treat it as
                // an SCC clobber and reject writes to the induction word.
                isZero=tag==0x10a && falseScc && b==128;
                // Only a full-width CSELECT can contribute EXEC to
                // the exit predicate. A DWORD result on Wave64 may
                // still be numeric zero, never the entire lane mask.
                if (tag==0x10b) width=2;
                set=tag==(wide ? 0x10bu : 0x10au) && inner==UINT_MAX &&
                    ((trueScc && a==126) || (falseScc && b==126));
            } else if ((op&0xff80ff00u)==(wide ? 0xbe802400u : 0xbe803c00u)) {
                if (inner!=UINT_MAX || dst>=106) return false;
                size_t next=pc;
                UINT gap=0;
                while (next<loop.edge-1 && compute_detail::ReadPod(e.code,next*4,gap) &&
                       gap>>16==0xbf80) ++next;
                terminal=next==loop.edge-1;
                if (terminal && (dst!=loop.parent || a>=108 || !setMask[a])) return false;
                save=true;
                width=1+UINT(wide);
            } else if (tag==(wide ? 0x10fu : 0x10eu) || tag==(wide ? 0x111u : 0x110u) ||
                       tag==(wide ? 0x113u : 0x112u)) {
                width=1+UINT(wide);
                set=tag==(wide ? 0x113u : 0x112u) && b==193 && a<108 && clearMask[a];
                if (tag==(wide ? 0x111u : 0x110u))
                    set=(a<108 && setMask[a]) || (b<108 && setMask[b]);
            } else return false;
            if (dst>106 || dst+width>108 || (wide && width==2 && (dst&1))) return false;
            for (UINT i=dst;i<dst+width;++i) {
                const UINT pair=wide ? i&~1u : i;
                if (pair==inner || loop.induction[i]) return false;
                loop.writes.set(i);
                zeroWord.reset(i);
                clearMask.reset(pair);
                setMask.reset(pair);
            }
            if (save) inner=dst;
            if (increment) loop.induction.set(dst);
            falseScc=trueScc=false;
            zeroWord.set(dst,isZero);
            clearMask.set(dst,clear);
            setMask.set(dst,set);
        }
        if (!terminal || inner!=loop.parent || restoreAt || loop.induction.count()!=1) return false;
        for (UINT i=0;i<108;++i) if (loop.writes[i]) {
            const UINT pair=wide ? i&~1u : i;
            if (pair==loop.remaining || pair==loop.restore || pair==survivors) return false;
            if (loop.induction[i]) {
                const int tag=e.state.s[i];
                if (tag!=Data && tag!=Zero && tag!=Immediate) return false;
                e.state.s[i]=Data;
            } else e.state.s[i]=Unknown;
            e.state.wordWhen[i]=e.state.wholeMask[i]=0;
            saved[pair]=Scope::Unknown;
            liveParents.reset(pair);
        }
        return true;
    }

    // A lane counter exits by equality or by a signed GE comparison.
    // Exactly one operand advances modulo 2^32. Signed GE must advance
    // the left operand, which eventually reaches INT_MAX.
    // Forward votes can guard independent arithmetic and explicit reads,
    // but not the increment, EXEC save or exit compare. SelectedBranch
    // checks the vote and the regular decoder still verifies each access.
    bool CountedBody(Emitter& e, Drain& loop)
    {
        const UINT left=narrowing&255, right=(narrowing>>9)&255;
        if (left==right) return false;
        const bool signedGe=((narrowing>>17)&255)==0x96;
        bool advanced=false, compared=false, narrowed=false, opposite=false;
        UINT execSave=UINT_MAX, carry=UINT_MAX;
        std::bitset<256> written;
        size_t bypassEnd=0, restoreAt=0;
        const bool wide=e.waveSize==64;
        const auto scalarWrite=[&](UINT dst,bool predicate) {
            const UINT pair=wide ? dst&~1u : dst;
            if (dst>106 || (dst==106 && !predicate) || (wide && predicate && (dst&1)) ||
                pair==loop.remaining || pair==execSave || pair==localSave || pair==outerSave)
                return false;
            for (const auto& frame:parents) if (pair==frame.mask) return false;
            loop.writes.set(dst);
            if (wide && predicate) loop.writes.set(dst+1);
            return true;
        };
        for (size_t pc=e.pc;pc<loop.edge-1;) {
            UINT words[5]{};
            const auto count=(std::min)(std::size(words),loop.edge-1-pc);
            std::memcpy(words,e.code.data()+pc*4,count*4);
            const auto n=compute_detail::InstructionLength({words,count},0);
            if (!n || n>loop.edge-1-pc) return false;
            pc+=n;
            const UINT op=words[0], tag=op>>25, src=op&511;
            if (op>>16==0xbf80) continue;
            if (compared) return false;
            const bool unconditional=pc-n>=bypassEnd && !narrowed;
            if (op==narrowing) {
                if (!advanced || execSave!=loop.parent || !unconditional) return false;
                compared=true;
                continue;
            }
            if (op>>16==0xbf8c || op==0x7e000000) continue;
            // A branchless CMPX (with optional complement) or an
            // EXECZ-guarded child can perform independent lane work.
            // Its restore must precede the next unconditional update.
            if (op>>8==(wide ? 0xbefe04u : 0xbefe03u)) {
                if (!narrowed || (op&255)!=execSave || (restoreAt && restoreAt!=pc-n)) return false;
                narrowed=opposite=false;
                execSave=UINT_MAX;
                restoreAt=0;
                continue;
            }
            if (op>>8==(wide ? 0x8afe7eu : 0x8a7e7eu)) {
                if (!narrowed || opposite || restoreAt || (op&255)!=execSave) return false;
                opposite=true;
                continue;
            }
            if (op>>16==0xbf88) {
                const auto delta=static_cast<int16_t>(op);
                if (!narrowed || restoreAt || delta<=0 || pc+delta>=loop.edge-1) return false;
                restoreAt=pc+delta;
                continue;
            }
            if (tag==62 || (op>>26==0x35 && ((op>>16)&1023)<256)) {
                const UINT kind=tag==62 ? (op>>17)&255 : (op>>16)&1023;
                if (tag==62 && (src==249 || src==250 || src==233 || src==234)) return false;
                if (kind&16) {
                    if (execSave==UINT_MAX || !unconditional) return false;
                    narrowed=true;
                } else if (!scalarWrite(tag==62 ? 106 : op&255,true)) return false;
                continue;
            }
            if ((op>>17)==(0xbf86u>>1)) {
                const auto delta=static_cast<int16_t>(op);
                if (narrowed || delta<=0 || pc+delta>=loop.edge-1) return false;
                bypassEnd=(std::max)(bypassEnd,pc+static_cast<size_t>(delta));
                continue;
            }
            // ANDN2 is a subset of the selection only with EXEC on
            // the left. Neither form modifies a carried lane counter.
            if ((op>>16==(wide ? 0x87eau : 0x876au) &&
                 ((op&255)==126 || ((op>>8)&255)==126)) ||
                (op>>16==(wide ? 0x8aeau : 0x8a6au) && (op&255)==126)) {
                loop.writes.set(106);
                if (wide) loop.writes.set(107);
                continue;
            }
            const bool save=(op&0xff80ffffu)==(wide ? 0xbe80047eu : 0xbe80037eu);
            if (save || op>>23==0x160 || (op&0xff80ff00u)==0xbe800300u ||
                (op&0xff80ff00u)==0xbe800b00u) {
                const UINT dst=(op>>16)&127;
                if (dst>=106 || !scalarWrite(dst,save)) return false;
                if (save) {
                    if (!unconditional || execSave!=UINT_MAX) return false;
                    execSave=dst;
                }
                continue;
            }
            UINT dst=(op>>17)&255, width=1;
            if ((op&0xffffc000u)==0xe0300000u) dst=(words[1]>>8)&255;
            else if ((op&~0xf3eu)==0xf0900000u || (op&~0xf3eu)==0xf09c0000u) {
                dst=(words[1]>>8)&255;
                width=std::popcount((op>>8)&15u);
            } else if (op>>16==0xd54b || op>>16==0xd501 || (op>>16>=0xd503 && op>>16<=0xd505) ||
                       op>>16==0xd507 || op>>16==0xd508) dst=op&255;
            else if (tag==63) {
                const auto savedPc=e.pc;
                e.pc=pc-n+1;
                const auto any=[](UINT){return true;};
                const bool single=GraphicsWaveFlow::UniformAlu(e,op,any,any);
                e.pc=savedPc;
                if (!single) return false;
            } else if ((tag!=1 && tag!=3 && tag!=4 && tag!=5 && tag!=7 && tag!=8 &&
                        tag!=31 && tag!=37 && tag!=43) ||
                       src==249 || src==250 || src==233 || src==234) return false;
            if (dst+width>256) return false;
            const auto writes=[&](UINT v){return v>=dst && v<dst+width;};
            const bool step=unconditional && tag==37 && src==129;
            if (writes(left) || writes(right)) {
                if (!unconditional || advanced || carry!=UINT_MAX || (signedGe && dst!=left)) return false;
                // An out-of-place add at the tail feeds a MOV at the
                // next header. Require the incoming word unchanged up to
                // that MOV and the new word unchanged after the add.
                if (signedGe && (op&0xfe01fe00u)==0x7e000200u && src>=256 &&
                    src-256!=left && src-256!=right && !written[src-256]) carry=src-256;
                else if (step && ((op>>9)&255)==dst) advanced=true;
                else return false;
            } else if (writes(carry)) {
                if (advanced) return false;
                if (step && ((op>>9)&255)==left) advanced=true;
            }
            for (UINT i=dst;i<dst+width;++i) written.set(i);
        }
        if (!compared) return false;
        // No scalar value carried from the prologue can justify a
        // descriptor read on a later trip after its slot was recycled.
        flow.uniform.reset(loop.remaining);
        for (UINT i=0;i<108;++i) if (loop.writes[i]) {
            const UINT pair=e.waveSize==64 ? i&~1u : i;
            e.state.s[i]=compute_detail::rdna::Unknown;
            e.state.wordWhen[i]=e.state.wholeMask[i]=0;
            saved[pair]=Scope::Unknown;
            flow.uniform.reset(pair);
        }
        loop.vectorWrites=written;
        return true;
    }

    bool DrainExec(Emitter& e, UINT op)
    {
        const bool wide=e.waveSize==64, selected=join!=0;
        const UINT mask=op&255;
        const bool counted=selected && !parents.empty();
        // After peeling, the first ANDN2 and the latch can both be
        // inside one scalar arm. Its bypass never enters the loop.
        // Either of the two unmodified EXEC copies can be scheduled
        // first. Require the other role to use an independent local
        // copy of that same scope when the restore is decoded below.
        const bool arm=!selected && !flow.arms.empty() && flow.loops.empty() && !flow.Selected() &&
            localSave==savedParent && (beforeSelect==Scope::Quad || beforeSelect==Scope::LiveQuad) &&
            (drain ? drain->armEnd==flow.arms.back().end && outerSave==UINT_MAX :
                     outerSave<106 && mask<106 && (outerSave==mask || localCopies[mask]));
        // A counted child may run within the same outer scalar trip
        // as its parent EXECZ. Check the whole chain at entry and latch.
        const bool enclosed=counted && flow.Open() && !flow.Selected() &&
            !flow.loops.empty() && !MaskedLoop() && !repeat && outerSave==UINT_MAX &&
            PixelCollectiveRegion(e,*this,beforeSelect==Scope::Quad,true);
        // A prior Exclude may have established survivors on the empty
        // edge. The selected drain may still proceed when that mask is
        // intact, untouched by any active drain, and the narrowing
        // parent copy is the selected subset itself.
        const bool survivorDrain=selected && survivors<106 && emptyPath && !retiredSurvivors &&
            (beforeSelect==Scope::LiveQuad || beforeSelect==Scope::Surviving) &&
            Mask(e,survivors)==Scope::Surviving && subset<106 &&
            Mask(e,subset)==Scope::Selected && selectedPredicates[subset] &&
            !(drain && (drain->writes[survivors] || (wide && drain->writes[survivors+1])));
        if ((selected && (!bypass || !CanNest() ||
            (survivors!=UINT_MAX && !survivorDrain) || firstArm.any())) ||
            (flow.Open() && !arm && !enclosed) || (drain && bool(drain->armEnd)!=arm) ||
            (!counted && !parents.empty()) || outstanding.any() ||
            ((selected || arm) && e.state.pendingScalar.any()) || e.state.spills || mask>=106 ||
            mask!=((op>>16)&127) || ((op>>8)&255)!=126 || mask==survivors ||
            (beforeSelect!=Scope::Quad && beforeSelect!=Scope::LiveQuad &&
             beforeSelect!=Scope::Covered && beforeSelect!=Scope::Surviving)) return false;
        // Check the saved EXEC at its consumer, after ordinary lowering
        // of SAVEEXEC or CMPX. A scheduling gap cannot change EXEC or
        // either of the copies that predate the narrowing.
        const UINT parent=selected ? subset : savedParent;
        const auto start=selected ? narrowedAt : savedAt;
        if (parent>=106 || !start || start>=e.pc || (selected && !selectedPredicates[parent]))
            return false;
        // A pending SMEM result can span a drain when none of its words
        // alias loop state. Check the implicit EXEC operands here. The
        // ordinary decoder still checks each explicit read against LGKM.
        const auto pendingMask=[&](UINT reg) {
            return reg<106 && (e.state.pendingScalar[reg] || (wide && e.state.pendingScalar[reg+1]));
        };
        if (pendingMask(mask) || pendingMask(parent) || pendingMask(survivors)) return false;
        for (size_t i=start;i+1<e.pc;++i) {
            UINT gap=0;
            if (!compute_detail::ReadPod(e.code,i*4,gap) || gap>>16!=0xbf80) return false;
        }
        if (counted) {
            const UINT kind=(narrowing>>17)&255;
            if ((narrowing>>25)!=62 || (narrowing&511)<256 ||
                (kind!=0xd2 && kind!=0x96) || !restCopies[parent]) return false;
            // A vector wait may cross neither trip boundary, but two
            // kinds of pending register are harmless. At entry, a
            // register outside the body's write set keeps its age in
            // the zero-trip merge, and the body decoder still rejects
            // any read or write of a pending register. At the latch, a
            // register pending only because this trip's load has not
            // retired carries its loaded value into the next trip and
            // into the exit merge alike. The write-set disjointness
            // check runs after CountedBody.
            if (drain)
                for (UINT i=0;i<256;++i)
                    if (e.state.PendingVector(i) && !drain->vectorWrites[i] &&
                        !drain->entry.PendingVector(i)) return false;
        } else if (selected) {
            UINT save=0;
            if (narrowing || restFirst.any() || !compute_detail::ReadPod(e.code,(start-1)*4,save) ||
                (save&0xff80ff00u)!=(wide ? 0xbe802400u : 0xbe803c00u) ||
                ((save>>16)&127)!=parent) return false;
        }
        const auto domain=selected ? Scope::Selected : beforeSelect;
        if (parent==mask || Mask(e,parent)!=domain || !e.IsPredicate(mask)) return false;
        const bool live=beforeSelect==Scope::LiveQuad || beforeSelect==Scope::Surviving;
        if (!drain) {
            // The loop mask and the unconditional exit restore must both
            // copy this selection, including lanes that skip the body.
            const auto owns=[&](UINT i) {
                if (i>=106 || pendingMask(i)) return false;
                return selected ? restCopies[i] && selectedPredicates[i] && e.IsPredicate(i) :
                                  Mask(e,i)==beforeSelect && (!live || liveParents[i]);
            };
            const auto it=flow.latches.find(e.pc+1);
            if (it==flow.latches.end() || it->second<=e.pc+3 || !owns(mask) ||
                (selected && (counted ? it->second+1!=join : it->second+1>=join))) return false;
            const auto edge=it->second;
            UINT restore=0, latch=0, update=0;
            if (!compute_detail::ReadPod(e.code,(edge+1)*4,restore) ||
                !compute_detail::ReadPod(e.code,edge*4,latch) ||
                !compute_detail::ReadPod(e.code,(edge-1)*4,update) || update!=op ||
                latch>>16!=0xbf85 || (restore>>8)!=(wide ? 0xbefe04u : 0xbefe03u)) return false;
            const UINT resume=restore&255;
            if (arm && (edge+1>=flow.arms.back().end || resume>=106 ||
                        (outerSave==mask ? !localCopies[resume] : resume!=outerSave)))
                return false;
            if (resume==mask || resume==parent || !e.Instruction(op)) return false;
            if (counted) {
                if (resume!=parents.back().mask || Mask(e,resume)!=Scope::Selected ||
                    parents.back().sharedRestore) return false;
            } else if (!owns(resume)) return false;
            const UINT skip=e.Next(), intersection=e.Next();
            if (skip>>16!=0xbf84 || e.pc-1+(skip&65535)!=edge+1 ||
                intersection>>16!=(wide ? 0x87feu : 0x877eu) ||
                !(((intersection&255)==parent && ((intersection>>8)&255)==mask) ||
                  ((intersection&255)==mask && ((intersection>>8)&255)==parent))) return false;
            e.body+="[loop]while("+e.Mask(mask)+"){\n";
            if (!e.Instruction(intersection)) return false;
            if (selected) {
                // Keep the enclosing EXECZ snapshot untouched. The
                // induction variable and all writes stay local to it.
                saved[resume]=Scope::Selected;
                subset=UINT_MAX;
                subsetCopies.reset();
                selectedCoverage=false;
                selectedUniform.reset();
                localCompare=false;
            } else {
                FinishSelection(e);
                scope=beforeSelect;
                e.masked=live;
            }
            saved[mask]=Scope::Unknown;
            liveParents.reset(mask);
            drain=std::make_unique<Drain>();
            if (arm) {
                drain->armEnd=flow.arms.back().end;
                // The drain now owns the restore. All other aliases
                // expire before the next instruction of the loop.
                localCopies.reset(mask);
                localCopies.reset(resume);
                localSave=outerSave=UINT_MAX;
            }
            drain->outerJoin=join;
            drain->edge=edge;
            drain->remaining=mask;
            drain->parent=parent;
            drain->restore=resume;
            drain->entry=e.state;
            drain->laneCounter=counted;
            if (!(counted ? CountedBody(e,*drain) : DrainBody(e,*drain)) ||
                (drain->entry.pendingScalar & drain->writes).any()) return false;
            if (counted) {
                const UINT operands[2]{narrowing&511,(narrowing>>9)&511};
                for (UINT operand:operands)
                    if (operand>=256 && drain->entry.PendingVector(operand-256)) return false;
                for (UINT i=0;i<256;++i)
                    if (drain->vectorWrites[i] && drain->entry.PendingVector(i)) return false;
            }
            // CountedBody invalidated every written scalar pair. Only
            // untouched parent predicates remain uniform on all subsets.
            if (!counted) flow.uniform.reset();
            e.state.uniform.reset();
            e.state.zero.reset();
            e.state.packed.reset();
            e.state.quadUniform.reset();
            e.state.aligned16.reset();
            e.ResetVectorFacts();
            return true;
        }
        // No new outstanding load may cross the latch. Merge(entry)
        // below retains the original waits even if the loop never runs.
        if ((e.state.pendingScalar & ~drain->entry.pendingScalar).any() || pendingMask(drain->restore) ||
            counted!=drain->laneCounter || join!=drain->outerJoin || e.pc!=drain->edge ||
            mask!=drain->remaining || parent!=drain->parent ||
            !e.Instruction(op) || !e.IsPredicate(mask)) return false;
        for (UINT i=0;i<106;++i) if (drain->induction[i] &&
            e.state.s[i]!=compute_detail::rdna::Data) return false;
        const UINT latch=e.Next();
        // A shared EXECZ exit must merge its bypass before consuming the
        // restore. Begin and Resume will perform that merge at the join.
        if (latch>>16!=0xbf85 || (!counted && (e.Next()&255)!=drain->restore) ||
            !e.valid || Mask(e,drain->restore)!=domain) return false;
        e.body+="}\n";
        if (selected) {
            if (!counted) saved[drain->restore]=Scope::Unknown;
            subset=UINT_MAX;
            subsetCopies.reset();
            selectedUniform.reset();
            localCompare=false;
        } else {
            FinishSelection(e);
            scope=beforeSelect;
            e.masked=live;
        }
        if (!counted) e.body+="active="+e.Mask(drain->restore)+";\n";
        e.state.Merge(drain->entry);
        e.state.uniform.reset();
        e.state.quadUniform.reset();
        drain->writes.set(mask);
        if (wide) drain->writes.set(mask+1);
        if (arm) {
            localSave=UINT_MAX;
            drain->writes.set(drain->restore);
            if (wide) drain->writes.set(drain->restore+1);
        }
        for (UINT i=0;i<108;++i) if (drain->writes[i]) {
            e.state.s[i]=compute_detail::rdna::Unknown;
            e.state.wordWhen[i]=e.state.wholeMask[i]=0;
            saved[wide ? i&~1u : i]=Scope::Unknown;
            liveParents.reset(wide ? i&~1u : i);
        }
        flow.uniform.reset();
        flow.execVote=false;
        e.state.scc=e.state.uniformScc=false;
        e.state.knownScc=-1;
        e.state.conditional.reset();
        drain.reset();
        return true;
    }

    // An inner discard can restore its selected parent intersected with
    // WQM(live). Its sibling may use the old whole-quad save *only* as
    // (parent & ~EXEC) & live. Never reinstate the stale helper mask.
    size_t killSibling=SIZE_MAX;
    bool KillSibling(Emitter& e, UINT op)
    {
        const bool wide=e.waveSize==64;
        const UINT parent=op&255;
        if (e.pc-1!=killSibling || join || !excluded || flow.Open() ||
            scope!=Scope::Selected || beforeSelect!=Scope::LiveQuad ||
            survivors>=106 || Mask(e,survivors)!=Scope::Surviving ||
            op>>8!=(wide ? 0x8afe7eu : 0x8a7e7eu) ||
            parent!=savedParent || Mask(e,parent)!=Scope::LiveQuad ||
            !e.Instruction(op)) return false;
        const UINT narrow=e.Next();
        if (narrow>>16!=(wide ? 0x87feu : 0x877eu) ||
            ((narrow&65535)!=((survivors<<8)|126u) && (narrow&65535)!=((126u<<8)|survivors)) ||
            !e.Instruction(narrow)) return false;
        // The killed arm has no definitions for its sibling. Retain
        // only incoming VGPRs and the shared, reduced coverage pair.
        FinishSelection(e);
        killSibling=SIZE_MAX;
        excluded=false;
        selectedCoverage=true;
        selectedVote=localCompare=flow.execVote=false;
        selectedUniform.reset();
        const UINT skip=e.Next();
        return e.valid && skip>>16==0xbf88 && BranchEmpty(e,skip);
    }

    bool LeaveRepeat(Emitter& e,UINT op)
    {
        const UINT mask=op&255;
        const size_t leave=e.pc-1;
        if (scope!=Scope::Selected || join!=repeat->exit || parents.size()!=repeat->depth ||
            !e.pixelRepeat || !RepeatScope(e) || outstanding.any() || drain ||
            e.state.pendingScalar.any() || mask>=106 || mask!=((op>>16)&127) ||
            ((op>>8)&255)!=126 || mask==subset || subset>=106 || Mask(e,subset)!=Scope::Selected ||
            narrowedAt<=repeat->header || narrowedAt>leave || !e.IsPredicate(mask) ||
            !selectedPredicates[mask]) return false;
        for (UINT i=0;i<256;++i) if (e.state.PendingVector(i)) return false;
        const UINT branch=e.Next();
        const size_t target=e.pc+static_cast<int16_t>(branch);
        const bool back=repeat->entry && leave+1==repeat->edge;
        if (!e.valid) return false;
        if (back) {
            if ((!repeat->retired && leave!=repeat->leaveAt) ||
                mask!=repeat->remaining || branch>>16!=0xbf85 ||
                target!=repeat->header || ++e.staticPasses[e.pc]>64 ||
                (e.expandedWords+=e.pc-target)>262144) return false;
        } else if (branch>>16!=0xbf84 || static_cast<int16_t>(branch)<=0) return false;
        else if (!repeat->retired) {
            if (!repeat->CheckMasks(e,leave,mask,target)) return false;
        } else if (leave!=repeat->leaveAt || mask!=repeat->remaining ||
                   target!=repeat->restoreAt) return false;
        // A post-discard loop can lose work lanes but must never
        // change the helper-free mask used by the final export.
        if (survivors!=UINT_MAX && (!LiveSelection() || retiredSurvivors || survivors>=106 ||
            Mask(e,survivors)!=Scope::Surviving || repeat->writes[survivors] ||
            (e.waveSize==64 && repeat->writes[survivors+1]))) return false;
        if (flow.Open() && (repeat->writes[localSave] ||
            (e.waveSize==64 && repeat->writes[localSave+1]))) return false;
        if (!e.Instruction(op)) return false;
        // SCC0 here means that no lane remains. Predicating the rest
        // on (saved EXEC & remaining) implements that exit even when
        // only a subset of the guest wave runs on a host wave.
        if (repeat->retired) repeat->retired->Merge(e.state);
        else repeat->retired=std::make_unique<PixelFlow::State>(e.state);
        // At the latch SCC1 selects the update, SCC0 the common
        // restore. Empty partitions execute no lane-visible updates.
        if (back) e.pc=target;
        UINT intersect=e.Next();
        while (e.valid && intersect>>16==0xbf80) {
            if (!e.Instruction(intersect)) return false;
            intersect=e.Next();
        }
        const UINT a=intersect&255, b=(intersect>>8)&255;
        if (!e.valid || intersect>>16!=(e.waveSize==64 ? 0x87feu : 0x877eu) ||
            !((a==mask && b==subset) || (a==subset && b==mask)) ||
            !e.Instruction(intersect)) return false;
        e.state.v&=restIncoming;
        e.state.uniform&=restIncoming;
        e.state.quadUniform&=restQuad & restIncoming;
        e.state.packed&=restPacked;
        e.state.zero&=restZero;
        firstArm=restFirst;
        if (!parents.empty()) parents.back().partition=restPartition;
        saved[subset]=Scope::Unknown;
        subset=UINT_MAX;
        subsetCopies.reset();
        selectedUniform.reset();
        selectedCopies.reset();
        selectedQuads=selectedVote=selectedCoverage=localCompare=false;
        RestoreParentVotes(e);
        if (back) {
            if (!repeat->CloseActiveTrip(e,false)) return false;
            PixelFlow::ProtectPendingWrites(e,e.state);
        }
        return true;
    }

    bool Exclude(Emitter& e, UINT op)
    {
        if (killSibling!=SIZE_MAX) return KillSibling(e,op);
        if (repeat) return LeaveRepeat(e,op);
        if (scope==Scope::Selected && (drain || flow.latches.contains(e.pc+1)))
            return DrainExec(e,op);
        selectedCoverage=false;
        const UINT dst=(op>>16)&127, src=op&255;
        // The local parent can restore EXEC, but it cannot resurrect
        // the old SCC0 source after that SGPR has become ordinary data.
        if (retiredSurvivors) return false;
        if (flow.Open() && (survivors==UINT_MAX || beforeSelect==Scope::Surviving)) {
            // Both the first kill and a repeated conditional kill must
            // shrink the same coverage pair already defined on the bypass.
            // Never merge a newly allocated mask with a stale parent.
            if (flow.arms.size()!=1 || flow.arms.back().alternate || !flow.loops.empty() ||
                localSave==UINT_MAX || dst!=src || dst>=106 || dst==localSave) return false;
            const auto& parent=flow.arms.back().incoming;
            if (parent.s[dst]!=compute_detail::rdna::Predicate || parent.pendingScalar[dst] ||
                (e.waveSize==64 && (parent.s[dst+1]!=compute_detail::rdna::Predicate ||
                                    parent.pendingScalar[dst+1]))) return false;
        }
        // EXECZ can guard a second kill. On the bypass EXEC is empty,
        // so removing its bits from the existing survivor mask is an
        // identity. Keep the bypass state for Begin: a wait in this
        // interval does not retire any loads on the empty edge.
        if (join && (!bypass || !parents.empty() || flow.Open() || !emptyPath ||
            testSurvivors || excluded || nullPath || retiredSurvivors ||
            (beforeSelect!=Scope::LiveQuad && beforeSelect!=Scope::Surviving) ||
            dst!=survivors || dst>=106 || Mask(e,dst)!=Scope::Surviving ||
            bypass->s[dst]!=compute_detail::rdna::Predicate || bypass->pendingScalar[dst] ||
            (e.waveSize==64 && (bypass->s[dst+1]!=compute_detail::rdna::Predicate ||
                                 bypass->pendingScalar[dst+1])))) return false;
        // A local MOV of EXEC before CMPX saves the selected parent.
        // Only that exact, unmodified copy may participate in the final
        // WQM intersection. A foreign predicate could resurrect lanes.
        const bool nested=join && beforeSelect==Scope::LiveQuad && quadInputs &&
            subset<106 && narrowedAt && restCopies[subset] && selectedPredicates[subset] &&
            selectedPredicates.count()==1 && Mask(e,subset)==Scope::Selected &&
            savedParent<106 && savedParent!=subset && Mask(e,savedParent)==Scope::LiveQuad &&
            firstArm.none() && !drain && !repeat;
        const bool freshParent=nested && liveParents[savedParent];
        if (scope!=Scope::Selected || outstanding.any() || (selectedPredicates.any() && !nested) ||
            dst>=106 || e.state.pendingScalar[dst] || (e.waveSize==64 && e.state.pendingScalar[dst+1]) ||
            (survivors==UINT_MAX ? Mask(e,src)!=Scope::Covered : src!=survivors || dst!=survivors) ||
            ((op>>8)&255)!=126 ||
            !e.Instruction(op) || !e.IsPredicate(dst)) return false;
        liveParents.reset();
        survivors=dst;
        saved[dst]=Scope::Surviving;
        testSurvivors=true;
        excluded=true;
        if (join) {
            if (e.pc>=join) return false;
            const UINT branch=e.Next();
            if (branch>>16!=0xbf84 || !BranchNoSurvivors(e,branch)) return false;
            // The selected arm may successively narrow itself to the
            // remaining live quads. The empty arm still has no lanes.
            // Do not let a conditional WQM temporary escape the join.
            const bool wide=e.waveSize==64;
            bool restored=false;
            while (e.pc<join) {
                const UINT word=e.Next();
                if (word>>16==0xbf80 || word>>16==0xbf8c) {
                    if (!e.Instruction(word)) return false;
                } else if ((word&0xff80ff00)==(wide ? 0xbe800a00u : 0xbe800900u)) {
                    const UINT tmp=(word>>16)&127;
                    const auto prior=Mask(e,tmp);
                    if (restored || !CanSave(e,tmp) || (nested && (tmp==subset || tmp==savedParent)) ||
                        (prior!=Scope::Unknown && !(nested && prior==Scope::LiveQuad)) ||
                        !ExpandSurvivors(e,word)) return false;
                } else {
                    const UINT tmp=expanded;
                    if (tmp>=106 || word>>16!=(wide ? 0x87feu : 0x877eu)) {
                        // The WQM pair is complete: expanded was reset
                        // and its temporary cleared above. Leave this
                        // word for the main dispatch; the nested join
                        // check below still applies.
                        if (!nested || !restored || tmp<106 ||
                            word>>16==(wide ? 0x87feu : 0x877eu)) return false;
                        --e.pc;
                        break;
                    }
                    const auto intersects=[&](UINT src) {
                        return (word&65535)==((tmp<<8)|src) || (word&65535)==((src<<8)|tmp);
                    };
                    restored=nested && intersects(subset);
                    if ((!restored && !intersects(126)) || !e.Instruction(word)) return false;
                    saved[tmp]=Scope::Unknown;
                    e.state.s[tmp]=compute_detail::rdna::Unknown;
                    if (wide) e.state.s[tmp+1]=compute_detail::rdna::Unknown;
                    expanded=UINT_MAX;
                }
            }
            if (!e.valid || expanded!=UINT_MAX || (nested && !restored)) return false;
            if (nested) {
                UINT next=0;
                if (!compute_detail::ReadPod(e.code,join*4,next)) return false;
                if (next>>8==(wide ? 0x8afe7eu : 0x8a7e7eu)) {
                    if (!freshParent || (next&255)!=savedParent) return false;
                    killSibling=join;
                } else if ((next&0xff80ff00u)!=(wide ? 0xbe800a00u : 0xbe800900u) ||
                           (next&255)!=survivors) return false;
            }
            e.state.knownScc=-1;
            e.state.scc=e.state.uniformScc=false;
            flow.execVote=false;
        }
        return true;
    }

    bool BranchNoSurvivors(const Emitter& e, UINT op)
    {
        // Removing coverage would change the loop's live parent, even
        // when a later WQM happens to recreate the same helper quads.
        if (MaskedLoop()) return false;
        const auto distance=static_cast<int16_t>(op);
        if (!testSurvivors || distance<=0) return false;
        // Every exclusion must target the same terminal, side-effect
        // free null export. A jump into its middle is not equivalent.
        const size_t target=e.pc+static_cast<UINT>(distance);
        if (target>=e.code.size()/4 || (emptyPath && emptyPath!=target)) return false;
        emptyPath=target;
        testSurvivors=false;
        return true;
    }

    bool Export(Emitter& e, UINT op)
    {
        if (!e.masked || epilogueExport) return !nullPath;
        if (scope!=Scope::Surviving || !emptyPath) return false;
        if (nullPath) {
            if (nullExport || (op&0x1fff)!=0x1890) return false;
            nullExport=true;
        } else if (!discarded) {
            e.body+="if(!active)discard;\n";
            discarded=true;
        }
        return true;
    }

    bool End(Emitter& e, bool& ended)
    {
        if (drain || repeat || join || !parents.empty() || outstanding.any()) return false;
        if (!emptyPath) {
            if (e.masked) return false;
        } else if (!nullPath) {
            if (!discarded) return false;
            if (!nullExport) {
                if (e.pc!=emptyPath) return false;
                if (retiredSurvivors) {
                    // The earlier SCC0 bypass never executed the load
                    // that reused this register. Validate that edge in
                    // isolation, with no live descriptor or wait facts.
                    if (!EmptyTerminal(e,std::nullopt)) return false;
                    nullExport=true;
                } else {
                    nullPath=true;
                    return true;
                }
            }
        } else if (!nullExport) return false;
        ended=true;
        return true;
    }

    bool BranchEmpty(const Emitter& e, UINT op)
    {
        const auto distance=static_cast<int16_t>(op);
        // The zero-survivor edge already terminates at EXP_NULL. A
        // second test of exactly the same set cannot branch here.
        if (Live() && scope==Scope::Surviving && !testSurvivors && !join && !flow.Open())
            return distance>0 && e.pc+static_cast<UINT>(distance)<emptyPath;
        if (scope!=Scope::Selected || (flow.Selected() && !RestoresInArm(e,subset,e.pc-1)) || distance<=0 ||
            !flow.Contains(e.pc+static_cast<UINT>(distance)) ||
            e.pc+static_cast<UINT>(distance)>=e.code.size()/4) return false;
        if (join) {
            const size_t target=e.pc+static_cast<UINT>(distance);
            if (target<join) {
                UINT word=0;
                if (parents.size()>=maxParents || subset>=106 || narrowedAt!=e.pc-1 ||
                    !e.IsPredicate(subset) || !selectedPredicates[subset] || outstanding.any() ||
                    !compute_detail::ReadPod(e.code,target*4,word)) return false;
                const bool wide=e.waveSize==64;
                if (word!=((wide ? 0xbefe0400u : 0xbefe0300u)|subset) &&
                    word!=((wide ? 0x8afe7e00u : 0x8a7e7e00u)|subset)) return false;
                // The inner restore dominates the next outer use. Only
                // an unpaired narrowing permanently loses parent lanes.
                if (Mask(e,subset)==Scope::Selected) {
                    firstArm=restFirst;
                    if (!parents.empty()) parents.back().partition=restPartition;
                }
                parents.push_back({subset,join,std::move(bypass),incoming,incomingPacked,incomingZero,
                                   firstArm,temporaryScalars,selectedPredicates,localCompare});
                parents.back().wholeQuads=restQuads;
                parents.back().quad=incomingQuad;
                parents.back().quadEntry=quadEntry;
                if (word>>24==0x8a) parents.back().partition.set();
                else {
                    // A direct restore returns to the identical EXEC.
                    // The destination of SAVEEXEC is consumed separately.
                    parents.back().copies=restCopies;
                    parents.back().copies.reset(subset);
                }
                saved[subset]=Scope::Selected;
                subset=UINT_MAX;
                subsetCopies.reset();
                incoming=e.state.v;
                quadEntry=incoming;
                incomingQuad=e.state.quadUniform;
                incomingPacked=e.state.packed;
                incomingZero=e.state.zero;
                firstArm.reset();
                temporaryScalars.reset();
                selectedPredicates.reset();
                localCompare=false;
                join=target;
                bypass=std::make_unique<PixelFlow::State>(e.state);
                return true;
            }
            // Repeated CMPX can narrow the same interval again. Each
            // EXECZ edge then contributes another distinct scalar state
            // to its common bypass, including any unretired loads.
            if (e.pc+static_cast<UINT>(distance)!=join || !bypass ||
                outstanding.any()) return false;
            // This empty edge would skip an intermediate complement,
            // so the saved subset cannot partition any further lanes.
            if (subset<106 && narrowedAt) {
                saved[subset]=Scope::Unknown;
                subset=UINT_MAX;
                subsetCopies.reset();
            }
            bypass->Merge(e.state);
            bypass->conditional.reset();
            return true;
        }
        // Vector writes are EXEC-predicated. Record scalar identities
        // separately so a skipped descriptor cannot reach the join.
        join=e.pc+static_cast<UINT>(distance);
        bypass=std::make_unique<compute_detail::rdna::State>(e.state);
        return true;
    }

    // The shared empty-wave terminal can be laid out between the two
    // arms. Only an established no-survivors edge can reach it. Decode
    // the entire block: EXEC must be emptied before the export, with no memory access,
    // color output or fallthrough. Export() emits the live discard.
    bool EmptyTerminal(Emitter& e, std::optional<size_t> continuation)
    {
        if (!emptyPath || e.pc!=emptyPath || nullPath || nullExport || testSurvivors ||
            survivors==UINT_MAX || (retiredSurvivors ? continuation.has_value() :
                                   Mask(e,survivors)!=Scope::Surviving)) return false;
        const auto end=continuation.value_or(e.code.size()/4);
        const bool wide=e.waveSize==64;
        bool emptyExec=false, exported=false;
        while (e.pc<end) {
            if (flow.latches.contains(e.pc)) return false;
            const UINT op=e.Next(), a=op&255, b=(op>>8)&255;
            if (!e.valid) return false;
            if (op==0xbf810000) return exported && (!continuation || e.pc==end);
            if ((op>>16)==0xbf80) continue;
            if (exported) return false;
            const bool restore=(op>>8)==(wide ? 0xbefe04u : 0xbefe03u) && a==survivors;
            const bool intersect=(op>>16)==(wide ? 0x87feu : 0x877eu) &&
                ((a==126 && b==survivors) || (b==126 && a==survivors));
            if (restore || intersect) {
                emptyExec=true;
                continue;
            }
            if (!emptyExec || op!=0xf8001890 || e.pc>=end || e.Next()!=0 || !e.valid) return false;
            exported=true;
        }
        return false;
    }

    bool Alternate(Emitter& e, UINT op)
    {
        const auto distance=static_cast<int16_t>(op);
        if (distance>0 && join && scope==Scope::Selected && RepeatScope(e) &&
            !drain && e.masked && outstanding.none()) {
            const auto dest=e.pc+static_cast<UINT>(distance);
            if (repeat) {
                if (!repeat->entry || !repeat->retired || e.pc-1!=repeat->exhausted ||
                    dest!=repeat->restoreAt || !repeat->CloseActiveTrip(e,true)) return false;
                e.staticPasses.erase(repeat->edge+1);
                e.pixelLoopPending.reset();
                e.pc=dest;
                return true;
            }
            // An interior entry skips the induction step exactly once.
            // Require a real SCC1 latch back to the skipped intersection.
            while (e.pc<dest && !flow.latches.contains(e.pc))
                if (e.Next()!=0xbf800000 || !e.valid) return false;
            const auto loop=flow.latches.find(e.pc);
            UINT latch=0;
            if (loop==flow.latches.end() || dest<=e.pc || dest>=loop->second ||
                loop->second>=join || !compute_detail::ReadPod(e.code,loop->second*4,latch) ||
                latch>>16!=0xbf85 || !Begin(e) || !repeat || !e.pixelRepeat) return false;
            repeat->entry=dest;
            e.pc=dest;
            return true;
        }
        if (distance<=0 || outstanding.any() || flow.arms.empty() || flow.arms.back().alternate) return false;
        if (join) {
            if (!flow.Selected() || scope!=Scope::Selected) return false;
        } else if (!Live() || flow.Selected() || !flow.loops.empty() ||
                   localSave!=UINT_MAX || !parents.empty() || e.pc!=emptyPath) return false;
        // The fallthrough can be a shared empty-wave terminal rather
        // than the ELSE entry. Resolve the jump before consuming it;
        // Alternate still checks containment in the enclosing arm.
        const size_t target=e.pc+static_cast<UINT>(distance), entry=flow.arms.back().end;
        if ((join && target>join) || target<=entry || entry<e.pc || (!join && entry==e.pc)) return false;
        // An aligned ELSE can follow one or more unreachable S_NOPs.
        // The taken edge jumps past the entire ELSE and the other edge
        // starts at entry. An incoming edge to padding would make it
        // a real block with its own register and wait state.
        if (join && e.pc<entry && e.pc!=emptyPath) {
            for (const auto to:flow.destinations)
                if (to>=e.pc && to<entry) return false;
            while (e.pc<entry)
                if (e.Next()!=0xbf800000 || !e.valid) return false;
        }
        if (entry!=e.pc) {
            if (!EmptyTerminal(e,entry)) return false;
            nullExport=true;
        }
        const size_t completed=SelectedVoteJoin(e);
        selectedVote=false;
        if (!flow.Alternate(e,target) || !ResumeAlternate(e)) return false;
        if (join) {
            // The other path starts with the split's facts. Keep the
            // completed arm only for the meet at the common target.
            auto& vote=flow.arms.back().voteJoin;
            selectedVote=vote==join && e.IsPredicate(106);
            if (selectedVote) selectedPredicates.set(106);
            vote=completed;
            flow.arms.back().selectedStart=e.pc;
            std::swap(selectedUniform,flow.arms.back().selectedWords);
            uniformEnd=e.pc;
        }
        return true;
    }

    size_t SelectedVoteJoin(const Emitter& e) const
    {
        return selectedVote && selectedPredicates[106] && e.IsPredicate(106) &&
               scope==Scope::Selected && !armSaveEnd && armPartition==UINT_MAX &&
               !drain && !repeat ? join : 0;
    }

    // A local scalar comparison defines SCC only on the selected set.
    // A uniform VCC predicate can use the lane's own bit. A varying
    // predicate needs an actual ballot of the selected guest wave.
    // Neither may inherit a vote from a different EXEC interval.
    bool SelectedBranch(Emitter& e,UINT op)
    {
        const auto distance=static_cast<int16_t>(op);
        const bool scalar=(op>>17)==(0xbf84u>>1);
        if (repeat && repeat->entry && repeat->test==SIZE_MAX && scalar && distance>0 &&
            RepeatScope(e) && !repeat->retired && e.pc+distance<repeat->edge) {
            // A top-tested loop has no earlier lane exit to establish
            // the common restore. Derive it from the exhaustion arm and
            // require the latch to drain the very same saved selection.
            UINT jump=0;
            const size_t end=e.pc+distance-1;
            if (compute_detail::ReadPod(e.code,end*4,jump) && jump>>16==0xbf82 &&
                static_cast<int16_t>(jump)>0 && end+1+(jump&65535)>repeat->edge) {
                UINT remove=0;
                const auto latch=repeat->edge-1;
                if (!compute_detail::ReadPod(e.code,latch*4,remove) ||
                    remove>>23!=(e.waveSize==64 ? 0x115u : 0x114u) ||
                    (remove&255)>=106 || ((remove>>8)&255)!=126 ||
                    ((remove>>16)&127)!=(remove&255)) return false;
                repeat->test=e.pc-1;
                repeat->exhausted=end;
                if (!repeat->CheckMasks(e,latch,remove&255,end+1+(jump&65535))) return false;
            }
        }
        if (repeat && repeat->entry && e.pc-1==repeat->test) {
            // Resolve the limit from the actual scalar induction state
            // each time. Unknown conditions are not static iterations.
            if (!scalar || !SelectedScc(e) || e.state.knownScc<0 || distance<=0 ||
                e.pc+distance!=repeat->exhausted+1 || !RepeatScope(e)) return false;
            if (e.state.knownScc==int((op>>16)&1)) e.pc+=distance;
            return true;
        }
        if (distance<0 && flow.Selected() && SelectedLoop()) {
            const auto& loop=flow.loops.back();
            std::string ballot;
            if (scalar!=loop.scalar || (scalar ? !SelectedScc(e) :
                !selectedVote || !e.IsPredicate(106) || !SelectedBallot(e,ballot)) ||
                e.pc-1!=loop.end || join!=loop.selectedJoin ||
                parents.size()!=loop.parentDepth || flow.arms.size()!=loop.armDepth ||
                armSaveEnd || armPartition!=UINT_MAX || subset!=UINT_MAX ||
                outstanding.any()) return false;
            // Local exchanges cannot cross a scalar loop. Branch joins
            // VM ages and enforces the scalar entry's pending set.
            for (const auto pending:e.state.pendingLocal) if (pending) return false;
            selectedUniform.reset();
            return flow.Branch(e,op,true,ballot);
        }
        if (repeat && scalar && distance<0) {
            // Use the same expansion and iteration limits as Compute.
            // A data-dependent or non-terminating latch is rejected.
            if (e.pc-1!=repeat->edge || e.pc-repeat->header!=size_t(-distance) ||
                join!=repeat->exit || parents.size()!=repeat->depth || !RepeatScope(e) ||
                outstanding.any() || (e.state.pendingScalar&~repeat->pendingScalar).any() ||
                !SelectedScc(e) ||
                e.state.knownScc<0) return false;
            for (const auto pending:e.state.pendingLocal) if (pending) return false;
            if (!e.Branch(op)) return false;
            if (repeat->retired) {
                // A completed pixel must not run a later trip. The
                // current trip is still decoded and checked in full.
                if (!repeat->CloseActiveTrip(e,e.pc!=repeat->header)) return false;
            } else repeat->FinishTrip(e,e.pc!=repeat->header);
            if (e.pc!=repeat->header) {
                // RepeatScope excludes a physical enclosing loop.
                e.pixelLoopPending.reset();
                if (!repeat->retired) repeat.reset();
            }
            return true;
        }
        if (!join || distance<=0 || outstanding.any() || flow.arms.size()>=8) return false;
        std::string condition=scalar ? "scc" : "mask[106]";
        if (scalar) {
            if (!SelectedScc(e)) return false;
        } else if (!selectedVote || !e.IsPredicate(106) ||
                   (!flow.uniform[106] && !SelectedBallot(e,condition))) return false;
        const size_t target=e.pc+static_cast<UINT>(distance);
        if (target>join || !flow.Contains(target)) return false;
        if (!scalar && survivors!=UINT_MAX && !flow.Selected()) {
            for (auto pc=e.pc;pc<target;++pc) {
                UINT first=0;
                if (!compute_detail::ReadPod(e.code,pc*4,first)) return false;
                if ((first>>16)==0xbf80) continue;
                if ((first>>23)==(e.waveSize==64 ? 0x115u : 0x114u) &&
                    ((first>>16)&127)==survivors) return GuardDiscard(e,op,target,condition);
                break;
            }
        }
        if (!flow.Selected()) {
            // The inactive corners must have a reaching definition at
            // the outer split. Active writes replace only their own lanes.
            e.quadSplit=e.body.size();
            e.quadSources=QuadOperands(e) & e.state.v;
            for (UINT i=0;i<256;++i)
                if (e.state.PendingVector(i)) e.quadSources.reset(i);
        }
        flow.arms.push_back({target,e.state,flow.uniform,false,true,localCompare,flow.rounding});
        flow.arms.back().selectedStart=e.pc;
        flow.arms.back().selectedWords=selectedUniform;
        uniformEnd=e.pc;
        // A scalar branch changes neither EXEC nor VCC. Both successors
        // can vote on this definition until a write or an EXEC change.
        flow.arms.back().voteJoin=SelectedVoteJoin(e);
        selectedVote=flow.arms.back().voteJoin!=0;
        flow.execVote=false;
        e.body+=((op>>16)&1) ? "if(active&&!" : "if(active&&";
        e.body+=condition+"){\n";
        flow.EnterPath(e);
        return true;
    }

    // Inside a nonempty EXECZ arm a uniform comparison is true for all
    // selected lanes or none. A VCC branch around an exclusion can thus
    // be evaluated locally: inactive lanes clear no bits in either case.
    // Accept only monotone removal, a shared empty exit and a matching
    // EXEC intersection. No selected values may escape via the bypass.
    bool GuardDiscard(Emitter& e, UINT op, size_t target,const std::string& condition)
    {
        selectedCoverage=false;
        selectedCopies.reset();
        const bool quad=beforeSelect==Scope::LiveQuad;
        if ((!quad && beforeSelect!=Scope::Surviving) || !emptyPath || retiredSurvivors) return false;
        const bool wide=e.waveSize==64;
        enum class Step { Remove, Test, Expand, Intersect, Done };
        auto step=Step::Remove;
        e.body+=((op>>16)&1) ? "if(!" : "if(";
        e.body+=condition+"){\n";
        while (e.pc<target) {
            if (flow.latches.contains(e.pc)) return false;
            const UINT word=e.Next(), src=word&255, other=(word>>8)&255;
            if (!e.valid) return false;
            if ((word>>16)==0xbf80) continue;
            if (step==Step::Remove && (word>>23)==(wide ? 0x115u : 0x114u) &&
                ((word>>16)&127)==survivors && src==survivors && other==126 &&
                e.Instruction(word)) {
                testSurvivors=true;
                step=Step::Test;
            } else if (step==Step::Test && word>>16==0xbf84 && BranchNoSurvivors(e,word)) {
                step=quad ? Step::Expand : Step::Intersect;
            } else if (step==Step::Expand &&
                       (word&0xff80ff00)==(wide ? 0xbe800a00u : 0xbe800900u)) {
                // WQM must run on a converged quad. On the bypass the
                // parent was already WQM(survivors), so re-intersection
                // with the unchanged quad mask is an identity. Compute
                // it outside the conditional, after publishing removals.
                e.body+="}\n";
                if (!ExpandSurvivors(e,word)) return false;
                step=Step::Intersect;
            } else if (step==Step::Intersect && (word>>16)==(wide ? 0x87feu : 0x877eu)) {
                const UINT mask=quad ? expanded : survivors;
                if (!((src==126 && other==mask) || (other==126 && src==mask))) return false;
                if (!e.Instruction(word)) return false;
                if (quad) {
                    // This is a local narrowing, not the outer restore:
                    // the EXECZ bypass stays open until its own join.
                    // The temporary is undefined on the skipped edge.
                    saved[mask]=Scope::Unknown;
                    expanded=UINT_MAX;
                    e.state.s[mask]=compute_detail::rdna::Unknown;
                    if (wide) e.state.s[mask+1]=compute_detail::rdna::Unknown;
                }
                step=Step::Done;
            }
            else return false;
        }
        if (!quad) e.body+="}\n";
        // The fallthrough updated SCC whereas the taken edge kept its
        // old wave-wide value. Neither one can be consumed as a scalar.
        e.state.scc=e.state.uniformScc=false;
        e.state.knownScc=-1;
        liveParents.reset();
        selectedVote=false;
        flow.uniform.reset();
        return step==Step::Done && e.valid;
    }

    // The inner selection can only subtract lanes from a saved coverage
    // mask. Its EXECZ bypass and the surrounding uniform bypass retain
    // that mask. Both converge on the original parent before further ALU.
    bool NestedKill(Emitter& e, UINT op)
    {
        selectedCoverage=false;
        const bool wide=e.waveSize==64;
        const UINT inner=(op>>16)&127, predicate=op&255;
        const bool quad=beforeSelect==Scope::Quad || beforeSelect==Scope::LiveQuad;
        if (!join || firstArm.any() || outstanding.any() || !bypass || localSave==UINT_MAX ||
            flow.arms.size()!=1 || flow.arms.back().alternate || join<e.pc ||
            (join-e.pc!=2 && (!quad || join-e.pc!=6)) ||
            !e.IsPredicate(predicate) || !selectedPredicates[predicate] ||
            inner>=106 || inner==localSave || e.state.pendingScalar[inner] ||
            (wide && ((inner&1) || e.state.pendingScalar[inner+1]))) return false;
        const UINT remove=e.Next(), branch=e.Next(), live=remove&255;
        if (!e.valid || live>=106 || live==inner || live==localSave ||
            (remove>>23)!=(wide ? 0x115u : 0x114u) || ((remove>>16)&127)!=live ||
            ((remove>>8)&255)!=126 || branch>>16!=0xbf84 ||
            (survivors==UINT_MAX ? Mask(e,live)!=Scope::Covered : live!=survivors) ||
            selectedPredicates[live] || temporaryScalars[live]) return false;
        const auto retained=[&](const auto& state) {
            return state.s[live]==compute_detail::rdna::Predicate && !state.pendingScalar[live] &&
                   (!wide || (state.s[live+1]==compute_detail::rdna::Predicate &&
                              !state.pendingScalar[live+1]));
        };
        if (!retained(*bypass) || !retained(flow.arms.back().incoming) ||
            !e.Instruction(op) || !e.Instruction(remove)) return false;
        const size_t armEnd=flow.arms.back().end;
        // The inner EXECZ join sits inside this arm and at least the
        // outer WQM/intersection pair remains before the arm ends.
        // Anything between that pair and armEnd is decoded normally.
        if (armEnd<join+(quad ? 2 : 1) || armEnd>e.code.size()/4) return false;
        liveParents.reset();
        survivors=live;
        saved[live]=Scope::Surviving;
        selectedPredicates.set(inner);
        saved[inner]=Scope::Unknown;
        testSurvivors=true;
        if (!BranchNoSurvivors(e,branch)) return false;
        if (e.pc==join) return true;
        // Two WQM/intersection pairs without intervening consumers
        // retire the inner mask. The outer WQM recomputes quad liveness
        // from the same survivors. Never publish dead temporary values.
        const UINT expand=e.Next(), narrow=e.Next(), again=e.Next(), restore=e.Next();
        const UINT tmp=(expand>>16)&127, andExec=wide ? 0x87feu : 0x877eu;
        const auto intersection=[&](UINT word, UINT src) {
            return (word>>16)==andExec &&
                ((word&65535)==((tmp<<8)|src) || (word&65535)==((src<<8)|tmp));
        };
        if (!e.valid || e.pc!=join || tmp>=106 || tmp==live || tmp==localSave || tmp==inner ||
            (expand&0xff80ff00)!=(wide ? 0xbe800a00u : 0xbe800900u) ||
            (expand&255)!=live || again!=expand || !intersection(narrow,126) ||
            !intersection(restore,inner) || e.state.pendingScalar[tmp] ||
            (wide && ((tmp&1) || e.state.pendingScalar[tmp+1]))) return false;
        selectedPredicates.set(tmp);
        saved[tmp]=Scope::Unknown;
        return true;
    }

    bool localCompare=false;

    bool CompareScalar(Emitter& e, UINT op)
    {
        if (!e.masked || Live()) return e.Instruction(op);
        if (!join || scope!=Scope::Selected) return false;
        // Only the current subset has initialized its SMEM operands.
        // A comparison or numeric SALU result can feed a local mask
        // select. Its SCC cannot feed a host branch past reconvergence.
        e.body+="if(active){\n";
        if (!e.Instruction(op)) return false;
        e.body+="}else{scc=false;}\n";
        localCompare=true;
        return true;
    }

    std::bitset<256> QuadOperands(const Emitter& e) const
    {
        // Use the entry to the first partial selection. A parent
        // containing complete quads can define fresh coordinates for
        // every participating corner before the next narrowing.
        const auto parent=scope==Scope::Selected ? beforeSelect : scope;
        if (parent==Scope::Surviving) {
            std::bitset<256> result=survivorInputs;
            if (!parents.empty()) {
                // survivorInputs is reset by some Selected->Surviving
                // transitions. Registers defined at every enclosing
                // snapshot (current entry, each parent's entry snapshot
                // and incoming state) were defined before the first
                // partial split on every participating corner.
                std::bitset<256> common=quadEntry&~outstanding;
                for (const auto& frame:parents) common&=frame.quadEntry&frame.incoming;
                for (UINT i=0;i<256;++i)
                    if (e.state.PendingVector(i)) common.reset(i);
                result|=common;
            }
            return result;
        }
        if (!quadInputs || (parent!=Scope::Quad && parent!=Scope::LiveQuad)) return {};
        for (const auto& frame:parents)
            if (!frame.wholeQuads) return frame.quadEntry;
        return quadEntry;
    }

    // Snapshot inputs before a packed result can alias its source.
    // The caller publishes the fact only after normal decoding succeeds.
    UINT UniformWrite(const Emitter& e,UINT op,UINT& width,bool& quadOnly)
    {
        quadSums.Observe(e,op,!flow.Open() && !join && parents.empty() && WholeQuads());
        const bool load=(op&0xfff3c000u)==0xe0300000u;
        const bool bias=(op&0xfffff0fdu)==0xf0940008u;
        const bool texel=(op&~0x00040f3au)==0xf0001000;
        if (!load && !texel && (op>>16)!=0xd711 && !bias && (op&0xfffff0fdu)!=0xf0800008u) return UINT_MAX;
        const bool quadLoad=load && WholeQuads();
        if (!quadLoad && (join || !parents.empty() || flow.Selected() || (!texel && !flow.loops.empty()) ||
            scope==Scope::Selected || (e.masked && !Live()))) return UINT_MAX;
        UINT arg=0;
        if (!compute_detail::ReadPod(e.code,e.pc*4,arg)) return UINT_MAX;
        // One NSA extension covers all the coordinates here, including
        // a leading bias or a trailing mip. Image validates the padding,
        // address count and the descriptor before publishing this fact.
        const auto sameCoordinates=[&](UINT count) {
            UINT extra=0;
            const bool nsa=(op&2)!=0;
            if (nsa && (count<2 || count>4 ||
                !compute_detail::ReadPod(e.code,(e.pc+1)*4,extra))) return false;
            for (UINT i=0;i<count;++i) {
                const UINT src=nsa && i ? (extra>>(8*(i-1)))&255 : (arg&255)+i;
                if (src>=256 || !e.state.v[src] || e.state.PendingVector(src)) return false;
                if (e.state.uniform[src]) continue;
                // An integer fetch or sample may agree on just one
                // quad. Never promote that local fact to a wave vote.
                if (!WholeQuads() || !e.state.quadUniform[src]) return false;
                quadOnly=true;
            }
            return true;
        };
        if (texel) {
            // An integer fetch from one table SRV has no gradients.
            // Require uniform coordinates (including NSA and any mip)
            // on every loop pass before DATA can alias the first input.
            // Image() still owns shape, bounds, descriptor and wait checks.
            const UINT base=((arg>>16)&31)*4;
            if (base>98 || e.state.s[base]<0 || (e.state.s[base]&7)) return UINT_MAX;
            const auto index=UINT(e.state.s[base])/8;
            if (index>=e.out.views.size()) return UINT_MAX;
            const auto& shapes=compute_detail::imageShapes;
            const auto shape=std::find_if(shapes.begin(),shapes.end(),[&](const auto& s) {
                return s.dim==((op>>3)&7) && s.srv==e.out.views[index].kind;
            });
            if (shape==shapes.end()) return UINT_MAX;
            const bool packed=(arg&0x40000000u)!=0, mip=(op&0x40000)!=0;
            if (packed && mip) return UINT_MAX;
            const UINT count=packed ? (shape->coords+1)/2 : shape->coords+UINT(mip);
            if (!sameCoordinates(count)) return UINT_MAX;
            // Require a single, complete table descriptor for this
            // proof. Graphics disallows direct heap writes. A writable
            // table view could alias the SRV, so only certify a read-only
            // layout here. Image still checks all eight words and LGKM.
            if (quadOnly) {
                if (e.state.s[base]>=compute_detail::rdna::HeapBuffer ||
                    !e.state.ImageChoices(base)[index]) return UINT_MAX;
                for (const auto& view:e.out.views) {
                    using Kind=compute_detail::rdna::Kind;
                    if (view.kind==Kind::Line || view.kind==Kind::Surface ||
                        view.kind==Kind::Volume || view.kind==Kind::SurfaceArray ||
                        view.kind==Kind::UintUav || view.kind==Kind::BufferUav) return UINT_MAX;
                }
            }
            width=std::popcount((op>>8)&15u);
            if (arg>>31) width=(width+1)/2;
            return (arg>>8)&255;
        }
        if (load) {
            // Snapshot both address registers before VDATA aliases them.
            // The read-only SRV returns the same tuple in the narrowest
            // proven domain. A selected quad cannot certify a wave vote.
            const UINT base=((arg>>16)&31)*4, addr=arg&255;
            if (base>102 || (arg>>24!=128 && arg>>24!=125)) return UINT_MAX;
            const auto view=UINT(e.state.s[base])/8;
            if (view>=e.out.views.size() ||
                e.out.views[view].kind!=compute_detail::rdna::Kind::Structured) return UINT_MAX;
            const UINT count=std::popcount(op&0x3000u);
            if (addr+count>256) return UINT_MAX;
            quadOnly=scope==Scope::Selected;
            for (UINT i=0;i<count;++i) {
                if (e.state.PendingVector(addr+i)) return UINT_MAX;
                if (e.state.uniform[addr+i]) continue;
                if (!quadLoad || !e.state.quadUniform[addr+i]) return UINT_MAX;
                quadOnly=true;
            }
            constexpr UINT widths[]{1,2,4,3};
            width=widths[(op>>18)&3];
            return (arg>>8)&255;
        }
        if (op>>16==0xd711) {
            const auto same=[&](UINT src) {
                UINT bits=0;
                if (src>=256) return e.state.uniform[src-256];
                return src==255 || InlineBits(src,bits) ||
                       (src<106 && (e.state.s[src]==compute_detail::rdna::Data ||
                                    e.state.Constant(src,0,bits)));
            };
            return same(arg&511) && same((arg>>9)&511) ? op&255 : UINT_MAX;
        }
        // A16 packs UV into one word. Identical UVs on complete quads
        // imply identical derivatives. A direct SRV loaded by scalar
        // SMEM has one captured offset. Per-lane waterfall descriptors
        // are private to PixelPartition and cannot escape its join.
        const UINT count=1+UINT(bias)+UINT(!(arg&0x40000000u));
        if ((arg&0xbc000000u) || !sameCoordinates(count) ||
            (scope!=Scope::Quad && scope!=Scope::LiveQuad) ||
            !quadInputs || e.quadSplit!=std::string::npos) return UINT_MAX;
        const UINT base=((arg>>16)&31)*4, ss=((arg>>21)&31)*4;
        if (base>98 || ss>102) return UINT_MAX;
        const UINT index=UINT(e.state.s[base])/8;
        if (e.state.s[base]!=Emitter::HeapWord(base,0,true) &&
            (index>=e.out.views.size() ||
             e.out.views[index].kind!=compute_detail::rdna::Kind::Texture2D)) return UINT_MAX;
        // A fixed heap slot has one tuple for the draw. Keep this
        // additional proof local to quads. Joined and dynamic handles
        // may designate different slots even when coordinates agree.
        const int sampler=e.state.s[ss];
        if (quadOnly && sampler>=compute_detail::rdna::HeapSampler &&
            sampler<compute_detail::rdna::RootWord) {
            if (e.state.SamplerChoices(ss).count()!=1) return UINT_MAX;
        } else {
            for (UINT i=0;i<4;++i) {
                UINT bits=0;
                if (!e.state.Constant(ss+i,0,bits)) return UINT_MAX;
            }
        }
        // SampleImage validates the complete descriptor, sampler, DMASK
        // and destination span before these facts become visible.
        width=std::popcount((op>>8)&15u);
        return (arg>>8)&255;
    }

    bool SelectedLoad(Emitter& e, UINT op)
    {
        // Vector image operands and results are EXEC-predicated even
        // without an EXECZ branch. Scalar identities still need a join.
        const bool image=op>>26==0x3c;
        if (!Live() && (scope!=Scope::Selected || (!join && !image))) return false;
        // Independent MIMG uses VM, not LGKM. Swizzle withdrew its
        // pending VGPRs from the read set. Reject conditional aliases
        // here and overlapping destinations in Begin before the wait.
        const bool smem=op>>26==0x3d;
        if (outstanding.any()) {
            // Scalar loads do not read or define the pending swizzle
            // VGPRs. Mixed LGKM can only retire at a common full drain.
            if (smem) mixedLgkm=true;
            else if (!image || (outstanding&e.state.conditional).any()) return false;
        }
        if (smem) {
            const UINT kind=(op>>18)&255, base=(op&63)*2;
            // The scalar decoder validates every descriptor, displacement
            // and bound. The PS adapter owns the EXECZ bypass: invalidate
            // all data words, including the tail of X4/X8/X16 loads.
            const bool data=kind>=8 && kind<=12;
            if (base>=105 || (!data && kind!=2 && kind!=3)) return false;
            if (!data) {
                const auto tag=e.state.s[base];
                if (tag<=compute_detail::rdna::Table) {
                    // A retry may arrive with this very descriptor still
                    // pending. Table loads bypass TemporaryWord below.
                    if (SelectedLoop() || repeat) {
                        const UINT dst=(op>>6)&127, width=1u<<kind;
                        if (dst+width>106) return false;
                        for (UINT i=0;i<width;++i) if (e.state.pendingScalar[dst+i]) return false;
                    }
                    return e.Instruction(op);
                }
                if (tag!=compute_detail::rdna::ResourceHeap && tag!=compute_detail::rdna::SamplerHeap)
                    return false;
            }
            // The heap selector may originate inside the selected arm.
            // Suppress the snapshot and dimensions query outside that arm.
            const UINT dst=(op>>6)&127, width=1u<<(data ? kind-8 : kind);
            if (!join || dst+width>106) return false;
            for (UINT i=dst;i<dst+width;++i) if (!TemporaryWord(e,i)) return false;
            e.body+="[branch]if(active){\n";
            if (!e.Instruction(op)) return false;
            e.body+="}\n";
            return true;
        }
        // LiveQuad and selections proven to retain whole quads can form
        // derivatives from coordinates defined inside the active arm.
        // A partial selection needs derivatives before the guard.
        // SelectedBranch requires an agreeing SCC or VCC on this EXEC.
        // The scalar edge can use local coordinates when *every* saved
        // selection retained complete quads. A later whole-quad compare
        // cannot bring back a corner missing from a parent selection.
        if (image && !(op&0x1000) && scope!=Scope::LiveQuad && !WholeQuads()) {
            // Inside a scalar arm the split snapshot taken at
            // SelectedBranch owns the gradient proof. Passing entry
            // definitions here would bypass that snapshot handling.
            static constexpr std::bitset<256> noSources{};
            const std::bitset<256> quadOps=QuadOperands(e);
            const auto& sources=LocalQuadArm(e) ? e.state.v :
                (flow.Selected() ? noSources : quadOps);
            // AcrossPixelPaths closes scalar arms, never a physical
            // loop. Do not reconverge with corners on another trip.
            const auto split=e.quadSplit;
            if (SelectedLoop()) e.quadSplit=std::string::npos;
            const bool ok=e.out.directRegister==UINT_MAX && e.Image(op,&sources) && !e.hasStore;
            e.quadSplit=split;
            return ok;
        }
        // Guard the whole access, including address formation. Stores
        // and atomics must descend from a helper-free EXEC. The shared
        // image and buffer decoders validate the opcode, type and GLC destination.
        const bool buffer=op>>26==0x38 || op>>26==0x3a;
        if (!buffer && !image) return false;
        const auto parent=scope==Scope::Selected ? beforeSelect : scope;
        const bool coveredSubset=scope==Scope::Selected && selectedCoverage &&
            ((parent==Scope::Quad && survivors==UINT_MAX) ||
             (parent==Scope::LiveQuad && survivors<106 && Mask(e,survivors)==Scope::Surviving)) &&
            !testSurvivors && !nullPath && !excluded && expanded==UINT_MAX;
        const bool writable=parent==Scope::Covered || parent==Scope::Surviving || coveredSubset;
        e.body+="if(active){\n";
        if (!e.Instruction(op) || (e.hasStore && !writable)) return false;
        e.body+="}\n";
        return true;
    }

    // A scalar arm may bypass an entire quad, but must never omit a
    // corner of a participating one. Check every enclosing EXEC split.
    bool LocalQuadArm(const Emitter& e) const
    {
        const bool live=beforeSelect==Scope::LiveQuad && survivors<106 && emptyPath &&
            !retiredSurvivors && !discarded && !testSurvivors && !nullPath &&
            expanded==UINT_MAX && savedSubset==UINT_MAX;
        // A uniform VCC selection sends all four corners of every
        // participating quad to the same scalar arm. The top-level
        // selectedQuads proof is unavailable once flow.Selected() is
        // open, so accept the equivalent wave vote directly.
        const bool wholeQuads=selectedQuads ||
            (selectedVote && flow.uniform[106] && e.IsPredicate(106));
        // Scalar and selected latches keep every participating corner
        // in the same trip. A varying latch can advance corners
        // independently, so their current-trip writes cannot form a
        // gradient for one another.
        const bool uniformLoop=std::all_of(flow.loops.begin(),flow.loops.end(),
            [](const auto& loop){return loop.scalar || loop.selectedJoin;});
        return flow.Selected() && scope==Scope::Selected && wholeQuads &&
            quadInputs && join && !excluded && !drain && uniformLoop &&
            (live || (beforeSelect==Scope::Quad && survivors==UINT_MAX)) &&
            std::all_of(parents.begin(),parents.end(),[](const auto& p){return p.wholeQuads;});
    }

    bool Swizzle(Emitter& e, UINT op, bool dpp=false)
    {
        const UINT arg=e.Next(), src=arg&255, dst=dpp ? (op>>17)&255 : arg>>24;
        // Quad permutations never leave the row, so BOUND_CTRL cannot
        // change the result. FI does matter after EXEC has narrowed.
        // The inactive source must have a definition at the first split,
        // including outside any scalar arm reopened by AcrossPixelPaths.
        const bool fetchInactive=dpp && (arg&0x40000u) && scope==Scope::Selected;
        if (dpp) {
            if ((arg&0xfff30000u)!=0xff000000u || !quadInputs) return false;
            if (fetchInactive && !WholeQuads() && !LocalQuadArm(e) &&
                !(flow.Selected() ? e.quadSources[src] : QuadOperands(e)[src])) return false;
            op=0x8000u|((arg>>8)&255);
        }
        const auto whole=scope==Scope::Selected ? beforeSelect : scope;
        if (!e.valid || (!dpp && (arg&0xffff00)) || outstanding[dst] || e.state.pendingBuffer[dst] ||
            (whole!=Scope::Quad && whole!=Scope::LiveQuad &&
             !(fetchInactive && whole==Scope::Surviving)))
            return false;
        if (!dpp) mixedLgkm|=e.state.pendingScalar.any();
        // Bit 15 selects a two-bit source per corner. The alternate
        // AND/OR/XOR encoding is quad-local only if bits 2..4 survive.
        if (!(op&0x8000) && ((op&28)!=28 || ((op>>5)&28) || ((op>>10)&28))) return false;
        std::array<UINT,4> pick{};
        for (UINT lane=0;lane<4;++lane)
            pick[lane]=(op&0x8000) ? (op>>(2*lane))&3 :
                ((lane&(op&3))|((op>>5)&3))^((op>>10)&3);
        // Broadcast and exchange are defined for helper lanes. Evaluate
        // the quad read before applying EXEC to the destination. The
        // ISA specifies zero when the source is outside EXEC.
        const auto input=e.Read(256+src,0);
        if (!e.valid) return false;
        // Inside a selected scalar arm a bypassed invocation must
        // participate in the quad operation without supplying its bits.
        if (flow.Selected() && (e.pixelPaths.empty() || SelectedLoop())) return false;
        const auto x=fetchInactive ? input : flow.Selected() ?
            "(pixelPath"+std::to_string(e.pixelPaths.back())+"&&active?"+input+":0u)" :
            e.masked ? "(active?"+input+":0u)" : input;
        const auto id=std::to_string(e.temp++), value="swizzled"+id;
        auto quad="uint "+value+"=";
        if (pick[0]==pick[1] && pick[1]==pick[2] && pick[2]==pick[3])
            quad+="QuadReadLaneAt("+x+","+e.Bits(pick[0])+");\n";
        else if ((1u^pick[1])==pick[0] && (2u^pick[2])==pick[0] && (3u^pick[3])==pick[0]) {
            // Exchange operators avoid assuming the wave's lane index
            // is the screen-space corner number.
            constexpr const char* swaps[]{"","QuadReadAcrossX","QuadReadAcrossY","QuadReadAcrossDiagonal"};
            quad+=std::string(swaps[pick[0]])+"("+x+");\n";
        } else {
            // Arbitrary QUAD_PERM includes row/column broadcasts. Use
            // the lane ID only as an identity token, never as a spatial
            // coordinate. Issue all reads before selecting a corner so
            // that helpers participate even across a selected EXEC.
            const auto lane="lane"+id, copies="corner"+id;
            quad="uint "+lane+"=WaveGetLaneIndex();\n";
            std::array<bool,4> used{};
            for (auto srcLane:pick) {
                if (used[srcLane]) continue;
                used[srcLane]=true;
                quad+="uint "+copies+"_"+std::to_string(srcLane)+"=QuadReadLaneAt("+x+","+e.Bits(srcLane)+");\n";
            }
            // HLSL 2021 short-circuits nested ternaries. Resolve each
            // corner identity before the conditional selection as well.
            const auto own="ownCorner"+id+"_";
            std::string select;
            for (UINT i=0;i<3;++i) if (pick[i]!=pick[3]) {
                const auto test=own+std::to_string(i);
                quad+="bool "+test+"="+lane+"==QuadReadLaneAt("+lane+","+e.Bits(i)+");\n";
                select+=test+"?"+copies+"_"+std::to_string(pick[i])+":";
            }
            quad+="uint "+value+"="+select+copies+"_"+std::to_string(pick[3])+";\n";
        }
        e.body+=e.AcrossPixelPaths(quad);
        // A permutation cannot break agreement across complete active
        // quads. Snapshot before Put handles a source/destination alias.
        // In a partial quad an inactive source contributes zero instead.
        const bool complete=(scope==Scope::Quad || scope==Scope::LiveQuad) &&
                            quadInputs && flow.loops.empty() && !flow.Selected();
        const bool uniform=complete && e.state.uniform[src];
        const bool flat=complete && (e.state.quadUniform[src] ||
                                    (pick[0]==pick[1] && pick[1]==pick[2] && pick[2]==pick[3]));
        e.Put(dst,value,e.state.packed[src]);
        if (uniform) e.state.uniform.set(dst);
        if (flat) e.state.quadUniform.set(dst);
        // A DPP move is a VALU operation and issues no LDS request.
        if (dpp) return e.valid;
        for (auto& n:age) if (n && n<64) ++n;
        age[dst]=1;
        outstanding.set(dst);
        e.state.v.reset(dst);
        return true;
    }

    void Wait(Emitter& e, UINT op)
    {
        const UINT left=(op>>8)&63;
        // SMEM and DS share LGKM but do not retire in a common issue
        // order. Only a complete drain proves both classes have retired.
        if (mixedLgkm && left) return;
        mixedLgkm=false;
        for (UINT i=0;i<age.size();++i) if (age[i]>left && left<63) {
            age[i]=0;
            outstanding.reset(i);
            e.state.v.set(i);
        }
    }
};

} // namespace pc_compat::native_shader
