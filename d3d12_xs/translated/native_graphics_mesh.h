#pragma once

#include "native_graphics_io.h"

namespace pc_compat::native_shader {

// NGG exports one vertex and one primitive per participating group lane.
// The record describes capacity. GS_ALLOC_REQ supplies the number of
// valid entries. An unknown allocation cannot use capacity as a substitute.
struct MeshExports {
    UINT lanes=0, maxVertices=0, maxPrimitives=0, vertices=0, primitives=0;
    bool indices=false;

    bool Prepare(compute_detail::rdna::Emitter& e, Bytes psv)
    {
        using compute_detail::ReadPod;
        const auto io=e.program.io;
        std::array<uint16_t,4> limits{};
        UINT clip=0, lds=0;
        if (!ReadPod(io,0x448,limits) || !ReadPod(io,0x194,clip) || clip ||
            !ReadPod(e.program.payload,e.program.record+76,lds) || lds) return false;
        lanes=limits[0];
        maxVertices=limits[1];
        maxPrimitives=limits[2];
        const UINT topology=limits[3]>>8;
        if (!lanes || lanes>128 || !maxVertices || maxVertices>256 ||
            !maxPrimitives || maxPrimitives>256 || topology!=2) return false;
        if (!psv.empty()) {
            UINT size=0, bounds=0;
            std::array<UINT,3> group{};
            if (!ReadPod(psv,0,size) || size<48 || !ReadPod(psv,16,bounds) ||
                (bounds&65535)!=maxVertices || (bounds>>16)!=maxPrimitives ||
                !ReadPod(psv,40,group) || group!=std::array<UINT,3>{lanes,1,1}) return false;
        }
        e.threads=lanes;
        return true;
    }

    bool Instruction(compute_detail::rdna::Emitter& e, UINT op)
    {
        using std::to_string;
        if (op==0xbf900009) { // S_SENDMSG GS_ALLOC_REQ
            if (vertices || !e.state.m0 || (*e.state.m0&~0x7ff7ffu)) return false;
            vertices=*e.state.m0 & 2047;
            primitives=(*e.state.m0>>12)&2047;
            if (!vertices || vertices>maxVertices || vertices>lanes ||
                !primitives || primitives>maxPrimitives || primitives>lanes) return false;
            e.body+="SetMeshOutputCounts("+to_string(vertices)+","+to_string(primitives)+");\n";
            return true;
        }
        if ((op&0xffffff00)==0xbefc0300 || (op>>23)==0x175)
            return e.Instruction(op) && e.valid;
        if ((op>>16)==0xd765 || (op>>16)==0xd766) {
            // A constant mask counts prior guest lanes, even when the
            // host wave width differs. Never read an implicit host ballot.
            UINT arg=0;
            return compute_detail::ReadPod(e.code,e.pc*4,arg) && (arg&511)==193 &&
                   e.Vector(op) && e.valid;
        }
        if ((op&0xfe01ffff)==0x7e000505 && !e.state.v[5]) {
            // V5 on entry carries the group's base through READFIRSTLANE.
            // It is not an ordinary per-lane input.
            const UINT dst=(op>>17)&255;
            if (dst>=106 || e.state.pendingScalar[dst]) return false;
            e.state.s[dst]=compute_detail::rdna::Data;
            e.body+=e.S(dst)+"=group.x*"+e.Bits(lanes)+";\n";
            return true;
        }
        return false;
    }

    bool ExportIndices(compute_detail::rdna::Emitter& e, const std::string& packed)
    {
        if (indices || !primitives) return false;
        indices=true;
        // Each ten-bit corner indexes this group's emitted vertices.
        // Bit 31 requests culling. Keep culled indices in range too.
        e.body+="if(lane<"+e.Bits(primitives)+"){uint word="+packed+
                ";uint3 tri=uint3(word,word>>10,word>>20)&1023u;"
                "primitive[lane].culled=(word>>31)!=0||any(tri>="+e.Bits(vertices)+");"
                "corners[lane]=min(tri,"+e.Bits(vertices-1)+");}\n";
        return true;
    }

    std::string Entry(const GraphicsLinkage& linkage) const
    {
        using std::to_string;
        std::string text="struct Vertex{";
        for (UINT pending=linkage.rows;pending;pending&=pending-1) {
            const auto row=to_string(std::countr_zero(pending));
            text+="float4 attr"+row+":TEXCOORD"+row+";";
        }
        text+="float4 pos:SV_Position;};struct Primitive{bool culled:SV_CullPrimitive;};\n";
        text+="[outputtopology(\"triangle\")][numthreads("+to_string(lanes)+",1,1)]"
              "void main(uint3 group:SV_GroupID,uint lane:SV_GroupIndex,"
              "out vertices Vertex result["+to_string(maxVertices)+"],"
              "out indices uint3 corners["+to_string(maxPrimitives)+"],"
              "out primitives Primitive primitive["+to_string(maxPrimitives)+"])";
        return text;
    }
};

} // namespace pc_compat::native_shader
