#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "../common/scarlett_native_unwrap.h"

namespace pc_compat::ffx_xbox {

struct FallbackDescriptorPage;
class FallbackDispatchBinding;

struct FfxInputScratch {
    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
    D3D12_RESOURCE_DESC desc{};
};

HRESULT PinFfxRecordingLeaseModule() noexcept;

// Uses the enclosing FFX context's mutex. Wrapped recordings retain their
// binding and resources independently of this pool until GPU retirement.
class FfxNativeComputePasses {
public:
    FfxNativeComputePasses();
    ~FfxNativeComputePasses() noexcept;

    HRESULT RecordFallbackUpscaleLocked(
        ID3D12Device* nativeDevice,
        ID3D12GraphicsCommandList* cmdList,
        IScarlettExternalRecordingLifetime* recordingLifetime,
        ID3D12Resource* srcColor, const D3D12_RESOURCE_DESC& srcDesc,
        DXGI_FORMAT srcViewFormat, D3D12_RESOURCE_STATES srcRestingState,
        ID3D12Resource* dstUavTarget, const D3D12_RESOURCE_DESC& dstDesc,
        D3D12_RESOURCE_STATES dstRestingState, ID3D12Resource* finalOutput,
        uint32_t renderW, uint32_t renderH, uint32_t outputW, uint32_t outputH,
        bool enableSharpening, float sharpness, bool emitTrailingUavBarrier) noexcept;
    HRESULT UnpackInputLocked(
        ID3D12Device* nativeDevice, PfnBoxPcXsTagUpscalerResourceV1 tagUpscalerResource,
        ID3D12GraphicsCommandList* cmdList, IScarlettExternalRecordingLifetime* recordingLifetime,
        IScarlettExternalPassResourceScope* resourceScope,
        ID3D12Resource* source, const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES sourceState, bool packedHdr, FfxInputScratch& scratch) noexcept;

private:
    template<typename T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    bool EnsureComputeRootLocked(ID3D12Device* nativeDevice) noexcept;
    bool EnsureComputePipelineLocked(
        ID3D12Device* nativeDevice, ComPtr<ID3D12PipelineState>& pso, D3D12_SHADER_BYTECODE shader) noexcept;
    HRESULT AcquireComputeBindingLocked(
        ID3D12Device* nativeDevice,
        IScarlettExternalRecordingLifetime* recordingLifetime, ID3D12PipelineState* pso,
        ID3D12Resource* srcColor, DXGI_FORMAT srvFormat,
        ID3D12Resource* dstUavTarget, DXGI_FORMAT uavFormat,
        ID3D12Resource* finalOutput, ComPtr<FallbackDispatchBinding>& out) noexcept;

    // Pipelines are created only when a recording first needs them.
    ComPtr<ID3D12RootSignature> computeRootSig;
    ComPtr<ID3D12PipelineState> fallbackPso;
    ComPtr<ID3D12PipelineState> depthUnpackPso;
    ComPtr<ID3D12PipelineState> hdrUnpackPso;
    UINT fallbackDescInc = 0u;
    std::vector<std::shared_ptr<FallbackDescriptorPage>> fallbackDescriptorPages;
    std::shared_ptr<FallbackDescriptorPage> nativeFallbackLastPage;
    std::map<std::pair<uint64_t, uint64_t>, ComPtr<FallbackDispatchBinding>> nativeFallbackBindings;
};

} // namespace pc_compat::ffx_xbox
