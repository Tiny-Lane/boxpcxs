#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "scarlett_resource_proxy.h"
#include "scarlett_timestamp_readback.h"
#include "scarlett_vram_budget.h"
#include "overlay/hud_overlay.h"
#include "overlay/f1_control_panel.h"
#include "../debug_trace.h"

#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace pc_compat {

using F1PanelWaitForGpuCallback = HRESULT(*)(void*) noexcept;
void SetF1PanelWaitForGpuCallback(F1ControlPanel* panel,
                                  F1PanelWaitForGpuCallback waitFn,
                                  void* userData) noexcept;
void SetF1PanelOutputColorSpace(F1ControlPanel* panel,
                                DXGI_COLOR_SPACE_TYPE colorSpace) noexcept;
void SetHudOverlayOutputColorSpace(HudOverlay* overlay,
                                   DXGI_COLOR_SPACE_TYPE colorSpace) noexcept;

// Lock-free process-wide Present timing profile separating 3D frames from UI frames.
// Tracks WaitForFenceValue(slot.fenceValue) backpressure stalls and IDXGISwapChain::Present()
// durations independently so fast UI frames cannot dilute 3D Present bottleneck visibility.
struct ScarlettPresentTimingProfile {
    static constexpr size_t kWaitSampleCapacity = 2048u;

    std::atomic<UINT64> pres3dCount{0ull};
    std::atomic<UINT64> pres3dWaitTicksSum{0ull};
    std::atomic<UINT64> pres3dWaitTicksMax{0ull};
    std::atomic<UINT64> pres3dWaitBlockedCount{0ull};
    std::atomic<UINT64> pres3dCallTicksSum{0ull};
    std::atomic<UINT64> pres3dCallTicksMax{0ull};
    std::atomic<UINT64> pres3dTotalTicksSum{0ull};
    std::atomic<UINT64> pres3dTotalTicksMax{0ull};

    std::atomic<UINT64> presUiCount{0ull};
    std::atomic<UINT64> presUiWaitTicksSum{0ull};
    std::atomic<UINT64> presUiWaitTicksMax{0ull};
    std::atomic<UINT64> presUiWaitBlockedCount{0ull};
    std::atomic<UINT64> presUiCallTicksSum{0ull};
    std::atomic<UINT64> presUiCallTicksMax{0ull};
    std::atomic<UINT64> diagnosticCapturesQueued{0ull};
    std::atomic<UINT64> diagnosticCapturesDropped{0ull};

    std::array<std::atomic<uint32_t>, kWaitSampleCapacity> pres3dWaitUsSamples{};
    std::atomic<UINT64> pres3dWaitSampleWriteSeq{0ull};

    static void AtomicUpdateMax(std::atomic<UINT64>& target, UINT64 value) noexcept
    {
        UINT64 prev = target.load(std::memory_order_relaxed);
        while (value > prev &&
               !target.compare_exchange_weak(prev, value, std::memory_order_relaxed)) {
        }
    }

    void RecordPresent(bool is3dFrame, UINT64 waitTicks, bool waitBlocked,
                       UINT64 callTicks, UINT64 totalTicks, UINT64 qpcFreq) noexcept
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
            pres3dTotalTicksSum.fetch_add(totalTicks, std::memory_order_relaxed);
            AtomicUpdateMax(pres3dTotalTicksMax, totalTicks);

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
            AtomicUpdateMax(presUiWaitTicksMax, waitTicks);
            if (waitBlocked) {
                presUiWaitBlockedCount.fetch_add(1ull, std::memory_order_relaxed);
            }
            presUiCallTicksSum.fetch_add(callTicks, std::memory_order_relaxed);
            AtomicUpdateMax(presUiCallTicksMax, callTicks);
        }
    }

    void Reset() noexcept
    {
        pres3dCount.store(0ull, std::memory_order_relaxed);
        pres3dWaitTicksSum.store(0ull, std::memory_order_relaxed);
        pres3dWaitTicksMax.store(0ull, std::memory_order_relaxed);
        pres3dWaitBlockedCount.store(0ull, std::memory_order_relaxed);
        pres3dCallTicksSum.store(0ull, std::memory_order_relaxed);
        pres3dCallTicksMax.store(0ull, std::memory_order_relaxed);
        pres3dTotalTicksSum.store(0ull, std::memory_order_relaxed);
        pres3dTotalTicksMax.store(0ull, std::memory_order_relaxed);
        presUiCount.store(0ull, std::memory_order_relaxed);
        presUiWaitTicksSum.store(0ull, std::memory_order_relaxed);
        presUiWaitTicksMax.store(0ull, std::memory_order_relaxed);
        presUiWaitBlockedCount.store(0ull, std::memory_order_relaxed);
        presUiCallTicksSum.store(0ull, std::memory_order_relaxed);
        presUiCallTicksMax.store(0ull, std::memory_order_relaxed);
        diagnosticCapturesQueued.store(0ull, std::memory_order_relaxed);
        diagnosticCapturesDropped.store(0ull, std::memory_order_relaxed);
        pres3dWaitSampleWriteSeq.store(0ull, std::memory_order_relaxed);
    }
};

inline ScarlettPresentTimingProfile& GetScarlettPresentTimingProfile() noexcept
{
    static ScarlettPresentTimingProfile profile{};
    return profile;
}

// Lock-free process-wide PresentX plane configuration and periodic pixel probe telemetry.
// Updated with relaxed atomics inside ScarlettPresenter::Present() (zero hot-path locks/allocs)
// and emitted into telemetry.txt from queue_exec_present.cpp.
struct ScarlettPresentPlaneTelemetry {
    static constexpr uint32_t kComposeModeClear = 0u;
    static constexpr uint32_t kComposeModeCopy1 = 1u;
    static constexpr uint32_t kComposeModeBlit1 = 2u;
    static constexpr uint32_t kComposeModeCompose2 = 3u;

    std::atomic<uint64_t> presentCalls{0ull};
    std::atomic<uint64_t> present3dCalls{0ull};

    // Latest PresentX snapshot (all frames).
    std::atomic<uint32_t> latestPlaneCount{0u};
    std::atomic<uint32_t> latestPlane0Format{0u};
    std::atomic<uint32_t> latestPlane1Format{0u};
    std::atomic<uint32_t> latestPlane0Width{0u};
    std::atomic<uint32_t> latestPlane0Height{0u};
    std::atomic<uint32_t> latestPlane1Width{0u};
    std::atomic<uint32_t> latestPlane1Height{0u};
    std::atomic<uint32_t> latestUseCompose{0u};
    std::atomic<uint32_t> latestComposeMode{0u};
    std::atomic<uint32_t> latestSwapchainFormat{0u};
    std::atomic<uint32_t> latestSwapchainWidth{0u};
    std::atomic<uint32_t> latestSwapchainHeight{0u};
    std::atomic<uint32_t> latestPlane0ColorSpace{0u};
    std::atomic<uint32_t> latestSwapchainColorSpace{0u};
    std::atomic<uint32_t> latestSwapchainHdrActive{0u};
    std::atomic<uint32_t> latestSubRectFlags{0u};
    std::atomic<uint32_t> latestPlane0InitialState{0u};

    // Latest 3D PresentX snapshot (retained even if app exits on a UI/pause frame).
    std::atomic<uint32_t> last3dPlaneCount{0u};
    std::atomic<uint32_t> last3dPlane0Format{0u};
    std::atomic<uint32_t> last3dPlane1Format{0u};
    std::atomic<uint32_t> last3dPlane0Width{0u};
    std::atomic<uint32_t> last3dPlane0Height{0u};
    std::atomic<uint32_t> last3dUseCompose{0u};
    std::atomic<uint32_t> last3dComposeMode{0u};
    std::atomic<uint32_t> last3dSwapchainFormat{0u};
    std::atomic<uint32_t> last3dPlane0ColorSpace{0u};
    std::atomic<uint32_t> last3dSwapchainColorSpace{0u};
    std::atomic<uint32_t> last3dSubRectFlags{0u};
    std::atomic<uint32_t> last3dPlane0InitialState{0u};

    // Cumulative mode and destination view-rect counters.
    std::atomic<uint64_t> clearCount{0ull};
    std::atomic<uint64_t> copy1Count{0ull};
    std::atomic<uint64_t> blit1Count{0ull};
    std::atomic<uint64_t> compose2Count{0ull};
    std::atomic<uint64_t> twoPlaneCount{0ull};
    std::atomic<uint64_t> dstViewRectNonNullCount{0ull};
    std::atomic<uint64_t> dstViewRectValidCount{0ull};
    std::atomic<uint64_t> dstViewRectRejectedCount{0ull};

    static const char* ComposeModeName(uint32_t mode) noexcept
    {
        switch (mode) {
        case kComposeModeClear:    return "clear";
        case kComposeModeCopy1:    return "copy1";
        case kComposeModeBlit1:    return "blit1";
        case kComposeModeCompose2: return "compose2";
        default:                   return "unknown";
        }
    }

    void RecordPlaneSnapshot(
        bool is3dFrame,
        uint32_t planeCount,
        uint32_t plane0Fmt,
        uint32_t plane1Fmt,
        uint32_t plane0W,
        uint32_t plane0H,
        uint32_t plane1W,
        uint32_t plane1H,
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
        latestPlaneCount.store(planeCount, std::memory_order_relaxed);
        latestPlane0Format.store(plane0Fmt, std::memory_order_relaxed);
        latestPlane1Format.store(plane1Fmt, std::memory_order_relaxed);
        latestPlane0Width.store(plane0W, std::memory_order_relaxed);
        latestPlane0Height.store(plane0H, std::memory_order_relaxed);
        latestPlane1Width.store(plane1W, std::memory_order_relaxed);
        latestPlane1Height.store(plane1H, std::memory_order_relaxed);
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

};

inline ScarlettPresentPlaneTelemetry& GetScarlettPresentPlaneTelemetry() noexcept
{
    static ScarlettPresentPlaneTelemetry telemetry{};
    return telemetry;
}

// Official GDKX 261000 D3D12XBOX_VIEW_RECT layout (16 bytes, 4 FLOATs).
struct ScarlettViewRect {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
};
static_assert(sizeof(ScarlettViewRect) == 16u);
static_assert(std::is_standard_layout_v<ScarlettViewRect>);

// Retail D3D12XBOX_PRESENT_PLANE_PARAMETERS layout (72-byte stride).
struct ScarlettPresentPlane {
    uint64_t token = 0u;
    uint32_t resourceCount = 0u;
    uint32_t pad0 = 0u;
    ID3D12Resource* const* resources = nullptr;
    const D3D12_RECT* sourceRects = nullptr;
    const ScarlettViewRect* destinationRect = nullptr;
    uint32_t colorSpace = 0u;
    uint32_t options[7]{};
};
static_assert(offsetof(ScarlettPresentPlane, token) == 0x00u);
static_assert(offsetof(ScarlettPresentPlane, resourceCount) == 0x08u);
static_assert(offsetof(ScarlettPresentPlane, resources) == 0x10u);
static_assert(offsetof(ScarlettPresentPlane, sourceRects) == 0x18u);
static_assert(offsetof(ScarlettPresentPlane, destinationRect) == 0x20u);
static_assert(offsetof(ScarlettPresentPlane, colorSpace) == 0x28u);
static_assert(offsetof(ScarlettPresentPlane, options) == 0x2Cu);
static_assert(sizeof(ScarlettPresentPlane) == 72u);
static_assert(std::is_standard_layout_v<ScarlettPresentPlane>);

// Optional per-frame telemetry snapshot fed from queue_exec_present.cpp into F1ControlPanel.
struct PresenterTelemetryInput {
    uint32_t dispatchCount = 0u;
    uint32_t meshDispatchCount = 0u;
    uint64_t umaBufferSyncCount = 0u;
    uint64_t umaBufferSyncBytes = 0u;
    uint64_t umaTextureSyncCount = 0u;
    uint64_t umaTextureSyncBytes = 0u;
    uint64_t umaCacheHits = 0u;
    uint64_t umaCacheMisses = 0u;
    uint32_t renderWidth = 0u;
    uint32_t renderHeight = 0u;
};

class ScarlettPresenter {
public:
    static constexpr size_t kMaxDiagnosticCaptureFrames = 16u;
    static constexpr std::array<UINT, 5> kDefaultDiagnosticCaptureFrames{
        15u, 360u, 1050u, 1500u, 2200u,
    };

    enum class DiagnosticCaptureFormat : unsigned char {
        Unsupported = 0,
        Rgba8,
        Bgra8,
        R10G10B10A2,
        R16G16B16A16Float,
        R11G11B10Float,
    };

    struct DiagnosticCaptureConfig {
        bool enabled{false};
        bool capture3d{false};
        wchar_t pathPrefix[MAX_PATH]{};
        std::array<UINT, kMaxDiagnosticCaptureFrames> frames{};
        size_t frameCount{0u};
        UINT maxFrame{0u};

        [[nodiscard]] bool ContainsFrame(UINT frame) const noexcept
        {
            if (frameCount == 0u || frame > maxFrame) {
                return false;
            }
            for (size_t i = 0; i < frameCount; ++i) {
                if (frames[i] == frame) {
                    return true;
                }
            }
            return false;
        }
    };

    ~ScarlettPresenter()
    {
        if (FAILED(WaitForAllCopies()) && device_ && SUCCEEDED(device_->GetDeviceRemovedReason())) {
            // A live queue may still reference these objects if retirement failed.
            for (auto& slot : copySlots_) {
                static_cast<void>(slot.allocator.Detach());
                static_cast<void>(slot.commands.Detach());
                static_cast<void>(slot.inFlightSource.Detach());
                static_cast<void>(slot.inFlightSource1.Detach());
                static_cast<void>(slot.capture.readback.Detach());
            }
            for (auto& buffer : backbuffers_) {
                static_cast<void>(buffer.Detach());
            }
            if (composeRuntime_) {
                static_cast<void>(composeRuntime_->rootSignature.Detach());
                static_cast<void>(composeRuntime_->pso1Plane.Detach());
                static_cast<void>(composeRuntime_->pso2Plane.Detach());
                static_cast<void>(composeRuntime_->srvHeap.Detach());
                composeRuntime_->ResetBlobs();
                composeRuntime_.reset();
            }
            if (overlayRuntime_) {
                overlayRuntime_->f1Panel.DetachResourcesOnAbandon();
                overlayRuntime_.reset();
            }
            hudOverlay_.DetachResourcesOnAbandon();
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
            hudOverlay_.Shutdown();
        }
        if (captureWorker_ && captureWorker_->thread.joinable()) {
            {
                std::lock_guard lock(captureWorker_->mutex);
                captureWorker_->stopping = true;
            }
            captureWorker_->ready.notify_one();
            captureWorker_->thread.join();
        }
    }

    static void SetDefaultDiagnosticCaptureFrames(DiagnosticCaptureConfig& config) noexcept
    {
        config.frames.fill(0u);
        config.frameCount = kDefaultDiagnosticCaptureFrames.size();
        config.maxFrame = 0u;
        for (size_t i = 0; i < kDefaultDiagnosticCaptureFrames.size(); ++i) {
            config.frames[i] = kDefaultDiagnosticCaptureFrames[i];
            if (config.frames[i] > config.maxFrame) {
                config.maxFrame = config.frames[i];
            }
        }
    }

    static void ParseDiagnosticCaptureFrames(const wchar_t* spec, DiagnosticCaptureConfig& config) noexcept
    {
        config.frames.fill(0u);
        config.frameCount = 0u;
        config.maxFrame = 0u;

        if (spec && *spec != L'\0') {
            const wchar_t* cursor = spec;
            while (*cursor != L'\0' && config.frameCount < kMaxDiagnosticCaptureFrames) {
                const wchar_t* tokenStart = cursor;
                while (*cursor != L'\0' && *cursor != L',') {
                    ++cursor;
                }
                const wchar_t* tokenEnd = cursor;
                if (*cursor == L',') {
                    ++cursor;
                }
                while (tokenStart < tokenEnd && IsAsciiSpace(*tokenStart)) {
                    ++tokenStart;
                }
                while (tokenEnd > tokenStart && IsAsciiSpace(*(tokenEnd - 1))) {
                    --tokenEnd;
                }
                if (tokenStart == tokenEnd) {
                    continue;
                }

                UINT64 parsed = 0u;
                bool valid = true;
                for (const wchar_t* p = tokenStart; p < tokenEnd; ++p) {
                    if (*p < L'0' || *p > L'9') {
                        valid = false;
                        break;
                    }
                    parsed = parsed * 10u + static_cast<UINT64>(*p - L'0');
                    if (parsed > UINT_MAX) {
                        valid = false;
                        break;
                    }
                }
                if (!valid || parsed == 0u) {
                    continue;
                }

                const UINT frame = static_cast<UINT>(parsed);
                bool duplicate = false;
                for (size_t i = 0; i < config.frameCount; ++i) {
                    if (config.frames[i] == frame) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    config.frames[config.frameCount++] = frame;
                    if (frame > config.maxFrame) {
                        config.maxFrame = frame;
                    }
                }
            }
        }

        if (config.frameCount == 0u) {
            SetDefaultDiagnosticCaptureFrames(config);
        }
    }

    static DiagnosticCaptureConfig LoadDiagnosticCaptureConfigFromEnv() noexcept
    {
        DiagnosticCaptureConfig config{};
        const DWORD lastError = GetLastError();
        const DWORD pathLen = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_DUMP_PRESENT_BMP",
                                                      config.pathPrefix, MAX_PATH);
        if (pathLen > 0u && pathLen < MAX_PATH) {
            config.enabled = true;
            wchar_t framesBuf[1024]{};
            const DWORD framesLen = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_DUMP_PRESENT_FRAMES",
                                                            framesBuf,
                                                            static_cast<DWORD>(std::size(framesBuf)));
            if (framesLen > 0u && framesLen < std::size(framesBuf)) {
                if (framesLen == 2u && framesBuf[0] == L'3' && framesBuf[1] == L'd') {
                    config.capture3d = true;
                } else {
                    ParseDiagnosticCaptureFrames(framesBuf, config);
                }
            } else {
                SetDefaultDiagnosticCaptureFrames(config);
            }
        }
        SetLastError(lastError);
        return config;
    }

    static DiagnosticCaptureFormat NormalizeDiagnosticCaptureFormat(DXGI_FORMAT format,
                                                                    DXGI_FORMAT& footprintFormat) noexcept
    {
        footprintFormat = format;
        switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            footprintFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            return DiagnosticCaptureFormat::Rgba8;
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DiagnosticCaptureFormat::Rgba8;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            footprintFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
            return DiagnosticCaptureFormat::Bgra8;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DiagnosticCaptureFormat::Bgra8;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            footprintFormat = DXGI_FORMAT_B8G8R8X8_UNORM;
            return DiagnosticCaptureFormat::Bgra8;
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return DiagnosticCaptureFormat::Bgra8;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            footprintFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
            return DiagnosticCaptureFormat::R10G10B10A2;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return DiagnosticCaptureFormat::R10G10B10A2;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            footprintFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
            return DiagnosticCaptureFormat::R16G16B16A16Float;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return DiagnosticCaptureFormat::R16G16B16A16Float;
        case DXGI_FORMAT_R11G11B10_FLOAT:
            return DiagnosticCaptureFormat::R11G11B10Float;
        default:
            footprintFormat = DXGI_FORMAT_UNKNOWN;
            return DiagnosticCaptureFormat::Unsupported;
        }
    }

    static UINT DiagnosticCapturePixelBytes(DiagnosticCaptureFormat format) noexcept
    {
        switch (format) {
        case DiagnosticCaptureFormat::Rgba8:
        case DiagnosticCaptureFormat::Bgra8:
        case DiagnosticCaptureFormat::R10G10B10A2:
        case DiagnosticCaptureFormat::R11G11B10Float:
            return 4u;
        case DiagnosticCaptureFormat::R16G16B16A16Float:
            return 8u;
        default:
            return 0u;
        }
    }

    static void DecodeDiagnosticPixelRgb(const unsigned char* pixel, DiagnosticCaptureFormat format,
                                         unsigned char& r, unsigned char& g, unsigned char& b) noexcept
    {
        switch (format) {
        case DiagnosticCaptureFormat::Rgba8:
            r = pixel[0];
            g = pixel[1];
            b = pixel[2];
            return;
        case DiagnosticCaptureFormat::Bgra8:
            r = pixel[2];
            g = pixel[1];
            b = pixel[0];
            return;
        case DiagnosticCaptureFormat::R10G10B10A2: {
            uint32_t packed = 0u;
            std::memcpy(&packed, pixel, sizeof(packed));
            const uint32_t r10 = packed & 0x3FFu;
            const uint32_t g10 = (packed >> 10u) & 0x3FFu;
            const uint32_t b10 = (packed >> 20u) & 0x3FFu;
            r = static_cast<unsigned char>((r10 * 255u + 511u) / 1023u);
            g = static_cast<unsigned char>((g10 * 255u + 511u) / 1023u);
            b = static_cast<unsigned char>((b10 * 255u + 511u) / 1023u);
            return;
        }
        case DiagnosticCaptureFormat::R16G16B16A16Float: {
            uint16_t channels[4]{};
            std::memcpy(channels, pixel, sizeof(channels));
            r = FloatToUnorm8(HalfToFloat(channels[0]));
            g = FloatToUnorm8(HalfToFloat(channels[1]));
            b = FloatToUnorm8(HalfToFloat(channels[2]));
            return;
        }
        case DiagnosticCaptureFormat::R11G11B10Float: {
            uint32_t packed = 0u;
            std::memcpy(&packed, pixel, sizeof(packed));
            r = FloatToUnorm8(UnsignedFloatToFloat(packed & 0x7FFu, 6u));
            g = FloatToUnorm8(UnsignedFloatToFloat((packed >> 11u) & 0x7FFu, 6u));
            b = FloatToUnorm8(UnsignedFloatToFloat((packed >> 22u) & 0x3FFu, 5u));
            return;
        }
        default:
            r = g = b = 0u;
            return;
        }
    }

    // Optional one-shot hint from a caller that the next presented source frame
    // has active rendered content worth capturing when PC_COMPAT_D3D12_DUMP_PRESENT_BMP is set.
    void NotifyActiveContentFrame() noexcept
    {
        activeContentCaptureRequested_.store(true, std::memory_order_release);
    }

    // Thread-safe HUD statistics update. If fps/frameMs are left <= 0, ScarlettPresenter
    // automatically populates them from its internal per-Present QPC EMA tracker.
    void SetHudStats(const pc_compat::HudFrameStats& stats) noexcept
    {
        currentFrameIs3d_.store(stats.is3d, std::memory_order_release);
        std::lock_guard lock(hudStatsMutex_);
        hudStats_ = stats;
    }

    // Convenience helper when callers only track draw counts / mode and let Present() track EMA FPS.
    void SetHudDrawCounts(uint32_t gbDraws, uint32_t uiDraws, uint32_t totalDraws,
                          bool is3d, uint64_t frameIndex = 0u) noexcept
    {
        currentFrameIs3d_.store(is3d, std::memory_order_release);
        std::lock_guard lock(hudStatsMutex_);
        hudStats_.gbDraws = gbDraws;
        hudStats_.uiDraws = uiDraws;
        hudStats_.totalDraws = totalDraws;
        hudStats_.is3d = is3d;
        hudStats_.frameIndex = frameIndex;
    }

    // Lightweight lock-free hint marking whether the next Present() represents a 3D frame.
    void SetNextPresentIs3D(bool is3d) noexcept
    {
        currentFrameIs3d_.store(is3d, std::memory_order_release);
    }

    // Thread-safe update for extended per-frame telemetry (dispatches, UMA sync, render res).
    void SetPanelTelemetry(const PresenterTelemetryInput& telemetry) noexcept
    {
        std::lock_guard lock(hudStatsMutex_);
        panelTelemetry_ = telemetry;
    }

    [[nodiscard]] bool IsF1PanelOpen() const noexcept
    {
        return overlayRuntime_ && overlayRuntime_->f1Panel.IsPanelOpen();
    }

    [[nodiscard]] pc_compat::HudFrameStats GetHudStatsSnapshot() const noexcept
    {
        std::lock_guard lock(hudStatsMutex_);
        return hudStats_;
    }

    [[nodiscard]] bool ShouldCapturePresentFrame(UINT frame, const DiagnosticCaptureConfig& config) noexcept
    {
        if (!config.enabled) {
            return false;
        }
        const bool scheduled = config.ContainsFrame(frame);
        const bool triggered = activeContentCaptureRequested_.load(std::memory_order_acquire) &&
                               activeContentCaptureRequested_.exchange(false, std::memory_order_acq_rel);
        return scheduled || triggered;
    }

    HRESULT Present(ID3D12CommandQueue* queue, UINT planeCount, const ScarlettPresentPlane* planes,
                    IDXGIFactory2* factory,
                    D3D12_RESOURCE_STATES plane0InitialState = D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATES plane1InitialState = D3D12_RESOURCE_STATE_COMMON)
    {
        std::lock_guard lock(mutex_);
        if (FAILED(queueStatus_)) {
            if (IsDeviceLostHr(queueStatus_) ||
                (device_ && FAILED(device_->GetDeviceRemovedReason()))) {
                return queueStatus_;
            }
            // Attempt recovery from transient non-device-removed signal failures.
            if (FAILED(WaitForAllCopies())) {
                return queueStatus_;
            }
            queueStatus_ = S_OK;
        }
        if (planeCount > 2u) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (planeCount && !planes) {
            return E_INVALIDARG;
        }
        ID3D12Resource* source0 = nullptr;
        ID3D12Resource* source1 = nullptr;
        if (planeCount >= 1u) {
            if (planes[0].resourceCount > 1u) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (planes[0].resourceCount == 0u || !planes[0].resources || !planes[0].resources[0]) {
                return E_INVALIDARG;
            }
            source0 = ScarlettResource::Unwrap(planes[0].resources[0]);
            if (!source0) {
                return E_INVALIDARG;
            }
        }
        if (planeCount == 2u) {
            if (planes[1].resourceCount > 1u) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (planes[1].resourceCount == 1u && planes[1].resources && planes[1].resources[0]) {
                source1 = ScarlettResource::Unwrap(planes[1].resources[0]);
                if (source1 == source0) {
                    source1 = nullptr;
                }
            }
        }
        if (!source0 && !swapchain_) {
            return S_OK;
        }
        const UINT64 presentEntryTicks = QueryPerfCounterNow();
        const bool is3dFrame = currentFrameIs3d_.load(std::memory_order_acquire);
        HRESULT hr = S_OK;
        D3D12_RESOURCE_DESC desc0{};
        D3D12_RESOURCE_DESC desc1{};
        const uint32_t plane0ColorSpace = (planeCount >= 1u && planes) ? planes[0].colorSpace : 0u;
        const uint32_t plane1ColorSpace = (planeCount == 2u && planes && source1) ? planes[1].colorSpace : 0u;
        DXGI_COLOR_SPACE_TYPE desiredColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (source0) {
            desc0 = source0->GetDesc();
            if (!ValidatePresentPlaneDesc(desc0)) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (source1) {
                desc1 = source1->GetDesc();
                if (!ValidatePresentPlaneDesc(desc1)) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
            }
            desiredColorSpace = DetermineDesiredSwapchainColorSpace(desc0.Format, plane0ColorSpace);
            UINT targetWidth = static_cast<UINT>(desc0.Width);
            UINT targetHeight = desc0.Height;
            const DXGI_FORMAT normFmt0 = NormalizeSwapchainFormat(desc0.Format);
            DXGI_FORMAT targetFormat =
                (normFmt0 != DXGI_FORMAT_UNKNOWN) ? normFmt0 : DXGI_FORMAT_R8G8B8A8_UNORM;
            if (desiredColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                targetFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
            } else if (desiredColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
                targetFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
            }
            if (source1) {
                const UINT w1 = static_cast<UINT>(desc1.Width);
                const UINT h1 = desc1.Height;
                if (w1 > targetWidth) {
                    targetWidth = w1;
                }
                if (h1 > targetHeight) {
                    targetHeight = h1;
                }
            }
            // If presenting scRGB FP16 onto an already-known SDR display, target SDR UNORM directly
            // so the compose shader tonemaps cleanly to sRGB without unnecessary FP16 scanout.
            if (targetFormat == DXGI_FORMAT_R16G16B16A16_FLOAT && swapchain_) {
                const OutputHdrStatus hdrOut = QueryContainingOutputHdrStatus();
                if (hdrOut.known && !hdrOut.isHdr) {
                    targetFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
                }
            }
            hr = PrepareSwapchain(queue, factory, targetWidth, targetHeight, targetFormat);
            if (FAILED(hr)) {
                return hr;
            }
            ConfigureSwapchainColorSpace(desiredColorSpace);
            if (format_ == DXGI_FORMAT_R16G16B16A16_FLOAT && !swapchainHdrActive_) {
                const OutputHdrStatus hdrOut = QueryContainingOutputHdrStatus();
                if (hdrOut.known && !hdrOut.isHdr) {
                    if (SUCCEEDED(PrepareSwapchain(queue, factory, targetWidth, targetHeight,
                                                   DXGI_FORMAT_R8G8B8A8_UNORM))) {
                        ConfigureSwapchainColorSpace(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
                    }
                }
            }
        }
        if (!fence_) {
            hr = PrepareCommands(queue);
            if (FAILED(hr)) {
                return hr;
            }
        }
        bool useCompose = false;
        ResolvedPlaneRects resolvedRects{};
        ComposeTransferParams transferParams{};
        if (source0) {
            resolvedRects = ResolvePresentRects(
                planes, planeCount, source0, desc0, source1, desc1, width_, height_);
            transferParams = ComputeComposeTransferParams(
                desc0.Format, plane0ColorSpace,
                source1 ? desc1.Format : DXGI_FORMAT_UNKNOWN, plane1ColorSpace,
                format_, swapchainColorSpace_, swapchainHdrActive_);
            const bool hasSubRect = resolvedRects.isSrcSubRect || resolvedRects.isDstSubRect;
            useCompose = (source1 != nullptr) ||
                !CanDirectCopyToBackbuffer(desc0, width_, height_, format_,
                                           hasSubRect, transferParams.directCopyBlockedByColorSpace);
            if (useCompose) {
                if ((desc0.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0u ||
                    MapPresentSourceSrvFormat(desc0.Format) == DXGI_FORMAT_UNKNOWN) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
                if (source1 &&
                    ((desc1.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0u ||
                     MapPresentSourceSrvFormat(desc1.Format) == DXGI_FORMAT_UNKNOWN)) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
                hr = EnsureComposeRuntime(format_);
                if (FAILED(hr)) {
                    if (!source1 &&
                        CanDirectCopyToBackbuffer(desc0, width_, height_, format_,
                                                  hasSubRect, transferParams.directCopyBlockedByColorSpace)) {
                        useCompose = false;
                    } else {
                        return hr;
                    }
                }
            }
        }
        MaybeLogPresentPlanes(planeCount, source0, desc0, source1, desc1, useCompose,
                              plane0ColorSpace, resolvedRects.isSrcSubRect || resolvedRects.isDstSubRect);
        {
            const uint32_t composeMode = !source0
                ? ScarlettPresentPlaneTelemetry::kComposeModeClear
                : (useCompose
                    ? (source1 ? ScarlettPresentPlaneTelemetry::kComposeModeCompose2
                               : ScarlettPresentPlaneTelemetry::kComposeModeBlit1)
                    : ScarlettPresentPlaneTelemetry::kComposeModeCopy1);
            const uint32_t subRectFlags =
                (resolvedRects.isSrcSubRect ? 1u : 0u) |
                (resolvedRects.isDstSubRect ? 2u : 0u);
            GetScarlettPresentPlaneTelemetry().RecordPlaneSnapshot(
                is3dFrame,
                planeCount,
                source0 ? static_cast<uint32_t>(desc0.Format) : 0u,
                source1 ? static_cast<uint32_t>(desc1.Format) : 0u,
                source0 ? static_cast<uint32_t>(desc0.Width > UINT32_MAX ? UINT32_MAX : desc0.Width) : 0u,
                source0 ? desc0.Height : 0u,
                source1 ? static_cast<uint32_t>(desc1.Width > UINT32_MAX ? UINT32_MAX : desc1.Width) : 0u,
                source1 ? desc1.Height : 0u,
                useCompose,
                composeMode,
                static_cast<uint32_t>(format_),
                width_,
                height_,
                plane0ColorSpace,
                static_cast<uint32_t>(swapchainColorSpace_),
                swapchainHdrActive_,
                subRectFlags,
                static_cast<uint32_t>(plane0InitialState));
        }
        auto& slot = copySlots_[copySlotIndex_];
        bool waitBlocked = false;
        const UINT64 waitStartTicks = QueryPerfCounterNow();
        hr = WaitForFenceValue(slot.fenceValue, &waitBlocked);
        const UINT64 waitEndTicks = QueryPerfCounterNow();
        const UINT64 waitTicks = (waitEndTicks >= waitStartTicks) ? (waitEndTicks - waitStartTicks) : 0ull;
        if (FAILED(hr)) {
            return hr;
        }
        static_cast<void>(gpuTimestamps_.ConsumeCompletedSlot(copySlotIndex_));
        QueueCompletedCapture(slot);
        slot.inFlightSource.Reset();
        slot.inFlightSource1.Reset();
        slot.capture = {};
        slot.fenceValue = 0u;
        const UINT bufferIndex = swapchain_->GetCurrentBackBufferIndex();
        auto& backbuffer = backbuffers_[bufferIndex];
        if (!backbuffer) {
            hr = swapchain_->GetBuffer(bufferIndex, IID_PPV_ARGS(backbuffer.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            device_->CreateRenderTargetView(backbuffer.Get(), nullptr, BackbufferRtv(bufferIndex));
        }
        hr = slot.allocator->Reset();
        if (FAILED(hr)) {
            return hr;
        }
        auto& commands = *slot.commands.Get();
        hr = commands.Reset(slot.allocator.Get(), nullptr);
        if (FAILED(hr)) {
            return hr;
        }
        gpuTimestamps_.RecordBegin(&commands, copySlotIndex_);
        if (!hudOverlayConfigLoaded_) {
            hudOverlayEnabled_ = HudOverlay::IsEnabledFromEnv();
            hudOverlayConfigLoaded_ = true;
        }
        if (!overlayRuntime_) {
            try {
                overlayRuntime_ = std::make_unique<OverlayRuntime>();
                SetF1PanelWaitForGpuCallback(
                    &overlayRuntime_->f1Panel, &ScarlettPresenter::WaitForAllCopiesCallback, this);
            } catch (...) {
            }
        }
        const D3D12_RESOURCE_STATES initialWrite =
            (source0 && !useCompose) ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_RENDER_TARGET;
        const D3D12_RESOURCE_STATES desiredSrcState =
            useCompose ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
        const bool transitionSrc0 = source0 && (plane0InitialState != desiredSrcState);
        const bool transitionSrc1 = useCompose && source1 && (source1 != source0) &&
                                    (plane1InitialState != desiredSrcState);
        D3D12_RESOURCE_BARRIER preBarriers[3]{};
        UINT preBarrierCount = 0u;
        preBarriers[preBarrierCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        preBarriers[preBarrierCount].Transition = {
            backbuffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_PRESENT, initialWrite};
        ++preBarrierCount;
        if (transitionSrc0) {
            preBarriers[preBarrierCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            preBarriers[preBarrierCount].Transition = {
                source0, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                plane0InitialState, desiredSrcState};
            ++preBarrierCount;
        }
        if (transitionSrc1) {
            preBarriers[preBarrierCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            preBarriers[preBarrierCount].Transition = {
                source1, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                plane1InitialState, desiredSrcState};
            ++preBarrierCount;
        }
        commands.ResourceBarrier(preBarrierCount, preBarriers);
        D3D12_RESOURCE_STATES currentState = initialWrite;
        const auto rtv = BackbufferRtv(bufferIndex);
        const bool captureThisFrame = source0 && EvaluateDiagnosticCaptureForPresent(is3dFrame, presentEntryTicks);
        if (source0) {
            if (useCompose) {
                RecordComposePass(commands, copySlotIndex_, rtv,
                                  source0, desc0, source1, desc1,
                                  resolvedRects, transferParams);
                D3D12_RESOURCE_BARRIER postSrcBarriers[2]{};
                UINT postSrcCount = 0u;
                if (transitionSrc0) {
                    postSrcBarriers[postSrcCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    postSrcBarriers[postSrcCount].Transition = {
                        source0, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        desiredSrcState, plane0InitialState};
                    ++postSrcCount;
                }
                if (transitionSrc1) {
                    postSrcBarriers[postSrcCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    postSrcBarriers[postSrcCount].Transition = {
                        source1, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        desiredSrcState, plane1InitialState};
                    ++postSrcCount;
                }
                if (postSrcCount > 0u) {
                    commands.ResourceBarrier(postSrcCount, postSrcBarriers);
                }
                if (captureThisFrame) {
                    Transition(commands, backbuffer.Get(), currentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    currentState = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    if (captureThisFrame) {
                        RecordDiagnosticCaptureUnchecked(slot, backbuffer.Get(), is3dFrame, presentEntryTicks);
                    }
                }
            } else {
                commands.CopyResource(backbuffer.Get(), source0);
                if (captureThisFrame) {
                    RecordDiagnosticCaptureUnchecked(slot, source0, is3dFrame, presentEntryTicks);
                }
                if (transitionSrc0) {
                    Transition(commands, source0, desiredSrcState, plane0InitialState);
                }
            }
        } else {
            constexpr float black[4]{0, 0, 0, 1};
            commands.ClearRenderTargetView(rtv, black, 0, nullptr);
        }
        const bool shouldRenderPanelOrOverlay = overlayRuntime_
            ? overlayRuntime_->f1Panel.PollHotkeysAndShouldRender(window_)
            : hudOverlayEnabled_;
        if (shouldRenderPanelOrOverlay) {
            if (currentState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                Transition(commands, backbuffer.Get(), currentState, D3D12_RESOURCE_STATE_RENDER_TARGET);
                currentState = D3D12_RESOURCE_STATE_RENDER_TARGET;
            }
            double rawFrameMs = 0.0;
            const HudFrameStats frameStats = AdvanceHudStatsForPresent(waitTicks, &rawFrameMs);
            bool renderedByF1Panel = false;
            if (overlayRuntime_) {
                SetF1PanelOutputColorSpace(&overlayRuntime_->f1Panel, swapchainColorSpace_);
                const F1PanelFrameData panelData =
                    BuildF1PanelFrameData(frameStats, rawFrameMs, *overlayRuntime_);
                const HRESULT panelHr = overlayRuntime_->f1Panel.Render(
                    device_.Get(), &commands, rtv,
                    width_, height_, format_, copySlotIndex_, panelData);
                renderedByF1Panel = SUCCEEDED(panelHr);
            }
            const bool allowHudFallback = hudOverlayEnabled_ &&
                (!overlayRuntime_ || overlayRuntime_->f1Panel.GetCurrentConfig().overlayEnabled);
            if (!renderedByF1Panel && allowHudFallback) {
                SetHudOverlayOutputColorSpace(&hudOverlay_, swapchainColorSpace_);
                static_cast<void>(hudOverlay_.Render(
                    device_.Get(), &commands, rtv,
                    width_, height_, format_, copySlotIndex_, frameStats));
            }
        } else {
            // Zero-overhead hidden path: keep QPC anchor fresh without GPU barriers, ImGui, or stats work.
            lastPresentQpc_ = static_cast<LONGLONG>(presentEntryTicks);
        }
        Transition(commands, backbuffer.Get(), currentState, D3D12_RESOURCE_STATE_PRESENT);
        gpuTimestamps_.RecordEndAndResolve(&commands, copySlotIndex_);
        hr = commands.Close();
        if (FAILED(hr)) {
            return hr;
        }
        slot.inFlightSource = source0;
        slot.inFlightSource1 = source1;
        ID3D12CommandList* lists[]{&commands};
        queue->ExecuteCommandLists(1, lists);
        UINT flags = 0u;
        if (syncInterval_ == 0u && (swapchainFlags_ & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) {
            BOOL fullscreen = TRUE;
            if (SUCCEEDED(swapchain_->GetFullscreenState(&fullscreen, nullptr)) && !fullscreen) {
                flags = DXGI_PRESENT_ALLOW_TEARING;
            }
        }
        const UINT64 callStartTicks = QueryPerfCounterNow();
        const HRESULT present = swapchain_->Present(syncInterval_, flags);
        const UINT64 callEndTicks = QueryPerfCounterNow();
        const UINT64 callTicks = (callEndTicks >= callStartTicks) ? (callEndTicks - callStartTicks) : 0ull;
        // The fence also covers DXGI's queued back-buffer work before resize or teardown.
        hr = queue->Signal(fence_.Get(), lastSignaledFenceValue_ + 1u);
        if (FAILED(hr)) {
            queueStatus_ = hr;
            return hr;
        }
        slot.fenceValue = ++lastSignaledFenceValue_;
        gpuTimestamps_.MarkSlotSubmitted(copySlotIndex_, is3dFrame);
        const UINT64 presentExitTicks = QueryPerfCounterNow();
        const UINT64 totalTicks = (presentExitTicks >= presentEntryTicks) ? (presentExitTicks - presentEntryTicks) : 0ull;
        GetScarlettPresentTimingProfile().RecordPresent(
            is3dFrame, waitTicks, waitBlocked, callTicks, totalTicks, QueryPerfFreqCachedPresenter());
        copySlotIndex_ = (copySlotIndex_ + 1u) % kCopySlotCount;
        ++presentCount_;
        return present;
    }

private:
    template<class Interface>
    using ComPtr = Microsoft::WRL::ComPtr<Interface>;

    static constexpr UINT kCopySlotCount = 3u;
    static_assert(kCopySlotCount == HudOverlay::kSlotCount);
    static constexpr UINT kSwapchainBufferCount = 3u;

    struct DiagnosticCapture {
        ComPtr<ID3D12Resource> readback;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64 totalBytes = 0;
        DiagnosticCaptureFormat format = DiagnosticCaptureFormat::Unsupported;
        UINT frame = 0;
    };

    struct CopySlot {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
        ComPtr<ID3D12Resource> inFlightSource;
        ComPtr<ID3D12Resource> inFlightSource1;
        DiagnosticCapture capture;
        UINT64 fenceValue = 0u;
    };

    struct CaptureWorker {
        std::mutex mutex;
        std::condition_variable ready;
        std::deque<DiagnosticCapture> queue;
        std::thread thread;
        bool stopping = false;
    };

    struct ComposeRuntime {
        ComPtr<ID3D12RootSignature> rootSignature;
        ComPtr<ID3D12PipelineState> pso1Plane;
        ComPtr<ID3D12PipelineState> pso2Plane;
        ComPtr<ID3D12DescriptorHeap> srvHeap;
        ComPtr<ID3DBlob> vsBlob;
        ComPtr<ID3DBlob> ps1Blob;
        ComPtr<ID3DBlob> ps2Blob;
        UINT srvStride = 0u;
        DXGI_FORMAT psoFormat = DXGI_FORMAT_UNKNOWN;
        HRESULT initFailure = S_OK;
        UINT failureLogCount = 0u;

        void ResetBlobs() noexcept
        {
            vsBlob.Reset();
            ps1Blob.Reset();
            ps2Blob.Reset();
        }
    };

    struct OverlayRuntime {
        F1ControlPanel f1Panel{};
        bool initialUpscalerSynced = false;
    };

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
        Trace("[pc_compat][f1_panel] upscaler_change mode=%s sharpness=%.2f reset=%u dlssLinked=0",
              UpscalerModeToString(mode),
              static_cast<double>(sharpnessOverride),
              resetHistory ? 1u : 0u);
    }

    static HRESULT WaitForAllCopiesCallback(void* userData) noexcept
    {
        auto* self = static_cast<ScarlettPresenter*>(userData);
        if (!self || !self->fence_) {
            return S_OK;
        }
        return self->WaitForAllCopies();
    }

    static bool IsDeviceLostHr(HRESULT hr) noexcept
    {
        return hr == DXGI_ERROR_DEVICE_REMOVED ||
               hr == DXGI_ERROR_DEVICE_RESET ||
               hr == DXGI_ERROR_DEVICE_HUNG ||
               hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    }

    F1PanelFrameData BuildF1PanelFrameData(
        const HudFrameStats& hudStats,
        double rawFrameMs,
        OverlayRuntime& rt) noexcept
    {
        F1PanelFrameData data{};
        data.fps = hudStats.fps;
        data.frameMs = (rawFrameMs > 0.0) ? rawFrameMs : hudStats.frameMs;
        data.cpuMs = hudStats.cpuMs;
        data.frameIndex = hudStats.frameIndex;
        data.is3d = hudStats.is3d;
        data.drawCount = hudStats.totalDraws;
        data.gbufferDraws = hudStats.gbDraws;
        data.uiDraws = hudStats.uiDraws;

        const GpuUtilizationSnapshot gpuSnap =
            GetScarlettGpuTimestampProfile().GetUtilizationSnapshot3d();
        if (gpuSnap.activeFrameSamples3d > 0ull || gpuSnap.activeSubmitCount3d > 0ull) {
            data.gpuMs = gpuSnap.activeGpuMs;
        }
        if (gpuSnap.frameSamples3d > 0ull &&
            (gpuSnap.activeFrameSamples3d > 0ull || gpuSnap.activeSubmitCount3d > 0ull)) {
            data.gpuBusyPct = gpuSnap.gpuBusyPct;
        } else if (hudStats.gpuBusyPct >= 0.0) {
            data.gpuBusyPct = hudStats.gpuBusyPct;
        }

        PresenterTelemetryInput ext{};
        {
            std::lock_guard lock(hudStatsMutex_);
            ext = panelTelemetry_;
        }
        data.dispatchCount = ext.dispatchCount;
        data.meshDispatchCount = ext.meshDispatchCount;
        data.umaBufferSyncCount = ext.umaBufferSyncCount;
        data.umaBufferSyncBytes = ext.umaBufferSyncBytes;
        data.umaTextureSyncCount = ext.umaTextureSyncCount;
        data.umaTextureSyncBytes = ext.umaTextureSyncBytes;
        data.umaCacheHits = ext.umaCacheHits;
        data.umaCacheMisses = ext.umaCacheMisses;

        if (const auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
            const auto vs = budget->SnapshotStats();
            data.vramLocalUsageBytes = (vs.dxgiLocalUsageBytes > 0ull)
                ? vs.dxgiLocalUsageBytes
                : (vs.liveUmaL1Bytes + vs.liveSrvTexL1Bytes + vs.liveInternalL1Bytes);
            data.vramLocalBudgetBytes = (vs.dxgiLocalBudgetBytes > 0ull)
                ? vs.dxgiLocalBudgetBytes
                : vs.dedicatedBytes;
            data.vramNonLocalUsageBytes = (vs.dxgiNonLocalUsageBytes > 0ull)
                ? vs.dxgiNonLocalUsageBytes
                : (vs.liveUmaL0Bytes + vs.liveStagingL0Bytes);
            data.vramNonLocalBudgetBytes = vs.dxgiNonLocalBudgetBytes;
            data.pooledGpuUploadBytes = vs.livePooledGpuUploadBytes;
            data.systemStagingBytes = vs.liveStagingL0Bytes;
        }

        if (!rt.initialUpscalerSynced) {
            const RuntimeConfig cfg = rt.f1Panel.GetCurrentConfig();
            if (cfg.upscalerMode == UpscalerMode::DLSS) {
                ffx_xbox::FfxConfigureDescPcCompatControl ctrl{};
                ctrl.updateMask = ffx_xbox::kFsrControlUpdateMode;
                ctrl.mode = static_cast<uint32_t>(ffx_xbox::FsrControlMode::Off);
                static_cast<void>(ffx_xbox::ApplyFsrXboxControl(ctrl));
            } else if (cfg.upscalerMode == UpscalerMode::FSR) {
                ffx_xbox::FfxConfigureDescPcCompatControl ctrl{};
                ctrl.updateMask = ffx_xbox::kFsrControlUpdateMode;
                ctrl.mode = static_cast<uint32_t>(ffx_xbox::FsrControlMode::Fsr);
                static_cast<void>(ffx_xbox::ApplyFsrXboxControl(ctrl));
            }
            rt.initialUpscalerSynced = true;
        }

        data.dlssAvailable = false;
        data.dlssProviderName = "DLSS (Not Linked)";
        data.dlssUnavailableReason =
            "DLSS bridge is isolated from d3d12_xs.dll (standalone module only)";

        data.outputWidth = width_;
        data.outputHeight = height_;
        if (ext.renderWidth > 0u && ext.renderHeight > 0u) {
            data.renderWidth = ext.renderWidth;
            data.renderHeight = ext.renderHeight;
        } else {
            data.renderWidth = width_;
            data.renderHeight = height_;
        }

        data.onUpscalerChange = &ScarlettPresenter::OnF1UpscalerChanged;
        data.onUpscalerChangeUserData = this;
        return data;
    }
    static BOOL CALLBACK FindWindow(HWND window, LPARAM context)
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

    using PfnD3DCompile = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
        LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

    static PfnD3DCompile ResolveD3DCompileProc() noexcept
    {
        static const PfnD3DCompile proc = []() noexcept -> PfnD3DCompile {
            HMODULE mod = GetModuleHandleA("d3dcompiler_47.dll");
            if (!mod) {
                wchar_t sysPath[MAX_PATH]{};
                const UINT dirLen = GetSystemDirectoryW(sysPath, ARRAYSIZE(sysPath));
                constexpr wchar_t kSuffix[] = L"\\d3dcompiler_47.dll";
                constexpr size_t kSuffixChars = sizeof(kSuffix) / sizeof(wchar_t);
                if (dirLen > 0u && dirLen <= ARRAYSIZE(sysPath) - kSuffixChars) {
                    std::memcpy(sysPath + dirLen, kSuffix, sizeof(kSuffix));
                    mod = LoadLibraryExW(sysPath, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                }
            }
            if (!mod) {
                mod = LoadLibraryA("d3dcompiler_47.dll");
            }
            if (!mod) {
                return nullptr;
            }
            FARPROC fp = GetProcAddress(mod, "D3DCompile");
            PfnD3DCompile fn = nullptr;
            static_assert(sizeof(fn) == sizeof(fp));
            std::memcpy(&fn, &fp, sizeof(fn));
            return fn;
        }();
        return proc;
    }

    static PFN_D3D12_SERIALIZE_ROOT_SIGNATURE ResolveD3D12SerializeRootSigProc() noexcept
    {
        static const PFN_D3D12_SERIALIZE_ROOT_SIGNATURE proc = []() noexcept -> PFN_D3D12_SERIALIZE_ROOT_SIGNATURE {
            HMODULE mod = GetModuleHandleW(L"d3d12.dll");
            if (!mod) {
                wchar_t sysPath[MAX_PATH]{};
                const UINT dirLen = GetSystemDirectoryW(sysPath, ARRAYSIZE(sysPath));
                constexpr wchar_t kSuffix[] = L"\\d3d12.dll";
                constexpr size_t kSuffixChars = sizeof(kSuffix) / sizeof(wchar_t);
                if (dirLen > 0u && dirLen <= ARRAYSIZE(sysPath) - kSuffixChars) {
                    std::memcpy(sysPath + dirLen, kSuffix, sizeof(kSuffix));
                    mod = LoadLibraryExW(sysPath, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                }
            }
            if (!mod) {
                return nullptr;
            }
            FARPROC fp = GetProcAddress(mod, "D3D12SerializeRootSignature");
            PFN_D3D12_SERIALIZE_ROOT_SIGNATURE fn = nullptr;
            static_assert(sizeof(fn) == sizeof(fp));
            std::memcpy(&fn, &fp, sizeof(fn));
            return fn;
        }();
        return proc;
    }

    static bool ValidatePresentPlaneDesc(const D3D12_RESOURCE_DESC& desc) noexcept
    {
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
               desc.Width > 0ull && desc.Width <= UINT_MAX &&
               desc.Height > 0u &&
               desc.DepthOrArraySize == 1u &&
               desc.MipLevels >= 1u &&
               desc.SampleDesc.Count == 1u;
    }

    static DXGI_FORMAT NormalizeSwapchainFormat(DXGI_FORMAT format) noexcept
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

    static DXGI_FORMAT MapPresentSourceSrvFormat(DXGI_FORMAT format) noexcept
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

    static bool IsDirectCopyFormatCompatible(DXGI_FORMAT sourceFormat, DXGI_FORMAT backbufferFormat) noexcept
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

    static bool CanDirectCopyToBackbuffer(
        const D3D12_RESOURCE_DESC& source,
        UINT backbufferWidth,
        UINT backbufferHeight,
        DXGI_FORMAT backbufferFormat,
        bool hasSubRect = false,
        bool colorSpaceConvertNeeded = false) noexcept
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

    static constexpr uint32_t kSrcTransferSrgbEncoded = 0u;
    static constexpr uint32_t kSrcTransferLinear709 = 1u;
    static constexpr uint32_t kSrcTransferScRgb80Nit = 2u;
    static constexpr uint32_t kSrcTransferHdr10Pq2020 = 3u;
    static constexpr uint32_t kSrcTransferHdr10StudioPq2020 = 4u;

    static constexpr uint32_t kDstTransferSrgbUnorm = 0u;
    static constexpr uint32_t kDstTransferLinearSrgbRtv = 1u;
    static constexpr uint32_t kDstTransferScRgb80Nit = 2u;
    static constexpr uint32_t kDstTransferHdr10Pq2020 = 3u;
    static constexpr uint32_t kDstTransferLinearSdrFp16 = 4u;

    static constexpr uint32_t kComposeFlagTonemapScene = 1u;

    struct ResolvedPlaneRects {
        float uvScaleBias0[4]{1.0f, 1.0f, 0.0f, 0.0f};
        float uvScaleBias1[4]{1.0f, 1.0f, 0.0f, 0.0f};
        D3D12_RECT dstRect{};
        bool isSrcSubRect = false;
        bool isDstSubRect = false;
    };

    struct ComposeTransferParams {
        uint32_t src0Mode = kSrcTransferSrgbEncoded;
        uint32_t src1Mode = kSrcTransferSrgbEncoded;
        uint32_t dstMode = kDstTransferSrgbUnorm;
        uint32_t flags = 0u;
        bool directCopyBlockedByColorSpace = false;
    };

    struct OutputHdrStatus {
        bool known = false;
        bool isHdr = false;
    };

    static bool TryReadPresentRectSafe(const D3D12_RECT* ptr, D3D12_RECT& outRect) noexcept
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

    static bool TryReadPresentViewRectSafe(const ScarlettViewRect* ptr, ScarlettViewRect& outRect) noexcept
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

    static bool ResolveViewRectToPixelRect(
        const ScarlettViewRect& raw, UINT extentW, UINT extentH, D3D12_RECT& outClamped) noexcept
    {
        if (extentW == 0u || extentH == 0u) {
            return false;
        }
        if (!std::isfinite(raw.left) || !std::isfinite(raw.top) ||
            !std::isfinite(raw.right) || !std::isfinite(raw.bottom)) {
            return false;
        }
        if (raw.right <= raw.left || raw.bottom <= raw.top) {
            return false;
        }
        const float fw = static_cast<float>(extentW);
        const float fh = static_cast<float>(extentH);
        D3D12_RECT pixelRect{};
        if (raw.left >= -1e-3f && raw.top >= -1e-3f &&
            raw.right <= 1.0f + 1e-3f && raw.bottom <= 1.0f + 1e-3f) {
            // Official GDKX D3D12XBOX_VIEW_RECT normalized [0..1] display coordinates.
            pixelRect.left = static_cast<LONG>(std::lround(raw.left * fw));
            pixelRect.top = static_cast<LONG>(std::lround(raw.top * fh));
            pixelRect.right = static_cast<LONG>(std::lround(raw.right * fw));
            pixelRect.bottom = static_cast<LONG>(std::lround(raw.bottom * fh));
        } else if (raw.left >= -fw && raw.top >= -fh &&
                   raw.right <= fw * 4.0f && raw.bottom <= fh * 4.0f) {
            // Fallback for pixel-space float coordinates.
            pixelRect.left = static_cast<LONG>(std::lround(raw.left));
            pixelRect.top = static_cast<LONG>(std::lround(raw.top));
            pixelRect.right = static_cast<LONG>(std::lround(raw.right));
            pixelRect.bottom = static_cast<LONG>(std::lround(raw.bottom));
        } else {
            return false;
        }
        return ClampValidRect(pixelRect, extentW, extentH, outClamped);
    }

    static bool ClampValidRect(const D3D12_RECT& raw, UINT extentW, UINT extentH, D3D12_RECT& outClamped) noexcept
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

    static ResolvedPlaneRects ResolvePresentRects(
        const ScarlettPresentPlane* planes,
        UINT planeCount,
        const ID3D12Resource* source0,
        const D3D12_RESOURCE_DESC& desc0,
        const ID3D12Resource* source1,
        const D3D12_RESOURCE_DESC& desc1,
        UINT bbW,
        UINT bbH) noexcept
    {
        ResolvedPlaneRects res{};
        res.dstRect = {0, 0, static_cast<LONG>(bbW), static_cast<LONG>(bbH)};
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
                res.uvScaleBias0[0] = static_cast<float>(clampedSrc0.right - clampedSrc0.left) * invW;
                res.uvScaleBias0[1] = static_cast<float>(clampedSrc0.bottom - clampedSrc0.top) * invH;
                res.uvScaleBias0[2] = static_cast<float>(clampedSrc0.left) * invW;
                res.uvScaleBias0[3] = static_cast<float>(clampedSrc0.top) * invH;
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
                    res.uvScaleBias1[0] = static_cast<float>(clampedSrc1.right - clampedSrc1.left) * invW;
                    res.uvScaleBias1[1] = static_cast<float>(clampedSrc1.bottom - clampedSrc1.top) * invH;
                    res.uvScaleBias1[2] = static_cast<float>(clampedSrc1.left) * invW;
                    res.uvScaleBias1[3] = static_cast<float>(clampedSrc1.top) * invH;
                }
            }
        }
        ScarlettViewRect rawDst{};
        D3D12_RECT clampedDst{};
        const ScarlettViewRect* dstPtr = planes[0].destinationRect;
        if (!dstPtr && source1 && planeCount >= 2u) {
            dstPtr = planes[1].destinationRect;
        }
        bool hasDst = false;
        if (dstPtr) {
            auto& planeTel = GetScarlettPresentPlaneTelemetry();
            planeTel.dstViewRectNonNullCount.fetch_add(1ull, std::memory_order_relaxed);
            hasDst = TryReadPresentViewRectSafe(dstPtr, rawDst) &&
                     ResolveViewRectToPixelRect(rawDst, bbW, bbH, clampedDst);
            if (!hasDst && dstPtr == planes[0].destinationRect && source1 && planeCount >= 2u &&
                planes[1].destinationRect) {
                hasDst = TryReadPresentViewRectSafe(planes[1].destinationRect, rawDst) &&
                         ResolveViewRectToPixelRect(rawDst, bbW, bbH, clampedDst);
            }
            if (hasDst) {
                planeTel.dstViewRectValidCount.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                planeTel.dstViewRectRejectedCount.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (hasDst) {
            res.dstRect = clampedDst;
            if (clampedDst.left != 0 || clampedDst.top != 0 ||
                clampedDst.right != static_cast<LONG>(bbW) ||
                clampedDst.bottom != static_cast<LONG>(bbH)) {
                res.isDstSubRect = true;
            }
        }
        return res;
    }

    static bool IsSrgbDxgiFormat(DXGI_FORMAT fmt) noexcept
    {
        return fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
               fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
               fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    }

    static bool IsFloatDxgiFormat(DXGI_FORMAT fmt) noexcept
    {
        return fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
               fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
               fmt == DXGI_FORMAT_R11G11B10_FLOAT;
    }

    static DXGI_COLOR_SPACE_TYPE DetermineDesiredSwapchainColorSpace(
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

    static uint32_t ClassifyPlaneInputTransfer(DXGI_FORMAT fmt, uint32_t planeColorSpace) noexcept
    {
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

    static ComposeTransferParams ComputeComposeTransferParams(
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
        if (tp.src0Mode == kSrcTransferHdr10StudioPq2020) {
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

    OutputHdrStatus QueryContainingOutputHdrStatus() const noexcept
    {
        OutputHdrStatus status{};
        if (!swapchain_) {
            return status;
        }
        ComPtr<IDXGIOutput> output;
        if (FAILED(swapchain_->GetContainingOutput(output.GetAddressOf())) || !output) {
            return status;
        }
        ComPtr<IDXGIOutput6> output6;
        if (FAILED(output.As(&output6)) || !output6) {
            return status;
        }
        DXGI_OUTPUT_DESC1 outDesc{};
        if (FAILED(output6->GetDesc1(&outDesc))) {
            return status;
        }
        status.known = true;
        status.isHdr = (outDesc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        return status;
    }

    void ConfigureSwapchainColorSpace(DXGI_COLOR_SPACE_TYPE desiredCs) noexcept
    {
        if (!swapchain_) {
            swapchainColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            swapchainColorSpaceValid_ = false;
            swapchainHdrActive_ = false;
            return;
        }
        const bool wantsHdr =
            (desiredCs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ||
            (desiredCs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
        if (wantsHdr) {
            const OutputHdrStatus outHdr = QueryContainingOutputHdrStatus();
            const bool outputAllowsHdr = !outHdr.known || outHdr.isHdr;
            UINT support = 0u;
            const bool csSupported = outputAllowsHdr &&
                SUCCEEDED(swapchain_->CheckColorSpaceSupport(desiredCs, &support)) &&
                ((support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0u);
            if (csSupported) {
                if (!swapchainColorSpaceValid_ || swapchainColorSpace_ != desiredCs) {
                    if (SUCCEEDED(swapchain_->SetColorSpace1(desiredCs))) {
                        swapchainColorSpace_ = desiredCs;
                        swapchainColorSpaceValid_ = true;
                    }
                }
                swapchainHdrActive_ = (swapchainColorSpaceValid_ && swapchainColorSpace_ == desiredCs);
                if (swapchainHdrActive_) {
                    return;
                }
            }
        }
        // SDR fallback or SDR content.
        const DXGI_COLOR_SPACE_TYPE sdrCs = (format_ == DXGI_FORMAT_R16G16B16A16_FLOAT)
            ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
            : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        if (!swapchainColorSpaceValid_ || swapchainColorSpace_ != sdrCs) {
            UINT support = 0u;
            if (SUCCEEDED(swapchain_->CheckColorSpaceSupport(sdrCs, &support)) &&
                ((support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0u)) {
                static_cast<void>(swapchain_->SetColorSpace1(sdrCs));
            }
            swapchainColorSpace_ = sdrCs;
            swapchainColorSpaceValid_ = true;
        }
        swapchainHdrActive_ = false;
    }

    static uint64_t ComputePresentPlaneSignature(
        UINT planeCount,
        const ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
        const ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
        UINT bbW, UINT bbH, DXGI_FORMAT bbFmt, bool useCompose) noexcept
    {
        uint64_t h = 14695981039346656037ull;
        auto mix = [&h](uint64_t v) noexcept {
            h ^= v;
            h *= 1099511628211ull;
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

    void MaybeLogPresentPlanes(
        UINT planeCount,
        const ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
        const ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
        bool useCompose,
        uint32_t plane0ColorSpace = 0u,
        bool hasSubRect = false) noexcept
    {
        if (!TraceEnabled()) {
            return;
        }
        uint64_t sig = ComputePresentPlaneSignature(
            planeCount, source0, desc0, source1, desc1, width_, height_, format_, useCompose);
        sig ^= (static_cast<uint64_t>(plane0ColorSpace) << 1u) | (hasSubRect ? 1ull : 0ull);
        sig ^= static_cast<uint64_t>(swapchainColorSpace_) << 16u;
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
        Trace("[pc_compat][present_planes] frame=%u planes=%u mode=%s "
              "p0=%llux%u(fmt=%u,cs=%u) p1=%llux%u(fmt=%u) bb=%ux%u(fmt=%u,cs=%u,hdr=%u) subrect=%u",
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
              hasSubRect ? 1u : 0u);
    }

    HRESULT EnsureComposeRuntime(DXGI_FORMAT rtvFormat) noexcept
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
        if (IsDeviceLostHr(rt.initFailure) || FAILED(removedReason)) {
            return FAILED(removedReason) ? removedReason : rt.initFailure;
        }
        if (rt.rootSignature && rt.pso1Plane && rt.pso2Plane && rt.srvHeap && rt.psoFormat == rtvFormat) {
            return S_OK;
        }

        if (!rt.vsBlob || !rt.ps1Blob || !rt.ps2Blob) {
            const PfnD3DCompile compileFn = ResolveD3DCompileProc();
            if (!compileFn) {
                const HRESULT hr = HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
                rt.initFailure = hr;
                if (rt.failureLogCount < 4u) {
                    ++rt.failureLogCount;
                    Trace("[pc_compat][present_compose] d3dcompiler_47.dll / D3DCompile unavailable");
                }
                return hr;
            }
            static constexpr char kComposeHlsl[] =
                "cbuffer ComposeParams : register(b0) {\n"
                "    float4 gUvScaleBias0;\n"
                "    float4 gUvScaleBias1;\n"
                "    uint4  gTransfer;\n"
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
                "static const float kSdrWhiteNits = 200.0f;\n"
                "static const float kScRgbWhite = 2.5f;\n"
                "float3 SrgbToLinear(float3 c) {\n"
                "    c = saturate(c);\n"
                "    float3 lo = c / 12.92f;\n"
                "    float3 hi = pow(abs((c + 0.055f) / 1.055f), 2.4f);\n"
                "    return lerp(hi, lo, step(c, 0.04045f));\n"
                "}\n"
                "float3 LinearToSrgb(float3 c) {\n"
                "    c = saturate(c);\n"
                "    float3 lo = c * 12.92f;\n"
                "    float3 hi = 1.055f * pow(abs(max(c, 0.0f)), 1.0f / 2.4f) - 0.055f;\n"
                "    return lerp(hi, lo, step(c, 0.0031308f));\n"
                "}\n"
                "float3 PqToLinearNorm(float3 pq) {\n"
                "    float3 p = pow(abs(saturate(pq)), 1.0f / kPqM2);\n"
                "    float3 num = max(p - kPqC1, 0.0f);\n"
                "    float3 den = max(kPqC2 - kPqC3 * p, 1.0e-6f);\n"
                "    return pow(abs(max(num / den, 0.0f)), 1.0f / kPqM1);\n"
                "}\n"
                "float3 LinearNormToPq(float3 lin) {\n"
                "    float3 y = pow(abs(saturate(lin)), kPqM1);\n"
                "    float3 num = kPqC1 + kPqC2 * y;\n"
                "    float3 den = 1.0f + kPqC3 * y;\n"
                "    return saturate(pow(abs(num / den), kPqM2));\n"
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
                "    if (mode == 0u) {\n"
                "        return SrgbToLinear(rgb);\n"
                "    }\n"
                "    if (mode == 1u) {\n"
                "        return max(rgb, 0.0f);\n"
                "    }\n"
                "    if (mode == 2u) {\n"
                "        return rgb / kScRgbWhite;\n"
                "    }\n"
                "    float3 pq = rgb;\n"
                "    if (mode == 4u) {\n"
                "        pq = saturate((pq - (64.0f / 1023.0f)) / (876.0f / 1023.0f));\n"
                "    }\n"
                "    float3 lin2020 = PqToLinearNorm(pq) * (10000.0f / kSdrWhiteNits);\n"
                "    return Rec2020ToRec709(lin2020);\n"
                "}\n"
                "float3 TonemapHdrToSdr(float3 rgb) {\n"
                "    rgb = max(rgb, 0.0f);\n"
                "    float luma = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));\n"
                "    if (luma <= 1.0e-5f) {\n"
                "        return float3(0.0f, 0.0f, 0.0f);\n"
                "    }\n"
                "    const float knee = 0.75f;\n"
                "    float mappedLuma = luma;\n"
                "    if (luma > knee) {\n"
                "        float over = luma - knee;\n"
                "        mappedLuma = knee + (1.0f - knee) * (over / (over + (1.0f - knee)));\n"
                "    }\n"
                "    float3 scaled = rgb * (mappedLuma / luma);\n"
                "    float maxCh = max(scaled.r, max(scaled.g, scaled.b));\n"
                "    if (maxCh > 1.0f) {\n"
                "        scaled = lerp(scaled / maxCh, float3(1.0f, 1.0f, 1.0f), saturate((maxCh - 1.0f) * 0.25f));\n"
                "    }\n"
                "    return saturate(scaled);\n"
                "}\n"
                "float3 EncodeWorking709ToDst(float3 rgb, uint dstMode) {\n"
                "    if (dstMode == 0u) {\n"
                "        return LinearToSrgb(rgb);\n"
                "    }\n"
                "    if (dstMode == 1u || dstMode == 4u) {\n"
                "        return saturate(rgb);\n"
                "    }\n"
                "    if (dstMode == 2u) {\n"
                "        return rgb * kScRgbWhite;\n"
                "    }\n"
                "    float3 lin2020 = max(Rec709ToRec2020(rgb), 0.0f);\n"
                "    return LinearNormToPq(lin2020 * (kSdrWhiteNits / 10000.0f));\n"
                "}\n"
                "float4 PSBlit1Plane(VsOut i) : SV_Target0 {\n"
                "    float2 uv0 = i.uv * gUvScaleBias0.xy + gUvScaleBias0.zw;\n"
                "    float4 scene = gPlane0.SampleLevel(gLinearClamp, uv0, 0.0f);\n"
                "    if ((gTransfer.x == 0u && gTransfer.z == 0u) ||\n"
                "        (gTransfer.x == 2u && gTransfer.z == 2u) ||\n"
                "        (gTransfer.x == 3u && gTransfer.z == 3u)) {\n"
                "        return float4(scene.rgb, 1.0f);\n"
                "    }\n"
                "    float3 work = DecodePlaneToWorking709(scene.rgb, gTransfer.x);\n"
                "    if ((gTransfer.w & 1u) != 0u) {\n"
                "        work = TonemapHdrToSdr(work);\n"
                "    }\n"
                "    return float4(EncodeWorking709ToDst(work, gTransfer.z), 1.0f);\n"
                "}\n"
                "float4 PSCompose2Plane(VsOut i) : SV_Target0 {\n"
                "    float2 uv0 = i.uv * gUvScaleBias0.xy + gUvScaleBias0.zw;\n"
                "    float2 uv1 = i.uv * gUvScaleBias1.xy + gUvScaleBias1.zw;\n"
                "    float4 scene = gPlane0.SampleLevel(gLinearClamp, uv0, 0.0f);\n"
                "    float4 overlay = gPlane1.SampleLevel(gLinearClamp, uv1, 0.0f);\n"
                "    float3 sceneWork = DecodePlaneToWorking709(scene.rgb, gTransfer.x);\n"
                "    if ((gTransfer.w & 1u) != 0u) {\n"
                "        sceneWork = TonemapHdrToSdr(sceneWork);\n"
                "    }\n"
                "    float3 uiWork = DecodePlaneToWorking709(overlay.rgb, gTransfer.y);\n"
                "    float alpha = saturate(overlay.a);\n"
                "    float3 comp = uiWork + sceneWork * (1.0f - alpha);\n"
                "    return float4(EncodeWorking709ToDst(comp, gTransfer.z), 1.0f);\n"
                "}\n";
            constexpr UINT kCompileFlags = (1u << 11) | (1u << 15) | (1u << 18);
            auto compileStage = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& outBlob) -> HRESULT {
                ComPtr<ID3DBlob> errors;
                const HRESULT hr = compileFn(
                    kComposeHlsl, sizeof(kComposeHlsl) - 1u, "scarlett_present_compose.hlsl",
                    nullptr, nullptr, entry, target, kCompileFlags, 0u,
                    outBlob.ReleaseAndGetAddressOf(), errors.GetAddressOf());
                if (FAILED(hr) && errors && errors->GetBufferPointer()) {
                    Trace("[pc_compat][present_compose] compile %s failed hr=0x%08lX: %.240s",
                          entry, static_cast<DWORD>(hr),
                          static_cast<const char*>(errors->GetBufferPointer()));
                }
                return hr;
            };
            HRESULT hr = compileStage("VSMain", "vs_5_0", rt.vsBlob);
            if (SUCCEEDED(hr)) {
                hr = compileStage("PSBlit1Plane", "ps_5_0", rt.ps1Blob);
            }
            if (SUCCEEDED(hr)) {
                hr = compileStage("PSCompose2Plane", "ps_5_0", rt.ps2Blob);
            }
            if (FAILED(hr)) {
                rt.ResetBlobs();
                rt.initFailure = hr;
                return hr;
            }
        }

        if (!rt.rootSignature) {
            const PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeFn = ResolveD3D12SerializeRootSigProc();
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
            params[1].Constants.Num32BitValues = 12u;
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
            heapDesc.NumDescriptors = kCopySlotCount * 2u;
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

        if (!rt.pso1Plane || !rt.pso2Plane || rt.psoFormat != rtvFormat) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = rt.rootSignature.Get();
            psoDesc.VS = {rt.vsBlob->GetBufferPointer(), rt.vsBlob->GetBufferSize()};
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

            psoDesc.PS = {rt.ps1Blob->GetBufferPointer(), rt.ps1Blob->GetBufferSize()};
            ComPtr<ID3D12PipelineState> pso1;
            HRESULT hr = device_->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(pso1.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            psoDesc.PS = {rt.ps2Blob->GetBufferPointer(), rt.ps2Blob->GetBufferSize()};
            ComPtr<ID3D12PipelineState> pso2;
            hr = device_->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(pso2.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            rt.pso1Plane = std::move(pso1);
            rt.pso2Plane = std::move(pso2);
            rt.psoFormat = rtvFormat;
        }
        rt.initFailure = S_OK;
        return S_OK;
    }

    void RecordComposePass(
        ID3D12GraphicsCommandList& commands,
        UINT slotIndex,
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,
        ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
        ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
        const ResolvedPlaneRects& rects,
        const ComposeTransferParams& transfer) noexcept
    {
        auto& rt = *composeRuntime_;
        const SIZE_T baseOffset = SIZE_T{slotIndex} * 2u * rt.srvStride;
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
        device_->CreateShaderResourceView(source0, &srv0, cpu0);

        if (source1) {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv1{};
            srv1.Format = MapPresentSourceSrvFormat(desc1.Format);
            srv1.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv1.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv1.Texture2D.MostDetailedMip = 0u;
            srv1.Texture2D.MipLevels = 1u;
            device_->CreateShaderResourceView(source1, &srv1, cpu1);
        } else {
            device_->CreateShaderResourceView(source0, &srv0, cpu1);
        }

        ID3D12DescriptorHeap* heaps[]{rt.srvHeap.Get()};
        commands.SetDescriptorHeaps(1u, heaps);
        commands.SetGraphicsRootSignature(rt.rootSignature.Get());
        commands.SetPipelineState(source1 ? rt.pso2Plane.Get() : rt.pso1Plane.Get());
        commands.OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
        if (rects.isDstSubRect) {
            constexpr float black[4]{0.0f, 0.0f, 0.0f, 1.0f};
            commands.ClearRenderTargetView(rtv, black, 0u, nullptr);
        }
        const D3D12_VIEWPORT vp{
            static_cast<float>(rects.dstRect.left),
            static_cast<float>(rects.dstRect.top),
            static_cast<float>(rects.dstRect.right - rects.dstRect.left),
            static_cast<float>(rects.dstRect.bottom - rects.dstRect.top),
            0.0f, 1.0f};
        const D3D12_RECT scissor = rects.dstRect;
        commands.RSSetViewports(1u, &vp);
        commands.RSSetScissorRects(1u, &scissor);
        commands.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        commands.SetGraphicsRootDescriptorTable(0u, gpu0);
        struct ComposeRootConstants {
            float uvScaleBias0[4];
            float uvScaleBias1[4];
            uint32_t transfer[4];
        };
        static_assert(sizeof(ComposeRootConstants) == 48u);
        ComposeRootConstants constants{};
        std::memcpy(constants.uvScaleBias0, rects.uvScaleBias0, sizeof(constants.uvScaleBias0));
        std::memcpy(constants.uvScaleBias1, rects.uvScaleBias1, sizeof(constants.uvScaleBias1));
        constants.transfer[0] = transfer.src0Mode;
        constants.transfer[1] = transfer.src1Mode;
        constants.transfer[2] = transfer.dstMode;
        constants.transfer[3] = transfer.flags;
        commands.SetGraphicsRoot32BitConstants(1u, 12u, &constants, 0u);
        commands.DrawInstanced(3u, 1u, 0u, 0u);
    }

    HRESULT PrepareSwapchain(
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
            if (windowValid && width_ == targetWidth && height_ == targetHeight && format_ == format) {
                return S_OK;
            }
            const HRESULT wait = WaitForAllCopies();
            if (FAILED(wait)) {
                return wait;
            }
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
                    format_ = resizedFormat;
                    swapchainColorSpaceValid_ = false;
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
        swapchainColorSpaceValid_ = false;
        swapchainHdrActive_ = false;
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
        const bool disableVsync = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_VSYNC", vsync, 2) == 1u &&
                                  vsync[0] == L'0';
        SetLastError(lastError);
        if (disableVsync) {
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
            swapchainFlags_ = desc.Flags;
            syncInterval_ = disableVsync ? 0u : 1u;
            swapchainColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            swapchainColorSpaceValid_ = false;
            swapchainHdrActive_ = false;
        }
        return hr;
    }

    HRESULT PrepareCommands(ID3D12CommandQueue* queue)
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
            const D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kSwapchainBufferCount,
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
            hudOverlay_.Shutdown();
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

    D3D12_CPU_DESCRIPTOR_HANDLE BackbufferRtv(UINT index) const noexcept
    {
        auto handle = clearView_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T{index} * rtvStride_;
        return handle;
    }

    static UINT64 QueryPerfCounterNow() noexcept
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart > 0 ? static_cast<UINT64>(now.QuadPart) : 0ull;
    }

    static UINT64 QueryPerfFreqCachedPresenter() noexcept
    {
        static const UINT64 freq = []() noexcept -> UINT64 {
            LARGE_INTEGER li{};
            return (QueryPerformanceFrequency(&li) && li.QuadPart > 0)
                ? static_cast<UINT64>(li.QuadPart)
                : 10000000ull;
        }();
        return freq;
    }

    HRESULT WaitForFenceValue(UINT64 value, bool* didBlock = nullptr) const
    {
        if (didBlock) {
            *didBlock = false;
        }
        if (value == 0u) {
            return S_OK;
        }
        const UINT64 completed = fence_->GetCompletedValue();
        if (completed == UINT64_MAX) {
            return DXGI_ERROR_DEVICE_REMOVED;
        }
        if (completed >= value) {
            return S_OK;
        }
        if (didBlock) {
            *didBlock = true;
        }
        const HRESULT hr = fence_->SetEventOnCompletion(value, nullptr);
        return SUCCEEDED(hr) && fence_->GetCompletedValue() == UINT64_MAX ? DXGI_ERROR_DEVICE_REMOVED : hr;
    }

    HRESULT WaitForAllCopies()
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
            // also retires that slot's diagnostic capture.
            copySlots_[copySlotIndex_].fenceValue = value;
            queueStatus_ = S_OK;
        }
        const HRESULT hr = WaitForFenceValue(lastSignaledFenceValue_);
        if (SUCCEEDED(hr)) {
            gpuTimestamps_.DrainCompletedSlots();
            gpuTimestamps_.ResetTracking();
            for (auto& slot : copySlots_) {
                QueueCompletedCapture(slot);
                slot.inFlightSource.Reset();
                slot.inFlightSource1.Reset();
                slot.capture = {};
                slot.fenceValue = 0u;
            }
        }
        return hr;
    }

    HudFrameStats AdvanceHudStatsForPresent(UINT64 waitTicks, double* outRawFrameMs) noexcept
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
        if (outRawFrameMs) {
            *outRawFrameMs = rawMs;
        }

        HudFrameStats stats{};
        {
            std::lock_guard lock(hudStatsMutex_);
            stats = hudStats_;
        }
        if (stats.frameMs <= 0.0 && hasEmaFrameMs_) {
            stats.frameMs = emaFrameMs_;
        }
        if (stats.fps <= 0.0 && stats.frameMs > 1e-4) {
            stats.fps = 1000.0 / stats.frameMs;
        }
        if (stats.cpuMs <= 0.0) {
            const double frameSampleMs = (rawMs > 0.0) ? rawMs : stats.frameMs;
            if (frameSampleMs > 0.0) {
                const UINT64 freq = QueryPerfFreqCachedPresenter();
                const double waitMs = (freq > 0ull)
                    ? (static_cast<double>(waitTicks) * 1000.0 / static_cast<double>(freq))
                    : 0.0;
                stats.cpuMs = (frameSampleMs > waitMs) ? (frameSampleMs - waitMs) : 0.0;
            }
        }
        if (stats.gpuBusyPct < 0.0) {
            const GpuUtilizationSnapshot gpuSnap =
                GetScarlettGpuTimestampProfile().GetUtilizationSnapshot3d();
            if (gpuSnap.frameSamples3d > 0ull &&
                (gpuSnap.activeFrameSamples3d > 0ull || gpuSnap.activeSubmitCount3d > 0ull)) {
                stats.gpuBusyPct = gpuSnap.gpuBusyPct;
            }
        }
        if (stats.frameIndex == 0u) {
            stats.frameIndex = static_cast<uint64_t>(presentCount_) + 1u;
        }
        if (stats.totalDraws == 0u && (stats.gbDraws != 0u || stats.uiDraws != 0u)) {
            stats.totalDraws = stats.gbDraws + stats.uiDraws;
        }
        return stats;
    }

    static void Transition(ID3D12GraphicsCommandList& commands, ID3D12Resource* resource,
                           D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        commands.ResourceBarrier(1, &barrier);
    }

    static bool IsAsciiSpace(wchar_t ch) noexcept
    {
        return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n';
    }

    static float HalfToFloat(uint16_t bits) noexcept
    {
        const uint32_t sign = static_cast<uint32_t>(bits >> 15u) << 31u;
        const uint32_t exp = (bits >> 10u) & 0x1Fu;
        const uint32_t mant = bits & 0x3FFu;
        if (exp == 0u) {
            if (mant == 0u) {
                float zero = 0.0f;
                std::memcpy(&zero, &sign, sizeof(zero));
                return zero;
            }
            const float value = static_cast<float>(mant) * (1.0f / 16777216.0f);
            return sign ? -value : value;
        }
        if (exp == 31u) {
            if (mant != 0u) {
                return 0.0f;
            }
            return sign ? 0.0f : 1.0f;
        }
        const uint32_t f32Bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
        float value = 0.0f;
        std::memcpy(&value, &f32Bits, sizeof(value));
        return value;
    }

    static float UnsignedFloatToFloat(uint32_t bits, uint32_t mantBits) noexcept
    {
        const uint32_t mantMask = (1u << mantBits) - 1u;
        const uint32_t exp = (bits >> mantBits) & 0x1Fu;
        const uint32_t mant = bits & mantMask;
        if (exp == 0u) {
            if (mant == 0u) {
                return 0.0f;
            }
            return static_cast<float>(mant) / static_cast<float>(1u << (14u + mantBits));
        }
        if (exp == 31u) {
            return (mant != 0u) ? 0.0f : 1.0f;
        }
        const uint32_t f32Bits = ((exp + 112u) << 23u) | (mant << (23u - mantBits));
        float value = 0.0f;
        std::memcpy(&value, &f32Bits, sizeof(value));
        return value;
    }

    static unsigned char FloatToUnorm8(float value) noexcept
    {
        if (!(value > 0.0f)) {
            return 0u;
        }
        if (value >= 1.0f) {
            return 255u;
        }
        const int quantized = static_cast<int>(value * 255.0f + 0.5f);
        if (quantized <= 0) {
            return 0u;
        }
        if (quantized >= 255) {
            return 255u;
        }
        return static_cast<unsigned char>(quantized);
    }

    bool EvaluateDiagnosticCaptureForPresent(bool is3dFrame, UINT64 presentTicks) noexcept
    {
        if (!device_) {
            return false;
        }
        if (!captureConfigLoaded_) {
            captureConfig_ = LoadDiagnosticCaptureConfigFromEnv();
            captureConfigLoaded_ = true;
        }
        // Only active when caller explicitly sets PC_COMPAT_D3D12_DUMP_PRESENT_BMP.
        const bool capture3d = captureConfig_.capture3d && is3dFrame &&
            (last3dCaptureTicks_ == 0u ||
             presentTicks - last3dCaptureTicks_ >= 2u * QueryPerfFreqCachedPresenter());
        return ShouldCapturePresentFrame(presentCount_, captureConfig_) || capture3d;
    }

    void RecordDiagnosticCaptureUnchecked(
        CopySlot& slot, ID3D12Resource* source, bool is3dFrame, UINT64 presentTicks) noexcept
    {
        if (!source || !device_) {
            return;
        }
        const bool capture3d = captureConfig_.capture3d && is3dFrame &&
            (last3dCaptureTicks_ == 0u ||
             presentTicks - last3dCaptureTicks_ >= 2u * QueryPerfFreqCachedPresenter());
        const D3D12_RESOURCE_DESC srcDesc = source->GetDesc();
        if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || srcDesc.SampleDesc.Count != 1u) {
            return;
        }
        DXGI_FORMAT footprintFormat = DXGI_FORMAT_UNKNOWN;
        const DiagnosticCaptureFormat captureFormat =
            NormalizeDiagnosticCaptureFormat(srcDesc.Format, footprintFormat);
        if (captureFormat == DiagnosticCaptureFormat::Unsupported) {
            return;
        }
        D3D12_RESOURCE_DESC footDesc = srcDesc;
        footDesc.Format = footprintFormat;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT numRows = 0;
        UINT64 rowSize = 0;
        UINT64 totalBytes = 0;
        device_->GetCopyableFootprints(&footDesc, 0, 1, 0, &footprint, &numRows, &rowSize, &totalBytes);
        if (!totalBytes || !numRows || footprint.Footprint.Width == 0u || footprint.Footprint.Height == 0u) {
            return;
        }
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        rbHeap.CreationNodeMask = rbHeap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = totalBytes;
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.Format = DXGI_FORMAT_UNKNOWN;
        rbDesc.SampleDesc = {1u, 0u};
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> readback;
        if (FAILED(device_->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.GetAddressOf())))) {
            return;
        }
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = readback.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = source;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0u;
        slot.commands->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        slot.capture = {std::move(readback), footprint, totalBytes, captureFormat, presentCount_};
        if (capture3d) {
            last3dCaptureTicks_ = presentTicks;
        }
    }

    // The slot fence was already observed for allocator reuse or teardown.
    // Hand only completed readbacks to the worker so it can map them directly.
    void QueueCompletedCapture(CopySlot& slot) noexcept
    {
        if (!slot.fenceValue || !slot.capture.readback) {
            return;
        }
        auto& profile = GetScarlettPresentTimingProfile();
        try {
            if (!captureWorker_) {
                captureWorker_ = std::make_unique<CaptureWorker>();
            }
            auto& worker = *captureWorker_;
            {
                std::lock_guard lock(worker.mutex);
                if (worker.queue.size() >= kMaxDiagnosticCaptureFrames) {
                    profile.diagnosticCapturesDropped.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if (!worker.thread.joinable()) {
                    worker.thread = std::thread([this] { CaptureWorkerLoop(*captureWorker_); });
                }
                worker.queue.push_back(std::move(slot.capture));
            }
            profile.diagnosticCapturesQueued.fetch_add(1, std::memory_order_relaxed);
            worker.ready.notify_one();
        } catch (...) {
            profile.diagnosticCapturesDropped.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void CaptureWorkerLoop(CaptureWorker& worker) noexcept
    {
        for (;;) {
            DiagnosticCapture capture;
            {
                std::unique_lock lock(worker.mutex);
                worker.ready.wait(lock, [&worker] { return worker.stopping || !worker.queue.empty(); });
                if (worker.queue.empty()) {
                    return;
                }
                capture = std::move(worker.queue.front());
                worker.queue.pop_front();
            }
            WriteDiagnosticCapture(capture, captureConfig_.pathPrefix);
        }
    }

    static void WriteDiagnosticCapture(const DiagnosticCapture& capture, const wchar_t* pathPrefix) noexcept
    {
        const auto& rb = capture.readback;
        const UINT w = capture.footprint.Footprint.Width;
        const UINT h = capture.footprint.Footprint.Height;
        const UINT rowPitch = capture.footprint.Footprint.RowPitch;
        const UINT pixelBytes = DiagnosticCapturePixelBytes(capture.format);
        if (w == 0u || h == 0u || pixelBytes == 0u || capture.totalBytes == 0u) {
            return;
        }
        const UINT64 minRowBytes = static_cast<UINT64>(w) * pixelBytes;
        if (rowPitch < minRowBytes ||
            capture.footprint.Offset > capture.totalBytes ||
            static_cast<UINT64>(h - 1u) * rowPitch + minRowBytes >
                capture.totalBytes - capture.footprint.Offset) {
            return;
        }
        const SIZE_T total = static_cast<SIZE_T>(capture.totalBytes);
        D3D12_RANGE readRange{0u, total};
        void* mapped = nullptr;
        if (FAILED(rb->Map(0, &readRange, &mapped)) || !mapped) {
            return;
        }
        const auto* base = static_cast<const unsigned char*>(mapped) + capture.footprint.Offset;
        UINT64 nonZeroRgb = 0;
        UINT64 brightPixels = 0;
        UINT64 diffFromCorner = 0;
        unsigned char cornerR = 0, cornerG = 0, cornerB = 0;
        DecodeDiagnosticPixelRgb(base, capture.format, cornerR, cornerG, cornerB);
        unsigned char minR = 255, minG = 255, minB = 255;
        unsigned char maxR = 0, maxG = 0, maxB = 0;
        // Downsample 2x2 if 4K so BMP stays quick & small (~2 MB).
        const UINT step = (w >= 2560u && h >= 1440u) ? 2u : 1u;
        const UINT outW = w / step;
        const UINT outH = h / step;
        const UINT bmpRowStride = ((outW * 3u) + 3u) & ~3u;
        const UINT bmpPixelBytes = bmpRowStride * outH;
        std::vector<unsigned char> bmp;
        try {
            bmp.resize(54u + bmpPixelBytes, 0u);
        } catch (...) {
            const D3D12_RANGE noWrite{0u, 0u};
            rb->Unmap(0, &noWrite);
            return;
        }
        for (UINT y = 0; y < h; ++y) {
            const unsigned char* row = base + static_cast<SIZE_T>(y) * rowPitch;
            for (UINT x = 0; x < w; ++x) {
                const unsigned char* p = row + static_cast<SIZE_T>(x) * pixelBytes;
                unsigned char r = 0, g = 0, b = 0;
                DecodeDiagnosticPixelRgb(p, capture.format, r, g, b);
                if (r < minR) minR = r;
                if (g < minG) minG = g;
                if (b < minB) minB = b;
                if (r > maxR) maxR = r;
                if (g > maxG) maxG = g;
                if (b > maxB) maxB = b;
                if (r || g || b) ++nonZeroRgb;
                if (r >= 200u && g >= 200u && b >= 200u) ++brightPixels;
                if (r != cornerR || g != cornerG || b != cornerB) ++diffFromCorner;
                if ((x % step) == 0u && (y % step) == 0u) {
                    const UINT ox = x / step;
                    const UINT oy = y / step;
                    if (ox < outW && oy < outH) {
                        const UINT dstRow = (outH - 1u - oy);
                        unsigned char* dst = bmp.data() + 54u + static_cast<SIZE_T>(dstRow) * bmpRowStride +
                                             static_cast<SIZE_T>(ox) * 3u;
                        dst[0] = b;
                        dst[1] = g;
                        dst[2] = r;
                    }
                }
            }
        }
        const D3D12_RANGE noWrite{0u, 0u};
        rb->Unmap(0, &noWrite);
        const uint32_t fileSize = static_cast<uint32_t>(54u + bmpPixelBytes);
        bmp[0] = 'B'; bmp[1] = 'M';
        std::memcpy(bmp.data() + 2, &fileSize, 4);
        const uint32_t pixOff = 54u;
        std::memcpy(bmp.data() + 10, &pixOff, 4);
        const uint32_t dibSize = 40u;
        std::memcpy(bmp.data() + 14, &dibSize, 4);
        const int32_t bw = static_cast<int32_t>(outW);
        const int32_t bh = static_cast<int32_t>(outH);
        std::memcpy(bmp.data() + 18, &bw, 4);
        std::memcpy(bmp.data() + 22, &bh, 4);
        const uint16_t planes = 1u;
        const uint16_t bpp = 24u;
        std::memcpy(bmp.data() + 26, &planes, 2);
        std::memcpy(bmp.data() + 28, &bpp, 2);
        std::memcpy(bmp.data() + 34, &bmpPixelBytes, 4);
        wchar_t framePath[MAX_PATH + 32]{};
        std::swprintf(framePath, MAX_PATH + 32, L"%ls_f%u.bmp", pathPrefix, capture.frame);
        FILE* f = nullptr;
        bool wrote = false;
        if (_wfopen_s(&f, framePath, L"wb") == 0 && f) {
            wrote = std::fwrite(bmp.data(), 1u, bmp.size(), f) == bmp.size();
            std::fclose(f);
        }
        Trace("[pc_compat] Scarlett PresentX capture frame=%u size=%ux%u out=%ux%u minRGB=(%u,%u,%u) maxRGB=(%u,%u,%u) "
              "nonZero=%llu bright=%llu diffCorner=%llu wrote=%u",
              capture.frame, w, h, outW, outH, minR, minG, minB, maxR, maxG, maxB,
              static_cast<unsigned long long>(nonZeroRgb),
              static_cast<unsigned long long>(brightPixels),
              static_cast<unsigned long long>(diffFromCorner),
              wrote ? 1u : 0u);
    }

    std::mutex mutex_;
    HWND window_{};
    UINT width_{};
    UINT height_{};
    DXGI_FORMAT format_{DXGI_FORMAT_UNKNOWN};
    DXGI_COLOR_SPACE_TYPE swapchainColorSpace_{DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
    bool swapchainColorSpaceValid_{false};
    bool swapchainHdrActive_{false};
    UINT swapchainFlags_{};
    UINT syncInterval_{1u};
    UINT copySlotIndex_{};
    UINT64 lastSignaledFenceValue_{};
    UINT presentCount_{};
    HRESULT queueStatus_{S_OK};
    ComPtr<IDXGISwapChain3> swapchain_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    std::array<CopySlot, kCopySlotCount> copySlots_;
    std::array<ComPtr<ID3D12Resource>, kSwapchainBufferCount> backbuffers_;
    ComPtr<ID3D12DescriptorHeap> clearView_;
    UINT rtvStride_{};
    ComPtr<ID3D12Fence> fence_;
    DiagnosticCaptureConfig captureConfig_{};
    bool captureConfigLoaded_{false};
    UINT64 last3dCaptureTicks_{0u};
    std::unique_ptr<CaptureWorker> captureWorker_;
    std::atomic<bool> activeContentCaptureRequested_{false};
    mutable std::mutex hudStatsMutex_;
    HudFrameStats hudStats_{};
    PresenterTelemetryInput panelTelemetry_{};
    LONGLONG qpcFreq_{0};
    LONGLONG lastPresentQpc_{0};
    double emaFrameMs_{0.0};
    bool hasEmaFrameMs_{false};
    bool hudOverlayConfigLoaded_{false};
    bool hudOverlayEnabled_{true};
    HudOverlay hudOverlay_{};
    std::unique_ptr<OverlayRuntime> overlayRuntime_;
    std::unique_ptr<ComposeRuntime> composeRuntime_;
    uint64_t lastLoggedPlaneSig_{0ull};
    uint32_t planeSigTransitionsLogged_{0u};
    std::atomic<bool> currentFrameIs3d_{false};
    ScarlettGpuFrameTimestampTracker gpuTimestamps_{};
};

static_assert(std::is_standard_layout_v<ScarlettPresenter>);

} // namespace pc_compat
