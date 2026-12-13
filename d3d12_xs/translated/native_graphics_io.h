#pragma once

#include "native_program.h"

#include <array>
#include <bit>
#include <string>

namespace pc_compat::native_shader {

// EXP's parameter and VINTRP's attribute are local to their own stage.
// Only the original signature row identifies the same data in both stages.
struct GraphicsLinkage {
    static constexpr UINT rowCount = 32;
    UINT rows = 0;
    std::array<UINT, rowCount> rowBySlot{};
    std::array<UINT, rowCount> maskBySlot{};

    bool Read(Bytes io, bool vertex)
    {
        using compute_detail::ReadPod;
        UINT count = 0, inputs = 0;
        if (vertex) {
            // The vertex ID is provided without a fetch shader.
            if (!ReadPod(io, 0xc4, inputs) || inputs || !ReadPod(io, 0x188, count)) return false;
        } else {
            // Perspective center is the sole enabled barycentric pair, v0:v1.
            if (!ReadPod(io, 0x124, count) || !ReadPod(io, 0x134, inputs) ||
                (count && inputs != 2)) return false;
        }
        // One output register is reserved for SV_Position. This also
        // keeps UINT_MAX unambiguous as the PSO's empty-link sentinel.
        if (count >= rowCount) return false;
        for (UINT i = 0; i < count; ++i) {
            const auto entry = io.subspan(vertex ? 0xc8 + 6*i : 0x24 + 8*i, vertex ? 6 : 8);
            const UINT row = entry[1], slot = entry[vertex ? 2 : 3];
            const UINT mask = vertex ? 15 : entry[2] & 15;
            // Require ordinary generic rows. Flat and packed forms need
            // different linkage and must not alias these float4 semantics.
            if (entry[0] != 6 || row >= rowCount || slot >= rowCount || !mask ||
                (vertex ? entry[5] != 0 : (entry[7] & 0x19) != 0) ||
                (rows & (1u << row)) || maskBySlot[slot]) return false;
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
            result += "float4 attr" + row + ":TEXCOORD" + row;
        }
        return result;
    }
};

} // namespace pc_compat::native_shader
