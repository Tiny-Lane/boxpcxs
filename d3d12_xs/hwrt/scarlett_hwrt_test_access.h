#pragma once

#include "scarlett_hwrt.h"

namespace pc_compat::hwrt {

// Test-only declarations for HWRT helpers exercised directly by tests.
// Production code does not call these free functions; it uses the
// ScarlettHwRtManager members and the internal CPU helpers in
// scarlett_hwrt.cpp instead.
[[nodiscard]] bool DecodeMeshletIndexBuffer(
    uint64_t ibVa,
    uint32_t indexCount,
    uint32_t vertexCount,
    uint64_t rawVertexStride,
    uint16_t* outIndices,
    uint32_t maxIndices,
    uint32_t& outIndexCount) noexcept;
[[nodiscard]] std::string_view RemapInstancesShaderHlsl() noexcept;
[[nodiscard]] uint32_t HashConsoleAsVa(uint64_t consoleVa) noexcept;
[[nodiscard]] bool ResolveConsoleBuffer(
    ID3D12Device* device,
    void* scarlettCmdList,
    uint64_t consoleVa,
    uint64_t requiredBytes,
    ResolvedHostBuffer& out) noexcept;
void EmitPostbuildInfos(
    ID3D12Device* device,
    void* scarlettCmdList,
    D3D12_GPU_VIRTUAL_ADDRESS asGpuVa,
    uint64_t resultMaxSize,
    const XboxPostbuildDesc* descs,
    uint32_t numDescs) noexcept;

} // namespace pc_compat::hwrt
