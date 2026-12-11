#pragma once

#include <array>
#include <d3d12.h>
#include <wrl/client.h>

#include "../common/scarlett_native_unwrap.h"
#include "ffx_xbox_abi.h"

namespace pc_compat::ffx_xbox {

DXGI_FORMAT SanitizeScarlettDxgiFormat(DXGI_FORMAT fmt) noexcept;
DXGI_FORMAT ResolveUavCompatibleFormat(DXGI_FORMAT fmt) noexcept;
DXGI_FORMAT ResolveSrvCompatibleFormat(DXGI_FORMAT fmt) noexcept;
bool IsSrgbFormat(DXGI_FORMAT fmt) noexcept;
bool NeedsPackedHdrUnpack(DXGI_FORMAT storage, const FfxApiResource& input) noexcept;
D3D12_RESOURCE_STATES FfxStateToD3D12State(uint32_t ffxState) noexcept;
bool IsD3D12StateComputeReadable(D3D12_RESOURCE_STATES state) noexcept;

FfxApiResource BuildRefreshedFfxResourceFromDesc(
    ID3D12Resource* nativeRes, const D3D12_RESOURCE_DESC& desc,
    uint32_t ffxState, bool isDepth, bool isUavOutput = false,
    uint32_t callerFfxFormatHint = FFX_API_SURFACE_FORMAT_UNKNOWN) noexcept;
FfxApiResource BuildRefreshedFfxResource(
    ID3D12Resource* nativeRes,
    uint32_t ffxState, bool isDepth, bool isUavOutput = false,
    uint32_t callerFfxFormatHint = FFX_API_SURFACE_FORMAT_UNKNOWN) noexcept;

bool EnsureUpscalerTexture(
    ID3D12Device* nativeDevice, PfnBoxPcXsTagUpscalerResourceV1 tagUpscalerResource,
    Microsoft::WRL::ComPtr<ID3D12Resource>& scratch, D3D12_RESOURCE_DESC& desc,
    uint32_t width, uint32_t height, DXGI_FORMAT format,
    D3D12_RESOURCE_STATES initialState) noexcept;

// Raw lists need local resting-state restoration. Wrapped lists hand the
// same transitions to the host resource scope instead.
struct ScopedFfxResourceStates {
    uint32_t PrepareInput(ID3D12Resource* res, uint32_t currentFfxState) noexcept;
    uint32_t PrepareUavOutput(ID3D12Resource* res, uint32_t currentFfxState,
                              bool emitTrailingUavIfAlreadyUav) noexcept;
    void Enter(ID3D12GraphicsCommandList* cmdList) noexcept;
    void EmitTrailingUavIfNeeded(ID3D12GraphicsCommandList* cmdList) noexcept;
    void Exit() noexcept;
    ~ScopedFfxResourceStates() noexcept;

private:
    struct Entry {
        ID3D12Resource* resource = nullptr;
        D3D12_RESOURCE_STATES before = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES during = D3D12_RESOURCE_STATE_COMMON;
    };
    std::array<Entry, 8u> transitions{};
    UINT count = 0u;
    ID3D12Resource* trailingUavResource = nullptr;
    ID3D12GraphicsCommandList* enteredList = nullptr;

};

} // namespace pc_compat::ffx_xbox
