#pragma once

#include <d3d12.h>

#include <cstdint>
#include <span>
#include <string>

namespace pc_compat::test_fixtures::graphics_mask_pair {

// Cold-only author-owned typed program. This lowers actual stages to HLSL;
// it does not compile or sign them and does not consume old package bytes.
[[nodiscard]] HRESULT BuildGraphicsMaskSources(std::string& vs, std::string& ps) noexcept;

// The host supplies the canonical empty IA root and official signed stages.
// The static input layout outlives the desc; the caller owns root and stage bytes.
[[nodiscard]] HRESULT MakeGraphicsMaskDesc(
    ID3D12RootSignature* root,
    std::span<const std::uint8_t> vertex,
    std::span<const std::uint8_t> pixel,
    UINT8 writeMask,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& out) noexcept;

struct MaskPairEvidence {
    UINT drawCalls = 0u;
    UINT checkedVisibleSamples = 0u;
    UINT checkedClearPixels = 0u;
    UINT64 completedFence = 0u;
};

// One private test process, one DIRECT list/queue/fence. The caller provides
// two real native PSOs and owns both through completion. If a submitted queue
// cannot be confirmed complete, the private proof process exits without unsafe
// resource unwinding. This function never creates or loads a PSO.
[[nodiscard]] HRESULT DrawGraphicsMaskPair(
    ID3D12Device* device, ID3D12RootSignature* root, ID3D12PipelineState* all,
    ID3D12PipelineState* red, MaskPairEvidence& out) noexcept;

} // namespace pc_compat::test_fixtures::graphics_mask_pair
