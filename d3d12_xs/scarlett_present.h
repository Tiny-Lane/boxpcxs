#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "../common/pc_compat_hash.h"
#include "scarlett_capture_types.h"
#include "scarlett_timestamp_readback.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>

namespace pc_compat {

namespace scarlett_present_detail {

inline constexpr float kFallbackSdrWhiteNits = 150.0f;
inline constexpr float kScRgbReferenceNits = 80.0f;

// Paper-white fallback used when display probing cannot identify a usable
// SDR white level. PC_COMPAT_HDR_PAPER_WHITE (nits, clamped to 80..500)
// overrides the fallback for applications that want a fixed reference
// independent of the Windows HDR calibration slider.
[[nodiscard]] inline float ConfiguredPaperWhiteNits() noexcept
{
    static const float configured = []() noexcept {
        wchar_t buffer[16]{};
        const DWORD length = GetEnvironmentVariableW(L"PC_COMPAT_HDR_PAPER_WHITE", buffer, 16);
        if (length == 0u || length >= 16u) {
            return kFallbackSdrWhiteNits;
        }
        const long parsed = std::wcstol(buffer, nullptr, 10);
        if (parsed <= 0) {
            return kFallbackSdrWhiteNits;
        }
        return static_cast<float>(std::clamp<long>(parsed, 80, 500));
    }();
    return configured;
}

// DISPLAYCONFIG_SDR_WHITE_LEVEL uses thousandths of 80 nits. Zero is not a
// usable white reference and would be a divisor in composition.
[[nodiscard]] inline float SdrWhiteNitsFromDisplayConfig(UINT level) noexcept
{
    return level ? static_cast<float>(level) / 1000.0f * kScRgbReferenceNits
                 : ConfiguredPaperWhiteNits();
}

[[nodiscard]] constexpr bool IsHdrSwapchainColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace) noexcept
{
    return colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
           colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
}

struct PresentOutputColor {
    bool known = false;
    bool isHdr = false;
    // Color mode and the display's white level are queried independently.
    float sdrWhiteNits = 0.0f;
};

[[nodiscard]] inline float PresentCompositionWhiteNits(bool hdrActive, PresentOutputColor output) noexcept
{
    return hdrActive && output.sdrWhiteNits > 0.0f ? output.sdrWhiteNits : ConfiguredPaperWhiteNits();
}

struct PresentOutputColorCache {
    static constexpr UINT64 kRefreshIntervalMs = 1000ull;

    HMONITOR monitor = nullptr;
    UINT64 lastProbeMs = 0ull;
    bool initialized = false;
    PresentOutputColor color{};

    [[nodiscard]] bool NeedsProbe(HMONITOR currentMonitor, UINT64 nowMs) const noexcept
    {
        return !initialized || monitor != currentMonitor || nowMs - lastProbeMs >= kRefreshIntervalMs;
    }

    // White changes affect shader constants only. Native color-space support
    // must be checked again when the selected output or its HDR mode changes.
    bool Observe(HMONITOR currentMonitor, UINT64 nowMs, PresentOutputColor current) noexcept
    {
        // Keep the independent last readings through a transient query
        // failure on the same display. A different target starts fresh.
        if (initialized && currentMonitor && monitor == currentMonitor) {
            if (!current.known && color.known) {
                current.known = true;
                current.isHdr = color.isHdr;
            }
            if (current.sdrWhiteNits == 0.0f) {
                current.sdrWhiteNits = color.sdrWhiteNits;
            }
        }
        const bool routeChanged = !initialized || monitor != currentMonitor ||
            color.known != current.known || color.isHdr != current.isHdr;
        monitor = currentMonitor;
        lastProbeMs = nowMs;
        initialized = true;
        color = current;
        return routeChanged;
    }
};

[[nodiscard]] constexpr DXGI_FORMAT SelectPresentOutputFormat(
    DXGI_FORMAT requested, PresentOutputColor output) noexcept
{
    return requested == DXGI_FORMAT_R16G16B16A16_FLOAT && output.known && !output.isHdr
        ? DXGI_FORMAT_R8G8B8A8_UNORM
        : requested;
}

[[nodiscard]] constexpr bool IsStudioRgb8Input(DXGI_FORMAT format, uint32_t colorSpace) noexcept
{
    // The RGBA8 UNORM SRV exposes the original encoded 16..235 RGB values.
    return format == DXGI_FORMAT_R8G8B8A8_UNORM && colorSpace == DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709;
}

} // namespace scarlett_present_detail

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

    std::atomic<UINT64> presUiCount{0ull};
    std::atomic<UINT64> presUiWaitTicksSum{0ull};
    std::atomic<UINT64> presUiCallTicksSum{0ull};

    std::array<std::atomic<uint32_t>, kWaitSampleCapacity> pres3dWaitUsSamples{};
    std::atomic<UINT64> pres3dWaitSampleWriteSeq{0ull};

    static void AtomicUpdateMax(std::atomic<UINT64>& target, UINT64 value) noexcept;

    void RecordPresent(bool is3dFrame, UINT64 waitTicks, bool waitBlocked,
                       UINT64 callTicks, UINT64 qpcFreq) noexcept;
};

ScarlettPresentTimingProfile& GetScarlettPresentTimingProfile() noexcept;

// Lock-free process-wide PresentX plane configuration and periodic pixel probe telemetry.
// Updated with relaxed atomics inside ScarlettPresenter::Present() (zero hot-path locks/allocs)
// and emitted into telemetry.txt from queue_exec_present.cpp.
struct ScarlettPresentPlaneTelemetry {
    static constexpr uint32_t kComposeModeClear = 0u;
    static constexpr uint32_t kComposeModeCopy1 = 1u;
    static constexpr uint32_t kComposeModeBlit1 = 2u;
    static constexpr uint32_t kComposeModeCompose2 = 3u;

    // Plane snapshots are prepared before waiting or submitting to DXGI.
    std::atomic<uint64_t> presentCalls{0ull};
    std::atomic<uint64_t> present3dCalls{0ull};
    std::atomic<uint64_t> dxgiResults{0ull};
    std::atomic<uint64_t> dxgiAccepted{0ull};
    std::atomic<uint64_t> dxgiAccepted3d{0ull};
    std::atomic<uint32_t> latestDxgiResult{0u};

    void RecordDxgiResult(bool is3dFrame, HRESULT hr) noexcept {
        // One final result per logical Present, after any tearing retry.
        // S_OK is DXGI acceptance, not proof of scanout or fence completion.
        latestDxgiResult.store(static_cast<uint32_t>(hr), std::memory_order_relaxed);
        dxgiResults.fetch_add(1ull, std::memory_order_relaxed);
        if (hr == S_OK) {
            dxgiAccepted.fetch_add(1ull, std::memory_order_relaxed);
            if (is3dFrame) dxgiAccepted3d.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    // Latest prepared PresentX snapshot (all frames).
    std::atomic<uint32_t> latestPlaneCount{0u};
    std::atomic<uint32_t> latestPlane0Format{0u};
    std::atomic<uint32_t> latestPlane1Format{0u};
    std::atomic<uint32_t> latestPlane0Width{0u};
    std::atomic<uint32_t> latestPlane0Height{0u};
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

    // Latest prepared 3D PresentX snapshot (retained during UI/pause frames).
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

    // A09 view-path grouping. Instrumentation only: these counters record
    // which Present path was taken and never alter that path.
    // presentAttempts counts every ScarlettPresenter::Present entry.
    // ordinaryPresentFrames counts prepared snapshots whose swapchain was
    // not HDR, so presentCalls minus this count is the HDR-swapchain
    // prepared subset. hdrOverlayFrames counts recorded HDR overlay
    // compositions and is a subset of that HDR-swapchain subset.
    // preSubmitFailures counts Present returns before ExecuteCommandLists;
    // the post-DXGI Signal failure return is excluded. headlessNoOps
    // counts the no-plane and no-swapchain S_OK return.
    std::atomic<uint64_t> presentAttempts{0ull};
    std::atomic<uint64_t> ordinaryPresentFrames{0ull};
    std::atomic<uint64_t> hdrOverlayFrames{0ull};
    std::atomic<uint64_t> hdrOverlayAllocations{0ull};
    std::atomic<uint64_t> hdrOverlayReleases{0ull};
    std::atomic<uint64_t> preSubmitFailures{0ull};
    std::atomic<uint64_t> headlessNoOps{0ull};

    // A09 view creation, descriptor copy and descriptor read attribution,
    // separated by compose pass. firstPass* counts the ordinary
    // RecordComposePass path; hdr* counts the HDR overlay pass, whose
    // per-slot cache hits are only valid after the slot fence was waited
    // on and cleared. planeDescReads counts GetDesc calls on title plane
    // sources in Present. stagingDescReads counts GetDesc calls on the
    // HDR staging resources: NEW-Q2-5 cached their descriptions at
    // allocation, so the current overlay path performs no such read and
    // this counter stays at zero unless a future path reads them again.
    std::atomic<uint64_t> presentSlotWaitCalls{0ull};
    std::atomic<uint64_t> presentSlotWaitBlocked{0ull};
    std::atomic<uint64_t> firstPassSrvCreations{0ull};
    std::atomic<uint64_t> firstPassDescriptorCopies{0ull};
    std::atomic<uint64_t> hdrOverlaySrvCreations{0ull};
    std::atomic<uint64_t> hdrOverlaySrvCacheHits{0ull};
    std::atomic<uint64_t> hdrSingleSourceFallbackCreations{0ull};
    std::atomic<uint64_t> planeDescReads{0ull};
    std::atomic<uint64_t> stagingDescReads{0ull};

    static const char* ComposeModeName(uint32_t mode) noexcept;

    void RecordPlaneSnapshot(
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
        uint32_t plane0InitState) noexcept;
};

ScarlettPresentPlaneTelemetry& GetScarlettPresentPlaneTelemetry() noexcept;

// Official GDKX 261000 D3D12XBOX_VIEW_RECT layout (16 bytes, 4 FLOATs).
struct ScarlettViewRect {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
};
static_assert(sizeof(ScarlettViewRect) == 16u);
static_assert(std::is_standard_layout_v<ScarlettViewRect>);

namespace scarlett_present_detail {

enum class PresentDestinationRectKind { Rejected, Full, SubRect };

[[nodiscard]] inline PresentDestinationRectKind ResolvePresentDestinationRect(
    const ScarlettViewRect& raw, UINT width, UINT height, float (&out)[4]) noexcept
{
    // The GDKX view rect uses normalized display coordinates. Rejected metadata
    // leaves the caller's unspecified/full-screen rectangle unchanged.
    if (width == 0u || height == 0u ||
        !std::isfinite(raw.left) || !std::isfinite(raw.top) ||
        !std::isfinite(raw.right) || !std::isfinite(raw.bottom) ||
        raw.right <= raw.left || raw.bottom <= raw.top ||
        raw.left < -1e-3f || raw.top < -1e-3f ||
        raw.right > 1.0f + 1e-3f || raw.bottom > 1.0f + 1e-3f) {
        return PresentDestinationRectKind::Rejected;
    }

    auto resolveAxis = [](float begin, float end, UINT extent,
                          float& outBegin, float& outEnd) noexcept {
        const float size = static_cast<float>(extent);
        const LONG limit = static_cast<LONG>(extent);
        const LONG first = std::clamp(std::lround(begin * size), 0L, limit);
        const LONG last = std::clamp(std::lround(end * size), 0L, limit);
        if (first == last) {
            // A valid narrow axis may round down to no width. Keep the clipped
            // normalized bounds so SamplePlane can test the actual coverage,
            // including zero coverage, rather than substituting full screen.
            outBegin = std::clamp(begin, 0.0f, 1.0f);
            outEnd = std::clamp(end, 0.0f, 1.0f);
            return false;
        }
        const float inv = 1.0f / size;
        outBegin = static_cast<float>(first) * inv;
        outEnd = static_cast<float>(last) * inv;
        return first == 0 && last == limit;
    };

    const bool fullX = resolveAxis(raw.left, raw.right, width, out[0], out[2]);
    const bool fullY = resolveAxis(raw.top, raw.bottom, height, out[1], out[3]);
    return fullX && fullY ? PresentDestinationRectKind::Full : PresentDestinationRectKind::SubRect;
}

} // namespace scarlett_present_detail

// Retail D3D12XBOX_PRESENT_PLANE_PARAMETERS layout (72-byte stride).
struct ScarlettPresentPlane {
    uint64_t token = 0u;
    uint32_t resourceCount = 0u;
    uint32_t pad0 = 0u;
    ID3D12Resource* const* resources = nullptr;
    const D3D12_RECT* sourceRects = nullptr;
    const ScarlettViewRect* destinationRect = nullptr;
    uint32_t colorSpace = 0u;
    uint32_t scaleFilter = 0u;
    uint32_t extendedDescCount = 0u;
    uint32_t pad1 = 0u;
    const void* extendedDescs = nullptr;
    uint32_t flags = 0u;
    uint32_t pad2 = 0u;
};
static_assert(offsetof(ScarlettPresentPlane, token) == 0x00u);
static_assert(offsetof(ScarlettPresentPlane, resourceCount) == 0x08u);
static_assert(offsetof(ScarlettPresentPlane, resources) == 0x10u);
static_assert(offsetof(ScarlettPresentPlane, sourceRects) == 0x18u);
static_assert(offsetof(ScarlettPresentPlane, destinationRect) == 0x20u);
static_assert(offsetof(ScarlettPresentPlane, colorSpace) == 0x28u);
static_assert(offsetof(ScarlettPresentPlane, scaleFilter) == 0x2Cu);
static_assert(offsetof(ScarlettPresentPlane, extendedDescCount) == 0x30u);
static_assert(offsetof(ScarlettPresentPlane, extendedDescs) == 0x38u);
static_assert(offsetof(ScarlettPresentPlane, flags) == 0x40u);
static_assert(sizeof(ScarlettPresentPlane) == 72u);
static_assert(std::is_standard_layout_v<ScarlettPresentPlane>);

namespace scarlett_present_detail {

// Trace of the prepared source route, not a DXGI result or sampled pixel.
enum class PresentTraceSampleRoute { Absent, Copy, Linear };
struct PreparedPresentPlaneTrace {
    PresentTraceSampleRoute sampling = PresentTraceSampleRoute::Absent;
    uint32_t requestedFilter = 0u;
    uint32_t declaredColorSpace = 0u;
    uint32_t preparedDecode = 0u;
    bool nonLinearUpscaleUsesLinear = false;
};

[[nodiscard]] constexpr const char* PresentTraceSampleRouteName(PresentTraceSampleRoute route) noexcept
{
    switch (route) {
    case PresentTraceSampleRoute::Copy: return "copy";
    case PresentTraceSampleRoute::Linear: return "linear";
    default: return "absent";
    }
}

[[nodiscard]] inline PreparedPresentPlaneTrace DescribePreparedPresentPlane(
    const ScarlettPresentPlane* plane, bool compose, uint32_t preparedDecode,
    const D3D12_RESOURCE_DESC& desc, UINT bbW, UINT bbH,
    const float (&src)[4], const float (&dst)[4]) noexcept
{
    if (!plane) return {};
    PreparedPresentPlaneTrace trace{
        compose ? PresentTraceSampleRoute::Linear : PresentTraceSampleRoute::Copy,
        plane->scaleFilter, plane->colorSpace, compose ? preparedDecode : 0u, false};
    // GDKX Gen9 explicitly defines non-linear *upscale* modes 2 (SINC4)
    // through 7 (LANCZOS10). A copy or a non-upscale is not a downgrade.
    if (!compose || trace.requestedFilter < 2u || trace.requestedFilter > 7u) return trace;

    const auto pixelSpan = [](float first, float last, UINT64 extent) noexcept {
        return (static_cast<double>(last) - static_cast<double>(first)) * static_cast<double>(extent);
    };
    const double sw = pixelSpan(src[0], src[2], desc.Width);
    const double sh = pixelSpan(src[1], src[3], desc.Height);
    const double dw = pixelSpan(dst[0], dst[2], bbW);
    const double dh = pixelSpan(dst[1], dst[3], bbH);
    // Tolerate normal float normalization error in same-size axes. Mixed
    // enlarge/shrink is left unclassified; no assertion about Xbox sampling.
    constexpr double epsilon = 1.0 / 128.0;
    trace.nonLinearUpscaleUsesLinear =
        sw > 0.0 && sh > 0.0 && dw > 0.0 && dh > 0.0 &&
        dw + epsilon >= sw && dh + epsilon >= sh && (dw > sw + epsilon || dh > sh + epsilon);
    return trace;
}

[[nodiscard]] constexpr uint64_t ExtendPresentPlaneTraceSignature(
    uint64_t signature, const PreparedPresentPlaneTrace& p0, const PreparedPresentPlaneTrace& p1) noexcept
{
    const auto mix = [&signature](uint64_t v) { signature = (signature ^ v) * pc_compat::hash::kFnv1a64Prime; };
    mix(p0.requestedFilter);
    mix(static_cast<uint32_t>(p0.sampling));
    mix(p0.nonLinearUpscaleUsesLinear);
    mix(static_cast<uint32_t>(p1.sampling));
    mix(p1.declaredColorSpace);
    mix(p1.preparedDecode);
    mix(p1.requestedFilter);
    mix(p1.nonLinearUpscaleUsesLinear);
    return signature;
}

inline constexpr char kPresentPlanesTraceFormat[] =
    "[pc_compat][present_planes] frame=%u planes=%u mode=%s "
    "p0=%llux%u(fmt=%u,cs=%u) p1=%llux%u(fmt=%u) bb=%ux%u(fmt=%u,cs=%u,hdr=%u) subrect=%u"
    " p0_requested_filter=%u p0_prepared_sampling=%s p0_upscale_linear_fallback=%u"
    " p1_prepared_active=%u p1_declared_cs=%u p1_prepared_decode=%u"
    " p1_requested_filter=%u p1_prepared_sampling=%s p1_upscale_linear_fallback=%u";

} // namespace scarlett_present_detail

// Optional per-frame telemetry snapshot fed from queue_exec_present.cpp into F1ControlPanel.
struct PresenterTelemetryInput {
    uint32_t gbDraws = 0u;
    uint32_t uiDraws = 0u;
    uint32_t totalDraws = 0u;
    uint64_t frameIndex = 0u;
    bool is3d = false;
    uint32_t dispatchCount = 0u;
    uint32_t meshDispatchCount = 0u;
    uint64_t umaBufferSyncCount = 0u;
    uint64_t umaBufferSyncBytes = 0u;
    uint64_t umaTextureSyncCount = 0u;
    uint64_t umaCacheHits = 0u;
    uint64_t umaCacheMisses = 0u;
    uint32_t renderWidth = 0u;
    uint32_t renderHeight = 0u;
};

class ScarlettPresenter {
public:
    ScarlettPresenter() noexcept;
    ~ScarlettPresenter();

    ScarlettPresenter(const ScarlettPresenter&) = delete;
    ScarlettPresenter& operator=(const ScarlettPresenter&) = delete;

    // Thread-safe update for per-frame draw counts, scene mode, and extended panel telemetry.
    void SetPanelTelemetry(const PresenterTelemetryInput& telemetry) noexcept
    {
        currentFrameIs3d_.store(telemetry.is3d, std::memory_order_release);
        std::lock_guard lock(hudStatsMutex_);
        panelTelemetry_ = telemetry;
    }

    HRESULT Present(ID3D12CommandQueue* queue, UINT planeCount, const ScarlettPresentPlane* planes,
                    IDXGIFactory2* factory,
                    D3D12_RESOURCE_STATES plane0InitialState = D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATES plane1InitialState = D3D12_RESOURCE_STATE_COMMON,
                    UINT* submittedPlaneMask = nullptr,
                    ScarlettCaptureFrame selectedFrame = {});

private:
    friend struct ScarlettHdr10OverlayTestAccess;

    template<class Interface>
    using ComPtr = Microsoft::WRL::ComPtr<Interface>;

    static constexpr UINT kCopySlotCount = 3u;
    static constexpr UINT kSwapchainBufferCount = 3u;
    static constexpr DXGI_FORMAT kHdr10OverlayLayerFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

    struct CopySlot {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
        ComPtr<ID3D12Resource> inFlightSource;
        ComPtr<ID3D12Resource> inFlightSource1;
        UINT64 fenceValue = 0u;
        std::array<ScarlettPresentCapture, 3> captures;
    };

    struct ComposeRuntime;
    struct OverlayRuntime;

    static constexpr uint32_t kSrcTransferSrgbEncoded = 0u;
    static constexpr uint32_t kSrcTransferLinear709 = 1u;
    static constexpr uint32_t kSrcTransferScRgb80Nit = 2u;
    static constexpr uint32_t kSrcTransferHdr10Pq2020 = 3u;
    static constexpr uint32_t kSrcTransferHdr10StudioPq2020 = 4u;
    static constexpr uint32_t kSrcTransferStudioRgb8 = 5u;

    static constexpr uint32_t kDstTransferSrgbUnorm = 0u;
    static constexpr uint32_t kDstTransferLinearSrgbRtv = 1u;
    static constexpr uint32_t kDstTransferScRgb80Nit = 2u;
    static constexpr uint32_t kDstTransferHdr10Pq2020 = 3u;
    static constexpr uint32_t kDstTransferLinearSdrFp16 = 4u;

    static constexpr uint32_t kComposeFlagTonemapScene = 1u;

    struct ResolvedPlaneRects {
        float srcRect0[4]{0.0f, 0.0f, 1.0f, 1.0f};
        float dstRect0[4]{0.0f, 0.0f, 1.0f, 1.0f};
        float srcRect1[4]{0.0f, 0.0f, 1.0f, 1.0f};
        float dstRect1[4]{0.0f, 0.0f, 1.0f, 1.0f};
        bool isSrcSubRect = false;
        bool isDstSubRect = false;
        std::optional<D3D12_VIEWPORT> contentViewport;
    };

    struct ComposeTransferParams {
        uint32_t src0Mode = kSrcTransferSrgbEncoded;
        uint32_t src1Mode = kSrcTransferSrgbEncoded;
        uint32_t dstMode = kDstTransferSrgbUnorm;
        uint32_t flags = 0u;
        bool directCopyBlockedByColorSpace = false;
    };

    void EnsureOverlayRuntime() noexcept;
    void RenderOverlayOrRefreshTiming(
        ID3D12GraphicsCommandList& commands,
        ID3D12Resource* backbuffer,
        D3D12_RESOURCE_STATES& currentState,
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,
        UINT64 waitTicks,
        UINT64 presentEntryTicks) noexcept;

    static HRESULT WaitForAllCopiesCallback(void* userData) noexcept;
    static bool IsDeviceLostHr(HRESULT hr) noexcept;
    static BOOL CALLBACK FindWindow(HWND window, LPARAM context);

    static bool ValidatePresentPlaneDesc(const D3D12_RESOURCE_DESC& desc) noexcept;
    static DXGI_FORMAT NormalizeSwapchainFormat(DXGI_FORMAT format) noexcept;
    static DXGI_FORMAT MapPresentSourceSrvFormat(DXGI_FORMAT format) noexcept;
    static bool IsDirectCopyFormatCompatible(DXGI_FORMAT sourceFormat, DXGI_FORMAT backbufferFormat) noexcept;
    static bool CanDirectCopyToBackbuffer(
        const D3D12_RESOURCE_DESC& source,
        UINT backbufferWidth,
        UINT backbufferHeight,
        DXGI_FORMAT backbufferFormat,
        bool hasSubRect = false,
        bool colorSpaceConvertNeeded = false) noexcept;

    static bool TryReadPresentRectSafe(const D3D12_RECT* ptr, D3D12_RECT& outRect) noexcept;
    static bool TryReadPresentViewRectSafe(const ScarlettViewRect* ptr, ScarlettViewRect& outRect) noexcept;
    static bool ClampValidRect(const D3D12_RECT& raw, UINT extentW, UINT extentH, D3D12_RECT& outClamped) noexcept;
    static ResolvedPlaneRects ResolvePresentRects(
        const ScarlettPresentPlane* planes,
        UINT planeCount,
        const ID3D12Resource* source0,
        const D3D12_RESOURCE_DESC& desc0,
        const ID3D12Resource* source1,
        const D3D12_RESOURCE_DESC& desc1,
        UINT bbW,
        UINT bbH,
        UINT clientWidth,
        UINT clientHeight) noexcept;

    static bool IsSrgbDxgiFormat(DXGI_FORMAT fmt) noexcept;
    static bool IsFloatDxgiFormat(DXGI_FORMAT fmt) noexcept;
    static DXGI_COLOR_SPACE_TYPE DetermineDesiredSwapchainColorSpace(
        DXGI_FORMAT fmt0, uint32_t plane0ColorSpace) noexcept;
    static uint32_t ClassifyPlaneInputTransfer(DXGI_FORMAT fmt, uint32_t planeColorSpace) noexcept;
    static ComposeTransferParams ComputeComposeTransferParams(
        DXGI_FORMAT fmt0, uint32_t cs0,
        DXGI_FORMAT fmt1, uint32_t cs1,
        DXGI_FORMAT bbFmt,
        DXGI_COLOR_SPACE_TYPE bbColorSpace,
        bool swapchainHdrActive) noexcept;

    void RefreshOutputColor() noexcept;
    void ConfigureSwapchainColorSpace(DXGI_COLOR_SPACE_TYPE desiredCs) noexcept;

    static uint64_t ComputePresentPlaneSignature(
        UINT planeCount,
        const ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
        const ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
        UINT bbW, UINT bbH, DXGI_FORMAT bbFmt, bool useCompose) noexcept;
    void MaybeLogPresentPlanes(
        UINT planeCount, const ScarlettPresentPlane* activePlanes,
        const ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
        const ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
        bool useCompose, uint32_t plane0ColorSpace,
        const ResolvedPlaneRects& rects, const ComposeTransferParams& transfer) noexcept;

    HRESULT EnsureComposeRuntime(DXGI_FORMAT rtvFormat, bool needHdr10Overlay = false) noexcept;
    void RecordComposePass(
        ID3D12GraphicsCommandList& commands,
        UINT slotIndex,
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,
        ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
        ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
        const ResolvedPlaneRects& rects,
        const ComposeTransferParams& transfer,
        bool hdr10Overlay = false) noexcept;

    HRESULT PrepareHdr10Overlay() noexcept;
    D3D12_CPU_DESCRIPTOR_HANDLE BeginHdr10Overlay(ID3D12GraphicsCommandList& commands,
        ID3D12Resource* backbuffer, D3D12_RESOURCE_STATES& currentState) noexcept;
    void EndHdr10Overlay(ID3D12GraphicsCommandList& commands, ID3D12Resource* backbuffer,
        D3D12_RESOURCE_STATES& currentState, D3D12_CPU_DESCRIPTOR_HANDLE rtv, bool composite) noexcept;
    void ReleaseHdr10Overlay(bool queueRetired = false) noexcept;

    HRESULT PrepareSwapchain(
        ID3D12CommandQueue* queue,
        IDXGIFactory2* factory,
        UINT targetWidth,
        UINT targetHeight,
        DXGI_FORMAT targetFormat);
    HRESULT PrepareCommands(ID3D12CommandQueue* queue);

    D3D12_CPU_DESCRIPTOR_HANDLE BackbufferRtv(UINT index) const noexcept;
    static UINT64 QueryPerfCounterNow() noexcept;
    static UINT64 QueryPerfFreqCachedPresenter() noexcept;
    HRESULT WaitForFenceValue(UINT64 value, bool* didBlock = nullptr) const;
    HRESULT WaitForAllCopies();
    double AdvancePresentTiming(double& outRawFrameMs) noexcept;
    static void Transition(ID3D12GraphicsCommandList& commands, ID3D12Resource* resource,
                           D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to);

    std::mutex mutex_;
    HWND window_{};
    UINT width_{};
    UINT height_{};
    DXGI_FORMAT format_{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT requestedFormat_{DXGI_FORMAT_UNKNOWN};
    DXGI_COLOR_SPACE_TYPE swapchainColorSpace_{DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
    DXGI_COLOR_SPACE_TYPE lastDesiredColorSpace_{DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
    bool swapchainColorSpaceValid_{false};
    bool swapchainHdrActive_{false};
    bool outputColorSpaceNeedsCheck_{true};
    scarlett_present_detail::PresentOutputColorCache outputColor_{};
    ComPtr<IDXGIFactory1> outputQueryFactory_;
    UINT swapchainFlags_{};
    UINT syncInterval_{0u};
    bool presentTearingEnabled_{false};
    UINT copySlotIndex_{};
    UINT64 lastSignaledFenceValue_{};
    UINT presentCount_{};
    UINT diagnostic3dCount_{};
    HRESULT queueStatus_{S_OK};
    ComPtr<IDXGISwapChain3> swapchain_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    std::array<CopySlot, kCopySlotCount> copySlots_;
    std::array<ComPtr<ID3D12Resource>, kSwapchainBufferCount> backbuffers_;
    ComPtr<ID3D12DescriptorHeap> clearView_;
    UINT rtvStride_{};
    ComPtr<ID3D12Fence> fence_;
    mutable std::mutex hudStatsMutex_;
    PresenterTelemetryInput panelTelemetry_{};
    LONGLONG qpcFreq_{0};
    LONGLONG lastPresentQpc_{0};
    double emaFrameMs_{0.0};
    bool hasEmaFrameMs_{false};
    std::unique_ptr<OverlayRuntime> overlayRuntime_;
    std::unique_ptr<ComposeRuntime> composeRuntime_;
    uint64_t lastLoggedPlaneSig_{0ull};
    uint32_t planeSigTransitionsLogged_{0u};
    std::atomic<bool> currentFrameIs3d_{false};
    ScarlettGpuFrameTimestampTracker gpuTimestamps_{};
};

static_assert(std::is_standard_layout_v<ScarlettPresenter>);

} // namespace pc_compat
