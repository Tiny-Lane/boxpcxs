#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "scarlett_timestamp_readback.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <type_traits>

namespace pc_compat {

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

    static void AtomicUpdateMax(std::atomic<UINT64>& target, UINT64 value) noexcept;

    void RecordPresent(bool is3dFrame, UINT64 waitTicks, bool waitBlocked,
                       UINT64 callTicks, UINT64 totalTicks, UINT64 qpcFreq) noexcept;

    void Reset() noexcept;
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

    static const char* ComposeModeName(uint32_t mode) noexcept;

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

    ScarlettPresenter() noexcept;
    ~ScarlettPresenter();

    ScarlettPresenter(const ScarlettPresenter&) = delete;
    ScarlettPresenter& operator=(const ScarlettPresenter&) = delete;

    static void SetDefaultDiagnosticCaptureFrames(DiagnosticCaptureConfig& config) noexcept;
    static void ParseDiagnosticCaptureFrames(const wchar_t* spec, DiagnosticCaptureConfig& config) noexcept;
    static DiagnosticCaptureConfig LoadDiagnosticCaptureConfigFromEnv() noexcept;

    static DiagnosticCaptureFormat NormalizeDiagnosticCaptureFormat(DXGI_FORMAT format,
                                                                    DXGI_FORMAT& footprintFormat) noexcept;
    static UINT DiagnosticCapturePixelBytes(DiagnosticCaptureFormat format) noexcept;
    static void DecodeDiagnosticPixelRgb(const unsigned char* pixel, DiagnosticCaptureFormat format,
                                         unsigned char& r, unsigned char& g, unsigned char& b) noexcept;

    // Thread-safe update for per-frame draw counts, scene mode, and extended panel telemetry.
    void SetPanelTelemetry(const PresenterTelemetryInput& telemetry) noexcept
    {
        currentFrameIs3d_.store(telemetry.is3d, std::memory_order_release);
        std::lock_guard lock(hudStatsMutex_);
        panelTelemetry_ = telemetry;
    }

    [[nodiscard]] static bool ShouldCapturePresentFrame(UINT frame, const DiagnosticCaptureConfig& config) noexcept
    {
        return config.enabled && config.ContainsFrame(frame);
    }

    HRESULT Present(ID3D12CommandQueue* queue, UINT planeCount, const ScarlettPresentPlane* planes,
                    IDXGIFactory2* factory,
                    D3D12_RESOURCE_STATES plane0InitialState = D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATES plane1InitialState = D3D12_RESOURCE_STATE_COMMON);

private:
    template<class Interface>
    using ComPtr = Microsoft::WRL::ComPtr<Interface>;

    static constexpr UINT kCopySlotCount = 3u;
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

    struct CaptureWorker;
    struct CaptureWorkerDeleter {
        void operator()(CaptureWorker* ptr) const noexcept;
    };

    struct ComposeRuntime;
    struct OverlayRuntime;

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
    static bool ResolveViewRectToPixelRect(
        const ScarlettViewRect& raw, UINT extentW, UINT extentH, D3D12_RECT& outClamped) noexcept;
    static bool ClampValidRect(const D3D12_RECT& raw, UINT extentW, UINT extentH, D3D12_RECT& outClamped) noexcept;
    static ResolvedPlaneRects ResolvePresentRects(
        const ScarlettPresentPlane* planes,
        UINT planeCount,
        const ID3D12Resource* source0,
        const D3D12_RESOURCE_DESC& desc0,
        const ID3D12Resource* source1,
        const D3D12_RESOURCE_DESC& desc1,
        UINT bbW,
        UINT bbH) noexcept;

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

    OutputHdrStatus QueryContainingOutputHdrStatus() const noexcept;
    void ConfigureSwapchainColorSpace(DXGI_COLOR_SPACE_TYPE desiredCs) noexcept;

    static uint64_t ComputePresentPlaneSignature(
        UINT planeCount,
        const ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
        const ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
        UINT bbW, UINT bbH, DXGI_FORMAT bbFmt, bool useCompose) noexcept;
    void MaybeLogPresentPlanes(
        UINT planeCount,
        const ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
        const ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
        bool useCompose,
        uint32_t plane0ColorSpace = 0u,
        bool hasSubRect = false) noexcept;

    HRESULT EnsureComposeRuntime(DXGI_FORMAT rtvFormat) noexcept;
    void RecordComposePass(
        ID3D12GraphicsCommandList& commands,
        UINT slotIndex,
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,
        ID3D12Resource* source0, const D3D12_RESOURCE_DESC& desc0,
        ID3D12Resource* source1, const D3D12_RESOURCE_DESC& desc1,
        const ResolvedPlaneRects& rects,
        const ComposeTransferParams& transfer) noexcept;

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
    static bool IsAsciiSpace(wchar_t ch) noexcept;

    static float HalfToFloat(uint16_t bits) noexcept;
    static float UnsignedFloatToFloat(uint32_t bits, uint32_t mantBits) noexcept;
    static unsigned char FloatToUnorm8(float value) noexcept;

    bool EvaluateDiagnosticCaptureForPresent(bool is3dFrame, UINT64 presentTicks) noexcept;
    void RecordDiagnosticCaptureUnchecked(
        CopySlot& slot, ID3D12Resource* source, bool is3dFrame, UINT64 presentTicks) noexcept;
    void QueueCompletedCapture(CopySlot& slot) noexcept;
    void ShutdownCaptureWorker() noexcept;
    void CaptureWorkerLoop(CaptureWorker& worker) noexcept;
    static void WriteDiagnosticCapture(const DiagnosticCapture& capture, const wchar_t* pathPrefix) noexcept;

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
    std::unique_ptr<CaptureWorker, CaptureWorkerDeleter> captureWorker_;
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
