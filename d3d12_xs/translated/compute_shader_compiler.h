#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {

// Include helper declarations and the entry point in the same source
// budget as the lowered instructions. The signed DXIL has a separate cap.
inline constexpr std::size_t kMaxNativeSourceBytes = 2u * 1024u * 1024u;

// A device holds an idle lease across batches. DLLs load lazily on first
// compilation. Each job holds a lease until it releases all DXC interfaces.
struct NativeCompilerModules;
[[nodiscard]] std::shared_ptr<NativeCompilerModules> AcquireNativeCompilerModules();

// Which step failed. Only DxcCompile/DxcOutput describe the source itself;
// SdkOpen and Validator describe the toolchain and must not be remembered
// per source.
enum class NativeCompileFailureClass : uint8_t {
    None,
    SdkOpen,
    DxcCompile,
    DxcOutput,
    Validator,
};

// Input must be generated from the checked instruction IR, never guest text.
HRESULT CompileNativeSource(std::string_view source, const wchar_t* profile, std::vector<uint8_t>& dxil,
                            NativeCompileFailureClass* failureClass = nullptr) noexcept;

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
// Only for the fixed, owned depth-blit emitter. Publish both stages or neither.
struct SignedDepthBlitStages {
    std::vector<std::uint8_t> vertex;
    std::vector<std::uint8_t> pixel;
};

[[nodiscard]] HRESULT CompileDepthBlitStages(std::string_view vertexHlsl,
    std::string_view pixelHlsl, SignedDepthBlitStages&) noexcept;
#endif

} // namespace pc_compat::translated_shader_cache::owned_cpp_compute
