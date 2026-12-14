#pragma once
#include <cstdint>

namespace pc_compat::stride_layout {
// t255 contains direct, leased and auxiliary slots. Only the prefix
// recorded in the trailer can be addressed by a guest heap byte offset.
// Bit 30 alone is unused by buffer strides (signed sets both high bits).
inline constexpr uint32_t texture2D = 1u << 30;
// Keep the reserved 01 class in bits 31:30 and typedSrv clear. Bit
// 28 is outside the legal buffer-stride range and distinguishes a line.
inline constexpr uint32_t texture1D = texture2D | (1u << 28);
// Bits 31:30 retain UINT/SINT. A typed SRV needs a separate bit:
// an untagged float stride is indistinguishable from a RAW projection
// of a structure of that size. UAVs never set this bit.
inline constexpr uint32_t typedSrv = 1u << 29;
inline constexpr uint32_t elementBytes = typedSrv-1;
// Only resolved SRV/UAV metadata may use this test. Pending raw
// descriptors store a heap identity in the same token field.
constexpr bool IsBuffer(uint32_t encoded) noexcept
{
    return encoded != 0 && encoded != texture2D && encoded != texture1D;
}

inline constexpr uint32_t slots = 1u << 21;
inline constexpr uint32_t directCountOffset = slots * sizeof(uint32_t);
inline constexpr uint32_t bytes = directCountOffset + sizeof(uint32_t);
} // namespace pc_compat::stride_layout
