#pragma once

#include "../compute/compute_internal.h"

#include <bit>

namespace pc_compat::native_shader {

using Bytes = std::span<const uint8_t>;
using HostCode = std::shared_ptr<const std::vector<uint8_t>>;
enum class Stage : UINT { Pixel = 0, Vertex = 1, Compute = 5 };

// Offsets belong to the decompressed payload. Keep the allocation alive
// until all stage metadata has been validated and consumed.
struct Program {
    std::vector<uint8_t> storage;
    Bytes payload, code, io;
    uint64_t record = 0;
    UINT resources = 0;
};

HRESULT Unpack(Bytes part, Stage stage, Program& out);
HRESULT Compile(std::string source, Stage stage, bool heapIndexed, HostCode& out);
bool TranslateGraphics(const D3D12_SHADER_BYTECODE& bc, Stage stage, HostCode& out, UINT& varyingRow) noexcept;

// Inline operands are register bit patterns. A later instruction decides
// whether to interpret those bits as an integer or a floating-point value.
inline bool InlineBits(UINT src, UINT& bits) noexcept
{
    constexpr float values[] = {0.5f, -0.5f, 1.f, -1.f, 2.f, -2.f, 4.f, -4.f};
    if (src >= 128 && src <= 192) bits = src - 128;
    else if (src >= 193 && src <= 208) bits = 192u - src;
    else if (src >= 240 && src < 248) bits = std::bit_cast<UINT>(values[src - 240]);
    else if (src == 248) bits = 0x3e22f983u; // GFX10 inline 1/(2*pi)
    else return false;
    return true;
}

// A VOP3 nop may encode a single trailing literal shared by its operands.
inline bool SkipVectorNop(Bytes code, size_t& at) noexcept
{
    UINT operand = 0;
    if (!compute_detail::ReadPod(code, at + 4, operand)) return false;
    at += 4;
    if ((operand & 511) == 255 || ((operand >> 9) & 511) == 255 ||
        ((operand >> 18) & 511) == 255) at += 4;
    return at < code.size();
}

} // namespace pc_compat::native_shader
