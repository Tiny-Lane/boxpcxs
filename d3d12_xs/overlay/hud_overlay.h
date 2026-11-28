#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pc_compat {

struct HudFrameStats {
    double fps = 0.0;
    double frameMs = 0.0;
    uint32_t gbDraws = 0u;
    uint32_t uiDraws = 0u;
    uint32_t totalDraws = 0u;
    uint64_t frameIndex = 0u;
    bool is3d = false;
    double cpuMs = 0.0;        // Optional: > 0.0 displays "CPU:X.Xms"
    double gpuBusyPct = -1.0;  // Optional: >= 0.0 displays "GPU:XX%" (clamped 0..100)
};

class HudOverlay {
public:
    static constexpr UINT kSlotCount = 3u;
    static constexpr UINT kMaxQuadsPerSlot = 4096u;
    static constexpr UINT kVerticesPerQuad = 6u;
    static constexpr UINT kMaxVerticesPerSlot = kMaxQuadsPerSlot * kVerticesPerQuad;

    HudOverlay() = default;
    ~HudOverlay();

    HudOverlay(const HudOverlay&) = delete;
    HudOverlay& operator=(const HudOverlay&) = delete;

    // Reads PC_COMPAT_D3D12_HUD_OVERLAY from environment:
    // "0" disables; unset or any other value enables.
    [[nodiscard]] static bool IsEnabledFromEnv() noexcept;

    // Normalizes typeless formats to concrete render-target formats supported by the HUD PSO.
    // Returns DXGI_FORMAT_UNKNOWN for unsupported formats.
    [[nodiscard]] static DXGI_FORMAT NormalizeRtvFormat(DXGI_FORMAT format) noexcept;

    // Formats the two HUD text lines into caller-supplied buffers.
    static void FormatHudLines(const HudFrameStats& stats,
                               char* line1, size_t line1Cap,
                               char* line2, size_t line2Cap) noexcept;

    // Lazily initializes GPU resources (root signature, shaders, 3-slot persistent upload VB).
    HRESULT Initialize(ID3D12Device* device) noexcept;

    // Cleanly unmaps and releases all GPU resources.
    void Shutdown() noexcept;

    // Emergency teardown when GPU retirement failed: detaches live GPU handles without releasing.
    void DetachResourcesOnAbandon() noexcept;

    // Records the HUD overlay draw onto commands using the supplied RTV handle.
    // The backbuffer bound by rtv must be in D3D12_RESOURCE_STATE_RENDER_TARGET, and
    // slotIndex % kSlotCount must not be in flight on the GPU.
    HRESULT Render(ID3D12Device* device,
                   ID3D12GraphicsCommandList* commands,
                   D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                   UINT targetWidth,
                   UINT targetHeight,
                   DXGI_FORMAT rtvFormat,
                   UINT slotIndex,
                   const HudFrameStats& stats) noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }

private:
    struct HudVertex {
        float x;
        float y;
        uint32_t rgba;
    };
    static_assert(sizeof(HudVertex) == 12u);

    struct FormatPsoEntry {
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    };

    HRESULT EnsurePsoForFormat(DXGI_FORMAT concreteFormat, ID3D12PipelineState** outPso) noexcept;
    UINT BuildHudVertices(HudVertex* outVerts, UINT maxVerts,
                          UINT targetWidth, UINT targetHeight,
                          const HudFrameStats& stats) const noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12Resource> uploadVb_;
    std::vector<uint8_t> vsBytecode_;
    std::vector<uint8_t> psBytecode_;
    std::vector<FormatPsoEntry> psoCache_;
    HudVertex* mappedVerts_ = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS vbGpuAddress_ = 0u;
    bool initialized_ = false;
    bool initFailed_ = false;
};

} // namespace pc_compat
