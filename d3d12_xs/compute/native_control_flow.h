#pragma once

#include "../translated/native_program.h"
#include <algorithm>
#include <cstring>

namespace pc_compat::compute_detail {

// A counted loop can interleave independent vector work between its
// scalar increment, comparison and branch. Constant-bound register
// loops stay on the statically checked M0 unroll path.
inline bool IsCounterLoop(native_shader::Bytes code, size_t header, size_t edge)
{
    UINT counter=UINT_MAX;
    for (size_t i=edge;i>header && edge-i<32;) {
        UINT op=0;
        if (!ReadPod(code,(--i)*4,op)) return false;
        if (counter==UINT_MAX) {
            if (((op>>16)==0xbf06 || (op>>16)==0xbf09) &&
                (op&255)<106 && ((op>>8)&255)<106) counter=op&255;
        } else if (op==(0x81008100u|(counter<<16)|counter)) return true;
    }
    return false;
}

// Some compute programs lay out a shared epilogue first. The nonempty
// EXEC path jumps over it to an outlined body whose exits all branch
// back to the epilogue. Rotate the two blocks in a private copy. Only
// decoded SOPP branches are rebased, never literals or operand words.
struct SharedEpilogue {
    std::vector<uint8_t> storage;
    size_t body = 0, join = 0, shift = 0;

    bool Arrange(native_shader::Bytes& code, size_t pc, UINT& op)
    {
        const auto word=[&](size_t index) {
            UINT value=0;
            return ReadPod(code,index*4,value) ? value : UINT_MAX;
        };
        if (!storage.empty() || op>>16!=0xbf88 || (op&0x8000) || !pc ||
            (word(pc)&0xffff8000)!=0xbf820000) return false;
        const size_t common=pc+(op&65535), start=pc+1+(word(pc)&65535);
        size_t end=code.size()/4;
        while (end && word(end-1)==0xbf9f0000) --end;
        const size_t padEnd=end;
        if (end && word(end-1)==0xbf810000) --end;
        size_t terminal=start;
        while (terminal>common && word(terminal-1)==0xbf800000) --terminal;
        if (common<=pc || terminal<=common || start>=end || end-common>32768 ||
            word(terminal-1)!=0xbf810000 || word(end-1)!=(0xbf820000u|(65536u-(end-common)))) return false;
        for (size_t n=pc+1;n<common;++n) if (word(n)!=0xbf800000) return false;
        if (end-(start-common)-pc>32767) return false;
        body=common;
        shift=start-common;
        join=end-shift;
        storage.assign(code.begin(),code.end());
        std::rotate(storage.begin()+4*common,storage.begin()+4*start,storage.begin()+4*end);
        const UINT nop=0xbf800000;
        std::memcpy(storage.data()+4*pc,&nop,sizeof(nop));
        // The old alignment NOPs are now unreachable terminal padding.
        const UINT padding=0xbf9f0000;
        for (size_t i=end-(start-terminal);i<padEnd;++i)
            std::memcpy(storage.data()+4*i,&padding,sizeof(padding));
        code=storage;
        op=0xbf880000u|static_cast<UINT>(join-pc);
        return true;
    }

    bool Rebase(size_t pc, UINT& op) const
    {
        if (storage.empty() || pc<=body) return true;
        const auto dest=static_cast<int64_t>(pc)+static_cast<int16_t>(op);
        if (pc>join) return dest>=static_cast<int64_t>(join);
        if (dest+static_cast<int64_t>(shift)==static_cast<int64_t>(body)) {
            op=(op&0xffff0000u)|static_cast<UINT>(join-pc);
            return true;
        }
        // All other edges must remain internal to their original block.
        return dest>=static_cast<int64_t>(body) && dest<static_cast<int64_t>(join);
    }
};

} // namespace pc_compat::compute_detail
