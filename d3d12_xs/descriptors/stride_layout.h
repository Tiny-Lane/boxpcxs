#pragma once
#include <cstdint>

namespace pc_compat::stride_layout {
// t255 contains direct, leased and auxiliary slots. Only the prefix
// recorded in the trailer can be addressed by a guest heap byte offset.
// Bit 30 alone is unused by buffer strides (signed sets both high bits).
inline constexpr uint32_t texture2D = 1u << 30;
// Only resolved SRV/UAV metadata may use this test. Pending raw
// descriptors store a heap identity in the same token field.
constexpr bool IsBuffer(uint32_t encoded) noexcept
{
    return encoded != 0 && encoded != texture2D;
}

inline constexpr uint32_t slots = 1u << 21;
inline constexpr uint32_t directCountOffset = slots * sizeof(uint32_t);
inline constexpr uint32_t bytes = directCountOffset + sizeof(uint32_t);
} // namespace pc_compat::stride_layout
