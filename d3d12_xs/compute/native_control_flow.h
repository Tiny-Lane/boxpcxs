#pragma once

#include "../translated/native_program.h"

#include <span>

namespace pc_compat::compute_detail {

// Hardware scheduling and trace hints have no register effects. They
// never retire pending memory operations or introduce a CFG edge, even
// when the immediate has bit 15 set. MODE must still be the default.
inline bool FallthroughSopp(UINT op)
{
    if ((op>>23)!=0x17f) return false;
    switch ((op>>16)&127) {
    case 3: case 19: case 36: // WAKEUP, ICACHE_INV, ROUND_MODE
        return !(op&65535);
    case 14: case 15: case 20: case 21: case 22: case 40: // Sleep, priority, counters, trace
    case 33: case 34: case 35: // CLAUSE, WAIT_IDLE, WAITCNT_DEPCTR
        return true;
    default: return false;
    }
}

// Decode the boundary before interpreting a word as control flow. As in
// LARP gfx10::instruction, this only determines the extent of the encoding.
// Lowering must still validate every opcode and consume exactly that extent.
inline size_t InstructionLength(std::span<const UINT> words, size_t pc)
{
    const UINT op=words[pc], tag=op>>26;
    if (!(op>>31)) {
        const UINT kind=op>>25, src=op&511;
        if (kind==0x3f) {
            const UINT unary=(op>>9)&255;
            if (unary==0 || unary==0x1b || unary==0x41) return 1; // No SRC0.
        }
        // MK/AK forms carry one constant. It shares the slot otherwise
        // selected by a literal or a DPP/SDWA extension.
        const bool constant=kind==0x20 || kind==0x21 || kind==0x2c ||
                            kind==0x2d || kind==0x37 || kind==0x38;
        return 1+(constant || src==233 || src==234 || src==249 || src==250 || src==255);
    }
    if (op>>30==2) {
        const UINT kind=op>>23, a=op&255, b=(op>>8)&255;
        if (kind==0x17d) return 1+(a==255); // SOP1
        if (kind==0x17f) return 1; // SOPP
        if (kind!=0x17e && op>>28==11) return 1+(kind==0x175); // SOPK
        return 1+(a==255 || b==255); // SOPC / SOP2
    }
    if (tag==0x32) return 1;
    if (tag==0x33 || tag==0x35) {
        if (pc+1>=words.size()) return 0;
        const UINT arg=words[pc+1];
        return 2+((arg&511)==255 || ((arg>>9)&511)==255 || ((arg>>18)&511)==255);
    }
    if (tag==0x3c) return 2+((op>>1)&3); // MIMG non-sequential addresses.
    if (tag==0x36 || tag==0x37 || tag==0x38 || tag==0x3a || tag==0x3d || tag==0x3e) return 2;
    return 0;
}

inline bool RelativeVector(UINT op)
{
    // V_MOVRELD/S/SD_B32 use the scalar M0 index.
    const UINT kind=(op>>9)&255;
    return (op>>16>=0xd5c2 && op>>16<=0xd5c4) ||
           (op>>25==0x3f && kind>=0x42 && kind<=0x44);
}

} // namespace pc_compat::compute_detail
