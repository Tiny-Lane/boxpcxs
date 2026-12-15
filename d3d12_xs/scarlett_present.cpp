#include "scarlett_present.h"
#include "core/queue_state/queue_state_internal.h"

#include <utility>

#include "scarlett_present_capture.h"
#include "translated/startup_prewarm.h"
#include "scarlett_resource_proxy.h"
#include "../common/pc_compat_config.h"

namespace pc_compat {

HRESULT ScarlettPresenter::Present(
    ID3D12CommandQueue* queue, UINT planeCount, const ScarlettPresentPlane* planes,
    IDXGIFactory2* factory, D3D12_RESOURCE_STATES plane0InitialState,
    D3D12_RESOURCE_STATES plane1InitialState, UINT* submittedPlaneMask,
    ScarlettCaptureFrame selectedFrame)
{
    if (submittedPlaneMask) *submittedPlaneMask = 0u;
    // A09 instrumentation only: count the attempt and the pre-submit
    // failure returns below without changing any return value or path.
    auto& planeTelemetry = GetScarlettPresentPlaneTelemetry();
    planeTelemetry.presentAttempts.fetch_add(1ull, std::memory_order_relaxed);
    std::lock_guard lock(mutex_);
    if (FAILED(queueStatus_)) {
        if (d3d12_internal::queue_state_detail::IsDeviceRemovedHResult(queueStatus_) ||
            (device_ && FAILED(device_->GetDeviceRemovedReason()))) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
            return queueStatus_;
        }
        // Attempt recovery from transient non-device-removed signal failures.
        const HRESULT retireHr = WaitForAllCopies();
        if (FAILED(retireHr)) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
            // A recovery signal can clear queueStatus_ before the wait fails.
            return retireHr;
        }
        queueStatus_ = S_OK;
    }
    if (planeCount > 2u) {
        planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (planeCount && !planes) {
        planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return E_INVALIDARG;
    }
    ID3D12Resource* source0 = nullptr;
    ID3D12Resource* source1 = nullptr;
    if (planeCount >= 1u) {
        if (planes[0].resourceCount > 1u) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (planes[0].resourceCount == 0u || !planes[0].resources || !planes[0].resources[0]) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
            return E_INVALIDARG;
        }
        source0 = ScarlettResource::Unwrap(planes[0].resources[0]);
        if (!source0) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
            return E_INVALIDARG;
        }
    }
    if (planeCount == 2u) {
        if (planes[1].resourceCount > 1u) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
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
        planeTelemetry.headlessNoOps.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    }
    const UINT64 presentEntryTicks = QueryPerfCounterNow();
    const bool is3dFrame = currentFrameIs3d_.load(std::memory_order_acquire);
    HRESULT hr = S_OK;
    D3D12_RESOURCE_DESC desc0{};
    D3D12_RESOURCE_DESC desc1{};
    uint32_t plane0ColorSpace = (planeCount >= 1u && planes) ? planes[0].colorSpace : 0u;
    uint32_t plane1ColorSpace = (planeCount == 2u && planes && source1) ? planes[1].colorSpace : 0u;
    ScarlettPresentPlane orderedPlanes[2]{};
    const ScarlettPresentPlane* activePlanes = planes;
    DXGI_COLOR_SPACE_TYPE desiredColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (source0) {
        desc0 = source0->GetDesc();
        planeTelemetry.planeDescReads.fetch_add(1ull, std::memory_order_relaxed);
        if (!ValidatePresentPlaneDesc(desc0)) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (source1) {
            desc1 = source1->GetDesc();
            planeTelemetry.planeDescReads.fetch_add(1ull, std::memory_order_relaxed);
            if (!ValidatePresentPlaneDesc(desc1)) {
                planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
                return DXGI_ERROR_UNSUPPORTED;
            }
            // Under 2-plane HDR output mode, the title may supply the 8-bit SDR UI plane
            // first and the HDR10/scRGB scene plane second. Make the HDR scene the base
            // plane (source0) so the SDR UI blends over it cleanly with premultiplied alpha.
            const DXGI_COLOR_SPACE_TYPE cs0 = DetermineDesiredSwapchainColorSpace(desc0.Format, plane0ColorSpace);
            const DXGI_COLOR_SPACE_TYPE cs1 = DetermineDesiredSwapchainColorSpace(desc1.Format, plane1ColorSpace);
            if (cs0 == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
                cs1 != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709) {
                std::swap(source0, source1);
                std::swap(desc0, desc1);
                std::swap(plane0ColorSpace, plane1ColorSpace);
                std::swap(plane0InitialState, plane1InitialState);
                orderedPlanes[0] = planes[1];
                orderedPlanes[1] = planes[0];
                activePlanes = orderedPlanes;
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
        const UINT sceneWidth = targetWidth;
        const UINT sceneHeight = targetHeight;
        if (source1) {
            const UINT w1 = static_cast<UINT>(desc1.Width);
            const UINT h1 = desc1.Height;
            if (w1 > targetWidth) {
                targetWidth = w1;
            }
            if (h1 > targetHeight) {
                targetHeight = h1;
            }
            // Match Xbox Series S implicit 1080p display discipline: prevent a 4K UI
            // overlay plane (plane 1) from inflating a <=1080p XSS scene swapchain to
            // 3840x2160 (saves ~71 MiB DXGI Local VRAM across 3 backbuffers and cuts
            // compose2/overlay fillrate 4x while keeping plane 0 1:1 and scaling plane 1
            // cleanly via normalized [0..1] GDKX view rects).
            if (sceneWidth <= 1920u && sceneHeight <= 1080u &&
                (targetWidth > 1920u || targetHeight > 1080u)) {
                static const bool kIsXssProfile = (GetActiveConsoleProfile() == ConsoleProfile::XSS);
                if (kIsXssProfile) {
                    if (targetWidth > 1920u) {
                        targetWidth = 1920u;
                    }
                    if (targetHeight > 1080u) {
                        targetHeight = 1080u;
                    }
                }
            }
        }
        const bool wantsHdr = scarlett_present_detail::IsHdrSwapchainColorSpace(desiredColorSpace);
        if (wantsHdr && swapchain_) {
            RefreshOutputColor();
        }
        // Use the current output before choosing whether scRGB needs SDR scanout.
        targetFormat = scarlett_present_detail::SelectPresentOutputFormat(targetFormat, outputColor_.color);
        hr = PrepareSwapchain(queue, factory, targetWidth, targetHeight, targetFormat);
        if (FAILED(hr)) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
            return hr;
        }
        if (wantsHdr && !outputColor_.initialized) {
            RefreshOutputColor();
        }
        ConfigureSwapchainColorSpace(desiredColorSpace);
        if (format_ == DXGI_FORMAT_R16G16B16A16_FLOAT && !swapchainHdrActive_) {
            if (outputColor_.color.known && !outputColor_.color.isHdr) {
                hr = PrepareSwapchain(queue, factory, targetWidth, targetHeight,
                                      DXGI_FORMAT_R8G8B8A8_UNORM);
                if (FAILED(hr)) {
                    planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
                    return hr;
                }
                ConfigureSwapchainColorSpace(desiredColorSpace);
            }
        }
    }
    if (!fence_) {
        hr = PrepareCommands(queue);
        if (FAILED(hr)) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
            return hr;
        }
    }
    bool useCompose = false;
    ResolvedPlaneRects resolvedRects{};
    ComposeTransferParams transferParams{};
    if (source0) {
        RECT client{};
        const bool hasClientSize = GetClientRect(window_, &client) &&
            client.right > 0 && client.bottom > 0;
        resolvedRects = ResolvePresentRects(
            activePlanes, planeCount, source0, desc0, source1, desc1, width_, height_,
            hasClientSize ? static_cast<UINT>(client.right) : 0u,
            hasClientSize ? static_cast<UINT>(client.bottom) : 0u);
        transferParams = ComputeComposeTransferParams(
            desc0.Format, plane0ColorSpace,
            source1 ? desc1.Format : DXGI_FORMAT_UNKNOWN, plane1ColorSpace,
            format_, swapchainColorSpace_, swapchainHdrActive_);
        const bool hasSubRect = resolvedRects.isSrcSubRect || resolvedRects.isDstSubRect;
        useCompose = (source1 != nullptr) ||
            !CanDirectCopyToBackbuffer(desc0, width_, height_, format_,
                                       hasSubRect, transferParams.directCopyBlockedByColorSpace);
        if (!useCompose && (desc0.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0u) {
            // Preserve the copy-only route for a plane that cannot be sampled.
            resolvedRects.contentViewport.reset();
        }
        useCompose = useCompose || resolvedRects.contentViewport.has_value();
        if (useCompose) {
            if ((desc0.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0u ||
                MapPresentSourceSrvFormat(desc0.Format) == DXGI_FORMAT_UNKNOWN) {
                planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (source1 &&
                ((desc1.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0u ||
                 MapPresentSourceSrvFormat(desc1.Format) == DXGI_FORMAT_UNKNOWN)) {
                planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
                return DXGI_ERROR_UNSUPPORTED;
            }
            hr = EnsureComposeRuntime(format_);
            if (FAILED(hr)) {
                planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
                return hr;
            }
        }
    }
    MaybeLogPresentPlanes(planeCount, activePlanes, source0, desc0, source1, desc1, useCompose,
                          plane0ColorSpace, resolvedRects, transferParams);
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
    planeTelemetry.presentSlotWaitCalls.fetch_add(1ull, std::memory_order_relaxed);
    hr = WaitForFenceValue(slot.fenceValue, &waitBlocked);
    if (waitBlocked) {
        planeTelemetry.presentSlotWaitBlocked.fetch_add(1ull, std::memory_order_relaxed);
    }
    const UINT64 waitEndTicks = QueryPerfCounterNow();
    const UINT64 waitTicks = (waitEndTicks >= waitStartTicks) ? (waitEndTicks - waitStartTicks) : 0ull;
    if (FAILED(hr)) {
        planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return hr;
    }
    static_cast<void>(gpuTimestamps_.ConsumeCompletedSlot(copySlotIndex_));
    for (auto& capture : slot.captures) capture.Consume();
    slot.inFlightSource.Reset();
    slot.inFlightSource1.Reset();
    slot.fenceValue = 0u;
    const UINT bufferIndex = swapchain_->GetCurrentBackBufferIndex();
    auto& backbuffer = backbuffers_[bufferIndex];
    if (!backbuffer) {
        hr = swapchain_->GetBuffer(bufferIndex, IID_PPV_ARGS(backbuffer.GetAddressOf()));
        if (FAILED(hr)) {
            planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
            return hr;
        }
        device_->CreateRenderTargetView(backbuffer.Get(), nullptr, BackbufferRtv(bufferIndex));
    }
    hr = slot.allocator->Reset();
    if (FAILED(hr)) {
        planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return hr;
    }
    auto& commands = *slot.commands.Get();
    hr = commands.Reset(slot.allocator.Get(), nullptr);
    if (FAILED(hr)) {
        planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return hr;
    }
    gpuTimestamps_.RecordBegin(&commands, copySlotIndex_);
    EnsureOverlayRuntime();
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
    // Diagnostic captures are bounded, disabled by default, and recorded on
    // the same queue as composition. Capture inputs and output without HUD.
    bool captureFrame = false;
    if (is3dFrame && ScarlettPresentCapture::Directory()) {
        ++diagnostic3dCount_;
        if (diagnostic3dCount_ <= 48u) {
            captureFrame = ((diagnostic3dCount_ - 1u) % 4u == 0u);
        } else if (diagnostic3dCount_ <= 480u) {
            captureFrame = ((diagnostic3dCount_ - 49u) % 12u == 0u);
        }
    }
    // Targeted reads are keyed by the title's scene and PresentX interval
    // sent by the caller, never by the presenter's preview counter above.
    const bool gbufferSelected = selectedFrame.present && ScarlettGbufferCapture::IsEnabled() &&
        ScarlettGbufferCapture::IsTarget3dFrame(selectedFrame.scene);
    const wchar_t* selectedDir = selectedFrame.present
        ? (gbufferSelected ? ScarlettGbufferCapture::OutputDir() : ScarlettPassProbeCapture::OutputDir())
        : nullptr;
    const present_capture_detail::SelectedPresentReadback selectedReadback{
        selectedDir ? selectedFrame.present : 0ull, reinterpret_cast<uintptr_t>(queue), 0ull};
    const UINT captureIndex = selectedDir ? selectedFrame.scene : diagnostic3dCount_;
    if (selectedDir || captureFrame) {
        // Readback P0 follows the actual composed order, not the input token order.
        auto selectedP0 = selectedReadback;
        if (selectedDir && source0 && activePlanes) selectedP0.sceneToken = activePlanes[0].token;
        // Composition reads through its SRV. Direct copies are interpreted by
        // the validated backbuffer RTV, including copies from typeless storage.
        const DXGI_FORMAT view0 = useCompose ? MapPresentSourceSrvFormat(desc0.Format) : format_;
        slot.captures[0].Record(device_.Get(), commands, source0, desiredSrcState, captureIndex, 0u,
                                view0, selectedDir, selectedP0);
        if (useCompose) {
            slot.captures[1].Record(device_.Get(), commands, source1, desiredSrcState, captureIndex, 1u,
                                    MapPresentSourceSrvFormat(desc1.Format), selectedDir, selectedReadback);
        }
    }
    D3D12_RESOURCE_STATES currentState = initialWrite;
    const auto rtv = BackbufferRtv(bufferIndex);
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
        } else {
            commands.CopyResource(backbuffer.Get(), source0);
            if (transitionSrc0) {
                Transition(commands, source0, desiredSrcState, plane0InitialState);
            }
        }
    } else {
        constexpr float black[4]{0, 0, 0, 1};
        commands.ClearRenderTargetView(rtv, black, 0, nullptr);
    }
    if (selectedDir || captureFrame) {
        slot.captures[2].Record(device_.Get(), commands, backbuffer.Get(), currentState, captureIndex, 2u,
                                format_, selectedDir, selectedReadback,
                                static_cast<UINT>(swapchainColorSpace_), swapchainHdrActive_);
    }
    RenderOverlayOrRefreshTiming(
        commands, backbuffer.Get(), currentState, rtv, waitTicks, presentEntryTicks);
    Transition(commands, backbuffer.Get(), currentState, D3D12_RESOURCE_STATE_PRESENT);
    gpuTimestamps_.RecordEndAndResolve(&commands, copySlotIndex_);
    hr = commands.Close();
    if (FAILED(hr)) {
        planeTelemetry.preSubmitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return hr;
    }
    slot.inFlightSource = source0;
    slot.inFlightSource1 = source1;
    ID3D12CommandList* lists[]{&commands};
    if (gbufferSelected) ScarlettGbufferCapture::SealPresent(selectedFrame);
    queue->ExecuteCommandLists(1, lists);
    UINT flags = 0u;
    if (syncInterval_ == 0u && presentTearingEnabled_ &&
        (swapchainFlags_ & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0u) {
        BOOL fullscreen = TRUE;
        if (SUCCEEDED(swapchain_->GetFullscreenState(&fullscreen, nullptr)) && !fullscreen) {
            flags = DXGI_PRESENT_ALLOW_TEARING;
        }
    }
    const UINT64 callStartTicks = QueryPerfCounterNow();
    HRESULT present = swapchain_->Present(syncInterval_, flags);
    if (FAILED(present) && flags == DXGI_PRESENT_ALLOW_TEARING && !d3d12_internal::queue_state_detail::IsDeviceRemovedHResult(present)) {
        presentTearingEnabled_ = false;
        present = swapchain_->Present(0u, 0u);
    }
    const UINT64 callEndTicks = QueryPerfCounterNow();
    GetScarlettPresentPlaneTelemetry().RecordDxgiResult(is3dFrame, present);
    const UINT64 callTicks = (callEndTicks >= callStartTicks) ? (callEndTicks - callStartTicks) : 0ull;
    // The fence also covers DXGI's queued back-buffer work before resize or teardown.
    hr = queue->Signal(fence_.Get(), lastSignaledFenceValue_ + 1u);
    if (FAILED(hr)) {
        queueStatus_ = hr;
        return hr;
    }
    slot.fenceValue = ++lastSignaledFenceValue_;
    gpuTimestamps_.MarkSlotSubmitted(copySlotIndex_, is3dFrame);
    GetScarlettPresentTimingProfile().RecordPresent(
        is3dFrame, waitTicks, waitBlocked, callTicks, QueryPerfFreqCachedPresenter());
    copySlotIndex_ = (copySlotIndex_ + 1u) % kCopySlotCount;
    translated_shader_cache::startupPrewarm.OnPresent(GetTickCount64());
    ++presentCount_;
    if (submittedPlaneMask && present == S_OK) {
        *submittedPlaneMask = (source0 ? 1u : 0u) | (source1 ? 2u : 0u);
    }
    return present;
}

} // namespace pc_compat
