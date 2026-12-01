#include "binding/binding_internal.h"

namespace pc_compat::d3d12_internal {

using namespace binding_detail;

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
        self->lastRootSrv160Va = 0ull;
        self->lastRootSrv160VaByParam = {};
        self->lastRootSrv160Mask = 0u;
        self->lastRootSrv160LastParam = 0u;
        self->hasLastRootC32 = false;
        self->lastRootC32Dw0 = 0u;
        self->lastRootC32Dw1 = 0u;
        self->lastRootTableArg = {};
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
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT> mockRootCount{0};
            const UINT sample = mockRootCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (sample <= 8u) {
                pc_compat::Trace("[pc_compat] Scarlett graphics mock bind 0x110 non-matching root list=%p root=%p -> 0x00000000 (sample %u/8)",
                                 self, titleRoot, sample);
            }
        }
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
            (void)binding->translatedOverlay.TriggerLazyCompile();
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
    constexpr UINT kStackConstantDwords = 64u;
    UINT32 stackValues[kStackConstantDwords];
    std::vector<UINT32> heapValues;
    const UINT32* stagedPtr = nullptr;
    if (num32BitValues > 0u) {
        if (!pSrcData || num32BitValues > (std::numeric_limits<SIZE_T>::max)() / sizeof(UINT32)) {
            self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                                E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
            return;
        }
        UINT32* dst = stackValues;
        if (num32BitValues > kStackConstantDwords) {
            try {
                heapValues.resize(num32BitValues);
                dst = heapValues.data();
            } catch (const std::bad_alloc&) {
                self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                                    E_OUTOFMEMORY, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
                return;
            }
        }
        const SIZE_T want = static_cast<SIZE_T>(num32BitValues) * sizeof(UINT32);
        if (!pc_compat::detail::SehCopyCurrentProcessMemory(dst, pSrcData, want)) {
            self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                                E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
            return;
        }
        stagedPtr = dst;
    }

    self->stagedGraphicsRootConstants.Stage(
        rootParameterIndex,
        std::span<const UINT32>(stagedPtr, num32BitValues),
        destOffsetIn32BitValues);
    if (rootParameterIndex == 4u || rootParameterIndex == 3u) {
        for (UINT i = 0u; i < num32BitValues; ++i) {
            const UINT slot = destOffsetIn32BitValues + i;
            if (slot == 0u) {
                self->lastRootC32Dw0 = stagedPtr[i];
                self->hasLastRootC32 = true;
            } else if (slot == 1u) {
                self->lastRootC32Dw1 = stagedPtr[i];
                self->hasLastRootC32 = true;
            }
        }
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
    self->lastStencilRef = ref;
    self->RecordGraphicsState("SetStencilRefX", 0xC0, _ReturnAddress(), [ref](ID3D12GraphicsCommandList& list) {
        list.OMSetStencilRef(ref);
        return S_OK;
    }, ref);
}

// EXE+0x32A06 passes four floats from context+0x12310.
void STDMETHODCALLTYPE ScarlettCommandList::SetBlendFactorX(ScarlettCommandList* self, const FLOAT* factors)
{
    self->RecordGraphicsState("SetBlendFactorX", 0xB8, _ReturnAddress(), [self, factors](ID3D12GraphicsCommandList& list) {
        std::array<FLOAT, 4> values{1.0f, 1.0f, 1.0f, 1.0f};
        if (factors && !pc_compat::detail::SehCopyCurrentProcessMemory(values.data(), factors, sizeof(values))) {
            return E_INVALIDARG;
        }
        list.OMSetBlendFactor(factors ? values.data() : nullptr);
        if (factors) {
            std::array<FLOAT, 4> sanitized = values;
            for (FLOAT& v : sanitized) {
                if (!std::isfinite(v)) {
                    v = 0.0f;
                }
            }
            self->hasLastBlendFactor = true;
            self->lastBlendFactor = sanitized;
        } else {
            self->hasLastBlendFactor = false;
            self->lastBlendFactor = {1.0f, 1.0f, 1.0f, 1.0f};
        }
        return S_OK;
    }, TraceArgValue(factors));
}

// EXE+0x33403 passes a stack array of rectangles.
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
            if (values[i].left > values[i].right || values[i].top > values[i].bottom) {
                return E_INVALIDARG;
            }
        }
        list.RSSetScissorRects(count, count ? values.data() : nullptr);
        self->hasLastScissor = count > 0;
        self->lastScissorCount = count;
        if (count > 0) {
            self->lastScissor = values[0];
            for (UINT i = 0; i < count; ++i) {
                self->lastScissors[i] = values[i];
            }
        }
        return S_OK;
    }, count, TraceArgValue(rects));
}

// EXE+0x33431 passes the six floats at context+0x12338.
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
        list.RSSetViewports(count, count ? values.data() : nullptr);
        self->hasLastViewport = count > 0;
        self->lastViewportCount = count;
        if (count > 0) {
            self->lastViewport = values[0];
            for (UINT i = 0; i < count; ++i) {
                self->lastViewports[i] = values[i];
            }
        }
        return S_OK;
    }, count, TraceArgValue(viewports));
}

// EXE+0x33390 passes the low and high depth bounds in XMM1 and XMM2.
void STDMETHODCALLTYPE ScarlettCommandList::SetDepthBoundsX(ScarlettCommandList* self, FLOAT minimum, FLOAT maximum)
{
    self->RecordGraphicsState("SetDepthBoundsX", 0x230, _ReturnAddress(), [self, minimum, maximum](ID3D12GraphicsCommandList& list) -> HRESULT {
        if (!(minimum >= 0 && minimum <= maximum && maximum <= 1)) {
            return E_INVALIDARG;
        }
        if (!self->cachedFeatures.initialized) {
            ComPtr<ID3D12Device> device;
            const HRESULT devHr = list.GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
            if (FAILED(devHr)) {
                return devHr;
            }
            self->cachedFeatures = CachedDeviceFeatures::Query(device.Get());
        }
        if (!self->cachedFeatures.depthBoundsSupported) {
            // Every PSO on this device has the bounds test disabled. The
            // full interval imposes no additional restriction.
            return minimum == 0 && maximum == 1 ? S_OK : DXGI_ERROR_UNSUPPORTED;
        }
        ComPtr<ID3D12GraphicsCommandList1> list1;
        const HRESULT hr = list.QueryInterface(IID_PPV_ARGS(list1.GetAddressOf()));
        if (SUCCEEDED(hr)) {
            list1->OMSetDepthBounds(minimum, maximum);
            self->hasLastDepthBounds = true;
            self->lastDepthBoundsMin = minimum;
            self->lastDepthBoundsMax = maximum;
        }
        return hr;
    }, std::bit_cast<UINT32>(minimum), std::bit_cast<UINT32>(maximum));
}



// The caller at 0x3281A passes a scalar and ignores the return register.
// Report the recording failure through Close and queue validation.
void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsState258X(ScarlettCommandList* self, UINT value)
{
    if (value <= 1) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<uint64_t> s_state258NoopTrace{0};
            if (pc_compat::ShouldSampleHotTrace(s_state258NoopTrace, FAILED(self->recordingStatus))) {
                pc_compat::Trace("[pc_compat] Scarlett graphics state 0x258 diagnostic-noop list=%p pso=%p value=%u status=0x%08lX",
                                 self, self->graphicsPipelineIdentity, value, static_cast<DWORD>(self->recordingStatus));
            }
        }
        return;
    }
    const HRESULT hr = E_INVALIDARG;
    if (SUCCEEDED(self->recordingStatus)) {
        self->RecordFailure("SetGraphicsState258X", 0x258, _ReturnAddress(), hr, value);
    }
    if (Enabled(L"PC_COMPAT_D3D12_DIAG_SLOT_258")) {
        pc_compat::Trace("[pc_compat] Scarlett graphics state 0x258 list=%p pso=%p value=%u -> 0x%08lX",
                         self, self->graphicsPipelineIdentity, value, static_cast<DWORD>(self->recordingStatus));
    }
}

// EXE+0x329E3 passes four packed 16-bit coverage masks in RDX.
void STDMETHODCALLTYPE ScarlettCommandList::SetSampleCoverageMaskX(ScarlettCommandList* self, UINT64 mask)
{
    const char* action = "skipped";
    self->RecordGraphicsState("SetSampleCoverageMaskX", 0x470, _ReturnAddress(), [&](ID3D12GraphicsCommandList&) -> HRESULT {
        // A full mask does not restrict the sample mask baked into the desktop PSO.
        if (mask == UINT64_MAX) {
            action = "full-coverage";
            return S_OK;
        }
        // Desktop D3D12 has a PSO-wide mask. Xbox can specify a separate
        // mask for each pixel of a quad. Preserve the PSO's coverage until
        // translated shaders can express the non-uniform mask.
        action = "quad-mask-unapplied";
        return S_FALSE;
    }, mask);
    if (pc_compat::TraceEnabled()) {
        static std::atomic<uint64_t> s_state470Trace{0};
        if (pc_compat::ShouldSampleHotTrace(s_state470Trace, FAILED(self->recordingStatus))) {
            pc_compat::Trace("[pc_compat] Scarlett graphics state 0x470 %s list=%p pso=%p mask=0x%016llX status=0x%08lX",
                             action, self, self->graphicsPipelineIdentity, static_cast<unsigned long long>(mask),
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
                if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width >= 1280u && d.Height >= 720u) {
                    self->activePassShared->RecordHdrSceneTarget(rt0, rtFmt);
                }
            } else if (rtFmt == DXGI_FORMAT_R10G10B10A2_UNORM || rtFmt == DXGI_FORMAT_R10G10B10A2_TYPELESS) {
                const D3D12_RESOURCE_DESC d = rt0->GetDesc();
                if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width >= 1280u && d.Height >= 720u) {
                    self->activePassShared->RecordLdrTonemapTarget(rt0, rtFmt);
                }
            }
        }
    }
}

__declspec(noinline) void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsRootSrvX(ScarlettCommandList* self,
                                                                                     UINT parameter, UINT64 titleVA)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsRootSrvX", 0x160, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, parameter, titleVA);
        return;
    }
    if (parameter < self->lastRootSrv160VaByParam.size()) {
        self->lastRootSrv160VaByParam[parameter] = titleVA;
        const UINT8 paramBit = static_cast<UINT8>(1u << parameter);
        if (titleVA >= 0x10000ull) {
            self->lastRootSrv160Mask = static_cast<UINT8>(self->lastRootSrv160Mask | paramBit);
        } else {
            self->lastRootSrv160Mask = static_cast<UINT8>(self->lastRootSrv160Mask & static_cast<UINT8>(~paramBit));
        }
        self->lastRootSrv160LastParam = static_cast<UINT8>(parameter);
    }
    if (parameter == 3u || parameter == 2u) {
        self->lastRootSrv160Va = titleVA;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> srvMockCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(srvMockCount, sample)) {
            pc_compat::Trace("[pc_compat] Scarlett graphics mock slot=0x160 list=%p pso=%p p=%u titleVA=0x%llX -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, parameter,
                             static_cast<unsigned long long>(titleVA), static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsRootDescriptorTableX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsRootDescriptorTableX", 0x120, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, baseDescriptor);
        return;
    }
    if (rootParameterIndex < self->lastRootTableArg.size()) {
        self->lastRootTableArg[rootParameterIndex] = baseDescriptor;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> mock120Count{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(mock120Count, sample)) {
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
            pc_compat::Trace("[pc_compat] Scarlett graphics mock slot=0x120 list=%p pso=%p rva=0x%llX "
                             "argc=2 args=%016llX,%016llX -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, static_cast<unsigned long long>(rva),
                             static_cast<unsigned long long>(rootParameterIndex),
                             static_cast<unsigned long long>(baseDescriptor),
                             static_cast<unsigned long long>(sample));
        }
    }
}

} // namespace pc_compat::d3d12_internal
