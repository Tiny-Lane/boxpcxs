#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

#include "../../amd_fidelityfx_xbox/ffx_xbox_control.h"
#include "../../common/pc_compat_config.h"

struct ImGuiContext;

namespace pc_compat {

using F1UpscalerChangeCallback = void(*)(
    UpscalerMode mode,
    float sharpnessOverride,
    bool resetHistory,
    void* userData);

struct F1PanelFrameData {
    // Frame timing and scene classification.
    double fps = 0.0;
    double frameMs = 0.0;
    double cpuMs = 0.0;       // <= 0.0 hides or marks unavailable.
    double gpuMs = 0.0;       // <= 0.0 hides or marks unavailable.
    double gpuBusyPct = -1.0; // < 0.0 hides; >= 0.0 clamped to [0, 100].
    uint64_t frameIndex = 0u;
    bool is3d = false;

    // Per-frame draw / dispatch / mesh counts.
    uint32_t drawCount = 0u;
    uint32_t dispatchCount = 0u;
    uint32_t meshDispatchCount = 0u;
    uint32_t gbufferDraws = 0u;
    uint32_t uiDraws = 0u;

    // DXGI local / non-local VRAM and ReBAR / GPU_UPLOAD usage (bytes).
    uint64_t vramLocalUsageBytes = 0u;
    uint64_t vramLocalBudgetBytes = 0u;
    uint64_t vramNonLocalUsageBytes = 0u;
    uint64_t vramNonLocalBudgetBytes = 0u;
    uint64_t pooledGpuUploadBytes = 0u;
    uint64_t systemStagingBytes = 0u;

    // Process memory (bytes). If both are 0, F1ControlPanel queries K32GetProcessMemoryInfo dynamically.
    uint64_t processWorkingSetBytes = 0u;
    uint64_t processCommitBytes = 0u;

    // UMA buffer / texture sync and cache hit stats.
    uint64_t umaBufferSyncCount = 0u;
    uint64_t umaBufferSyncBytes = 0u;
    uint64_t umaTextureSyncCount = 0u;
    uint64_t umaTextureSyncBytes = 0u;
    uint64_t umaCacheHits = 0u;
    uint64_t umaCacheMisses = 0u;

    // Render and output resolution (fallback when loader status does not report dimensions).
    uint32_t renderWidth = 0u;
    uint32_t renderHeight = 0u;
    uint32_t outputWidth = 0u;
    uint32_t outputHeight = 0u;

    // Live upscaler / DLSS status.
    bool dlssAvailable = false;
    const char* dlssProviderName = nullptr;
    const char* dlssUnavailableReason = nullptr;
    const char* activeUpscalerOverride = nullptr;

    // Optional notification callback invoked when live upscaler controls change.
    F1UpscalerChangeCallback onUpscalerChange = nullptr;
    void* onUpscalerChangeUserData = nullptr;
};

class F1ControlPanel {
public:
    static constexpr UINT kDefaultFramesInFlight = 3u;
    static constexpr UINT kFrameHistoryCapacity = 120u;

    F1ControlPanel() = default;
    ~F1ControlPanel();

    F1ControlPanel(const F1ControlPanel&) = delete;
    F1ControlPanel& operator=(const F1ControlPanel&) = delete;

    // Normalizes typeless formats to concrete render-target formats supported by the overlay PSO.
    [[nodiscard]] static DXGI_FORMAT NormalizeRtvFormat(DXGI_FORMAT format) noexcept;

    // Initializes Dear ImGui context, Win32 backend (when hwnd != nullptr), and D3D12 backend
    // with zero static d3d12.lib / d3dcompiler.lib / dxgi.lib imports.
    HRESULT Initialize(ID3D12Device* device,
                       HWND hwnd,
                       DXGI_FORMAT rtvFormat,
                       UINT numFramesInFlight) noexcept;

    // Cleanly shuts down ImGui backends and releases GPU resources.
    void Shutdown() noexcept;

    // Emergency teardown when GPU retirement failed: detaches live GPU handles without releasing.
    void DetachResourcesOnAbandon() noexcept;

    // Optional Win32 WndProc hook forwarding. Returns true if message was consumed by the panel.
    bool OnWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

    // Sets the presentation target window and installs a lightweight WndProc subclass
    // that forwards mouse/keyboard input to ImGui only while the F1 panel is open.
    void SetTargetWindow(HWND hwnd) noexcept;

    // Fast pre-render check for PresentX: polls debounced F1/ESC hotkeys (window-focused)
    // and returns true only if either the F1 control panel is open or the telemetry overlay
    // is enabled. When this returns false, PresentX can skip RTV transitions and ImGui work.
    [[nodiscard]] bool PollHotkeysAndShouldRender(HWND hwnd) noexcept;

    [[nodiscard]] bool IsPanelOpen() const noexcept;
    void SetPanelOpen(bool open) noexcept;
    [[nodiscard]] bool IsInitialized() const noexcept;
    [[nodiscard]] RuntimeConfig GetCurrentConfig() const noexcept;

    // Renders compact telemetry overlay and/or F1 control panel onto rtv.
    // When the F1 panel is closed AND overlayEnabled is false, returns S_OK immediately
    // with zero GPU work, zero vertex uploads, and zero draw calls.
    HRESULT Render(ID3D12Device* device,
                   ID3D12GraphicsCommandList* commands,
                   D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                   UINT width,
                   UINT height,
                   DXGI_FORMAT rtvFormat,
                   UINT slotIndex,
                   const F1PanelFrameData& data) noexcept;

private:
    HRESULT InitializeLocked(ID3D12Device* device,
                             HWND hwnd,
                             DXGI_FORMAT rtvFormat,
                             UINT numFramesInFlight) noexcept;
    void EnsureConfigLoadedLocked() noexcept;
    void AttachWindowHook(HWND hwnd) noexcept;
    void DetachWindowHook() noexcept;
    void PollHotkeysLocked() noexcept;
    void PollFallbackInputLocked(UINT width, UINT height) noexcept;
    void RefreshLiveStatusLocked(bool force) noexcept;
    void RefreshProcessMemoryLocked(const F1PanelFrameData& data) noexcept;
    void PushFrameTimingSampleLocked(double frameMs) noexcept;
    void ComputeFrameTimeStatsLocked(float& outMedianMs, float& outP95Ms, float& outMaxMs) const noexcept;
    void ApplyLiveUpscalerLocked(const F1PanelFrameData& data,
                                 bool updateMode,
                                 bool updateSharpness,
                                 bool resetHistory) noexcept;
    void DrawCompactOverlayLocked(UINT width, UINT height, const F1PanelFrameData& data) noexcept;
    void DrawControlPanelLocked(UINT width, UINT height, const F1PanelFrameData& data) noexcept;
    void ApplyPanelStyleLocked() noexcept;

    mutable std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap_;
    HWND hwnd_ = nullptr;
    HWND targetHwnd_ = nullptr;
    std::atomic<HWND> hookedHwnd_{nullptr};
    DXGI_FORMAT initRtvFormat_ = DXGI_FORMAT_UNKNOWN;
    UINT numFramesInFlight_ = kDefaultFramesInFlight;
    ImGuiContext* imguiCtx_ = nullptr;
    bool win32BackendInit_ = false;
    bool dx12BackendInit_ = false;
    bool initialized_ = false;
    bool initFailed_ = false;

    std::atomic<bool> panelOpen_{false};
    bool prevPanelOpenRendered_ = false;
    bool f1PrevDown_ = false;
    bool escPrevDown_ = false;
    uint64_t lastF1ToggleTickMs_ = 0u;
    uint64_t lastWndProcInputTickMs_ = 0u;
    bool prevMouseButtons_[3]{false, false, false};
    uint64_t lastRenderQpc_ = 0u;
    uint64_t qpcFrequency_ = 0u;

    RuntimeConfig config_{};
    bool configLoaded_ = false;
    bool lastSaveOk_ = true;
    uint64_t lastSaveTickMs_ = 0u;

    // Live FSR status cache (polled via zero-link QueryFsrXboxStatus).
    ffx_xbox::FfxQueryDescPcCompatStatus fsrStatus_{};
    bool fsrStatusValid_ = false;
    uint64_t lastFsrQueryTickMs_ = 0u;
    bool fsrSharpnessOverrideEnabled_ = false;
    float fsrSharpnessValue_ = 0.5f;
    bool fsrSharpnessInitialized_ = false;

    // Process memory cache (polled dynamically via K32GetProcessMemoryInfo).
    uint64_t cachedWorkingSetBytes_ = 0u;
    uint64_t cachedCommitBytes_ = 0u;
    uint64_t lastProcMemQueryTickMs_ = 0u;

    // Rolling frame-time ring buffer for median/P95 and sparkline graph.
    std::array<float, kFrameHistoryCapacity> frameTimeRing_{};
    UINT frameTimeHead_ = 0u;
    UINT frameTimeCount_ = 0u;
};

} // namespace pc_compat
