#include "binding/binding_internal.h"
#include "binding/root_buffer_range.h"

namespace pc_compat::d3d12_internal {

using namespace binding_detail;

void STDMETHODCALLTYPE ScarlettCommandList::SetIndexBufferX(ScarlettCommandList* self, const D3D12_INDEX_BUFFER_VIEW* titleView)
{
    if (FAILED(self->recordingStatus)) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> skippedCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(skippedCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett graphics index 0x178 list=%p view=%p skipped -> 0x%08lX (sample=%llu)",
                                 self, titleView, static_cast<DWORD>(self->recordingStatus),
                                 static_cast<unsigned long long>(sample));
            }
        }
        return;
    }

    D3D12_INDEX_BUFFER_VIEW view{};
    HRESULT hr = DXGI_ERROR_INVALID_CALL;
    if (!self->closed) {
        if (!self->desktop || self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            hr = E_INVALIDARG;
        } else {
            hr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        }
        if (SUCCEEDED(hr)) {
            if (titleView && !pc_compat::detail::SehCopyCurrentProcessMemory(&view, titleView, sizeof(view))) {
                hr = E_INVALIDARG;
            } else {
                if (!titleView) {
                    self->vertexBufferStaging.ClearPendingIndexBuffer(/*markDirty=*/true);
                } else {
                    UINT indexSize = 0u;
                    switch (view.Format) {
                    case DXGI_FORMAT_R16_UINT: indexSize = 2u; break;
                    case DXGI_FORMAT_R32_UINT: indexSize = 4u; break;
                    default: hr = E_INVALIDARG; break;
                    }
                    if (SUCCEEDED(hr)) {
                        constexpr auto maxAddress = (std::numeric_limits<D3D12_GPU_VIRTUAL_ADDRESS>::max)();
                        if (!view.BufferLocation || !view.SizeInBytes ||
                            (view.BufferLocation % indexSize) != 0u ||
                            (view.SizeInBytes % indexSize) != 0u ||
                            view.SizeInBytes > maxAddress - view.BufferLocation) {
                            hr = E_INVALIDARG;
                        } else {
                            uint64_t umaCpuVa = 0ull;
                            const bool readableUma = pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(
                                view.BufferLocation, view.SizeInBytes, &umaCpuVa);
                            bool resolved = readableUma;
                            if (!resolved && self->resourceRegistry) {
                                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata buffer{};
                                if (self->resourceRegistry->TryPeekAnyMetadata(
                                        view.BufferLocation, buffer, D3D12_RESOURCE_DIMENSION_BUFFER) &&
                                    buffer.hasNative && buffer.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                                    // GPU-only views may start inside a registered buffer. The draw
                                    // path still resolves the native resource and retains it there.
                                    const UINT64 remaining = binding_common::RootBufferRemaining(
                                        buffer.desc, buffer.offset, buffer.backingBytes, buffer.nativeBaseOffset);
                                    resolved = view.SizeInBytes <= remaining &&
                                        (buffer.nativeBaseOffset + buffer.offset) % indexSize == 0ull;
                                }
                                if (!resolved && buffer.exactBase && !buffer.isProjectedBuffer) {
                                    // Preserve the exact-base case when a shorter registration
                                    // hides an older full view. Draw staging clamps the newer view.
                                    ComPtr<ID3D12Resource> exactBuffer;
                                    resolved = SUCCEEDED(self->resourceRegistry->ResolveBuffer(
                                        view.BufferLocation, view.SizeInBytes, exactBuffer));
                                }
                            }
                            if (!resolved) {
                                hr = E_NOINTERFACE;
                            } else {
                                self->vertexBufferStaging.SetPendingIndexBuffer(view);
                            }
                        }
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        self->RecordFailure("SetIndexBufferX", 0x178, _ReturnAddress(), hr, TraceArgValue(titleView),
                            view.BufferLocation, view.SizeInBytes);
        pc_compat::Trace("[pc_compat] Scarlett graphics index 0x178 list=%p view=%p address=0x%llX bytes=%u format=%u -> 0x%08lX",
                         self, titleView, static_cast<unsigned long long>(view.BufferLocation), view.SizeInBytes,
                         static_cast<UINT>(view.Format), static_cast<DWORD>(hr));
    } else {
        if (titleView) {
            self->lastStagedIbVa = view.BufferLocation;
            self->lastStagedIbBytes = view.SizeInBytes;
            // Preserve Format/SizeInBytes immediately while leaving BufferLocation == 0
            // until StageTranslatedIndexBuffer() materializes the native view at draw time.
            self->lastNativeIbView = {};
            self->lastNativeIbView.SizeInBytes = view.SizeInBytes;
            self->lastNativeIbView.Format = view.Format;
        } else {
            self->lastStagedIbVa = 0;
            self->lastStagedIbBytes = 0;
            self->lastNativeIbView = {};
        }
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> okCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(okCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett graphics index 0x178 list=%p view=%p address=0x%llX bytes=%u format=%u -> 0x%08lX (sample=%llu)",
                                 self, titleView, static_cast<unsigned long long>(view.BufferLocation), view.SizeInBytes,
                                 static_cast<UINT>(view.Format), static_cast<DWORD>(hr),
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetVertexBuffersX(ScarlettCommandList* self, UINT first, UINT count,
                                                              const D3D12_VERTEX_BUFFER_VIEW* views)
{
    const bool validRange = first < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT &&
        count <= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - first;
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            first, count, TraceArgValue(views));
        return;
    }
    if (!validRange) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), E_INVALIDARG,
                            first, count, TraceArgValue(views));
        return;
    }
    if (!self->desktop || self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), E_INVALIDARG,
                            first, count, TraceArgValue(views));
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), streamHr,
                            first, count, TraceArgValue(views));
        return;
    }
    if (count == 0u || !views) {
        if (count > 0u) {
            self->vertexBufferStaging.ClearPendingVertexBuffers(first, count);
            if (first == 0u) {
                self->lastStagedVbVa = 0;
                self->lastStagedVbBytes = 0;
                self->lastStagedVbStride = 0;
            }
        }
        return;
    }
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> titleSnapshot{};
    const SIZE_T expectedBytes = static_cast<SIZE_T>(count) * sizeof(D3D12_VERTEX_BUFFER_VIEW);
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(titleSnapshot.data(), views, expectedBytes)) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), E_INVALIDARG,
                            first, count, TraceArgValue(views));
        return;
    }
    self->vertexBufferStaging.SetPendingVertexBuffers(first, count, titleSnapshot.data());
    const D3D12_VERTEX_BUFFER_VIEW& firstView = titleSnapshot[0];
    if (first == 0u) {
        self->lastStagedVbVa = firstView.BufferLocation;
        self->lastStagedVbBytes = firstView.SizeInBytes;
        self->lastStagedVbStride = firstView.StrideInBytes;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> vbTraceCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(vbTraceCount, sample)) {
            pc_compat::Trace("[pc_compat] Scarlett graphics vertex 0x180 list=%p pso=%p first=%u count=%u "
                             "va=0x%llX bytes=%u stride=%u -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, first, count,
                             static_cast<unsigned long long>(firstView.BufferLocation),
                             firstView.SizeInBytes, firstView.StrideInBytes,
                             static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetPrimitiveTopologyX(ScarlettCommandList* self, UINT topology)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    // Scarlett D3D topology values include RECTLIST and two QUADLIST encodings.
    constexpr UINT firstPatch = D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
    constexpr UINT lastPatch = D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST;
    constexpr UINT kScarlettTriangleFanTopology = 6u;
    constexpr UINT kScarlettRectListTopology = 17u;
    constexpr UINT kScarlettLineLoopTopology = 18u;
    constexpr UINT kScarlettQuadListTopology19 = 19u;
    constexpr UINT kScarlettQuadStripTopology = 20u;
    constexpr UINT kScarlettQuadListTopology32 = 32u;
    const bool desktopSupported = (topology >= D3D_PRIMITIVE_TOPOLOGY_POINTLIST &&
                                   topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) ||
                                  (topology >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ &&
                                   topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ) ||
                                  (topology >= firstPatch && topology <= lastPatch);
    const bool isEmulatedConsoleTopology = (topology == kScarlettTriangleFanTopology ||
                                            topology == kScarlettLineLoopTopology ||
                                            topology == kScarlettQuadStripTopology);
    const bool isConsolePoly = (topology == kScarlettRectListTopology ||
                                topology == kScarlettQuadListTopology19 ||
                                topology == kScarlettQuadListTopology32);
    const bool emulatedConsolePoly = isEmulatedConsoleTopology || isConsolePoly;
    if ((!desktopSupported && !emulatedConsolePoly) || self->closed ||
        self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        self->RecordFailure("SetPrimitiveTopologyX", 0xA0, _ReturnAddress(), E_INVALIDARG,
                            topology, self->closed ? 1u : 0u, 1u);
        return;
    }
    self->topology = static_cast<D3D_PRIMITIVE_TOPOLOGY>(topology);
    if (emulatedConsolePoly) {
        // Keep desktop D3D12 Debug Layer valid while preserving the exact
        // Xbox enum in self->topology so console topology expansion stays exact.
        const D3D_PRIMITIVE_TOPOLOGY desktopFallbackTopology =
            (topology == kScarlettLineLoopTopology)
                ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP
                : ((topology == kScarlettQuadStripTopology)
                       ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                       : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        self->desktop->IASetPrimitiveTopology(desktopFallbackTopology);
        static std::atomic<UINT> consolePolyTraceCount{0};
        const UINT sample = consolePolyTraceCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (sample <= 4u) {
            pc_compat::Trace("[pc_compat] Scarlett topology 0xA0 emulated CONSOLE_POLY(%u)->%u list=%p "
                             "pso=%p (sample %u/4)",
                             topology, static_cast<UINT>(desktopFallbackTopology),
                             self, self->graphicsPipelineIdentity, sample);
        }
        return;
    }
    self->desktop->IASetPrimitiveTopology(self->topology);
}

} // namespace pc_compat::d3d12_internal
