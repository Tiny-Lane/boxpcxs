#pragma once

#include <string>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {

enum class DepthSeedIrStatus { Success, Unsupported, OutOfMemory };

// Lowers the fixed D24 plane-to-R32_FLOAT seed. No caller-supplied program.
[[nodiscard]] DepthSeedIrStatus LowerDepthSeedFloat32(std::string& out) noexcept;

} // namespace pc_compat::translated_shader_cache::owned_cpp_compute
