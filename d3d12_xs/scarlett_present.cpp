#include "scarlett_present.h"

#include <cstdio>
#include <cwchar>
#include <vector>

namespace pc_compat {

HRESULT ScarlettPresenter::Present(
    ID3D12CommandQueue* queue, UINT planeCount, const ScarlettPresentPlane* planes,
    IDXGIFactory2* factory, D3D12_RESOURCE_STATES plane0InitialState,
    D3D12_RESOURCE_STATES plane1InitialState)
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
    if (!overlayRuntime_) {
        try {
            overlayRuntime_ = std::make_unique<OverlayRuntime>();
            overlayRuntime_->f1Panel.SetWaitForGpuCallback(
                &ScarlettPresenter::WaitForAllCopiesCallback, this);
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
                RecordDiagnosticCaptureUnchecked(slot, backbuffer.Get(), is3dFrame, presentEntryTicks);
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
    if (overlayRuntime_ && overlayRuntime_->f1Panel.PollHotkeysAndShouldRender(window_)) {
        if (currentState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            Transition(commands, backbuffer.Get(), currentState, D3D12_RESOURCE_STATE_RENDER_TARGET);
            currentState = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        overlayRuntime_->f1Panel.SetOutputColorSpace(swapchainColorSpace_);
        const F1PanelFrameData panelData =
            BuildF1PanelFrameData(waitTicks, *overlayRuntime_);
        static_cast<void>(overlayRuntime_->f1Panel.Render(
            device_.Get(), &commands, rtv,
            width_, height_, format_, copySlotIndex_, panelData));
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

ScarlettPresenter::DiagnosticCaptureFormat ScarlettPresenter::NormalizeDiagnosticCaptureFormat(DXGI_FORMAT format,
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

UINT ScarlettPresenter::DiagnosticCapturePixelBytes(DiagnosticCaptureFormat format) noexcept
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

void ScarlettPresenter::DecodeDiagnosticPixelRgb(const unsigned char* pixel, DiagnosticCaptureFormat format,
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

float ScarlettPresenter::HalfToFloat(uint16_t bits) noexcept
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

float ScarlettPresenter::UnsignedFloatToFloat(uint32_t bits, uint32_t mantBits) noexcept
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

unsigned char ScarlettPresenter::FloatToUnorm8(float value) noexcept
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

bool ScarlettPresenter::EvaluateDiagnosticCaptureForPresent(bool is3dFrame, UINT64 presentTicks) noexcept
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

void ScarlettPresenter::RecordDiagnosticCaptureUnchecked(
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

void ScarlettPresenter::QueueCompletedCapture(CopySlot& slot) noexcept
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

void ScarlettPresenter::CaptureWorkerLoop(CaptureWorker& worker) noexcept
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

void ScarlettPresenter::WriteDiagnosticCapture(const DiagnosticCapture& capture, const wchar_t* pathPrefix) noexcept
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

} // namespace pc_compat
