#pragma once

#include "native_program.h"
#include "../compute/native_emitter.h"

#include <array>
#include <bit>
#include <string>

namespace pc_compat::native_shader {

// EXP's parameter and VINTRP's attribute are local to their own stage.
// Only the original signature row identifies the same data in both stages.
struct GraphicsLinkage {
    static constexpr UINT rowCount = 32;
    UINT rows = 0, flat = 0, address = 0, fetchCount = 0;
    std::array<UINT, rowCount> rowBySlot{};
    std::array<UINT, rowCount> maskBySlot{};

    bool Read(Bytes io, Stage stage)
    {
        using compute_detail::ReadPod;
        UINT count = 0;
        const bool outputs = stage != Stage::Pixel;
        if (outputs) {
            if (!ReadPod(io, 0x188, count)) return false;
            if (stage == Stage::Vertex && (!ReadPod(io, 0xc4, fetchCount) || fetchCount > rowCount))
                return false;
        } else {
            // SPI_PS_INPUT_ADDR allocates VGPRs in bit order. The only
            // barycentric pair used here is perspective center, in v0:v1.
            if (!ReadPod(io, 0x124, count) || !ReadPod(io, 0x134, address) ||
                (address & ~0x1f02u)) return false;
        }
        // One output register is reserved for SV_Position. This also
        // keeps UINT_MAX unambiguous as the PSO's empty-link sentinel.
        if (count >= rowCount) return false;
        for (UINT i = 0; i < count; ++i) {
            const auto e = io.subspan(outputs ? 0xc8 + 6*i : 0x24 + 8*i, outputs ? 6 : 8);
            const UINT row = e[1], slot = e[outputs ? 2 : 3];
            const UINT mask = outputs ? 15 : e[2];
            if (e[0] != 6 || row >= rowCount || slot >= rowCount || !mask || mask > 15 ||
                (outputs ? e[5] != 0 : e[7] > 2) || (rows & (1u << row)) || maskBySlot[slot])
                return false;
            if (!outputs) {
                if (e[7] & 1) flat |= 1u << row;
                else if (!(address & 2)) return false;
            }
            rows |= 1u << row;
            rowBySlot[slot] = row;
            maskBySlot[slot] = mask;
        }
        return true;
    }

    UINT Key() const { return rows ? rows : UINT_MAX; }

    // DXC assigns consecutive host registers in declaration order. Sort
    // by guest row independently of table order and instruction order.
    std::string Parameters(bool vertex) const
    {
        std::string result;
        for (UINT pending = rows; pending; pending &= pending-1) {
            const auto row = std::to_string(std::countr_zero(pending));
            if (!result.empty()) result += ",";
            if (vertex) result += "out ";
            else if (flat & (pending & (0u-pending))) result += "nointerpolation ";
            result += "float4 attr" + row + ":TEXCOORD" + row;
        }
        return result;
    }

    std::string PixelInputs(compute_detail::rdna::Emitter& e) const
    {
        auto parameters = Parameters(false);
        UINT next = (address & 2) ? 2 : 0;
        if (address & 0xf00) {
            if (!parameters.empty()) parameters += ",";
            parameters += "float4 pos:SV_Position";
            for (UINT i=0; i<4; ++i) if (address & (0x100u << i))
                e.Put(next++, std::string("asuint(pos.") + "xyzw"[i] + ")");
        }
        if (address & 0x1000) {
            if (!parameters.empty()) parameters += ",";
            parameters += "bool front:SV_IsFrontFace";
            e.Put(next, "uint(front)");
        }
        return parameters;
    }

    // The host IA performs the conversion specified by its input layout.
    // Match signature rows to the fetch program's actual VGPR assignments.
    // A semantic name comes from the container and must be an identifier.
    bool Fetch(Bytes io, Bytes container, compute_detail::rdna::Emitter& e,
               std::string& inputs, GraphicsSignature& signature) const
    {
        using compute_detail::ReadPod;
        Bytes table;
        UINT count = 0, start = 0, seen = 0;
        if (!fetchCount || !translated_shader_cache::detail::FindDxbcChunk(container,"ISG1",table) ||
            !ReadPod(table,0,count) || !ReadPod(table,4,start) || start != 8 || count > rowCount ||
            !compute_detail::ContainsRange(table.size(),start,count*32ull)) return false;
        for (UINT i=0; i<fetchCount; ++i) {
            const auto f = io.subspan(0x24 + i*5,5);
            if (f[0]!=6 || f[1]>=rowCount || !f[2] || f[2]>15 || f[3]<4 ||
                f[4]!=std::bit_width(UINT(f[2]))-1 || f[3]+f[4]>=256 || (seen & (1u<<f[1])))
                return false;
            seen |= 1u<<f[1];
            UINT covered=0;
            for (UINT j=0; j<count; ++j) {
                std::array<UINT,8> entry{};
                if (!ReadPod(table,start+j*32,entry)) return false;
                const auto [stream,name,index,system,type,row,masks,precision]=entry;
                const UINT mask=masks&255;
                if (row!=f[1] || !(mask&f[2])) continue;
                if (stream || system || type<1 || type>3 || mask>15 || precision ||
                    (mask&covered) || name<start+count*32 || name>=table.size()) return false;
                const UINT width=std::popcount(mask), low=std::countr_zero(mask);
                if ((mask>>low)!=(1u<<width)-1) return false;
                std::string semantic;
                for (size_t k=name; k<table.size() && table[k]; ++k) {
                    const auto ch=table[k];
                    if (semantic.size()>=255 || !((ch>='A' && ch<='Z') || (ch>='a' && ch<='z') ||
                        ch=='_' || (!semantic.empty() && ch>='0' && ch<='9'))) return false;
                    semantic += static_cast<char>(ch);
                }
                if (semantic.empty() || name+semantic.size()>=table.size()) return false;
                const auto id="a"+std::to_string(j);
                inputs += ",";
                inputs += type==1 ? "uint" : type==2 ? "int" : "float";
                inputs += std::to_string(width)+" "+id+":"+semantic+std::to_string(index);
                ++signature.inputElements;
                for (UINT k=0; k<width; ++k) {
                    if (!(f[2] & (1u<<(low+k)))) continue;
                    const UINT reg=f[3]+low+k;
                    if (e.state.v[reg]) return false;
                    e.Put(reg,"asuint("+id+"."+ "xyzw"[k]+")");
                    // S_SWAPPC's fetch shader issues VMEM reads. The
                    // caller still needs to wait before using the results.
                    e.state.pendingBuffer[reg]=1;
                }
                covered |= mask;
            }
            if ((f[2]&covered)!=f[2]) return false;
        }
        return true;
    }
};

} // namespace pc_compat::native_shader
