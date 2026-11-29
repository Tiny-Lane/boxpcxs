#pragma once

#include "../d3d12_xs_abi.h"

#include <cstddef>
#include <cstdint>

namespace pc_compat {

inline constexpr SIZE_T kScarlettGraphicsStreamSizeBytes   = 0x2B0u;

enum class BytecodeContainerKind : uint32_t {
    Empty = 0,
    Dxbc = 1,
    Dxil = 2,
    OpaqueOrNonDesktop = 3,
    StrippedConsoleDxilNobc = 4,
};

struct ShaderBytecodeInfo {
    BytecodeContainerKind container = BytecodeContainerKind::Empty;
};

struct ParsedScarlettGraphicsStream {
    HRESULT parseStatus = E_FAIL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicsDesc{};
    D3D12_DEPTH_STENCIL_DESC1 depthStencil1{};
    bool depthBoundsTestEnable = false;

    bool isAmplificationShader = false;
};

ShaderBytecodeInfo InspectShaderBytecode(const D3D12_SHADER_BYTECODE& bytecode) noexcept;

ParsedScarlettGraphicsStream ParseScarlettGraphicsPipelineStream(
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream) noexcept;

} // namespace pc_compat
