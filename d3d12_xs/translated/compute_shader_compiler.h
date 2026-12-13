#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {

// Input must be generated from the checked instruction IR, never guest text.
HRESULT CompileNativeSource(std::string_view source, const wchar_t* profile, std::vector<uint8_t>& dxil) noexcept;

// The opt-in internal trial owns one exact shader and its fixed t0/u0 root.
// Counts are attempts in this call; on failure both byte vectors stay empty.
struct CompiledTrialRecipe {
    std::vector<std::uint8_t> signedDxil;
    std::vector<std::uint8_t> serializedRoot;
    std::uint32_t lowerCalls = 0;
    std::uint32_t compileCalls = 0;
    std::uint32_t validateCalls = 0;
};

[[nodiscard]] HRESULT CompileFixedRecipe(CompiledTrialRecipe&) noexcept;

// The caller has checked the identity of the privately published recipe.
// Recheck signed bytes and the exact canonical root without lowering/compiling.
[[nodiscard]] HRESULT RestoreFixedRecipe(std::span<const std::uint8_t> shader,
    std::span<const std::uint8_t> root, CompiledTrialRecipe&) noexcept;

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
// Only for the fixed, owned depth-blit emitter. Publish both stages or neither.
struct SignedDepthBlitStages {
    std::vector<std::uint8_t> vertex;
    std::vector<std::uint8_t> pixel;
};

[[nodiscard]] HRESULT CompileDepthBlitStages(std::string_view vertexHlsl,
    std::string_view pixelHlsl, SignedDepthBlitStages&) noexcept;
#endif

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
// Only the fixed, owned SeedFloat32 emitter. On failure the output is empty.
[[nodiscard]] HRESULT CompileDepthSeedFloat32(std::string_view hlsl,
    std::vector<std::uint8_t>& out) noexcept;
#endif

#if defined(PC_COMPAT_ENABLE_OWNED_GRAPHICS_MASK_PROOF)
// This isolated proof only consumes the fixed independent graphics IR pair.
// Both vectors stay empty on failure; counts are actual API attempts.
struct SignedGraphicsMaskStages {
    std::vector<std::uint8_t> vertex, pixel;
    std::uint32_t compileCalls = 0;
    std::uint32_t validateCalls = 0;
};

[[nodiscard]] HRESULT CompileGraphicsMaskStages(std::string_view vs, std::string_view ps,
    SignedGraphicsMaskStages&) noexcept;
// Replay independently validates identity and shape without constructing a compiler.
[[nodiscard]] HRESULT ValidateGraphicsMaskStages(std::span<const std::uint8_t> vs,
    std::span<const std::uint8_t> ps, std::uint32_t& validateCalls) noexcept;
#endif

} // namespace pc_compat::translated_shader_cache::owned_cpp_compute
