#include "binding/binding_internal.h"
#include "cmdlist/cmdlist_barriers_state.h"
#include "../scarlett_present_capture.h"

namespace pc_compat::d3d12_internal {

using namespace binding_detail;

namespace {

inline bool PrepareFixedFunctionDedupCache(
    ScarlettCommandList& self,
    ID3D12GraphicsCommandList& list) noexcept
{
    auto& cache = self.desktopGfxCache;
    if (self.externalNativeUnwrapActive) {
        cache.viewportValid = false;
        cache.scissorValid = false;
        cache.stencilValid = false;
        cache.blendFactorValid = false;
        cache.depthBoundsValid = false;
        return false;
    }
    if (cache.cmdList != &list || cache.recordingGeneration != self.recordingGeneration) {
        cache.InvalidateAll();
        cache.cmdList = &list;
        cache.recordingGeneration = self.recordingGeneration;
    }
    return true;
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    // Graphics and compute root signatures are independent state slots in D3D12.
    // Never let an interleaved SetGraphicsRootSignature clear lastPipelineWasCompute while
    // a compute PSO is bound or before a graphics PSO has been bound.
    if (!self->closed && self->graphicsPipelineIdentity != nullptr &&
        !self->computeRecording.ActiveTitlePso()) {
        self->lastPipelineWasCompute = false;
    }
    if (!self->closed && titleRoot != self->lastBoundTitleRoot) {
        // Per D3D12 spec, switching to a different graphics root signature invalidates
        // all previously bound graphics root arguments; re-setting the identical root
        // signature preserves existing bindings.
        self->stagedGraphicsRootConstants.Reset();
    }
    HRESULT hr = !self->closed && self->pipelineRegistry
        ? self->graphicsRecording.RecordRootSignature(self->desktop.Get(), titleRoot)
        : DXGI_ERROR_INVALID_CALL;
    const auto& binding = self->graphicsRecording.Active();
    ID3D12RootSignature* nativeRoot = SUCCEEDED(hr) ? binding->root.Get() : nullptr;
    if (hr == E_NOINTERFACE) {
        // Root signature binding is valid before a PSO is selected.
        if (const auto entry = LookupCachedRootSignature(self->rootSignatureCatalog.get(), titleRoot);
            entry && entry->root) {
            hr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
            if (SUCCEEDED(hr)) {
                hr = pipeline_binding::BindGraphicsRootSignature(self->desktop.Get(), entry->root.Get());
                nativeRoot = SUCCEEDED(hr) ? entry->root.Get() : nullptr;
            }
        }
    }
    if (hr == E_NOINTERFACE) {
        self->lastBoundTitleRoot = titleRoot;
        self->activeDesktopGraphicsRoot = nullptr;
        self->desktopGraphicsRootClobbered = true;
        return;
    }
    if (FAILED(hr)) {
        self->activeDesktopGraphicsRoot = nullptr;
        self->desktopGraphicsRootClobbered = true;
        self->RecordFailure("SetGraphicsRootSignatureX", 0x110, _ReturnAddress(), hr, TraceArgValue(titleRoot));
    } else {
        self->lastBoundTitleRoot = titleRoot;
        self->activeDesktopGraphicsRoot = nativeRoot;
        self->desktopGraphicsRootClobbered = false;
        if (!self->lastPipelineWasCompute && self->graphicsPipelineIdentity &&
            binding && binding->titleRoot == titleRoot && !binding->pipeline) {
            binding->translatedOverlay.RequestDemandPrewarm();
        }
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<uint64_t> s_bind110Trace{0};
        if (pc_compat::ShouldSampleHotTrace(s_bind110Trace, FAILED(hr))) {
            pc_compat::Trace("[pc_compat] Scarlett graphics bind 0x110 list=%p root=%p -> 0x%08lX",
                             self, titleRoot, static_cast<DWORD>(hr));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                            streamHr, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    using Constants = pc_compat::scarlett_compute::StagedRootConstants;
    constexpr UINT kStackConstantDwords = Constants::kMaxDwordsPerParam;
    if (rootParameterIndex >= Constants::kMaxParams ||
        destOffsetIn32BitValues > kStackConstantDwords ||
        num32BitValues > kStackConstantDwords - destOffsetIn32BitValues) {
        self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                            E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    if (num32BitValues == 0u) return;
    UINT32 stackValues[kStackConstantDwords];
    const SIZE_T want = static_cast<SIZE_T>(num32BitValues) * sizeof(UINT32);
    if (!pSrcData || !pc_compat::detail::SehCopyCurrentProcessMemory(stackValues, pSrcData, want)) {
        self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                            E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    const UINT32* stagedPtr = stackValues;
    const HRESULT stageHr = self->stagedGraphicsRootConstants.Stage(
        rootParameterIndex,
        std::span<const UINT32>(stagedPtr, num32BitValues),
        destOffsetIn32BitValues);
    if (FAILED(stageHr)) {
        self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                            stageHr, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }

    bool canForwardNative = false;
    if (!self->desktopGraphicsRootClobbered && self->activeDesktopGraphicsRoot &&
        self->rootSignatureCatalog && self->desktop &&
        self->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (const auto rsEntry = LookupCachedRootSignature(
                self->rootSignatureCatalog.get(), self->activeDesktopGraphicsRoot)) {
            canForwardNative = rsEntry->Accepts32BitConstants(
                rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        }
    }
    if (canForwardNative) {
        self->desktop->SetGraphicsRoot32BitConstants(
            rootParameterIndex, num32BitValues, stagedPtr, destOffsetIn32BitValues);
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> native140Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(native140Count, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett graphics native slot=0x140 list=%p pso=%p root=%p "
                                 "p=%u n=%u off=%u (sample=%llu)",
                                 self, self->graphicsPipelineIdentity, self->activeDesktopGraphicsRoot,
                                 rootParameterIndex, num32BitValues, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> staged140Count{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(staged140Count, sample)) {
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
            pc_compat::Trace("[pc_compat] Scarlett graphics staged slot=0x140 list=%p pso=%p rva=0x%llX "
                             "p=%u n=%u off=%u clobbered=%u -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, static_cast<unsigned long long>(rva),
                             rootParameterIndex, num32BitValues, destOffsetIn32BitValues,
                             self->desktopGraphicsRootClobbered ? 1u : 0u,
                             static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetStencilRefX(ScarlettCommandList* self, UINT ref)
{
    self->RecordGraphicsState("SetStencilRefX", 0xC0, _ReturnAddress(), [self, ref](ID3D12GraphicsCommandList& list) {
        auto& stats = fixed_function_state::GetFixedFunctionDedupAtomics();
        const bool canDedup = PrepareFixedFunctionDedupCache(*self, list);
        auto& cache = self->desktopGfxCache;
        self->lastStencilRef = ref;
        if (canDedup && cache.stencilValid && cache.boundStencilRef == ref) {
            stats.stencilDeduped.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }
        list.OMSetStencilRef(ref);
        stats.stencilEmitted.fetch_add(1ull, std::memory_order_relaxed);
        if (canDedup) {
            cache.boundStencilRef = ref;
            cache.stencilValid = true;
        }
        return S_OK;
    }, ref);
}

void STDMETHODCALLTYPE ScarlettCommandList::SetBlendFactorX(ScarlettCommandList* self, const FLOAT* factors)
{
    self->RecordGraphicsState("SetBlendFactorX", 0xB8, _ReturnAddress(), [self, factors](ID3D12GraphicsCommandList& list) {
        std::array<FLOAT, 4> values{1.0f, 1.0f, 1.0f, 1.0f};
        if (factors && !pc_compat::detail::SehCopyCurrentProcessMemory(values.data(), factors, sizeof(values))) {
            return E_INVALIDARG;
        }
        for (FLOAT& v : values) {
            if (!std::isfinite(v)) {
                v = 0.0f;
            }
        }
        auto& stats = fixed_function_state::GetFixedFunctionDedupAtomics();
        const bool canDedup = PrepareFixedFunctionDedupCache(*self, list);
        auto& cache = self->desktopGfxCache;
        self->lastBlendFactor = values;
        if (canDedup && cache.blendFactorValid &&
            fixed_function_state::FloatArrayBitEqual(cache.boundBlendFactor, values)) {
            stats.blendDeduped.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }
        // Represent the default blend factor explicitly. Some native
        // drivers dereference the argument even for the default state.
        list.OMSetBlendFactor(values.data());
        stats.blendEmitted.fetch_add(1ull, std::memory_order_relaxed);
        if (canDedup) {
            cache.boundBlendFactor = values;
            cache.blendFactorValid = true;
        }
        return S_OK;
    }, TraceArgValue(factors));
}

void STDMETHODCALLTYPE ScarlettCommandList::SetScissorRectsX(ScarlettCommandList* self, UINT count, const D3D12_RECT* rects)
{
    self->RecordGraphicsState("SetScissorRectsX", 0xB0, _ReturnAddress(), [self, count, rects](ID3D12GraphicsCommandList& list) {
        std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> values{};
        if (count > values.size() ||
            (count && (!rects || !pc_compat::detail::SehCopyCurrentProcessMemory(
                                     values.data(), rects,
                                     static_cast<SIZE_T>(count) * sizeof(values[0]))))) {
            return E_INVALIDARG;
        }
        for (UINT i = 0; i < count; ++i) {
            if (values[i].left < 0) values[i].left = 0;
            if (values[i].top < 0) values[i].top = 0;
            if (values[i].right < values[i].left) values[i].right = values[i].left;
            if (values[i].bottom < values[i].top) values[i].bottom = values[i].top;
        }
        self->scissorStateSet = true;
        self->lastScissorCount = count;
        if (count > 0) {
            for (UINT i = 0; i < count; ++i) {
                self->lastScissors[i] = values[i];
            }
        }
        auto& stats = fixed_function_state::GetFixedFunctionDedupAtomics();
        const bool canDedup = PrepareFixedFunctionDedupCache(*self, list);
        auto& cache = self->desktopGfxCache;
        if (canDedup && cache.scissorValid && cache.boundScissorCount == count &&
            (count == 0u || fixed_function_state::RectsEqual(
                                cache.boundScissors.data(), values.data(), count))) {
            stats.scissorDeduped.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }
        list.RSSetScissorRects(count, count ? values.data() : nullptr);
        stats.scissorEmitted.fetch_add(1ull, std::memory_order_relaxed);
        if (canDedup) {
            cache.boundScissorCount = count;
            for (UINT i = 0; i < count; ++i) {
                cache.boundScissors[i] = values[i];
            }
            cache.scissorValid = true;
        }
        return S_OK;
    }, count, TraceArgValue(rects));
}

void STDMETHODCALLTYPE ScarlettCommandList::SetViewportsX(ScarlettCommandList* self, UINT count, const D3D12_VIEWPORT* viewports)
{
    self->RecordGraphicsState("SetViewportsX", 0xA8, _ReturnAddress(), [self, count, viewports](ID3D12GraphicsCommandList& list) {
        std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> values{};
        if (count > values.size() ||
            (count && (!viewports || !pc_compat::detail::SehCopyCurrentProcessMemory(
                                         values.data(), viewports,
                                         static_cast<SIZE_T>(count) * sizeof(values[0]))))) {
            return E_INVALIDARG;
        }
        for (UINT i = 0; i < count; ++i) {
            const auto& v = values[i];
            if (!std::isfinite(v.TopLeftX) || !std::isfinite(v.TopLeftY) ||
                !std::isfinite(v.Width) || !std::isfinite(v.Height) ||
                !std::isfinite(v.MinDepth) || !std::isfinite(v.MaxDepth) ||
                v.Width < 0 || v.Height < 0 ||
                v.TopLeftX < D3D12_VIEWPORT_BOUNDS_MIN || v.TopLeftY < D3D12_VIEWPORT_BOUNDS_MIN ||
                v.TopLeftX + v.Width > D3D12_VIEWPORT_BOUNDS_MAX ||
                v.TopLeftY + v.Height > D3D12_VIEWPORT_BOUNDS_MAX ||
                v.MinDepth < 0 || v.MinDepth > 1 || v.MaxDepth < 0 || v.MaxDepth > 1) {
                return E_INVALIDARG;
            }
        }
        self->viewportStateSet = true;
        self->lastViewportCount = count;
        if (count > 0) {
            for (UINT i = 0; i < count; ++i) {
                self->lastViewports[i] = values[i];
            }
        }
        auto& stats = fixed_function_state::GetFixedFunctionDedupAtomics();
        const bool canDedup = PrepareFixedFunctionDedupCache(*self, list);
        auto& cache = self->desktopGfxCache;
        if (canDedup && cache.viewportValid && cache.boundViewportCount == count &&
            (count == 0u || fixed_function_state::ViewportsBitEqual(
                                cache.boundViewports.data(), values.data(), count))) {
            stats.viewportDeduped.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }
        list.RSSetViewports(count, count ? values.data() : nullptr);
        stats.viewportEmitted.fetch_add(1ull, std::memory_order_relaxed);
        if (canDedup) {
            cache.boundViewportCount = count;
            for (UINT i = 0; i < count; ++i) {
                cache.boundViewports[i] = values[i];
            }
            cache.viewportValid = true;
        }
        return S_OK;
    }, count, TraceArgValue(viewports));
}

void STDMETHODCALLTYPE ScarlettCommandList::SetDepthBoundsX(ScarlettCommandList* self, FLOAT minimum, FLOAT maximum)
{
    self->RecordGraphicsState("SetDepthBoundsX", 0x230, _ReturnAddress(), [self, minimum, maximum](ID3D12GraphicsCommandList& list) -> HRESULT {
        if (!(minimum >= 0 && minimum <= maximum && maximum <= 1)) {
            return E_INVALIDARG;
        }
        if (!self->cachedFeatures.initialized) {
            ComPtr<ID3D12Device> device;
            ID3D12Device* devPtr = self->cachedDesktopDevice.Get();
            if (!devPtr) {
                const HRESULT devHr = list.GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
                if (FAILED(devHr)) {
                    return devHr;
                }
                devPtr = device.Get();
            }
            self->cachedFeatures = CachedDeviceFeatures::Query(devPtr);
        }
        if (!self->cachedFeatures.depthBoundsSupported) {
            // Every PSO on this device has the bounds test disabled. The
            // full interval imposes no additional restriction.
            return minimum == 0 && maximum == 1 ? S_OK : DXGI_ERROR_UNSUPPORTED;
        }
        auto& stats = fixed_function_state::GetFixedFunctionDedupAtomics();
        const bool alreadyQueriedList1 = self->desktopList1Queried;
        ID3D12GraphicsCommandList1* const list1 = self->AcquireDesktopList1();
        if (!list1) {
            return E_NOINTERFACE;
        }
        if (alreadyQueriedList1) {
            stats.depthBoundsList1CachedHits.fetch_add(1ull, std::memory_order_relaxed);
        }
        const bool canDedup = PrepareFixedFunctionDedupCache(*self, list);
        auto& cache = self->desktopGfxCache;
        self->hasLastDepthBounds = true;
        self->lastDepthBoundsMin = minimum;
        self->lastDepthBoundsMax = maximum;
        if (canDedup && cache.depthBoundsValid &&
            fixed_function_state::FloatBitEqual(cache.boundDepthBoundsMin, minimum) &&
            fixed_function_state::FloatBitEqual(cache.boundDepthBoundsMax, maximum)) {
            stats.depthBoundsDeduped.fetch_add(1ull, std::memory_order_relaxed);
            return S_OK;
        }
        list1->OMSetDepthBounds(minimum, maximum);
        stats.depthBoundsEmitted.fetch_add(1ull, std::memory_order_relaxed);
        if (canDedup) {
            cache.boundDepthBoundsMin = minimum;
            cache.boundDepthBoundsMax = maximum;
            cache.depthBoundsValid = true;
        }
        return S_OK;
    }, std::bit_cast<UINT32>(minimum), std::bit_cast<UINT32>(maximum));
}



// SetPixelShaderDepthForceZOrderX (0x258): any nonzero BOOL requests
// late-Z pixel depth ordering for subsequent draws. Desktop D3D12 exposes
// no per-list command for this; the state is retained on the list (reset by
// Reset/ClearState). Pixel shaders that write SV_Depth already force late-Z
// on desktop hardware, which is the documented use of this state.
void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsState258X(ScarlettCommandList* self, UINT value)
{
    self->pixelShaderDepthForceZOrder = value != 0u;
    if (pc_compat::TraceEnabled()) {
        static std::atomic<uint64_t> s_state258Trace{0};
        if (pc_compat::ShouldSampleHotTrace(s_state258Trace, self->pixelShaderDepthForceZOrder)) {
            pc_compat::Trace("[pc_compat] Scarlett graphics state 0x258 force-z-order list=%p pso=%p raw=%u state=%u status=0x%08lX",
                             self, self->graphicsPipelineIdentity, value,
                             self->pixelShaderDepthForceZOrder ? 1u : 0u,
                             static_cast<DWORD>(self->recordingStatus));
        }
    }
}

// Accepts four packed 16-bit coverage masks.
void STDMETHODCALLTYPE ScarlettCommandList::SetSampleCoverageMaskX(ScarlettCommandList* self, UINT64 mask)
{
    self->RecordGraphicsState("SetSampleCoverageMaskX", 0x470, _ReturnAddress(),
        [self, mask](ID3D12GraphicsCommandList&) -> HRESULT {
            // Attachments can change the pipeline's actual sample count before the draw.
            self->SetQuadSampleMask(mask);
            return S_OK;
        }, mask);
    if (pc_compat::TraceEnabled()) {
        static std::atomic<uint64_t> s_state470Trace{0};
        if (pc_compat::ShouldSampleHotTrace(s_state470Trace, FAILED(self->recordingStatus))) {
            pc_compat::Trace("[pc_compat] Scarlett graphics state 0x470 list=%p pso=%p mask=0x%016llX status=0x%08lX",
                             self, self->graphicsPipelineIdentity, static_cast<unsigned long long>(mask),
                             static_cast<DWORD>(self->recordingStatus));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetRenderTargetsX(ScarlettCommandList* self, UINT count,
    const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
{
    const char* stage = FAILED(self->recordingStatus) ? "recording-already-failed" : "list-state";
    SIZE_T firstRtv = 0;
    SIZE_T dsvHandle = 0;
    self->RecordGraphicsState("SetRenderTargetsX", 0x190, _ReturnAddress(), [&](ID3D12GraphicsCommandList& list) -> HRESULT {
        if (!self->descriptors) {
            stage = "missing-bridge";
            return E_NOTIMPL;
        }
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> handles{};
        D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
        stage = "rtv-input";
        const UINT handleCount = contiguous && count > 0u ? 1u : count;
        if (count > handles.size() || (handleCount && (!targets ||
            !pc_compat::detail::SehCopyCurrentProcessMemory(
                handles.data(), targets, static_cast<SIZE_T>(handleCount) * sizeof(handles[0]))))) {
            return E_INVALIDARG;
        }
        firstRtv = handles[0].ptr;
        if (contiguous && count > 1u) {
            // This bridge exposes RTV heap addresses with the desktop increment.
            const UINT stride = self->cachedDesktopDevice
                ? self->cachedDesktopDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
                : 0u;
            const SIZE_T endOffset = static_cast<SIZE_T>(count - 1u) * stride;
            if (stride == 0u || firstRtv == 0u || firstRtv > SIZE_MAX - endOffset) {
                return E_INVALIDARG;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE nativeStart{};
            const HRESULT hr = self->descriptors->ResolveCpu(
                D3D12_DESCRIPTOR_HEAP_TYPE_RTV, firstRtv, count, nativeStart);
            if (FAILED(hr)) {
                return hr;
            }
            for (UINT i = 1u; i < count; ++i) {
                handles[i].ptr = firstRtv + static_cast<SIZE_T>(i) * stride;
            }
        }
        stage = "dsv-input";
        if (depth && !pc_compat::detail::SehCopyCurrentProcessMemory(&dsv, depth, sizeof(dsv))) {
            return E_INVALIDARG;
        }
        dsvHandle = dsv.ptr;
        stage = "attachments";
        return pc_compat::BindScarlettAttachments(list, *self->descriptors, {handles.data(), count},
            dsv.ptr ? &dsv : nullptr, self->clearResources, &self->clearAttachments, &stage,
            &self->attachmentScratch);
    }, count, TraceArgValue(targets), TraceArgValue(depth));
    if (pc_compat::TraceEnabled()) {
        static std::atomic<uint64_t> s_state190Trace{0};
        if (pc_compat::ShouldSampleHotTrace(s_state190Trace, FAILED(self->recordingStatus))) {
            pc_compat::Trace("[pc_compat] Scarlett graphics state 0x190 list=%p rec=%llu count=%u contiguous=%d "
                             "rtvArg=%p dsvArg=%p firstRtv=0x%llX dsv=0x%llX stage=%s status=0x%08lX",
                             self, self->recordingGeneration, count, contiguous, targets, depth,
                             firstRtv, dsvHandle, stage, static_cast<DWORD>(self->recordingStatus));
        }
    }
    if (SUCCEEDED(self->recordingStatus)) {
        if (self->activePassShared) {
            const uint64_t f3d = self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed);
            if (f3d != 0ull) {
                pc_compat::scarlett_pipeline::ObservePsoLruFrame3d(f3d);
            }
        }
        if (self->activePassShared && count >= 3u &&
            self->clearAttachments.color[0].resource && self->clearAttachments.depth.resource) {
            self->activePassShared->RecordGBufferTargets(
                self->clearAttachments.color[0].resource.Get(), self->clearAttachments.color[0].format,
                self->clearAttachments.color[1].resource.Get(), self->clearAttachments.color[1].format,
                self->clearAttachments.color[2].resource.Get(), self->clearAttachments.color[2].format,
                self->clearAttachments.depth.resource.Get(), self->clearAttachments.depth.format,
                count);
        } else if (self->activePassShared && count == 1u && self->clearAttachments.color[0].resource) {
            ID3D12Resource* const rt0 = self->clearAttachments.color[0].resource.Get();
            const DXGI_FORMAT rtFmt = self->clearAttachments.color[0].format;
            if (rtFmt == DXGI_FORMAT_R16G16B16A16_FLOAT || rtFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                rtFmt == DXGI_FORMAT_R11G11B10_FLOAT) {
                const D3D12_RESOURCE_DESC d = rt0->GetDesc();
                // Accept native 720p (1280x720) and FSR-scaled XSS 720p internal targets (e.g. 853x480 Quality).
                if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width >= 640u && d.Height >= 360u) {
                    self->activePassShared->RecordHdrSceneTarget(rt0, rtFmt);
                }
            }
        }
    }
}

} // namespace pc_compat::d3d12_internal
