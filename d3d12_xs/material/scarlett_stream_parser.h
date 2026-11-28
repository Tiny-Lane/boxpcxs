#pragma once

#include "../d3d12_xs_abi.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace pc_compat {

inline constexpr SIZE_T kScarlettGraphicsStreamSizeBytes   = 0x2B0u;
inline constexpr SIZE_T kScarlettPsoInlineHeaderOffset     = 0x010u;
inline constexpr SIZE_T kScarlettPsoInlineHeaderBytes      = 0x020u;
inline constexpr SIZE_T kScarlettCmdListPsoShadowOffset    = 0x544u;
inline constexpr SIZE_T kScarlettCmdListMinSafeObjectBytes = 0x564u;

enum class BytecodeContainerKind : uint32_t {
    Empty = 0,
    Dxbc = 1,
    Dxil = 2,
    OpaqueOrNonDesktop = 3,
    StrippedConsoleDxilNobc = 4,
};

struct ShaderBytecodeInfo {
    BytecodeContainerKind container = BytecodeContainerKind::Empty;
    size_t byteLength = 0u;
    bool hasDxbcHashChunk = false;
    bool hasPrivChunk = false;
    bool hasDxilBitcode = false;
    bool isStrippedNobc = false;
    std::array<uint8_t, 16> dxbcHash{};
    std::array<uint8_t, 32> sha256{};
};

struct ParsedScarlettGraphicsStream {
    HRESULT parseStatus = E_FAIL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicsDesc{};
    D3D12_DEPTH_STENCIL_DESC1 depthStencil1{};
    bool depthBoundsTestEnable = false;

    bool isMeshShader = false;
    bool isAmplificationShader = false;
    bool hasUnsupportedStages = false;

    ShaderBytecodeInfo vsInfo{};
    ShaderBytecodeInfo psInfo{};
};

ShaderBytecodeInfo InspectShaderBytecode(const D3D12_SHADER_BYTECODE& bytecode) noexcept;

ParsedScarlettGraphicsStream ParseScarlettGraphicsPipelineStream(
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream) noexcept;

} // namespace pc_compat
