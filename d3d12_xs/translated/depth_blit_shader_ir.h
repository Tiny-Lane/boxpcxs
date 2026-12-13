#pragma once

#include <cstdint>
#include <string>

namespace pc_compat::translated_shader_cache::owned_depth_blit {

struct DepthBlitShaderText {
    std::string vertex;
    std::string pixel;
};

enum class DepthBlitLowerStatus : std::uint8_t { Success, Unsupported, OutOfMemory };

// Lower only the owned D24 float-twin depth-writeback pair. Produces HLSL for
// vs_main and ps_main, not PSO state or bytecode. No caller-supplied shader,
// bindings or format. A failure leaves both outputs empty.
[[nodiscard]] DepthBlitLowerStatus LowerD24FloatDepthBlit(DepthBlitShaderText& out) noexcept;

} // namespace pc_compat::translated_shader_cache::owned_depth_blit
