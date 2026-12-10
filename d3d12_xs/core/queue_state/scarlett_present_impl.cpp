#include "../../scarlett_present.h"
#include "../../scarlett_fence_wait.h"
#include "../d3d12_xs_internal.h"

#include "../../scarlett_vram_budget.h"
#include "../../overlay/f1_control_panel.h"
#include "../../translated/menu_pso_prewarm.h"
#include "../../translated/translated_runtime_helpers.h"
#include "../../../debug_trace.h"
#include "../../../common/pc_compat_hash.h"

#include <climits>
#include <cmath>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

namespace pc_compat {

// ---------------------------------------------------------------------------
// ScarlettPresentTimingProfile
// ---------------------------------------------------------------------------

void ScarlettPresentTimingProfile::AtomicUpdateMax(std::atomic<UINT64>& target, UINT64 value) noexcept
{
    UINT64 prev = target.load(std::memory_order_relaxed);
    while (value > prev &&
           !target.compare_exchange_weak(prev, value, std::memory_order_relaxed)) {
    }
}

void ScarlettPresentTimingProfile::RecordPresent(bool is3dFrame, UINT64 waitTicks, bool waitBlocked,
                                                 UINT64 callTicks, UINT64 qpcFreq) noexcept
{
    if (is3dFrame) {
        pres3dCount.fetch_add(1ull, std::memory_order_relaxed);
        pres3dWaitTicksSum.fetch_add(waitTicks, std::memory_order_relaxed);
        AtomicUpdateMax(pres3dWaitTicksMax, waitTicks);
        if (waitBlocked) {
            pres3dWaitBlockedCount.fetch_add(1ull, std::memory_order_relaxed);
        }
        pres3dCallTicksSum.fetch_add(callTicks, std::memory_order_relaxed);
        AtomicUpdateMax(pres3dCallTicksMax, callTicks);

        UINT64 waitUs64 = 0ull;
        if (qpcFreq > 0ull) {
            waitUs64 = (waitTicks / qpcFreq) * 1000000ull +
                       ((waitTicks % qpcFreq) * 1000000ull) / qpcFreq;
        }
        const uint32_t waitUs = (waitUs64 > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(waitUs64);
        const UINT64 seq = pres3dWaitSampleWriteSeq.fetch_add(1ull, std::memory_order_relaxed);
        pres3dWaitUsSamples[seq % kWaitSampleCapacity].store(waitUs, std::memory_order_relaxed);
    } else {
        presUiCount.fetch_add(1ull, std::memory_order_relaxed);
        presUiWaitTicksSum.fetch_add(waitTicks, std::memory_order_relaxed);
        presUiCallTicksSum.fetch_add(callTicks, std::memory_order_relaxed);
    }
}

ScarlettPresentTimingProfile& GetScarlettPresentTimingProfile() noexcept
{
    static ScarlettPresentTimingProfile profile{};
    return profile;
}

// ---------------------------------------------------------------------------
// ScarlettPresentPlaneTelemetry
// ---------------------------------------------------------------------------

const char* ScarlettPresentPlaneTelemetry::ComposeModeName(uint32_t mode) noexcept
{
    switch (mode) {
    case kComposeModeClear:    return "clear";
    case kComposeModeCopy1:    return "copy1";
    case kComposeModeBlit1:    return "blit1";
    case kComposeModeCompose2: return "compose2";
    default:                   return "unknown";
    }
}

void ScarlettPresentPlaneTelemetry::RecordPlaneSnapshot(
    bool is3dFrame,
    uint32_t planeCount,
    uint32_t plane0Fmt,
    uint32_t plane1Fmt,
    uint32_t plane0W,
    uint32_t plane0H,
    bool useCompose,
    uint32_t composeMode,
    uint32_t swapchainFmt,
    uint32_t swapchainW,
    uint32_t swapchainH,
    uint32_t plane0Cs,
    uint32_t swapchainCs,
    bool swapchainHdr,
    uint32_t subRectFlags,
    uint32_t plane0InitState) noexcept
{
    presentCalls.fetch_add(1ull, std::memory_order_relaxed);
    if (!swapchainHdr) {
        ordinaryPresentFrames.fetch_add(1ull, std::memory_order_relaxed);
    }
    latestPlaneCount.store(planeCount, std::memory_order_relaxed);
    latestPlane0Format.store(plane0Fmt, std::memory_order_relaxed);
    latestPlane1Format.store(plane1Fmt, std::memory_order_relaxed);
    latestPlane0Width.store(plane0W, std::memory_order_relaxed);
    latestPlane0Height.store(plane0H, std::memory_order_relaxed);
    latestUseCompose.store(useCompose ? 1u : 0u, std::memory_order_relaxed);
    latestComposeMode.store(composeMode, std::memory_order_relaxed);
    latestSwapchainFormat.store(swapchainFmt, std::memory_order_relaxed);
    latestSwapchainWidth.store(swapchainW, std::memory_order_relaxed);
    latestSwapchainHeight.store(swapchainH, std::memory_order_relaxed);
    latestPlane0ColorSpace.store(plane0Cs, std::memory_order_relaxed);
    latestSwapchainColorSpace.store(swapchainCs, std::memory_order_relaxed);
    latestSwapchainHdrActive.store(swapchainHdr ? 1u : 0u, std::memory_order_relaxed);
    latestSubRectFlags.store(subRectFlags, std::memory_order_relaxed);
    latestPlane0InitialState.store(plane0InitState, std::memory_order_relaxed);

    if (composeMode == kComposeModeClear) {
        clearCount.fetch_add(1ull, std::memory_order_relaxed);
    } else if (composeMode == kComposeModeCopy1) {
        copy1Count.fetch_add(1ull, std::memory_order_relaxed);
    } else if (composeMode == kComposeModeBlit1) {
        blit1Count.fetch_add(1ull, std::memory_order_relaxed);
    } else if (composeMode == kComposeModeCompose2) {
        compose2Count.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (planeCount >= 2u) {
        twoPlaneCount.fetch_add(1ull, std::memory_order_relaxed);
    }

    if (is3dFrame) {
        present3dCalls.fetch_add(1ull, std::memory_order_relaxed);
        last3dPlaneCount.store(planeCount, std::memory_order_relaxed);
        last3dPlane0Format.store(plane0Fmt, std::memory_order_relaxed);
        last3dPlane1Format.store(plane1Fmt, std::memory_order_relaxed);
        last3dPlane0Width.store(plane0W, std::memory_order_relaxed);
        last3dPlane0Height.store(plane0H, std::memory_order_relaxed);
        last3dUseCompose.store(useCompose ? 1u : 0u, std::memory_order_relaxed);
        last3dComposeMode.store(composeMode, std::memory_order_relaxed);
        last3dSwapchainFormat.store(swapchainFmt, std::memory_order_relaxed);
        last3dPlane0ColorSpace.store(plane0Cs, std::memory_order_relaxed);
        last3dSwapchainColorSpace.store(swapchainCs, std::memory_order_relaxed);
        last3dSubRectFlags.store(subRectFlags, std::memory_order_relaxed);
        last3dPlane0InitialState.store(plane0InitState, std::memory_order_relaxed);
    }
}

ScarlettPresentPlaneTelemetry& GetScarlettPresentPlaneTelemetry() noexcept
{
    static ScarlettPresentPlaneTelemetry telemetry{};
    return telemetry;
}

// ---------------------------------------------------------------------------
// ScarlettPresenter nested private runtimes
// ---------------------------------------------------------------------------

struct ScarlettPresenter::ComposeRuntime {
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> pso1Plane;
    ComPtr<ID3D12PipelineState> pso2Plane;
    ComPtr<ID3D12DescriptorHeap> srvHeap;
    ComPtr<ID3D12PipelineState> psoHdr10Overlay;
    ComPtr<ID3D12Resource> hdr10SceneCopy;
    ComPtr<ID3D12Resource> hdr10OverlayLayer;
    // NEW-Q2-5: descriptions captured at creation for the two persistent
    // HDR staging resources above. EndHdr10Overlay reuses them instead of
    // re-reading both resources on every HDR frame (RecordComposePass
    // consumes only their Format fields). Set together with the resources
    // in PrepareHdr10Overlay and cleared with them on release.
    D3D12_RESOURCE_DESC hdr10SceneDesc{};
    D3D12_RESOURCE_DESC hdr10LayerDesc{};
    std::vector<uint8_t> vsBytecode;
    std::vector<uint8_t> ps1Bytecode;
    std::vector<uint8_t> ps2Bytecode;
    std::vector<uint8_t> psHdr10OverlayBytecode;
    UINT srvStride = 0u;
    DXGI_FORMAT psoFormat = DXGI_FORMAT_UNKNOWN;
    HRESULT initFailure = S_OK;
    UINT failureLogCount = 0u;
    UINT64 hdr10OverlayFence = 0u;
    struct Hdr10OverlaySrvCacheEntry {
        ComPtr<ID3D12Resource> resource;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        bool valid = false;
    };
    // Indexed by ring slot, then by the two HDR descriptor slots at
    // baseOffset +2/+3. Entries are never reused across ring slots.
    std::array<std::array<Hdr10OverlaySrvCacheEntry, 2u>, ScarlettPresenter::kCopySlotCount>
        hdr10OverlaySrvCache{};

    void ResetBlobs() noexcept
    {
        vsBytecode.clear();
        ps1Bytecode.clear();
        ps2Bytecode.clear();
        psHdr10OverlayBytecode.clear();
    }
};

struct ScarlettPresenter::OverlayRuntime {
    static_assert(ScarlettPresenter::kCopySlotCount == F1ControlPanel::kDefaultFramesInFlight);

    F1ControlPanel f1Panel{};
    bool initialUpscalerSynced = false;

    static void OnF1UpscalerChanged(
        UpscalerMode mode,
        float sharpnessOverride,
        bool resetHistory,
        void* userData) noexcept
    {
        auto* self = static_cast<ScarlettPresenter*>(userData);
        if (!self || !self->overlayRuntime_) {
            return;
        }
        Trace("[pc_compat][f1_panel] upscaler_change mode=%s sharpness=%.2f reset=%u",
              UpscalerModeToString(mode),
              static_cast<double>(sharpnessOverride),
              resetHistory ? 1u : 0u);
    }

    static F1PanelFrameData BuildFrameData(
        ScarlettPresenter& self,
        UINT64 waitTicks,
        OverlayRuntime& rt) noexcept
    {
        double rawFrameMs = 0.0;
        const double emaFrameMs = self.AdvancePresentTiming(rawFrameMs);

        PresenterTelemetryInput ext{};
        {
            std::lock_guard lock(self.hudStatsMutex_);
            ext = self.panelTelemetry_;
        }

        F1PanelFrameData data{};
        data.frameMs = (rawFrameMs > 0.0) ? rawFrameMs : emaFrameMs;
        if (emaFrameMs > 1e-4) {
            data.fps = 1000.0 / emaFrameMs;
        }
        if (data.frameMs > 0.0) {
            const UINT64 freq = ScarlettPresenter::QueryPerfFreqCachedPresenter();
            const double waitMs = (freq > 0ull)
                ? (static_cast<double>(waitTicks) * 1000.0 / static_cast<double>(freq))
                : 0.0;
            data.cpuMs = (data.frameMs > waitMs) ? (data.frameMs - waitMs) : 0.0;
        }
        data.frameIndex = (ext.frameIndex != 0u)
            ? ext.frameIndex
            : (static_cast<uint64_t>(self.presentCount_) + 1u);
        data.is3d = ext.is3d;
        data.drawCount = (ext.totalDraws != 0u)
            ? ext.totalDraws
            : (ext.gbDraws + ext.uiDraws);
        data.gbufferDraws = ext.gbDraws;
        data.uiDraws = ext.uiDraws;

        const GpuUtilizationSnapshot gpuSnap =
            GetScarlettGpuTimestampProfile().GetUtilizationSnapshot3d();
        if (gpuSnap.activeSubmitCount3d > 0ull) {
            data.gpuMs = gpuSnap.activeGpuMs;
            if (gpuSnap.frameSamples3d > 0ull) {
                data.gpuBusyPct = gpuSnap.gpuBusyPct;
            }
        }

        data.dispatchCount = ext.dispatchCount;
        data.meshDispatchCount = ext.meshDispatchCount;
        data.umaBufferSyncCount = ext.umaBufferSyncCount;
        data.umaBufferSyncBytes = ext.umaBufferSyncBytes;
        data.umaTextureSyncCount = ext.umaTextureSyncCount;
        data.umaCacheHits = ext.umaCacheHits;
        data.umaCacheMisses = ext.umaCacheMisses;

        if (const auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
            const auto vs = budget->SnapshotStats();
            data.vramLocalUsageBytes = (vs.dxgiLocalUsageBytes > 0ull)
                ? vs.dxgiLocalUsageBytes
                : vs.totalCardTrackedBytes;
            data.vramLocalBudgetBytes = (vs.dxgiLocalBudgetBytes > 0ull)
                ? vs.dxgiLocalBudgetBytes
                : vs.dedicatedBytes;
            data.vramNonLocalUsageBytes = (vs.dxgiNonLocalUsageBytes > 0ull)
                ? vs.dxgiNonLocalUsageBytes
                : vs.totalPcTrackedBytes;
            data.vramNonLocalBudgetBytes = vs.dxgiNonLocalBudgetBytes;
            data.pooledGpuUploadBytes = vs.livePooledGpuUploadBytes;
            data.systemStagingBytes = vs.liveStagingL0Bytes;
        }

        if (!rt.initialUpscalerSynced) {
            const RuntimeConfig cfg = rt.f1Panel.GetCurrentConfig();
            if (cfg.upscalerMode == UpscalerMode::FSR) {
                ffx_xbox::FfxConfigureDescPcCompatControl ctrl{};
                ctrl.updateMask = ffx_xbox::kFsrControlUpdateMode;
                ctrl.mode = static_cast<uint32_t>(ffx_xbox::FsrControlMode::Fsr);
                static_cast<void>(ffx_xbox::ApplyFsrXboxControl(ctrl));
            } else {
                ffx_xbox::FfxConfigureDescPcCompatControl ctrl{};
                ctrl.updateMask = ffx_xbox::kFsrControlUpdateMode;
                ctrl.mode = static_cast<uint32_t>(ffx_xbox::FsrControlMode::Off);
                static_cast<void>(ffx_xbox::ApplyFsrXboxControl(ctrl));
            }
            rt.initialUpscalerSynced = true;
        }

        data.outputWidth = self.width_;
        data.outputHeight = self.height_;
        if (ext.renderWidth > 0u && ext.renderHeight > 0u) {
            data.renderWidth = ext.renderWidth;
            data.renderHeight = ext.renderHeight;
        } else {
            data.renderWidth = self.width_;
            data.renderHeight = self.height_;
        }

        data.onUpscalerChange = &OverlayRuntime::OnF1UpscalerChanged;
        data.onUpscalerChangeUserData = &self;

        const auto prewarmSnap =
            pc_compat::translated_shader_cache::MenuPrewarmCoordinator::Global().Snapshot();
        data.prewarm.active = prewarmSnap.showBanner;
        data.prewarm.holdingInput = prewarmSnap.holdingInput;
        data.prewarm.loadingCache = prewarmSnap.loadingCache;
        data.prewarm.csDone = prewarmSnap.computeCompleted;
        data.prewarm.csTotal = prewarmSnap.computeQueued;
        data.prewarm.gfxDone = prewarmSnap.graphicsCompleted;
        data.prewarm.gfxTotal = prewarmSnap.graphicsQueued;
        data.prewarm.done = prewarmSnap.computeCompleted + prewarmSnap.graphicsCompleted;
        data.prewarm.total = prewarmSnap.computeQueued + prewarmSnap.graphicsQueued;
        data.prewarm.elapsedMs = prewarmSnap.elapsedMs;
        data.onSkipPrewarm = &OverlayRuntime::OnPrewarmSkipRequested;
        data.onSkipPrewarmUserData = nullptr;
        return data;
    }

    static void OnPrewarmSkipRequested(void*) noexcept
    {
        pc_compat::translated_shader_cache::MenuPrewarmCoordinator::Global().RequestUserSkip();
    }
};

// ---------------------------------------------------------------------------
// ScarlettPresenter lifecycle
// ---------------------------------------------------------------------------

ScarlettPresenter::ScarlettPresenter() noexcept = default;

ScarlettPresenter::~ScarlettPresenter()
{
    if (FAILED(WaitForAllCopies()) && device_ && SUCCEEDED(device_->GetDeviceRemovedReason())) {
        // A live queue may still reference these objects if retirement failed.
        for (auto& slot : copySlots_) {
            static_cast<void>(slot.allocator.Detach());
            static_cast<void>(slot.commands.Detach());
            static_cast<void>(slot.inFlightSource.Detach());
            static_cast<void>(slot.inFlightSource1.Detach());
            for (auto& capture : slot.captures) static_cast<void>(capture.buffer.Detach());
        }
        for (auto& buffer : backbuffers_) {
            static_cast<void>(buffer.Detach());
        }
        if (composeRuntime_) {
            static_cast<void>(composeRuntime_->rootSignature.Detach());
            static_cast<void>(composeRuntime_->pso1Plane.Detach());
            static_cast<void>(composeRuntime_->pso2Plane.Detach());
            static_cast<void>(composeRuntime_->psoHdr10Overlay.Detach());
            static_cast<void>(composeRuntime_->hdr10SceneCopy.Detach());
            static_cast<void>(composeRuntime_->hdr10OverlayLayer.Detach());
            static_cast<void>(composeRuntime_->srvHeap.Detach());
            composeRuntime_->ResetBlobs();
            composeRuntime_.reset();
        }
        if (overlayRuntime_) {
            overlayRuntime_->f1Panel.DetachResourcesOnAbandon();
            overlayRuntime_.reset();
        }
        gpuTimestamps_.DetachResourcesOnAbandon();
        static_cast<void>(swapchain_.Detach());
        static_cast<void>(fence_.Detach());
        static_cast<void>(queue_.Detach());
        OutputDebugStringA("ScarlettPresenter: could not retire outstanding GPU work\n");
    } else {
        composeRuntime_.reset();
        if (overlayRuntime_) {
            overlayRuntime_->f1Panel.Shutdown();
            overlayRuntime_.reset();
        }
        gpuTimestamps_.Shutdown();
    }
}

void ScarlettPresenter::EnsureOverlayRuntime() noexcept
{
    if (!overlayRuntime_) {
        try {
            overlayRuntime_ = std::make_unique<OverlayRuntime>();
            overlayRuntime_->f1Panel.SetWaitForGpuCallback(
                &ScarlettPresenter::WaitForAllCopiesCallback, this);
        } catch (...) {
        }
    }
}

void ScarlettPresenter::RenderOverlayOrRefreshTiming(
    ID3D12GraphicsCommandList& commands,
    ID3D12Resource* backbuffer,
    D3D12_RESOURCE_STATES& currentState,
    D3D12_CPU_DESCRIPTOR_HANDLE rtv,
    UINT64 waitTicks,
    UINT64 presentEntryTicks) noexcept
{
    auto& menuPrewarm = pc_compat::translated_shader_cache::MenuPrewarmCoordinator::Global();
    menuPrewarm.NotifyPresent(currentFrameIs3d_.load(std::memory_order_acquire));
    const bool prewarmBannerActive = menuPrewarm.ShouldShowBanner();
    if (overlayRuntime_ && overlayRuntime_->f1Panel.PollHotkeysAndShouldRender(
            window_, prewarmBannerActive, &OverlayRuntime::OnPrewarmSkipRequested, nullptr)) {
        const F1PanelFrameData panelData =
            OverlayRuntime::BuildFrameData(*this, waitTicks, *overlayRuntime_);
        if (swapchainHdrActive_ && swapchainColorSpace_ == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
            if (SUCCEEDED(PrepareHdr10Overlay())) {
                const auto layerRtv = BeginHdr10Overlay(commands, backbuffer, currentState);
                overlayRuntime_->f1Panel.SetOutputColorSpace(
                    DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709, true, outputColor_.color.sdrWhiteNits);
                const HRESULT draw = overlayRuntime_->f1Panel.Render(
                    device_.Get(), &commands, layerRtv, width_, height_,
                    kHdr10OverlayLayerFormat, copySlotIndex_, panelData, true);
                EndHdr10Overlay(commands, backbuffer, currentState, rtv, SUCCEEDED(draw));
            }
            return;
        }
        ReleaseHdr10Overlay();
        if (currentState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            Transition(commands, backbuffer, currentState, D3D12_RESOURCE_STATE_RENDER_TARGET);
            currentState = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        overlayRuntime_->f1Panel.SetOutputColorSpace(
            swapchainColorSpace_, swapchainHdrActive_, outputColor_.color.sdrWhiteNits);
        static_cast<void>(overlayRuntime_->f1Panel.Render(
            device_.Get(), &commands, rtv,
            width_, height_, format_, copySlotIndex_, panelData));
    } else {
        ReleaseHdr10Overlay();
        // Zero-overhead hidden path: keep QPC anchor fresh without GPU barriers, ImGui, or stats work.
        lastPresentQpc_ = static_cast<LONGLONG>(presentEntryTicks);
    }
}

HRESULT ScarlettPresenter::WaitForAllCopiesCallback(void* userData) noexcept
{
    auto* self = static_cast<ScarlettPresenter*>(userData);
    if (!self || !self->fence_) {
        return S_OK;
    }
    return self->WaitForAllCopies();
}

bool ScarlettPresenter::IsDeviceLostHr(HRESULT hr) noexcept
{
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

BOOL CALLBACK ScarlettPresenter::FindWindow(HWND window, LPARAM context)
{
    DWORD owner{};
    GetWindowThreadProcessId(window, &owner);
    if (owner != GetCurrentProcessId() || !IsWindowVisible(window) || GetWindow(window, GW_OWNER)) {
        return TRUE;
    }
    RECT client{};
    if (!GetClientRect(window, &client) || client.right <= client.left || client.bottom <= client.top) {
        return TRUE;
    }
    *reinterpret_cast<HWND*>(context) = window;
    return FALSE;
}

bool ScarlettPresenter::ValidatePresentPlaneDesc(const D3D12_RESOURCE_DESC& desc) noexcept
{
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
           desc.Width > 0ull && desc.Width <= UINT_MAX &&
           desc.Height > 0u &&
           desc.DepthOrArraySize == 1u &&
           desc.MipLevels >= 1u &&
           desc.SampleDesc.Count == 1u;
}

DXGI_FORMAT ScarlettPresenter::NormalizeSwapchainFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT ScarlettPresenter::MapPresentSourceSrvFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM:        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:   return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM:        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:   return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM:        return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:   return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM:     return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:    return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R11G11B10_FLOAT:       return DXGI_FORMAT_R11G11B10_FLOAT;
    default:                                return format;
    }
}

bool ScarlettPresenter::IsDirectCopyFormatCompatible(DXGI_FORMAT sourceFormat, DXGI_FORMAT backbufferFormat) noexcept
{
    switch (backbufferFormat) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return sourceFormat == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
               sourceFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
               sourceFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return sourceFormat == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
               sourceFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
               sourceFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return sourceFormat == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
               sourceFormat == DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return sourceFormat == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
               sourceFormat == DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return false;
    }
}

bool ScarlettPresenter::CanDirectCopyToBackbuffer(
    const D3D12_RESOURCE_DESC& source,
    UINT backbufferWidth,
    UINT backbufferHeight,
    DXGI_FORMAT backbufferFormat,
    bool hasSubRect,
    bool colorSpaceConvertNeeded) noexcept
{
    if (hasSubRect ||
        colorSpaceConvertNeeded ||
        source.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        source.Width != backbufferWidth ||
        source.Height != backbufferHeight ||
        source.DepthOrArraySize != 1u ||
        source.MipLevels != 1u ||
        source.SampleDesc.Count != 1u) {
        return false;
    }
    return IsDirectCopyFormatCompatible(source.Format, backbufferFormat) &&
           backbufferFormat != DXGI_FORMAT_UNKNOWN;
}

bool ScarlettPresenter::TryReadPresentRectSafe(const D3D12_RECT* ptr, D3D12_RECT& outRect) noexcept
{
    if (!ptr) {
        return false;
    }
    __try {
        const D3D12_RECT r = *ptr;
        outRect = r;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outRect = {};
        return false;
    }
}

bool ScarlettPresenter::TryReadPresentViewRectSafe(const ScarlettViewRect* ptr, ScarlettViewRect& outRect) noexcept
{
    if (!ptr) {
        return false;
    }
    __try {
        const ScarlettViewRect r = *ptr;
        outRect = r;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outRect = {};
        return false;
    }
}

bool ScarlettPresenter::ClampValidRect(const D3D12_RECT& raw, UINT extentW, UINT extentH, D3D12_RECT& outClamped) noexcept
{
    if (extentW == 0u || extentH == 0u || raw.right <= raw.left || raw.bottom <= raw.top) {
        return false;
    }
    const LONG maxW = static_cast<LONG>(extentW);
    const LONG maxH = static_cast<LONG>(extentH);
    const LONG l = (raw.left < 0) ? 0 : ((raw.left > maxW) ? maxW : raw.left);
    const LONG t = (raw.top < 0) ? 0 : ((raw.top > maxH) ? maxH : raw.top);
    const LONG r = (raw.right < 0) ? 0 : ((raw.right > maxW) ? maxW : raw.right);
    const LONG b = (raw.bottom < 0) ? 0 : ((raw.bottom > maxH) ? maxH : raw.bottom);
    if (r <= l || b <= t) {
        return false;
    }
    outClamped = {l, t, r, b};
    return true;
}

ScarlettPresenter::ResolvedPlaneRects ScarlettPresenter::ResolvePresentRects(
    const ScarlettPresentPlane* planes,
    UINT planeCount,
    const ID3D12Resource* source0,
    const D3D12_RESOURCE_DESC& desc0,
    const ID3D12Resource* source1,
    const D3D12_RESOURCE_DESC& desc1,
    UINT bbW,
    UINT bbH,
    UINT clientWidth,
    UINT clientHeight) noexcept
{
    ResolvedPlaneRects res{};
    if (!planes || planeCount == 0u || !source0) {
        return res;
    }
    const UINT w0 = static_cast<UINT>(desc0.Width);
    const UINT h0 = desc0.Height;
    D3D12_RECT rawSrc0{};
    D3D12_RECT clampedSrc0{};
    if (TryReadPresentRectSafe(planes[0].sourceRects, rawSrc0) &&
        ClampValidRect(rawSrc0, w0, h0, clampedSrc0)) {
        if (clampedSrc0.left != 0 || clampedSrc0.top != 0 ||
            clampedSrc0.right != static_cast<LONG>(w0) ||
            clampedSrc0.bottom != static_cast<LONG>(h0)) {
            res.isSrcSubRect = true;
            const float invW = 1.0f / static_cast<float>(w0);
            const float invH = 1.0f / static_cast<float>(h0);
            res.srcRect0[0] = static_cast<float>(clampedSrc0.left) * invW;
            res.srcRect0[1] = static_cast<float>(clampedSrc0.top) * invH;
            res.srcRect0[2] = static_cast<float>(clampedSrc0.right) * invW;
            res.srcRect0[3] = static_cast<float>(clampedSrc0.bottom) * invH;
        }
    }
    if (source1 && planeCount >= 2u) {
        const UINT w1 = static_cast<UINT>(desc1.Width);
        const UINT h1 = desc1.Height;
        D3D12_RECT rawSrc1{};
        D3D12_RECT clampedSrc1{};
        if (TryReadPresentRectSafe(planes[1].sourceRects, rawSrc1) &&
            ClampValidRect(rawSrc1, w1, h1, clampedSrc1)) {
            if (clampedSrc1.left != 0 || clampedSrc1.top != 0 ||
                clampedSrc1.right != static_cast<LONG>(w1) ||
                clampedSrc1.bottom != static_cast<LONG>(h1)) {
                res.isSrcSubRect = true;
                const float invW = 1.0f / static_cast<float>(w1);
                const float invH = 1.0f / static_cast<float>(h1);
                res.srcRect1[0] = static_cast<float>(clampedSrc1.left) * invW;
                res.srcRect1[1] = static_cast<float>(clampedSrc1.top) * invH;
                res.srcRect1[2] = static_cast<float>(clampedSrc1.right) * invW;
                res.srcRect1[3] = static_cast<float>(clampedSrc1.bottom) * invH;
            }
        }
    }
    auto resolvePlaneDst = [&](const ScarlettViewRect* dstPtr, float (&outDstRect)[4]) noexcept {
        if (!dstPtr || bbW == 0u || bbH == 0u) {
            return;
        }
        auto& planeTel = GetScarlettPresentPlaneTelemetry();
        planeTel.dstViewRectNonNullCount.fetch_add(1ull, std::memory_order_relaxed);
        using scarlett_present_detail::PresentDestinationRectKind;
        ScarlettViewRect rawDst{};
        const auto kind = TryReadPresentViewRectSafe(dstPtr, rawDst) ?
            scarlett_present_detail::ResolvePresentDestinationRect(rawDst, bbW, bbH, outDstRect) :
            PresentDestinationRectKind::Rejected;
        if (kind == PresentDestinationRectKind::Rejected) {
            planeTel.dstViewRectRejectedCount.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        planeTel.dstViewRectValidCount.fetch_add(1ull, std::memory_order_relaxed);
        res.isDstSubRect = res.isDstSubRect || kind == PresentDestinationRectKind::SubRect;
    };
    resolvePlaneDst(planes[0].destinationRect, res.dstRect0);
    if (source1 && planeCount >= 2u) {
        resolvePlaneDst(planes[1].destinationRect, res.dstRect1);
    }
    if (bbW && bbH && clientWidth && clientHeight) {
        // PC_COMPAT_D3D12_STRETCH=1 disables aspect compensation entirely.
        static const bool stretchDisabled = []() noexcept {
            wchar_t value[2]{};
            return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_STRETCH", value, 2) == 1u &&
                value[0] == L'1';
        }();
        const UINT64 canvas = static_cast<UINT64>(bbW) * clientHeight;
        const UINT64 client = static_cast<UINT64>(clientWidth) * bbH;
        // Sub-1% aspect differences are per-pixel sizing noise; only larger
        // mismatches earn a compensated viewport with cleared borders.
        const UINT64 aspectDiff = canvas > client ? canvas - client : client - canvas;
        const UINT64 aspectMax = canvas > client ? canvas : client;
        if (!stretchDisabled && aspectDiff != 0u && aspectDiff * 100u >= aspectMax) {
            // The HWND swapchain stretches the whole backbuffer to its client
            // area. Pre-compensate both planes together, preserving GDKX
            // destination rectangles within the same logical canvas.
            const float width = static_cast<float>(bbW);
            const float height = static_cast<float>(bbH);
            const float fitWidth = client > canvas
                ? width * static_cast<float>(static_cast<double>(canvas) / static_cast<double>(client)) : width;
            const float fitHeight = client < canvas
                ? height * static_cast<float>(static_cast<double>(client) / static_cast<double>(canvas)) : height;
            res.contentViewport = D3D12_VIEWPORT{
                (width - fitWidth) * 0.5f, (height - fitHeight) * 0.5f,
                fitWidth, fitHeight, 0.0f, 1.0f};
        }
    }
    return res;
}

bool ScarlettPresenter::IsSrgbDxgiFormat(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

bool ScarlettPresenter::IsFloatDxgiFormat(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
           fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
           fmt == DXGI_FORMAT_R11G11B10_FLOAT;
}

DXGI_COLOR_SPACE_TYPE ScarlettPresenter::DetermineDesiredSwapchainColorSpace(
    DXGI_FORMAT fmt0, uint32_t plane0ColorSpace) noexcept
{
    if (plane0ColorSpace == static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ||
        plane0ColorSpace == static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020)) {
        return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    }
    if (plane0ColorSpace == static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) ||
        IsFloatDxgiFormat(fmt0)) {
        return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    }
    return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

uint32_t ScarlettPresenter::ClassifyPlaneInputTransfer(DXGI_FORMAT fmt, uint32_t planeColorSpace) noexcept
{
    if (scarlett_present_detail::IsStudioRgb8Input(fmt, planeColorSpace)) {
        return kSrcTransferStudioRgb8;
    }
    if (planeColorSpace == static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)) {
        return kSrcTransferHdr10Pq2020;
    }
    if (planeColorSpace == static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020)) {
        return kSrcTransferHdr10StudioPq2020;
    }
    if (planeColorSpace == static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)) {
        return kSrcTransferScRgb80Nit;
    }
    if (IsSrgbDxgiFormat(fmt)) {
        return kSrcTransferLinear709;
    }
    if (IsFloatDxgiFormat(fmt)) {
        return kSrcTransferLinear709;
    }
    return kSrcTransferSrgbEncoded;
}

ScarlettPresenter::ComposeTransferParams ScarlettPresenter::ComputeComposeTransferParams(
    DXGI_FORMAT fmt0, uint32_t cs0,
    DXGI_FORMAT fmt1, uint32_t cs1,
    DXGI_FORMAT bbFmt,
    DXGI_COLOR_SPACE_TYPE bbColorSpace,
    bool swapchainHdrActive) noexcept
{
    ComposeTransferParams tp{};
    tp.src0Mode = ClassifyPlaneInputTransfer(fmt0, cs0);
    if (IsFloatDxgiFormat(fmt0) && cs0 == 0u &&
        swapchainHdrActive && bbColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
        tp.src0Mode = kSrcTransferScRgb80Nit;
    }
    tp.src1Mode = (fmt1 != DXGI_FORMAT_UNKNOWN)
        ? ClassifyPlaneInputTransfer(fmt1, cs1)
        : kSrcTransferSrgbEncoded;

    if (swapchainHdrActive && bbColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
        tp.dstMode = kDstTransferHdr10Pq2020;
    } else if (swapchainHdrActive && bbColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
        tp.dstMode = kDstTransferScRgb80Nit;
    } else if (bbFmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        tp.dstMode = kDstTransferLinearSdrFp16;
    } else if (IsSrgbDxgiFormat(bbFmt)) {
        tp.dstMode = kDstTransferLinearSrgbRtv;
    } else {
        tp.dstMode = kDstTransferSrgbUnorm;
    }

    const bool src0IsHdr =
        (tp.src0Mode == kSrcTransferScRgb80Nit) ||
        (tp.src0Mode == kSrcTransferHdr10Pq2020) ||
        (tp.src0Mode == kSrcTransferHdr10StudioPq2020) ||
        IsFloatDxgiFormat(fmt0);
    const bool dstIsSdr =
        (tp.dstMode == kDstTransferSrgbUnorm) ||
        (tp.dstMode == kDstTransferLinearSrgbRtv) ||
        (tp.dstMode == kDstTransferLinearSdrFp16);
    if (src0IsHdr && dstIsSdr) {
        tp.flags |= kComposeFlagTonemapScene;
    }

    // Direct copy is only color-accurate when source and backbuffer share the same
    // encoding and color space (including _SRGB -> _UNORM raw sRGB byte copy on SDR).
    if (tp.src0Mode == kSrcTransferStudioRgb8 || tp.src0Mode == kSrcTransferHdr10StudioPq2020) {
        tp.directCopyBlockedByColorSpace = true;
    } else if (src0IsHdr && dstIsSdr) {
        tp.directCopyBlockedByColorSpace = true;
    } else if (tp.src0Mode == kSrcTransferHdr10Pq2020 && tp.dstMode != kDstTransferHdr10Pq2020) {
        tp.directCopyBlockedByColorSpace = true;
    } else if (tp.src0Mode == kSrcTransferScRgb80Nit && tp.dstMode != kDstTransferScRgb80Nit) {
        tp.directCopyBlockedByColorSpace = true;
    } else if (!src0IsHdr && !dstIsSdr) {
        tp.directCopyBlockedByColorSpace = true;
    }
    return tp;
}

namespace {

using scarlett_present_detail::PresentOutputColor;

struct ComposeRootConstants {
    float srcRect0[4];
    float dstRect0[4];
    float srcRect1[4];
    float dstRect1[4];
    uint32_t transfer[4];
    float sdrWhiteNits;
};

// Match the HLSL cbuffer: four float4 rectangles, uint4 transfers, one float.
static_assert(offsetof(ComposeRootConstants, sdrWhiteNits) == 80u);
static_assert(sizeof(ComposeRootConstants) == 84u);
constexpr UINT kComposeRootDwords = static_cast<UINT>(sizeof(ComposeRootConstants) / sizeof(UINT32));

bool FindDisplayConfigTarget(HMONITOR monitor, DISPLAYCONFIG_PATH_TARGET_INFO& target)
{
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO*>(&info))) {
        return false;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    constexpr UINT32 flags = QDC_ONLY_ACTIVE_PATHS;
    // Active paths can change between the size and data calls when Windows
    // reconfigures a monitor. Leave the next periodic refresh to retry.
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        UINT32 pathCount = 0, modeCount = 0;
        if (GetDisplayConfigBufferSizes(flags, &pathCount, &modeCount) != ERROR_SUCCESS) {
            return false;
        }
        paths.resize(pathCount);
        modes.resize(modeCount);
        const LONG query = QueryDisplayConfig(flags, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (query == ERROR_INSUFFICIENT_BUFFER) {
            continue;
        }
        if (query != ERROR_SUCCESS) {
            return false;
        }
        paths.resize(pathCount);
        bool found = false;
        for (const auto& path : paths) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
            source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.size = sizeof(source);
            source.header.adapterId = path.sourceInfo.adapterId;
            source.header.id = path.sourceInfo.id;
            if (!path.targetInfo.targetAvailable || DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
                CompareStringOrdinal(info.szDevice, -1, source.viewGdiDeviceName, -1, TRUE) != CSTR_EQUAL) {
                continue;
            }
            // A clone source can map to several physical targets. A per-target
            // white level is usable only when this monitor identifies one.
            if (found) {
                return false;
            }
            target = path.targetInfo;
            found = true;
        }
        return found;
    }
    return false;
}

PresentOutputColor QueryDisplayConfigOutputColor(HMONITOR monitor) noexcept
try {
    PresentOutputColor color{};
    DISPLAYCONFIG_PATH_TARGET_INFO target{};
    if (!monitor || !FindDisplayConfigTarget(monitor, target)) {
        return color;
    }
    DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
    white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
    white.header.size = sizeof(white);
    white.header.adapterId = target.adapterId;
    white.header.id = target.id;
    if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS) {
        color.sdrWhiteNits = scarlett_present_detail::SdrWhiteNitsFromDisplayConfig(white.SDRWhiteLevel);
    }
#if defined(NTDDI_WIN11_GA) && NTDDI_VERSION >= NTDDI_WIN11_GA
    // Advanced color includes both WCG and HDR. Only the active HDR mode
    // selects HDR presentation. Previous Windows versions use DXGI below.
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 advanced{};
    advanced.header = white.header;
    advanced.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2;
    advanced.header.size = sizeof(advanced);
    if (DisplayConfigGetDeviceInfo(&advanced.header) == ERROR_SUCCESS) {
        color.known = true;
        color.isHdr = advanced.activeColorMode == DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR;
    }
#endif
    return color;
} catch (...) {
    return {};
}

void QueryDxgiOutputColor(HMONITOR monitor, Microsoft::WRL::ComPtr<IDXGIFactory1>& factory,
                          PresentOutputColor& color) noexcept
{
    // DXGI snapshots output luminance and color information in the factory.
    // A swapchain can still belong to an older factory after a screen change,
    // so resolve the equivalent current output by its monitor identity.
    if (!factory || !factory->IsCurrent()) {
        factory.Reset();
        const auto create = d3d12_internal::Runtime().createDxgiFactory1;
        if (!create || FAILED(create(IID_PPV_ARGS(factory.GetAddressOf())))) {
            return;
        }
    }
    for (UINT adapterIndex = 0; ; ++adapterIndex) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(adapterIndex, adapter.GetAddressOf()))) {
            break;
        }
        for (UINT outputIndex = 0; ; ++outputIndex) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(outputIndex, output.GetAddressOf()))) {
                break;
            }
            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc)) || desc.Monitor != monitor) {
                continue;
            }
            Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
            DXGI_OUTPUT_DESC1 desc1{};
            if (SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&desc1))) {
                color.known = true;
                color.isHdr = desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            }
            return;
        }
    }
}

} // namespace

void ScarlettPresenter::RefreshOutputColor() noexcept
{
    if (!swapchain_) {
        return;
    }
    const HMONITOR monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    const UINT64 nowMs = GetTickCount64();
    if (!outputColor_.NeedsProbe(monitor, nowMs)) {
        return;
    }
    auto color = QueryDisplayConfigOutputColor(monitor);
    if (monitor && !color.known) {
        QueryDxgiOutputColor(monitor, outputQueryFactory_, color);
    }
    if (!color.known && monitor && outputColor_.monitor == monitor && outputColor_.color.known) {
        // A transient OS query failure on the same display does not justify
        // switching formats. Continue to poll; do not inherit across outputs.
        color = outputColor_.color;
    }
    const bool previouslyProbed = outputColor_.initialized;
    if (outputColor_.Observe(monitor, nowMs, color)) {
        outputColorSpaceNeedsCheck_ = true;
        if (previouslyProbed) {
            requestedFormat_ = DXGI_FORMAT_UNKNOWN;
        }
    }
    // A previous driver rejection can cease to apply without a monitor
    // change. Retry an unavailable HDR transfer only at the probe cadence.
    if (!swapchainHdrActive_ && scarlett_present_detail::IsHdrSwapchainColorSpace(lastDesiredColorSpace_) &&
        (!color.known || color.isHdr)) {
        outputColorSpaceNeedsCheck_ = true;
    }
}

void ScarlettPresenter::ConfigureSwapchainColorSpace(DXGI_COLOR_SPACE_TYPE desiredCs) noexcept
{
    if (!swapchain_) {
        swapchainColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        lastDesiredColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        swapchainColorSpaceValid_ = false;
        swapchainHdrActive_ = false;
        outputColorSpaceNeedsCheck_ = true;
        return;
    }
    if (!outputColorSpaceNeedsCheck_ && swapchainColorSpaceValid_ && lastDesiredColorSpace_ == desiredCs) {
        return;
    }
    auto tryApply = [&](DXGI_COLOR_SPACE_TYPE colorSpace) noexcept {
        if (!outputColorSpaceNeedsCheck_ && swapchainColorSpaceValid_ && swapchainColorSpace_ == colorSpace) {
            return true;
        }
        UINT support = 0u;
        if (FAILED(swapchain_->CheckColorSpaceSupport(colorSpace, &support)) ||
            (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == 0u ||
            FAILED(swapchain_->SetColorSpace1(colorSpace))) {
            return false;
        }
        swapchainColorSpace_ = colorSpace;
        swapchainColorSpaceValid_ = true;
        outputColorSpaceNeedsCheck_ = false;
        return true;
    };
    const bool hdrFormat = (desiredCs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 &&
                            format_ == DXGI_FORMAT_R10G10B10A2_UNORM) ||
                           (desiredCs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 &&
                            format_ == DXGI_FORMAT_R16G16B16A16_FLOAT);
    if (hdrFormat && (!outputColor_.color.known || outputColor_.color.isHdr) && tryApply(desiredCs)) {
        swapchainHdrActive_ = true;
        lastDesiredColorSpace_ = desiredCs;
        return;
    }
    // SDR fallback or SDR content.
    const DXGI_COLOR_SPACE_TYPE sdrCs = (format_ == DXGI_FORMAT_R16G16B16A16_FLOAT)
        ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
        : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    // Only a successful SetColorSpace1 (or an already-applied matching space)
    // advances the applied state. A failed transition leaves it intact.
    if (tryApply(sdrCs)) {
        swapchainHdrActive_ = false;
        lastDesiredColorSpace_ = desiredCs;
    }
}

uint64_t ScarlettPresenter::ComputePresentPlaneSignature(
    UINT planeCount,
    const ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
    const ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
    UINT bbW, UINT bbH, DXGI_FORMAT bbFmt, bool useCompose) noexcept
{
    uint64_t h = pc_compat::hash::kFnv1a64OffsetBasis;
    auto mix = [&h](uint64_t v) noexcept {
        h ^= v;
        h *= pc_compat::hash::kFnv1a64Prime;
    };
    mix(planeCount);
    mix(useCompose ? 1ull : 0ull);
    mix(source0 ? desc0.Width : 0ull);
    mix(source0 ? desc0.Height : 0ull);
    mix(source0 ? static_cast<uint64_t>(desc0.Format) : 0ull);
    mix(source1 ? desc1.Width : 0ull);
    mix(source1 ? desc1.Height : 0ull);
    mix(source1 ? static_cast<uint64_t>(desc1.Format) : 0ull);
    mix(bbW);
    mix(bbH);
    mix(static_cast<uint64_t>(bbFmt));
    return h;
}

void ScarlettPresenter::MaybeLogPresentPlanes(
    UINT planeCount, const ScarlettPresentPlane* activePlanes,
    const ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
    const ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
    bool useCompose, uint32_t plane0ColorSpace,
    const ResolvedPlaneRects& rects, const ComposeTransferParams& transfer) noexcept
{
    if (!TraceEnabled()) {
        return;
    }
    using namespace scarlett_present_detail;
    // activePlanes is in the same (possibly HDR-reordered) order as the actual
    // source resources. A clear or an ignored overlay has no P1 input.
    const auto p0 = DescribePreparedPresentPlane(
        source0 && activePlanes && planeCount >= 1u ? &activePlanes[0] : nullptr,
        useCompose, transfer.src0Mode, desc0, width_, height_, rects.srcRect0, rects.dstRect0);
    const auto p1 = DescribePreparedPresentPlane(
        source0 && source1 && useCompose && activePlanes && planeCount >= 2u ? &activePlanes[1] : nullptr,
        useCompose, transfer.src1Mode, desc1, width_, height_, rects.srcRect1, rects.dstRect1);

    const bool hasSubRect = rects.isSrcSubRect || rects.isDstSubRect;
    uint64_t sig = ComputePresentPlaneSignature(
        planeCount, source0, desc0, source1, desc1, width_, height_, format_, useCompose);
    sig ^= (static_cast<uint64_t>(plane0ColorSpace) << 1u) | (hasSubRect ? 1ull : 0ull);
    sig ^= static_cast<uint64_t>(swapchainColorSpace_) << 16u;
    sig = ExtendPresentPlaneTraceSignature(sig, p0, p1);
    const bool isFirst5 = presentCount_ < 5u;
    const bool isTransition = (sig != lastLoggedPlaneSig_) && (planeSigTransitionsLogged_ < 64u);
    const bool isPeriodic = (presentCount_ > 0u) && ((presentCount_ % 600u) == 0u);
    if (!isFirst5 && !isTransition && !isPeriodic) {
        return;
    }
    if (sig != lastLoggedPlaneSig_) {
        lastLoggedPlaneSig_ = sig;
        ++planeSigTransitionsLogged_;
    }
    const char* modeStr = source0 ? (useCompose ? (source1 ? "compose2" : "blit1") : "copy1") : "clear";
    Trace(kPresentPlanesTraceFormat,
          presentCount_, planeCount, modeStr,
          source0 ? static_cast<unsigned long long>(desc0.Width) : 0ull,
          source0 ? desc0.Height : 0u,
          source0 ? static_cast<UINT>(desc0.Format) : 0u,
          static_cast<UINT>(plane0ColorSpace),
          source1 ? static_cast<unsigned long long>(desc1.Width) : 0ull,
          source1 ? desc1.Height : 0u,
          source1 ? static_cast<UINT>(desc1.Format) : 0u,
          width_, height_, static_cast<UINT>(format_),
          static_cast<UINT>(swapchainColorSpace_),
          swapchainHdrActive_ ? 1u : 0u,
          hasSubRect ? 1u : 0u,
          p0.requestedFilter, PresentTraceSampleRouteName(p0.sampling), p0.nonLinearUpscaleUsesLinear ? 1u : 0u,
          p1.sampling != PresentTraceSampleRoute::Absent ? 1u : 0u, p1.declaredColorSpace, p1.preparedDecode,
          p1.requestedFilter, PresentTraceSampleRouteName(p1.sampling), p1.nonLinearUpscaleUsesLinear ? 1u : 0u);
}

HRESULT ScarlettPresenter::EnsureComposeRuntime(DXGI_FORMAT rtvFormat, bool needHdr10Overlay) noexcept
{
    if (!device_) {
        return E_POINTER;
    }
    if (!composeRuntime_) {
        try {
            composeRuntime_ = std::make_unique<ComposeRuntime>();
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }
    auto& rt = *composeRuntime_;
    const HRESULT removedReason = device_->GetDeviceRemovedReason();
    if (FAILED(removedReason) || (FAILED(rt.initFailure) && rt.initFailure != E_OUTOFMEMORY)) {
        return FAILED(removedReason) ? removedReason : rt.initFailure;
    }
    const bool needRegularPso = !rt.pso1Plane || !rt.pso2Plane || rt.psoFormat != rtvFormat;
    const bool needHdr10OverlayPso = needHdr10Overlay && !rt.psoHdr10Overlay;
    if (rt.rootSignature && rt.srvHeap && !needRegularPso && !needHdr10OverlayPso) {
        return S_OK;
    }

    const bool needRegularBytecode = rt.vsBytecode.empty() || rt.ps1Bytecode.empty() || rt.ps2Bytecode.empty();
    const bool needHdr10OverlayBytecode = needHdr10OverlayPso && rt.psHdr10OverlayBytecode.empty();
    if (needRegularBytecode || needHdr10OverlayBytecode) {
        static constexpr char kComposeHlsl[] =
            "cbuffer ComposeParams : register(b0) {\n"
            "    float4 gSrcRect0;\n"
            "    float4 gDstRect0;\n"
            "    float4 gSrcRect1;\n"
            "    float4 gDstRect1;\n"
            "    uint4  gTransfer;\n"
            "    float  gSdrWhiteNits;\n"
            "};\n"
            "struct VsOut {\n"
            "    float4 pos : SV_Position;\n"
            "    float2 uv  : TEXCOORD0;\n"
            "};\n"
            "VsOut VSMain(uint id : SV_VertexID) {\n"
            "    VsOut o;\n"
            "    float2 uv = float2((id << 1) & 2, id & 2);\n"
            "    o.uv = uv;\n"
            "    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);\n"
            "    return o;\n"
            "}\n"
            "Texture2D<float4> gPlane0 : register(t0);\n"
            "Texture2D<float4> gPlane1 : register(t1);\n"
            "SamplerState gLinearClamp : register(s0);\n"
            "static const float kPqM1 = 0.1593017578125f;\n"
            "static const float kPqM2 = 78.84375f;\n"
            "static const float kPqC1 = 0.8359375f;\n"
            "static const float kPqC2 = 18.8515625f;\n"
            "static const float kPqC3 = 18.6875f;\n"
            "float clean1(float x) {\n"
            "    return ((asuint(x) & 0x7FFFFFFFu) > 0x7F800000u) ? 1.0f : saturate(x);\n"
            "}\n"
            "float3 clean3(float3 x) {\n"
            "    return float3(clean1(x.r), clean1(x.g), clean1(x.b));\n"
            "}\n"
            "float cleanNonNeg1(float x) {\n"
            "    uint u = asuint(x);\n"
            "    uint bits = u & 0x7FFFFFFFu;\n"
            "    float infVal = ((u & 0x80000000u) != 0u) ? 0.0f : 1.0f;\n"
            "    float res = max(x, 0.0f);\n"
            "    res = (bits == 0x7F800000u) ? infVal : res;\n"
            "    res = (bits > 0x7F800000u) ? 1.0f : res;\n"
            "    return res;\n"
            "}\n"
            "float3 cleanNonNeg3(float3 x) {\n"
            "    return float3(cleanNonNeg1(x.r), cleanNonNeg1(x.g), cleanNonNeg1(x.b));\n"
            "}\n"
            "float cleanSigned1(float x) {\n"
            "    uint u = asuint(x);\n"
            "    uint bits = u & 0x7FFFFFFFu;\n"
            "    float infVal = ((u & 0x80000000u) != 0u) ? -1.0f : 1.0f;\n"
            "    float res = x;\n"
            "    res = (bits == 0x7F800000u) ? infVal : res;\n"
            "    res = (bits > 0x7F800000u) ? 0.0f : res;\n"
            "    return res;\n"
            "}\n"
            "float3 cleanSigned3(float3 x) {\n"
            "    return float3(cleanSigned1(x.r), cleanSigned1(x.g), cleanSigned1(x.b));\n"
            "}\n"
            "float4 SamplePlane(Texture2D<float4> tex, float4 srcRect, float4 dstRect, float2 uv) {\n"
            "    float4 res = float4(0.0f, 0.0f, 0.0f, 0.0f);\n"
            "    float2 denom = dstRect.zw - dstRect.xy;\n"
            "    if (all(denom > 0.0f)) {\n"
            "        float2 f = (uv - dstRect.xy) / denom;\n"
            "        if (all(f >= 0.0f) && all(f <= 1.0f)) {\n"
            "            float2 sampleUv = lerp(srcRect.xy, srcRect.zw, f);\n"
            "            if (any(srcRect.xy != 0.0f) || any(srcRect.zw != 1.0f)) {\n"
            "                uint width = 1u;\n"
            "                uint height = 1u;\n"
            "                tex.GetDimensions(width, height);\n"
            "                float2 halfTexel = 0.5f / float2(max(width, 1u), max(height, 1u));\n"
            "                float2 mid = 0.5f * (srcRect.xy + srcRect.zw);\n"
            "                float2 uvMin = min(srcRect.xy + halfTexel, mid);\n"
            "                float2 uvMax = max(srcRect.zw - halfTexel, mid);\n"
            "                sampleUv = clamp(sampleUv, uvMin, uvMax);\n"
            "            }\n"
            "            res = tex.SampleLevel(gLinearClamp, sampleUv, 0.0f);\n"
            "        }\n"
            "    }\n"
            "    return res;\n"
            "}\n"
            "float3 SrgbToLinear(float3 c) {\n"
            "    c = clean3(c);\n"
            "    float3 lo = c / 12.92f;\n"
            "    float3 hi = pow(abs((c + 0.055f) / 1.055f), 2.4f);\n"
            "    return lerp(hi, lo, step(c, 0.04045f));\n"
            "}\n"
            "float3 LinearToSrgb(float3 c) {\n"
            "    c = clean3(c);\n"
            "    float3 lo = c * 12.92f;\n"
            "    float3 hi = 1.055f * pow(abs(max(c, 0.0f)), 1.0f / 2.4f) - 0.055f;\n"
            "    return lerp(hi, lo, step(c, 0.0031308f));\n"
            "}\n"
            // Range expansion precedes the existing SDR transfer. Alpha is full range.
            "float3 ExpandStudioRgb8(float3 c) {\n"
            "    return saturate((c * 255.0f - 16.0f) / 219.0f);\n"
            "}\n"
            "float3 PqToLinearNorm(float3 pq) {\n"
            "    float3 p = pow(abs(clean3(pq)), 1.0f / kPqM2);\n"
            "    float3 num = max(p - kPqC1, 0.0f);\n"
            "    float3 den = max(kPqC2 - kPqC3 * p, 1.0e-6f);\n"
            "    return pow(abs(max(num / den, 0.0f)), 1.0f / kPqM1);\n"
            "}\n"
            "float3 LinearNormToPq(float3 lin) {\n"
            "    float3 y = pow(abs(clean3(lin)), kPqM1);\n"
            "    float3 num = kPqC1 + kPqC2 * y;\n"
            "    float3 den = 1.0f + kPqC3 * y;\n"
            "    return clean3(pow(abs(num / den), kPqM2));\n"
            "}\n"
            "float3 Rec2020ToRec709(float3 c) {\n"
            "    return float3(\n"
            "         1.6604910f * c.r - 0.5876411f * c.g - 0.0728499f * c.b,\n"
            "        -0.1245505f * c.r + 1.1328999f * c.g - 0.0083494f * c.b,\n"
            "        -0.0181508f * c.r - 0.1005789f * c.g + 1.1187297f * c.b);\n"
            "}\n"
            "float3 Rec709ToRec2020(float3 c) {\n"
            "    return float3(\n"
            "        0.6274039f * c.r + 0.3292830f * c.g + 0.0433131f * c.b,\n"
            "        0.0690973f * c.r + 0.9195404f * c.g + 0.0113623f * c.b,\n"
            "        0.0163914f * c.r + 0.0880133f * c.g + 0.8955953f * c.b);\n"
            "}\n"
            "float3 DecodePlaneToWorking709(float3 rgb, uint mode) {\n"
            "    float3 res = float3(0.0f, 0.0f, 0.0f);\n"
            "    if (mode == 0u) {\n"
            "        res = SrgbToLinear(rgb);\n"
            "    } else if (mode == 5u) {\n"
            "        res = SrgbToLinear(ExpandStudioRgb8(rgb));\n"
            "    } else if (mode == 1u) {\n"
            "        res = cleanNonNeg3(rgb);\n"
            "    } else if (mode == 2u) {\n"
            "        res = cleanSigned3(rgb) * (80.0f / gSdrWhiteNits);\n"
            "    } else {\n"
            "        float3 pq = rgb;\n"
            "        if (mode == 4u) {\n"
            "            pq = clean3((pq - (64.0f / 1023.0f)) / (876.0f / 1023.0f));\n"
            "        }\n"
            "        float3 lin2020 = PqToLinearNorm(pq) * (10000.0f / gSdrWhiteNits);\n"
            "        res = Rec2020ToRec709(lin2020);\n"
            "    }\n"
            "    return res;\n"
            "}\n"
            "float3 TonemapHdrToSdr(float3 rgb) {\n"
            "    rgb = cleanNonNeg3(rgb);\n"
            "    float luma = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));\n"
            "    float3 res = float3(0.0f, 0.0f, 0.0f);\n"
            "    if (luma > 1.0e-5f) {\n"
            "        const float knee = 0.75f;\n"
            "        float mappedLuma = luma;\n"
            "        if (luma > knee) {\n"
            "            float over = luma - knee;\n"
            "            mappedLuma = knee + (1.0f - knee) * (over / (over + (1.0f - knee)));\n"
            "        }\n"
            "        float3 scaled = rgb * (mappedLuma / luma);\n"
            "        float maxCh = max(scaled.r, max(scaled.g, scaled.b));\n"
            "        if (maxCh > 1.0f) {\n"
            "            scaled = lerp(scaled / maxCh, float3(1.0f, 1.0f, 1.0f), saturate((maxCh - 1.0f) * 0.25f));\n"
            "        }\n"
            "        res = clean3(scaled);\n"
            "    }\n"
            "    return res;\n"
            "}\n"
            "float3 EncodeWorking709ToDst(float3 rgb, uint dstMode) {\n"
            "    float3 res = float3(0.0f, 0.0f, 0.0f);\n"
            "    if (dstMode == 0u) {\n"
            "        res = LinearToSrgb(rgb);\n"
            "    } else if (dstMode == 1u || dstMode == 4u) {\n"
            "        res = clean3(rgb);\n"
            "    } else if (dstMode == 2u) {\n"
            "        res = cleanSigned3(rgb) * (gSdrWhiteNits / 80.0f);\n"
            "    } else {\n"
            "        float3 lin2020 = max(Rec709ToRec2020(rgb), 0.0f);\n"
            "        res = LinearNormToPq(lin2020 * (gSdrWhiteNits / 10000.0f));\n"
            "    }\n"
            "    return res;\n"
            "}\n"
            "float4 PSBlit1Plane(VsOut i) : SV_Target0 {\n"
            "    float4 scene = SamplePlane(gPlane0, gSrcRect0, gDstRect0, i.uv);\n"
            // Preserve the encoded-domain blit for a full-range UNORM output.
            "    if (gTransfer.x == 5u && gTransfer.z == 0u) {\n"
            "        return float4(ExpandStudioRgb8(scene.rgb), scene.a);\n"
            "    }\n"
            "    float3 outRgb = float3(0.0f, 0.0f, 0.0f);\n"
            "    if ((gTransfer.x == 0u && gTransfer.z == 0u) ||\n"
            "        (gTransfer.x == 3u && gTransfer.z == 3u)) {\n"
            "        outRgb = clean3(scene.rgb);\n"
            "    } else if (gTransfer.x == 2u && gTransfer.z == 2u) {\n"
            "        outRgb = cleanSigned3(scene.rgb);\n"
            "    } else {\n"
            "        float3 work = DecodePlaneToWorking709(scene.rgb, gTransfer.x);\n"
            "        if ((gTransfer.w & 1u) != 0u) {\n"
            "            work = TonemapHdrToSdr(work);\n"
            "        }\n"
            "        outRgb = EncodeWorking709ToDst(work, gTransfer.z);\n"
            "    }\n"
            "    return float4(outRgb, 1.0f);\n"
            "}\n"
            "float4 PSCompose2Plane(VsOut i) : SV_Target0 {\n"
            "    float4 scene = SamplePlane(gPlane0, gSrcRect0, gDstRect0, i.uv);\n"
            "    float4 overlay = SamplePlane(gPlane1, gSrcRect1, gDstRect1, i.uv);\n"
            "    float3 sceneWork = DecodePlaneToWorking709(scene.rgb, gTransfer.x);\n"
            "    if ((gTransfer.w & 1u) != 0u) {\n"
            "        sceneWork = TonemapHdrToSdr(sceneWork);\n"
            "    }\n"
            "    float3 uiWork = DecodePlaneToWorking709(overlay.rgb, gTransfer.y);\n"
            "    float alpha = clean1(overlay.a);\n"
            "    float3 comp = uiWork + sceneWork * (1.0f - alpha);\n"
            "    return float4(EncodeWorking709ToDst(comp, gTransfer.z), 1.0f);\n"
            "}\n"
            // The F1 layer contains premultiplied scRGB at 80 nits per unit.
            // Load exact pixels so an unaffected PQ code survives bit for bit.
            "float4 PSBlendHdr10Overlay(VsOut i) : SV_Target0 {\n"
            "    int3 texel = int3(int2(i.pos.xy), 0);\n"
            "    float4 scene = gPlane0.Load(texel);\n"
            "    float4 overlay = gPlane1.Load(texel);\n"
            "    float alpha = saturate(overlay.a);\n"
            "    if (alpha == 0.0f) return scene;\n"
            "    float3 overlay2020 = Rec709ToRec2020(overlay.rgb) * (80.0f / 10000.0f);\n"
            "    float3 scene2020 = PqToLinearNorm(scene.rgb);\n"
            "    float3 rgb = LinearNormToPq(overlay2020 + scene2020 * (1.0f - alpha));\n"
            "    return float4(rgb, alpha + scene.a * (1.0f - alpha));\n"
            "}\n";
        constexpr UINT kCompileFlags = (1u << 11) | (1u << 15) | (1u << 18);
        auto compileStage = [&](const char* entry, const char* target, std::vector<uint8_t>& outBytes) -> HRESULT {
            std::string errMsg;
            if (translated_detail::CompileOrLoadCachedDxbc(
                    "present_compose",
                    kComposeHlsl, sizeof(kComposeHlsl) - 1u,
                    entry, target, kCompileFlags, nullptr, outBytes, &errMsg)) {
                return S_OK;
            }
            const HRESULT hr = E_FAIL;
            if (!errMsg.empty()) {
                Trace("[pc_compat][present_compose] compile %s failed: %.240s", entry, errMsg.c_str());
            }
            return hr;
        };
        if (needRegularBytecode) {
            HRESULT hr = compileStage("VSMain", "vs_5_0", rt.vsBytecode);
            if (SUCCEEDED(hr)) {
                hr = compileStage("PSBlit1Plane", "ps_5_0", rt.ps1Bytecode);
            }
            if (SUCCEEDED(hr)) {
                hr = compileStage("PSCompose2Plane", "ps_5_0", rt.ps2Bytecode);
            }
            if (FAILED(hr)) {
                rt.ResetBlobs();
                rt.initFailure = hr;
                return hr;
            }
        }
        if (needHdr10OverlayBytecode) {
            const HRESULT hr = compileStage("PSBlendHdr10Overlay", "ps_5_0", rt.psHdr10OverlayBytecode);
            if (FAILED(hr)) {
                return hr;
            }
        }
    }

    if (!rt.rootSignature) {
        const PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeFn =
            translated_detail::GetSystemD3D12Serialize().serializeV1;
        if (!serializeFn) {
            const HRESULT hr = HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
            rt.initFailure = hr;
            if (rt.failureLogCount < 4u) {
                ++rt.failureLogCount;
                Trace("[pc_compat][present_compose] D3D12SerializeRootSignature unavailable");
            }
            return hr;
        }
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 2u;
        srvRange.BaseShaderRegister = 0u;
        srvRange.RegisterSpace = 0u;
        srvRange.OffsetInDescriptorsFromTableStart = 0u;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable.NumDescriptorRanges = 1u;
        params[0].DescriptorTable.pDescriptorRanges = &srvRange;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants.ShaderRegister = 0u;
        params[1].Constants.RegisterSpace = 0u;
        params[1].Constants.Num32BitValues = kComposeRootDwords;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MipLODBias = 0.0f;
        sampler.MaxAnisotropy = 1u;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
        sampler.MinLOD = 0.0f;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0u;
        sampler.RegisterSpace = 0u;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = static_cast<UINT>(std::size(params));
        rsDesc.pParameters = params;
        rsDesc.NumStaticSamplers = 1u;
        rsDesc.pStaticSamplers = &sampler;
        rsDesc.Flags =
            D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
            D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

        ComPtr<ID3DBlob> serialized;
        ComPtr<ID3DBlob> rsErrors;
        HRESULT hr = serializeFn(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                                 serialized.GetAddressOf(), rsErrors.GetAddressOf());
        if (FAILED(hr)) {
            rt.initFailure = hr;
            return hr;
        }
        hr = device_->CreateRootSignature(
            0u, serialized->GetBufferPointer(), serialized->GetBufferSize(),
            IID_PPV_ARGS(rt.rootSignature.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            rt.initFailure = hr;
            return hr;
        }
    }

    if (!rt.srvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        // Keep the title compose and final HDR overlay SRVs in separate
        // pairs. Rewriting the earlier descriptor table would race the GPU.
        heapDesc.NumDescriptors = kCopySlotCount * 4u;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        heapDesc.NodeMask = 0u;
        const HRESULT hr = device_->CreateDescriptorHeap(
            &heapDesc, IID_PPV_ARGS(rt.srvHeap.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            rt.initFailure = hr;
            return hr;
        }
        rt.srvStride = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    if (needRegularPso || needHdr10OverlayPso) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rt.rootSignature.Get();
        psoDesc.VS = {rt.vsBytecode.data(), rt.vsBytecode.size()};
        psoDesc.BlendState.AlphaToCoverageEnable = FALSE;
        psoDesc.BlendState.IndependentBlendEnable = FALSE;
        psoDesc.BlendState.RenderTarget[0].BlendEnable = FALSE;
        psoDesc.BlendState.RenderTarget[0].LogicOpEnable = FALSE;
        psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        psoDesc.SampleMask = UINT_MAX;
        psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        psoDesc.RasterizerState.DepthClipEnable = TRUE;
        psoDesc.DepthStencilState.DepthEnable = FALSE;
        psoDesc.DepthStencilState.StencilEnable = FALSE;
        psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        psoDesc.NumRenderTargets = 1u;
        psoDesc.RTVFormats[0] = rtvFormat;
        psoDesc.SampleDesc = {1u, 0u};

        if (needRegularPso) {
            psoDesc.PS = {rt.ps1Bytecode.data(), rt.ps1Bytecode.size()};
            ComPtr<ID3D12PipelineState> pso1;
            HRESULT hr = device_->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(pso1.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            psoDesc.PS = {rt.ps2Bytecode.data(), rt.ps2Bytecode.size()};
            ComPtr<ID3D12PipelineState> pso2;
            hr = device_->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(pso2.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            rt.pso1Plane = std::move(pso1);
            rt.pso2Plane = std::move(pso2);
            rt.psoFormat = rtvFormat;
        }
        if (needHdr10OverlayPso) {
            psoDesc.PS = {rt.psHdr10OverlayBytecode.data(), rt.psHdr10OverlayBytecode.size()};
            const HRESULT hr = device_->CreateGraphicsPipelineState(
                &psoDesc, IID_PPV_ARGS(rt.psoHdr10Overlay.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
        }
    }
    rt.initFailure = S_OK;
    return S_OK;
}

void ScarlettPresenter::RecordComposePass(
    ID3D12GraphicsCommandList& commands,
    UINT slotIndex,
    D3D12_CPU_DESCRIPTOR_HANDLE rtv,
    ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
    ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
    const ResolvedPlaneRects& rects,
    const ComposeTransferParams& transfer, bool hdr10Overlay) noexcept
{
    auto& rt = *composeRuntime_;
    auto& planeTelemetry = GetScarlettPresentPlaneTelemetry();
    const SIZE_T baseOffset = (SIZE_T{slotIndex} * 4u + (hdr10Overlay ? 2u : 0u)) * rt.srvStride;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = rt.srvHeap->GetCPUDescriptorHandleForHeapStart();
    cpu0.ptr += baseOffset;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = cpu0;
    cpu1.ptr += rt.srvStride;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = rt.srvHeap->GetGPUDescriptorHandleForHeapStart();
    gpu0.ptr += baseOffset;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv0{};
    srv0.Format = MapPresentSourceSrvFormat(desc0.Format);
    srv0.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv0.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv0.Texture2D.MostDetailedMip = 0u;
    srv0.Texture2D.MipLevels = 1u;

    // HDR overlay sources are persistent. Reuse is allowed only for the
    // same ring slot after its previous fence was waited on and cleared
    // (copySlots_[slotIndex].fenceValue == 0), so the descriptor slot at
    // baseOffset is no longer read by the GPU.
    const bool hdrCacheable = hdr10Overlay && slotIndex < ScarlettPresenter::kCopySlotCount;
    const bool hdrSlotWaited = hdrCacheable && copySlots_[slotIndex].fenceValue == 0u;
    const auto sameSrvDesc = [](const D3D12_SHADER_RESOURCE_VIEW_DESC& lhs,
                                const D3D12_SHADER_RESOURCE_VIEW_DESC& rhs) noexcept {
        return lhs.Format == rhs.Format && lhs.ViewDimension == rhs.ViewDimension &&
               lhs.Shader4ComponentMapping == rhs.Shader4ComponentMapping &&
               lhs.Texture2D.MostDetailedMip == rhs.Texture2D.MostDetailedMip &&
               lhs.Texture2D.MipLevels == rhs.Texture2D.MipLevels &&
               lhs.Texture2D.PlaneSlice == rhs.Texture2D.PlaneSlice &&
               lhs.Texture2D.ResourceMinLODClamp == rhs.Texture2D.ResourceMinLODClamp;
    };
    if (hdrCacheable) {
        auto& cache0 = rt.hdr10OverlaySrvCache[slotIndex][0u];
        if (!(hdrSlotWaited && cache0.valid && cache0.resource.Get() == source0 &&
              sameSrvDesc(cache0.srvDesc, srv0))) {
            device_->CreateShaderResourceView(source0, &srv0, cpu0);
            planeTelemetry.hdrOverlaySrvCreations.fetch_add(1ull, std::memory_order_relaxed);
            cache0.resource = source0;
            cache0.srvDesc = srv0;
            cache0.valid = source0 != nullptr;
        } else {
            planeTelemetry.hdrOverlaySrvCacheHits.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else {
        device_->CreateShaderResourceView(source0, &srv0, cpu0);
        // Not cacheable: attribute by pass (HDR creation vs first pass).
        if (hdr10Overlay) {
            planeTelemetry.hdrOverlaySrvCreations.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            planeTelemetry.firstPassSrvCreations.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    if (source1) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv1{};
        srv1.Format = MapPresentSourceSrvFormat(desc1.Format);
        srv1.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv1.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv1.Texture2D.MostDetailedMip = 0u;
        srv1.Texture2D.MipLevels = 1u;
        if (hdrCacheable) {
            auto& cache1 = rt.hdr10OverlaySrvCache[slotIndex][1u];
            if (!(hdrSlotWaited && cache1.valid && cache1.resource.Get() == source1 &&
                  sameSrvDesc(cache1.srvDesc, srv1))) {
                device_->CreateShaderResourceView(source1, &srv1, cpu1);
                planeTelemetry.hdrOverlaySrvCreations.fetch_add(1ull, std::memory_order_relaxed);
                cache1.resource = source1;
                cache1.srvDesc = srv1;
                cache1.valid = true;
            } else {
                planeTelemetry.hdrOverlaySrvCacheHits.fetch_add(1ull, std::memory_order_relaxed);
            }
        } else {
            device_->CreateShaderResourceView(source1, &srv1, cpu1);
            if (hdr10Overlay) {
                planeTelemetry.hdrOverlaySrvCreations.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                planeTelemetry.firstPassSrvCreations.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    } else if (!hdr10Overlay) {
        // The two-slot table (t0/t1) is part of the root-signature contract
        // even though PSBlit1Plane samples only t0, so t1 must still be
        // written. In this single-plane path t1 holds the same view as t0
        // by construction: same source0 and srv0, freshly created above,
        // so resource/format/mip match exactly after any resize. Copy the
        // descriptor instead of creating the identical SRV a second time.
        // The caller has already waited on this ring slot's fence.
        device_->CopyDescriptors(1u, &cpu1, nullptr, 1u, &cpu0, nullptr,
                                 D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        planeTelemetry.firstPassDescriptorCopies.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        if (hdrCacheable) {
            // cpu1 now mirrors source0, so cache1 no longer describes it.
            auto& cache1 = rt.hdr10OverlaySrvCache[slotIndex][1u];
            cache1.resource.Reset();
            cache1.srvDesc = {};
            cache1.valid = false;
        }
        device_->CreateShaderResourceView(source0, &srv0, cpu1);
        planeTelemetry.hdrSingleSourceFallbackCreations.fetch_add(1ull, std::memory_order_relaxed);
    }

    ID3D12DescriptorHeap* heaps[]{rt.srvHeap.Get()};
    commands.SetDescriptorHeaps(1u, heaps);
    commands.SetGraphicsRootSignature(rt.rootSignature.Get());
    commands.SetPipelineState(hdr10Overlay ? rt.psoHdr10Overlay.Get()
                                         : (source1 ? rt.pso2Plane.Get() : rt.pso1Plane.Get()));
    commands.OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
    const D3D12_VIEWPORT fullViewport{
        0.0f,
        0.0f,
        static_cast<float>(width_),
        static_cast<float>(height_),
        0.0f, 1.0f};
    if (rects.contentViewport) {
        constexpr float black[4]{0.0f, 0.0f, 0.0f, 1.0f};
        commands.ClearRenderTargetView(rtv, black, 0u, nullptr);
    }
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(width_), static_cast<LONG>(height_)};
    commands.RSSetViewports(1u, rects.contentViewport ? &*rects.contentViewport : &fullViewport);
    commands.RSSetScissorRects(1u, &scissor);
    commands.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commands.SetGraphicsRootDescriptorTable(0u, gpu0);
    ComposeRootConstants constants{};
    std::memcpy(constants.srcRect0, rects.srcRect0, sizeof(constants.srcRect0));
    std::memcpy(constants.dstRect0, rects.dstRect0, sizeof(constants.dstRect0));
    std::memcpy(constants.srcRect1, rects.srcRect1, sizeof(constants.srcRect1));
    std::memcpy(constants.dstRect1, rects.dstRect1, sizeof(constants.dstRect1));
    constants.transfer[0] = transfer.src0Mode;
    constants.transfer[1] = transfer.src1Mode;
    constants.transfer[2] = transfer.dstMode;
    constants.transfer[3] = transfer.flags;
    // In HDR the common working white scales SDR layers while the HDR scene
    // stays absolute through the reciprocal input and output conversions.
    // Keep the SDR tone-mapping reference independent of the Windows slider.
    constants.sdrWhiteNits =
        scarlett_present_detail::PresentCompositionWhiteNits(swapchainHdrActive_, outputColor_.color);
    commands.SetGraphicsRoot32BitConstants(1u, kComposeRootDwords, &constants, 0u);
    commands.DrawInstanced(3u, 1u, 0u, 0u);
}

HRESULT ScarlettPresenter::PrepareHdr10Overlay() noexcept
{
    const HRESULT prepare = EnsureComposeRuntime(DXGI_FORMAT_R10G10B10A2_UNORM, true);
    if (FAILED(prepare)) {
        return prepare;
    }
    auto& rt = *composeRuntime_;
    if (rt.hdr10OverlayLayer) {
        return S_OK;
    }

    // Preserve the ordinary title-plane path and its pre-overlay readback.
    // The swapchain may lack SRV usage. Keep a private, sampleable scene copy.
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, width_, height_,
        1u, 1u, DXGI_FORMAT_R10G10B10A2_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> scene;
    HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(scene.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    const D3D12_RESOURCE_DESC sceneDesc = desc;
    desc.Format = kHdr10OverlayLayerFormat;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const D3D12_CLEAR_VALUE clear{desc.Format, {0.0f, 0.0f, 0.0f, 0.0f}};
    ComPtr<ID3D12Resource> overlay;
    hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_RENDER_TARGET, &clear, IID_PPV_ARGS(overlay.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    device_->CreateRenderTargetView(overlay.Get(), nullptr, BackbufferRtv(kSwapchainBufferCount));
    rt.hdr10SceneCopy = std::move(scene);
    rt.hdr10OverlayLayer = std::move(overlay);
    rt.hdr10SceneDesc = sceneDesc;
    rt.hdr10LayerDesc = desc;
    // Cached descriptions above come from the creation parameters, not
    // from GetDesc on the staging resources (see stagingDescReads).
    GetScarlettPresentPlaneTelemetry().hdrOverlayAllocations.fetch_add(
        1ull, std::memory_order_relaxed);
    return S_OK;
}

D3D12_CPU_DESCRIPTOR_HANDLE ScarlettPresenter::BeginHdr10Overlay(
    ID3D12GraphicsCommandList& commands, ID3D12Resource* backbuffer,
    D3D12_RESOURCE_STATES& currentState) noexcept
{
    // The presenter submits all uses in order on a single graphics queue.
    // Both scratch textures return to their initial state before submission.
    auto& rt = *composeRuntime_;
    rt.hdr10OverlayFence = lastSignaledFenceValue_ + 1u;
    Transition(commands, backbuffer, currentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    currentState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    commands.CopyResource(rt.hdr10SceneCopy.Get(), backbuffer);
    const auto rtv = BackbufferRtv(kSwapchainBufferCount);
    constexpr float transparent[4]{};
    commands.ClearRenderTargetView(rtv, transparent, 0u, nullptr);
    return rtv;
}

void ScarlettPresenter::EndHdr10Overlay(
    ID3D12GraphicsCommandList& commands, ID3D12Resource* backbuffer,
    D3D12_RESOURCE_STATES& currentState, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
    bool composite) noexcept
{
    if (!composite) {
        return;
    }
    GetScarlettPresentPlaneTelemetry().hdrOverlayFrames.fetch_add(
        1ull, std::memory_order_relaxed);
    auto& rt = *composeRuntime_;
    auto* scene = rt.hdr10SceneCopy.Get();
    auto* layer = rt.hdr10OverlayLayer.Get();
    constexpr auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    Transition(commands, scene, D3D12_RESOURCE_STATE_COPY_DEST, read);
    Transition(commands, layer, D3D12_RESOURCE_STATE_RENDER_TARGET, read);
    Transition(commands, backbuffer, currentState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    currentState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    RecordComposePass(commands, copySlotIndex_, rtv, scene, rt.hdr10SceneDesc,
        layer, rt.hdr10LayerDesc, {}, {}, true);
    Transition(commands, scene, read, D3D12_RESOURCE_STATE_COPY_DEST);
    Transition(commands, layer, read, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

void ScarlettPresenter::ReleaseHdr10Overlay(bool queueRetired) noexcept
{
    if (composeRuntime_ && composeRuntime_->hdr10OverlayLayer &&
        (queueRetired || fence_->GetCompletedValue() >= composeRuntime_->hdr10OverlayFence)) {
        composeRuntime_->hdr10OverlayLayer.Reset();
        composeRuntime_->hdr10SceneCopy.Reset();
        composeRuntime_->hdr10SceneDesc = {};
        composeRuntime_->hdr10LayerDesc = {};
        GetScarlettPresentPlaneTelemetry().hdrOverlayReleases.fetch_add(
            1ull, std::memory_order_relaxed);
        composeRuntime_->hdr10OverlayFence = 0u;
        for (auto& slotCache : composeRuntime_->hdr10OverlaySrvCache) {
            for (auto& entry : slotCache) {
                entry.resource.Reset();
                entry.srvDesc = {};
                entry.valid = false;
            }
        }
    }
}

HRESULT ScarlettPresenter::PrepareSwapchain(
    ID3D12CommandQueue* queue,
    IDXGIFactory2* factory,
    UINT targetWidth,
    UINT targetHeight,
    DXGI_FORMAT targetFormat)
{
    if (!targetWidth || !targetHeight) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const DXGI_FORMAT format = NormalizeSwapchainFormat(targetFormat);
    if (format == DXGI_FORMAT_UNKNOWN) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (swapchain_) {
        const bool windowValid = IsWindow(window_) != FALSE;
        if (windowValid && width_ == targetWidth && height_ == targetHeight &&
            (format_ == format || requestedFormat_ == format)) {
            // The driver may have accepted only the SDR fallback. Keep the
            // stable chain until the request or output capabilities change.
            requestedFormat_ = format;
            return S_OK;
        }
        const HRESULT wait = WaitForAllCopies();
        if (FAILED(wait)) {
            return wait;
        }
        ReleaseHdr10Overlay(true);
        if (windowValid) {
            // DXGI requires releasing outstanding backbuffer references before ResizeBuffers.
            // Save old references out of backbuffers_ only long enough to call ResizeBuffers;
            // if ResizeBuffers fails and we cannot recreate, re-acquire the unchanged buffers.
            for (auto& buffer : backbuffers_) {
                buffer.Reset();
            }
            DXGI_FORMAT resizedFormat = format;
            HRESULT hr = swapchain_->ResizeBuffers(0, targetWidth, targetHeight, resizedFormat, swapchainFlags_);
            if (FAILED(hr) && !IsDeviceLostHr(hr) && resizedFormat != DXGI_FORMAT_R8G8B8A8_UNORM) {
                resizedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
                hr = swapchain_->ResizeBuffers(0, targetWidth, targetHeight, resizedFormat, swapchainFlags_);
            }
            if (SUCCEEDED(hr)) {
                width_ = targetWidth;
                height_ = targetHeight;
                if (format_ != resizedFormat) {
                    // Until the new format's color space is configured, do
                    // not interpret the backbuffer with the old HDR transfer.
                    swapchainColorSpace_ = resizedFormat == DXGI_FORMAT_R16G16B16A16_FLOAT
                        ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                        : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
                    swapchainHdrActive_ = false;
                }
                format_ = resizedFormat;
                requestedFormat_ = format;
                swapchainColorSpaceValid_ = false;
                outputColorSpaceNeedsCheck_ = true;
                return S_OK;
            }
            if (IsDeviceLostHr(hr) || !factory) {
                // Restore backbuffer views on the unchanged swapchain if still live.
                if (!IsDeviceLostHr(hr) && device_ && clearView_) {
                    for (UINT i = 0u; i < kSwapchainBufferCount; ++i) {
                        if (SUCCEEDED(swapchain_->GetBuffer(i, IID_PPV_ARGS(backbuffers_[i].GetAddressOf())))) {
                            device_->CreateRenderTargetView(backbuffers_[i].Get(), nullptr, BackbufferRtv(i));
                        }
                    }
                }
                return hr;
            }
            // Recoverable ResizeBuffers failure with a factory available: recreate cleanly below.
        } else {
            for (auto& buffer : backbuffers_) {
                buffer.Reset();
            }
        }
    }
    if (!factory) {
        return E_POINTER;
    }
    swapchain_.Reset();
    swapchainColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    lastDesiredColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    swapchainColorSpaceValid_ = false;
    swapchainHdrActive_ = false;
    outputColorSpaceNeedsCheck_ = true;
    outputColor_ = {};
    HWND window{};
    EnumWindows(&FindWindow, reinterpret_cast<LPARAM>(&window));
    if (!window) {
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = targetWidth;
    desc.Height = targetHeight;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kSwapchainBufferCount;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    wchar_t vsync[2]{};
    const DWORD lastError = GetLastError();
    const bool enableVsync = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_VSYNC", vsync, 2) == 1u &&
                             vsync[0] == L'1';
    SetLastError(lastError);
    if (!enableVsync) {
        ComPtr<IDXGIFactory5> factory5;
        BOOL allowTearing = FALSE;
        if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(factory5.GetAddressOf()))) &&
            SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                    &allowTearing, sizeof(allowTearing))) &&
            allowTearing) {
            desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }
    }
    ComPtr<IDXGISwapChain1> created;
    HRESULT hr = factory->CreateSwapChainForHwnd(queue, window, &desc, nullptr, nullptr, created.GetAddressOf());
    if (FAILED(hr) && !IsDeviceLostHr(hr) && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        hr = factory->CreateSwapChainForHwnd(queue, window, &desc, nullptr, nullptr, created.GetAddressOf());
    }
    if (FAILED(hr)) {
        return hr;
    }
    hr = created.As(&swapchain_);
    if (SUCCEEDED(hr)) {
        window_ = window;
        width_ = desc.Width;
        height_ = desc.Height;
        format_ = desc.Format;
        requestedFormat_ = format;
        swapchainFlags_ = desc.Flags;
        syncInterval_ = enableVsync ? 1u : 0u;
        presentTearingEnabled_ = (!enableVsync) && ((desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0u);
        swapchainColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        lastDesiredColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        swapchainColorSpaceValid_ = false;
        swapchainHdrActive_ = false;
    }
    return hr;
}

HRESULT ScarlettPresenter::PrepareCommands(ID3D12CommandQueue* queue)
{
    ComPtr<ID3D12Device> device;
    std::array<CopySlot, kCopySlotCount> slots;
    ComPtr<ID3D12DescriptorHeap> clearView;
    ComPtr<ID3D12Fence> fence;
    HRESULT hr = queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    for (auto& slot : slots) {
        if (FAILED(hr)) {
            return hr;
        }
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(slot.allocator.GetAddressOf()));
        if (SUCCEEDED(hr)) {
            hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
                                           IID_PPV_ARGS(slot.commands.GetAddressOf()));
        }
        if (SUCCEEDED(hr)) {
            hr = slot.commands->Close();
        }
    }
    if (SUCCEEDED(hr)) {
        const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kSwapchainBufferCount + 1u,
                                             D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(clearView.GetAddressOf()));
    }
    if (SUCCEEDED(hr)) {
        hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    }
    if (SUCCEEDED(hr)) {
        composeRuntime_.reset();
        if (overlayRuntime_) {
            overlayRuntime_->f1Panel.Shutdown();
            overlayRuntime_->initialUpscalerSynced = false;
        }
        device_ = std::move(device);
        queue_ = queue;
        copySlots_ = std::move(slots);
        clearView_ = std::move(clearView);
        rtvStride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        fence_ = std::move(fence);
        static_cast<void>(gpuTimestamps_.Initialize(device_.Get(), queue_.Get(), kCopySlotCount));
    }
    return hr;
}

D3D12_CPU_DESCRIPTOR_HANDLE ScarlettPresenter::BackbufferRtv(UINT index) const noexcept
{
    auto handle = clearView_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += SIZE_T{index} * rtvStride_;
    return handle;
}

UINT64 ScarlettPresenter::QueryPerfCounterNow() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart > 0 ? static_cast<UINT64>(now.QuadPart) : 0ull;
}

UINT64 ScarlettPresenter::QueryPerfFreqCachedPresenter() noexcept
{
    static const UINT64 freq = []() noexcept -> UINT64 {
        LARGE_INTEGER li{};
        return (QueryPerformanceFrequency(&li) && li.QuadPart > 0)
            ? static_cast<UINT64>(li.QuadPart)
            : 10000000ull;
    }();
    return freq;
}

HRESULT ScarlettPresenter::WaitForFenceValue(UINT64 value, bool* didBlock) const
{
    if (didBlock) {
        *didBlock = false;
    }
    if (value == 0u) {
        return S_OK;
    }
    const HRESULT progress = CheckFenceProgress(fence_.Get(), value, device_.Get());
    if (progress != S_FALSE) {
        return progress;
    }
    if (didBlock) {
        *didBlock = true;
    }
    // A wake alone is not retirement. Use the common completion check so
    // device removal is reported even when the presentation slot is blocked.
    return WaitForFenceProgress(fence_.Get(), value, INFINITE, device_.Get());
}

HRESULT ScarlettPresenter::WaitForAllCopies()
{
    if (!fence_) {
        return S_OK;
    }
    if (FAILED(queueStatus_)) {
        // The list was executed before the signal failed. Queue a retirement marker again.
        const UINT64 value = lastSignaledFenceValue_ + 1u;
        const HRESULT hr = queue_->Signal(fence_.Get(), value);
        if (FAILED(hr)) {
            return hr;
        }
        lastSignaledFenceValue_ = value;
        // Execute succeeded before the signal failed. The recovery marker
        // retires that slot's fence value.
        copySlots_[copySlotIndex_].fenceValue = value;
        queueStatus_ = S_OK;
    }
    const HRESULT hr = WaitForFenceValue(lastSignaledFenceValue_);
    if (SUCCEEDED(hr)) {
        gpuTimestamps_.DrainCompletedSlots();
        gpuTimestamps_.ResetTracking();
        for (auto& slot : copySlots_) {
            for (auto& capture : slot.captures) capture.Consume();
            slot.inFlightSource.Reset();
            slot.inFlightSource1.Reset();
            slot.fenceValue = 0u;
        }
    }
    return hr;
}

double ScarlettPresenter::AdvancePresentTiming(double& outRawFrameMs) noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (qpcFreq_ == 0) {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            qpcFreq_ = freq.QuadPart;
        }
    }
    double rawMs = 0.0;
    if (qpcFreq_ > 0 && lastPresentQpc_ != 0 && now.QuadPart > lastPresentQpc_) {
        rawMs =
            static_cast<double>(now.QuadPart - lastPresentQpc_) * 1000.0 /
            static_cast<double>(qpcFreq_);
        if (rawMs >= 0.05 && rawMs <= 10000.0) {
            if (!hasEmaFrameMs_) {
                emaFrameMs_ = rawMs;
                hasEmaFrameMs_ = true;
            } else {
                const double alpha = 1.0 - std::exp(-rawMs / 250.0);
                emaFrameMs_ += alpha * (rawMs - emaFrameMs_);
            }
        }
    }
    lastPresentQpc_ = now.QuadPart;
    outRawFrameMs = rawMs;
    return hasEmaFrameMs_ ? emaFrameMs_ : 0.0;
}

void ScarlettPresenter::Transition(ID3D12GraphicsCommandList& commands, ID3D12Resource* resource,
                                   D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    commands.ResourceBarrier(1, &barrier);
}

} // namespace pc_compat
