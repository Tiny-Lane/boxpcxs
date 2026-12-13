#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace pc_compat {

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
// Available only in the scoped D24 acceptance build. Counts successful native
// graphics PSOs from the owned IR, never legacy fallback or failed attempts.
[[nodiscard]] std::uint32_t OwnedDepthBlitIrPsoBuildsForTests() noexcept;
#endif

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
    static void RecordBlitFailureTelemetry() noexcept;

    // Sentinel for RecordBlit::dstStencilCurrentState indicating plane 1 shares dstCurrentState.
    static constexpr D3D12_RESOURCE_STATES kInheritDepthPlaneState =
        static_cast<D3D12_RESOURCE_STATES>(0x40000000);

    // Copies one entire D24 plane-0 subresource to a footprint and decodes it into
    // the effective typed UAV's encoding. Requires a DIRECT command list.
    // Restores both resource states and orders the UAV writes. On success it sets
    // the clobber flag, leaving it untouched on failure. Rebind the prior heaps,
    // compute root state, graphics descriptor tables and PSO before their next use.
    // The current predication applies to the copy and dispatch.
    [[nodiscard]] bool RecordD24Seed(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* depthSrc,
        ID3D12Resource* colourTwinDst,
        UINT srcSubresource,
        UINT dstSubresource,
        DXGI_FORMAT twinUavFormat,
        D3D12_RESOURCE_STATES srcCurrentState,
        D3D12_RESOURCE_STATES dstCurrentState,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outKeepAlive,
        bool* outClobberedComputeAndHeaps) noexcept;

    // Packs the twin into an entire D24 plane and copies it without rasterizing
    // samples into an open occlusion query. Restores resource states and never
    // touches stencil. The caller must restore compute state, heaps and PSO.
    [[nodiscard]] bool RecordD24Copy(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* depthDst,
        ID3D12Resource* colourTwinSrc,
        UINT dstSubresource,
        UINT srcSubresource,
        DXGI_FORMAT twinUavFormat,
        D3D12_RESOURCE_STATES dstCurrentState,
        D3D12_RESOURCE_STATES srcCurrentState,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outKeepAlive) noexcept;

    // Records a fullscreen depth-only triangle draw from colourTwinSrc (srcSubresource)
    // into plane 0 of depthDst (dstSubresource) using the effective typed UAV format.
    // Requires a DIRECT command list.
    // Leaves plane 0 in dstCurrentState, plane 1 (when depthDst has a stencil plane)
    // in dstStencilCurrentState (or dstCurrentState when kInheritDepthPlaneState),
    // and colourTwinSrc in srcCurrentState.
    // Clobbers descriptor heaps, graphics root sig, PSO, RTV/DSV, viewport, scissor, topology,
    // and resets VRS to 1x1 when supported; callers MUST restore active graphics state afterward.
    [[nodiscard]] bool RecordBlit(
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* depthDst,
        ID3D12Resource* colourTwinSrc,
        UINT dstSubresource,
        UINT srcSubresource,
        DXGI_FORMAT twinUavFormat,
        D3D12_RESOURCE_STATES dstCurrentState,
        D3D12_RESOURCE_STATES srcCurrentState,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outKeepAlive,
        D3D12_RESOURCE_STATES dstStencilCurrentState = kInheritDepthPlaneState) noexcept;

private:
    enum class BlitPsoKind : std::uint8_t { Float, U16, OwnedD24Float };

    struct CachedPso {
        BlitPsoKind kind = BlitPsoKind::Float;
        DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    };

    struct CachedSeedPso {
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    };

    HRESULT EnsureBaseInitialized() noexcept;
    ID3D12PipelineState* GetOrCreatePso(DXGI_FORMAT twinUavFormat, DXGI_FORMAT dsvFormat) noexcept;
    ID3D12PipelineState* GetOrCreateSeedPso(DXGI_FORMAT twinUavFormat) noexcept;
    ID3D12PipelineState* GetOrCreatePackPso(bool useU16Steps) noexcept;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> GetOrCreateTwinViews(
        ID3D12Resource& twin, DXGI_FORMAT format, UINT mips, UINT slices, bool unorderedAccess) noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    std::mutex mutex_;
    bool baseInitAttempted_ = false;
    bool vrsSupported_ = false;
    HRESULT baseInitStatus_ = E_PENDING;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig_;
    std::vector<uint8_t> vsBytecode_;
    std::vector<uint8_t> psFloatBytecode_;
    std::vector<uint8_t> psU16Bytecode_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap_;
    D3D12_CPU_DESCRIPTOR_HANDLE dsvCpuBase_{};
    UINT viewStep_ = 0u;
    std::vector<CachedPso> cachedPsos_;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> seedRootSig_;
    std::vector<CachedSeedPso> seedPsos_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> packRootSig_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> packPsos_[2];
};

} // namespace pc_compat
