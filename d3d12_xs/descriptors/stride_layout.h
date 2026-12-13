#pragma once
#include <cstdint>

namespace pc_compat::stride_layout {
// t255 contains direct, leased and auxiliary slots. Only the prefix
// recorded in the trailer can be addressed by a guest heap byte offset.
inline constexpr uint32_t slots = 1u << 21;
inline constexpr uint32_t directCountOffset = slots * sizeof(uint32_t);
inline constexpr uint32_t bytes = directCountOffset + sizeof(uint32_t);
} // namespace pc_compat::stride_layout
