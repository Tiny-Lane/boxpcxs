#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace pc_compat {

// Clean-room fullscreen depth-plane blit pass for console DEPTH_STENCIL | UNORDERED_ACCESS
// textures. Desktop D3D12 forbids UAV writes directly to depth-stencil resources, so compute
// shaders write to a colour twin texture (R32_TYPELESS or R16_TYPELESS) and this pass copies
// plane 0 back into the depth plane via SV_Depth with DepthFunc=ALWAYS and StencilEnable=FALSE.
class ScarlettDepthPlaneBlitPass final {
public:
    struct TelemetrySnapshot {
        uint64_t depthBlits = 0ull;
        uint64_t singlePlaneCopies = 0ull;
        uint64_t stencilCopies = 0ull;
        uint64_t blitFailures = 0ull;
    };

    explicit ScarlettDepthPlaneBlitPass(ID3D12Device* device) noexcept;
    ~ScarlettDepthPlaneBlitPass() noexcept = default;

    ScarlettDepthPlaneBlitPass(const ScarlettDepthPlaneBlitPass&) = delete;
    ScarlettDepthPlaneBlitPass& operator=(const ScarlettDepthPlaneBlitPass&) = delete;

    [[nodiscard]] static std::shared_ptr<ScarlettDepthPlaneBlitPass> AcquireForDevice(
        ID3D12Device* device) noexcept;
    static void ReleaseForDevice(ID3D12Device* device) noexcept;

    [[nodiscard]] static TelemetrySnapshot SnapshotGlobalTelemetry() noexcept;
    static void RecordSinglePlaneCopyTelemetry() noexcept;
    static void RecordStencilCopyTelemetry() noexcept;

    // Records a fullscreen depth-only triangle draw from colourTwinSrc (srcSubresource)
    // into plane 0 of depthDst (dstSubresource). Requires a DIRECT command list.
    // Leaves both resources in their original states (dstCurrentState / srcCurrentState).
    // Clobbers descriptor heaps, graphics root sig, PSO, RTV/DSV, viewport, scissor, topology;
    // callers MUST restore active command-list graphics state and descriptor heaps afterward.
    [[nodiscard]] bool RecordBlit(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* depthDst,
        ID3D12Resource* colourTwinSrc,
        UINT dstSubresource,
        UINT srcSubresource,
        D3D12_RESOURCE_STATES dstCurrentState,
        D3D12_RESOURCE_STATES srcCurrentState,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outKeepAlive) noexcept;

private:
    struct CachedPso {
        bool useU16Steps = false;
        DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    };

    HRESULT EnsureBaseInitialized() noexcept;
    ID3D12PipelineState* GetOrCreatePso(bool useU16Steps, DXGI_FORMAT dsvFormat) noexcept;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> GetOrCreateTwinViews(
        ID3D12Resource& twin, DXGI_FORMAT format, UINT mips, UINT slices) noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    std::mutex mutex_;
    bool baseInitAttempted_ = false;
    HRESULT baseInitStatus_ = E_PENDING;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig_;
    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob_;
    Microsoft::WRL::ComPtr<ID3DBlob> psFloatBlob_;
    Microsoft::WRL::ComPtr<ID3DBlob> psU16Blob_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap_;
    D3D12_CPU_DESCRIPTOR_HANDLE dsvCpuBase_{};
    UINT srvStep_ = 0u;
    std::vector<CachedPso> cachedPsos_;
};

} // namespace pc_compat
