#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "../../amd_fidelityfx_xbox/ffx_xbox_control.h"
#include "../../common/pc_compat_config.h"

struct ImGuiContext;

namespace pc_compat {

using F1UpscalerChangeCallback = void(*)(
    UpscalerMode mode,
    float sharpnessOverride,
    bool resetHistory,
    void* userData);

using F1PanelWaitForGpuCallback = HRESULT(*)(void*) noexcept;
using F1PrewarmSkipCallback = void(*)(void*) noexcept;

struct F1PanelPrewarmState {
    bool active = false;
    bool holdingInput = false;
    bool loadingCache = false;
    uint64_t done = 0ull;
    uint64_t total = 0ull;
    uint64_t csDone = 0ull;
    uint64_t csTotal = 0ull;
    uint64_t gfxDone = 0ull;
    uint64_t gfxTotal = 0ull;
    uint64_t elapsedMs = 0ull;
};

struct F1PanelFrameData {
    // Frame timing and scene classification.
    double fps = 0.0;
    double frameMs = 0.0;
    double presentSlotWaitMs = -1.0; // Fence wait for this Present's copy slot only.
    double gpu3dActiveAvgMs = 0.0;   // Process-wide average over completed 3D frames.
    double gpu3dBusyPct = -1.0;     // < 0.0 marks unavailable.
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

    // UMA buffer / texture sync and cache hit stats.
    uint64_t umaBufferSyncCount = 0u;
    uint64_t umaBufferSyncBytes = 0u;
    uint64_t umaTextureSyncCount = 0u;
    uint64_t umaCacheHits = 0u;
    uint64_t umaCacheMisses = 0u;

    // Render and output resolution (fallback when loader status does not report dimensions).
    uint32_t renderWidth = 0u;
    uint32_t renderHeight = 0u;
    uint32_t outputWidth = 0u;
    uint32_t outputHeight = 0u;

    // Optional notification callback invoked when live upscaler controls change.
    F1UpscalerChangeCallback onUpscalerChange = nullptr;
    void* onUpscalerChangeUserData = nullptr;

    // Optional startup/menu PSO prewarm progress banner state and skip callback.
    F1PanelPrewarmState prewarm{};
    F1PrewarmSkipCallback onSkipPrewarm = nullptr;
    void* onSkipPrewarmUserData = nullptr;
};

class F1ControlPanel {
public:
    static constexpr UINT kDefaultFramesInFlight = 3u;
    static constexpr UINT kFrameHistoryCapacity = 120u;

    F1ControlPanel() = default;
    ~F1ControlPanel();

    F1ControlPanel(const F1ControlPanel&) = delete;
    F1ControlPanel& operator=(const F1ControlPanel&) = delete;

    // Cleanly shuts down ImGui backends and releases GPU resources.
    void Shutdown() noexcept;

    // Emergency teardown when GPU retirement failed: detaches live GPU handles without releasing.
    void DetachResourcesOnAbandon() noexcept;

    // Optional Win32 WndProc hook forwarding. Returns true if message was consumed by the panel.
    bool OnWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

    // Registers a callback used to retire in-flight GPU work before switching D3D12 devices.
    void SetWaitForGpuCallback(F1PanelWaitForGpuCallback waitFn, void* userData) noexcept;

    // Uses the same scanout transfer and SDR white as the presenter composition.
    void SetOutputColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace, bool hdrActive, float sdrWhiteNits) noexcept;

    // Fast pre-render check for PresentX: polls debounced F1/ESC (and prewarm skip)
    // hotkeys (window-focused) and returns true only if the F1 control panel is open,
    // the telemetry overlay is enabled, or an external banner (menu PSO prewarm) is active.
    // When this returns false, PresentX skips RTV transitions and ImGui work completely.
    [[nodiscard]] bool PollHotkeysAndShouldRender(
        HWND hwnd,
        bool externalBannerActive = false,
        F1PrewarmSkipCallback onSkipPrewarm = nullptr,
        void* onSkipPrewarmUserData = nullptr) noexcept;

    [[nodiscard]] bool IsPanelOpen() const noexcept;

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
                   const F1PanelFrameData& data,
                   bool requireLinearPipeline = false) noexcept;

private:
    struct HdrPsoEntry {
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
    };

    HRESULT InitializeLocked(ID3D12Device* device,
                             HWND hwnd,
                             DXGI_FORMAT rtvFormat,
                             UINT numFramesInFlight) noexcept;
    void ReleaseImGuiAndGpuLocked(bool detachOnly) noexcept;
    void Teardown(bool detachOnly) noexcept;
    void EnsureConfigLoadedLocked() noexcept;
    void AttachWindowHook(HWND hwnd) noexcept;
    void DetachWindowHook() noexcept;
    void PollHotkeysLocked() noexcept;
    void PollFallbackInputLocked(UINT width, UINT height) noexcept;
    [[nodiscard]] UpscalerMode GetDisplayedUpscalerModeLocked() const noexcept;
    void RefreshLiveStatusLocked(bool force) noexcept;
    void RefreshProcessMemoryLocked() noexcept;
    void PushFrameTimingSampleLocked(double frameMs) noexcept;
    void ComputeFrameTimeStatsLocked(float& outMedianMs, float& outP95Ms) const noexcept;
    void ApplyLiveUpscalerLocked(const F1PanelFrameData& data,
                                 bool updateMode,
                                 bool updateSharpness,
                                 bool resetHistory) noexcept;
    void DrawCompactOverlayLocked(UINT width, UINT height, const F1PanelFrameData& data) noexcept;
    void DrawMenuPrewarmBannerLocked(UINT width, UINT height, const F1PanelFrameData& data) noexcept;
    void DrawControlPanelLocked(UINT width, UINT height, const F1PanelFrameData& data) noexcept;
    void ApplyPanelStyleLocked() noexcept;
    void ResetHdrGpuResourcesLocked(bool detachOnly) noexcept;
    bool EnsureHdrPipelineForFormatLocked(ID3D12Device* device,
                                          DXGI_FORMAT concreteFormat,
                                          ID3D12RootSignature** outRootSig,
                                          ID3D12PipelineState** outPso) noexcept;
    void QueryOutputScalingLocked(DXGI_FORMAT concreteFormat,
                                  float& outMode,
                                  float& outSdrWhiteNits) const noexcept;

    mutable std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap_;
    HWND hwnd_ = nullptr;
    HWND targetHwnd_ = nullptr;
    std::atomic<HWND> hookedHwnd_{nullptr};
    UINT numFramesInFlight_ = kDefaultFramesInFlight;
    ImGuiContext* imguiCtx_ = nullptr;
    bool win32BackendInit_ = false;
    bool dx12BackendInit_ = false;
    bool initialized_ = false;
    bool initFailed_ = false;

    std::atomic<bool> panelOpen_{false};
    std::atomic<bool> prewarmSkipActive_{false};
    std::atomic<bool> skipPrewarmRequested_{false};
    bool prevPanelOpenRendered_ = false;
    bool f1PrevDown_ = false;
    bool escPrevDown_ = false;
    bool skipChordPrevDown_ = false;
    uint64_t lastF1ToggleTickMs_ = 0u;
    uint64_t lastWndProcInputTickMs_ = 0u;
    bool prevMouseButtons_[3]{false, false, false};
    uint64_t lastRenderQpc_ = 0u;
    uint64_t qpcFrequency_ = 0u;
    bool hotkeysPolledForNextRender_ = false;
    UINT lastSwapchainWidth_ = 0u;
    UINT lastSwapchainHeight_ = 0u;
    float bakedFontPx_ = 13.0f;
    float lastAppliedUiScale_ = 0.0f;
    DXGI_COLOR_SPACE_TYPE outputColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool hdrOutputActive_ = false;
    float outputSdrWhiteNits_ = 80.0f;
    bool hasRenderedAnyFrame_ = false;
    F1PanelWaitForGpuCallback waitForGpuFn_ = nullptr;
    void* waitForGpuUserData_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> hdrDevice_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> hdrRootSig_;
    std::vector<HdrPsoEntry> hdrPsos_;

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
