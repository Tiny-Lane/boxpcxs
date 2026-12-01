#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../scarlett_translated_shader_cache.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <mutex>

namespace pc_compat {

// Clean-room screen-space indirect lighting and volumetric fog compensation
// pass for compute pipelines when hardware/BVH ray-tracing writes are not
// producing hits yet. Compiles minimal SM 5.1 compute shaders at runtime via
// dynamically loaded System32 d3dcompiler_47.dll (zero static d3d12.lib or
// d3dcompiler.lib imports).
class ScarlettTranslatedAmbientPass final {
public:
    using Role = translated_shader_cache::AmbientPassRole;

    struct TableSlotRef {
        uint8_t rootParam = 0u;
        uint32_t dwordOffset = 0u;

        [[nodiscard]] constexpr uint32_t DescriptorIndex() const noexcept
        {
            return dwordOffset / 8u;
        }
    };

    // Title compute root-table offsets (root parameter index, dword offset).
    static constexpr TableSlotRef kRadianceTarget{1u, 16u};      // CS_CacheScreenSpaceRadiance UAV (R11G11B10_FLOAT 2D)
    static constexpr TableSlotRef kResolveLightTarget{1u, 176u}; // CS_ScreenProbes_TemporalResolve UAV (R32_UINT / R9G9B9E5 2D)
    static constexpr TableSlotRef kResolveDepthSource{0u, 464u}; // CS_ScreenProbes_TemporalResolve SRV (depth 2D)
    static constexpr TableSlotRef kAirVolumeTarget{1u, 32u};     // CS_AccumulateLocalLightInscatteringVolume UAV (R11G11B10_FLOAT 3D)

    struct Views {
        D3D12_GPU_DESCRIPTOR_HANDLE imageHandle{};
        D3D12_GPU_DESCRIPTOR_HANDLE depthHandle{};
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t depthSlices = 1u;
    };

    struct TelemetrySnapshot {
        uint64_t radiance = 0ull;
        uint64_t resolve = 0ull;
        uint64_t air = 0ull;
        uint64_t matchedPso = 0ull;
        uint64_t dispatchesSeen = 0ull;
        uint64_t indirectSeen = 0ull;
        uint64_t resolveFail = 0ull;
        uint64_t shapeFail = 0ull;
        uint64_t noHistorySkip = 0ull; // Legacy field. GPU history skips have no CPU count.
        uint64_t leftOutRtResolvePso = 0ull;
        uint64_t leftOutActivateRaysPso = 0ull;
        uint64_t leftOutDispatches = 0ull;
        bool active = false;
    };

    using RetainObjectFn = bool (*)(void* ctx, IUnknown* obj) noexcept;

    explicit ScarlettTranslatedAmbientPass(ID3D12Device* device) noexcept;
    ~ScarlettTranslatedAmbientPass() = default;

    ScarlettTranslatedAmbientPass(const ScarlettTranslatedAmbientPass&) = delete;
    ScarlettTranslatedAmbientPass& operator=(const ScarlettTranslatedAmbientPass&) = delete;

    // Checks PC_COMPAT_D3D12_AMBIENT_ESTIMATE when BVH traversal is disabled.
    [[nodiscard]] static bool ShouldRunForBvhState(bool bvhEnabled) noexcept;

    [[nodiscard]] static std::shared_ptr<ScarlettTranslatedAmbientPass> AcquireForDevice(
        ID3D12Device* device) noexcept;
    static void ReleaseForDevice(ID3D12Device* device) noexcept;

    [[nodiscard]] static TelemetrySnapshot SnapshotGlobalTelemetry() noexcept;

    static void NoteMatchedPso(Role role) noexcept;
    static void NoteDispatchSeen(bool isIndirect) noexcept;
    static void NoteResolveFail() noexcept;
    static void NoteShapeFail() noexcept;
    static void NoteLeftOutPso(translated_shader_cache::LeftOutComputeFamily family) noexcept;
    static void NoteLeftOutDispatch() noexcept;

    // Starts fresh history for subsequent recordings. Lists already holding
    // history resources can still execute against their original buffers.
    void InvalidateHistory() noexcept;

    // Records the compensation compute pass immediately after the title's
    // matching compute dispatch (with the title's shader-visible CBV_SRV_UAV
    // heap still bound). The caller must retain the supplied objects through
    // command-list execution. Ambient GPU work must be ordered across queues.
    // Returns true if commands were recorded and the caller must invalidate
    // cached desktop compute root/PSO state.
    [[nodiscard]] bool RecordAfterDispatch(
        ID3D12GraphicsCommandList* cmdList,
        Role role,
        const Views& views,
        bool bvhEnabled,
        RetainObjectFn retainFn,
        void* retainCtx) noexcept;

private:
    // Called under initMutex_.
    HRESULT EnsureInitialized() noexcept;
    HRESULT AcquireHistory(
        Microsoft::WRL::ComPtr<ID3D12Resource>& grid,
        Microsoft::WRL::ComPtr<ID3D12Resource>& probes) noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    std::mutex initMutex_;
    bool initAttempted_ = false;
    HRESULT initStatus_ = E_PENDING;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootNoDepth_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootWithDepth_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoDownsample_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoTemporalMean_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoProjectGrid_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoAccumulateProbes_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoApplyDiffuse_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> psoClampAir_;
    Microsoft::WRL::ComPtr<ID3D12Resource> gridBuffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> probeBuffer_;
};

} // namespace pc_compat
