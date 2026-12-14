#pragma once

#include "native_graphics_bindings.h"

namespace pc_compat::native_shader {

// The amplification launch supplies the payload VA in 16-byte units,
// high word first. Only the low nibble of that high word is address data.
// Follow the individual words through scalar and vector moves, then read
// from the host payload by offset. No guest address enters the HLSL.
struct MeshPayload {
    using Emitter=compute_detail::rdna::Emitter;
    UINT bytes=0;

    bool Prepare(Emitter& e, Bytes psv, std::string& source, UINT& payloadBytes)
    {
        using compute_detail::ReadPod;
        using namespace compute_detail::rdna;
        payloadBytes=0;
        if (psv.empty()) return true;
        if (!ReadPod(psv,12,bytes)) return false;
        if (!bytes) return true;
        if (bytes%4 || bytes>16384) return false;

        // The dispatch ABI reserves the first eight user words. Verify
        // the PRS register count against the shared record and every
        // declared root range, including arguments unused by this stage.
        constexpr UINT reserved=8, hi=kMeshUserBase+2, lo=kMeshUserBase+3;
        const auto& program=e.program;
        const auto p=program.payload;
        const auto r=program.record;
        uint8_t users=0, top=0;
        UINT ranges=0;
        uint64_t layout=0;
        if (!ReadPod(program.io,0x44e,users) || !ReadPod(p,r+22,top) ||
            users!=top || users<reserved || users>32 ||
            !ReadPod(p,r+56,ranges) || !ReadPod(p,r+40,layout)) return false;
        for (UINT j=0;j<ranges;++j) {
            std::array<UINT,5> entry{};
            if (!ReadPod(p,layout+20ull*j,entry)) return false;
            if (entry[0]==4) continue; // Inline sampler, no SGPR.
            const UINT first=entry[4]&255;
            if (first<reserved || first>=users || entry[2]>users-first) return false;
        }
        if (e.state.s[hi]!=Unknown || e.state.s[lo]!=Unknown) return false;
        e.state.s[hi]=PayloadPackedHi;
        e.state.s[lo]=PayloadEncodedLo;
        // The AS/MS contract includes the declared size, even when this
        // entry never reads the payload. Validate every actual load below.
        payloadBytes=bytes;
        source+="struct Payload{uint words["+to_string(bytes/4)+"];};\n";
        return true;
    }

    bool Instruction(Emitter& e, UINT op, bool& handled)
    {
        using namespace compute_detail::rdna;
        handled=false;
        if (!bytes) return true;
        auto& state=e.state;
        const UINT kind=op>>23, dst=(op>>16)&127, a=op&255, b=(op>>8)&255;
        const auto tag=[&](UINT src) {
            return src<106 && !state.pendingScalar[src] ? state.s[src] : int(Unknown);
        };
        const auto constant=[&](UINT src,UINT expected) {
            UINT value=0;
            return !(src<106 && state.pendingScalar[src]) &&
                state.Constant(src,src==255 ? e.Next() : 0,value) && e.valid && value==expected;
        };
        const auto define=[&](UINT reg,int value) {
            if (reg>=106 || state.pendingScalar[reg]) return false;
            state.s[reg]=value;
            state.wordWhen[reg]=state.wholeMask[reg]=0;
            state.descriptorDefined[reg]=e.pc;
            handled=true;
            return true;
        };
        // MOV preserves opaque scalar identities. The two arithmetic
        // operations set SCC from pointer bits which cannot be exposed.
        if ((op&0xff80ff00)==0xbe800300 && tag(a)<=PayloadPackedHi && tag(a)>=PayloadHigh)
            return define(dst,tag(a));
        if (kind==0x10e && (tag(a)==PayloadPackedHi || tag(b)==PayloadPackedHi)) {
            if (!constant(tag(a)==PayloadPackedHi ? b : a,15) ||
                !define(dst,PayloadEncodedHi)) return false;
        } else if (kind==0x11f && tag(a)==PayloadEncodedLo) {
            if (((a|dst)&1) || tag(a+1)!=PayloadEncodedHi || !constant(b,4) ||
                !define(dst,PayloadLow) || !define(dst+1,PayloadHigh)) return false;
        } else if ((op&0xfe01fe00)==0x7e000200) {
            const UINT src=op&511, target=(op>>17)&255;
            const bool low=src>=256 ? state.payloadLow[src-256] : tag(src)==PayloadLow;
            const bool high=src>=256 ? state.payloadHigh[src-256] : tag(src)==PayloadHigh;
            if (!low && !high) return true;
            if ((src>=256 && state.pendingBuffer[src-256]) ||
                state.pendingBuffer[target] || state.HasSpill(target)) return false;
            e.DefineVector(target,false);
            state.v.reset(target);
            state.payloadLow.set(target,low);
            state.payloadHigh.set(target,high);
            handled=true;
            return true;
        } else if ((op&~0x000c0fffu)==0xdc308000) {
            // GLOBAL_LOAD_DWORD[X2/X4/X3], null SADDR. GFX10 uses a
            // signed 12-bit byte offset. Reject negative, misaligned or
            // partial reads, including reads into the AS record padding.
            constexpr UINT widths[]={1,2,4,3};
            const UINT arg=e.Next(), base=arg&255, target=arg>>24;
            const UINT width=widths[(op>>18)&3], offset=op&4095;
            if (!e.valid || (arg&0x00ffff00)!=0x007d0000 || base==255 ||
                !state.payloadLow[base] || !state.payloadHigh[base+1] ||
                state.pendingBuffer[base] || state.pendingBuffer[base+1] ||
                (offset&0x803) || offset+4*width>bytes || target+width>256) return false;
            for (UINT i=0;i<width;++i) if (state.pendingBuffer[target+i]) return false;
            // Snapshot every word before publishing overlapping destinations.
            // The complete instruction contributes one VM wait-counter age.
            const auto name="payloadLoad"+to_string(e.temp++);
            const auto type=width==1 ? std::string("uint") : "uint"+to_string(width);
            e.body+=type+" "+name+"="+type+"(";
            for (UINT i=0;i<width;++i) {
                if (i) e.body+=",";
                e.body+="inputPayload.words["+to_string(offset/4+i)+"]";
            }
            e.body+=");\n";
            e.PublishLoad(target,width,name);
            handled=true;
            return e.valid;
        } else return true;
        state.scc=state.uniformScc=false;
        state.knownScc=-1;
        return true;
    }

};

} // namespace pc_compat::native_shader
