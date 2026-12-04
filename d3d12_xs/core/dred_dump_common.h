#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace pc_compat::d3d12_internal::dred_dump {

struct DredDumpOptions {
    uint32_t maxSelectedNodes = 16u;
    uint32_t maxFallbackNodes = 16u;
    uint32_t maxScanNodes = 16384u;
    UINT32 breadcrumbWindowHalf = 6u;
    uint32_t maxAllocNodes = 32u;
    bool emitPivotSummary = true;
    bool emitBreadcrumbContexts = true;
    bool includeAllocObjectPtr = true;
    bool reportTruncation = true;
};

inline const char* DeviceRemovedReasonName(HRESULT hr) noexcept
{
    switch (hr) {
    case S_OK: return "S_OK";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    default: return "OTHER";
    }
}

inline __declspec(noinline) void SafeFormatDebugName(
    const char* nameA, const wchar_t* nameW, char* out, size_t outCap) noexcept
{
    if (!out || outCap == 0u) {
        return;
    }
    out[0] = '\0';
    size_t written = 0u;
    __try {
        if (nameA && nameA[0] != '\0') {
            for (size_t i = 0u; i + 1u < outCap && nameA[i] != '\0'; ++i) {
                const unsigned char ch = static_cast<unsigned char>(nameA[i]);
                out[written++] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : '?';
            }
            out[written] = '\0';
        } else if (nameW && nameW[0] != L'\0') {
            for (size_t i = 0u; i + 1u < outCap && nameW[i] != L'\0'; ++i) {
                const wchar_t wc = nameW[i];
                out[written++] = (wc >= 0x20 && wc <= 0x7E) ? static_cast<char>(wc) : '?';
            }
            out[written] = '\0';
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        written = 0u;
        out[0] = '\0';
    }
    if (written == 0u) {
        std::snprintf(out, outCap, "<unnamed>");
    }
}

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
inline const char* AutoBreadcrumbOpName(D3D12_AUTO_BREADCRUMB_OP op) noexcept
{
    switch (op) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return "CopyTiles";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "ClearUnorderedAccessView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return "BeginSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return "EndSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME: return "DecodeFrame";
    case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES: return "ProcessFrames";
    case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT: return "AtomicCopyBufferUINT";
    case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT64: return "AtomicCopyBufferUINT64";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCEREGION: return "ResolveSubresourceRegion";
    case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE: return "WriteBufferImmediate";
    case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME1: return "DecodeFrame1";
    case D3D12_AUTO_BREADCRUMB_OP_SETPROTECTEDRESOURCESESSION: return "SetProtectedResourceSession";
    case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME2: return "DecodeFrame2";
    case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES1: return "ProcessFrames1";
    case D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE: return "BuildRaytracingAS";
    case D3D12_AUTO_BREADCRUMB_OP_EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO: return "EmitRaytracingASPostbuildInfo";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRAYTRACINGACCELERATIONSTRUCTURE: return "CopyRaytracingAS";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS: return "DispatchRays";
    case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND: return "InitializeMetaCommand";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND: return "ExecuteMetaCommand";
    case D3D12_AUTO_BREADCRUMB_OP_ESTIMATEMOTION: return "EstimateMotion";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEMOTIONVECTORHEAP: return "ResolveMotionVectorHeap";
    case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1: return "SetPipelineState1";
    case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEEXTENSIONCOMMAND: return "InitializeExtensionCommand";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEEXTENSIONCOMMAND: return "ExecuteExtensionCommand";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH: return "DispatchMesh";
    case D3D12_AUTO_BREADCRUMB_OP_ENCODEFRAME: return "EncodeFrame";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEENCODEROUTPUTMETADATA: return "ResolveEncoderOutputMetadata";
    case D3D12_AUTO_BREADCRUMB_OP_BARRIER: return "Barrier";
    case D3D12_AUTO_BREADCRUMB_OP_BEGIN_COMMAND_LIST: return "BeginCommandList";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHGRAPH: return "DispatchGraph";
    case D3D12_AUTO_BREADCRUMB_OP_SETPROGRAM: return "SetProgram";
    default: return "UnknownOp";
    }
}

inline const char* DredAllocationTypeName(D3D12_DRED_ALLOCATION_TYPE type) noexcept
{
    switch (type) {
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_QUEUE: return "CommandQueue";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_ALLOCATOR: return "CommandAllocator";
    case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_STATE: return "PipelineState";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_LIST: return "CommandList";
    case D3D12_DRED_ALLOCATION_TYPE_FENCE: return "Fence";
    case D3D12_DRED_ALLOCATION_TYPE_DESCRIPTOR_HEAP: return "DescriptorHeap";
    case D3D12_DRED_ALLOCATION_TYPE_HEAP: return "Heap";
    case D3D12_DRED_ALLOCATION_TYPE_QUERY_HEAP: return "QueryHeap";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_SIGNATURE: return "CommandSignature";
    case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_LIBRARY: return "PipelineLibrary";
    case D3D12_DRED_ALLOCATION_TYPE_VIDEO_DECODER: return "VideoDecoder";
    case D3D12_DRED_ALLOCATION_TYPE_VIDEO_PROCESSOR: return "VideoProcessor";
    case D3D12_DRED_ALLOCATION_TYPE_RESOURCE: return "Resource";
    case D3D12_DRED_ALLOCATION_TYPE_PASS: return "Pass";
    case D3D12_DRED_ALLOCATION_TYPE_CRYPTOSESSION: return "CryptoSession";
    case D3D12_DRED_ALLOCATION_TYPE_CRYPTOSESSIONPOLICY: return "CryptoSessionPolicy";
    case D3D12_DRED_ALLOCATION_TYPE_PROTECTEDRESOURCESESSION: return "ProtectedResourceSession";
    case D3D12_DRED_ALLOCATION_TYPE_VIDEO_DECODER_HEAP: return "VideoDecoderHeap";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_POOL: return "CommandPool";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_RECORDER: return "CommandRecorder";
    case D3D12_DRED_ALLOCATION_TYPE_STATE_OBJECT: return "StateObject";
    case D3D12_DRED_ALLOCATION_TYPE_METACOMMAND: return "MetaCommand";
    case D3D12_DRED_ALLOCATION_TYPE_SCHEDULINGGROUP: return "SchedulingGroup";
    case D3D12_DRED_ALLOCATION_TYPE_INVALID: return "Invalid";
    default: return "Unknown";
    }
}

#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
inline const char* DredDeviceStateName(D3D12_DRED_DEVICE_STATE state) noexcept
{
    switch (state) {
    case D3D12_DRED_DEVICE_STATE_UNKNOWN: return "Unknown";
    case D3D12_DRED_DEVICE_STATE_HUNG: return "Hung";
    case D3D12_DRED_DEVICE_STATE_FAULT: return "Fault";
    case D3D12_DRED_DEVICE_STATE_PAGEFAULT: return "PageFault";
    default: return "Other";
    }
}
#endif

template<class NodeT, class SinkT>
__declspec(noinline) void SafeDumpDredAllocNodeList(
    const char* label,
    const NodeT* head,
    SinkT* sink,
    const DredDumpOptions& opts) noexcept
{
    if (!sink || !label) {
        return;
    }
    const uint32_t maxNodes = opts.maxAllocNodes;
    uint32_t count = 0u;
    const NodeT* node = head;
    __try {
        while (node && count < maxNodes) {
            char objName[128]{};
            SafeFormatDebugName(node->ObjectNameA, node->ObjectNameW, objName, sizeof(objName));
            if constexpr (requires(const NodeT* n) { n->pObject; }) {
                if (opts.includeAllocObjectPtr) {
                    sink->AppendFmt(
                        "  %s[%u] type=%s(%u) name=\"%s\" obj=0x%p\r\n",
                        label,
                        count,
                        DredAllocationTypeName(node->AllocationType),
                        static_cast<unsigned>(node->AllocationType),
                        objName,
                        static_cast<const void*>(node->pObject));
                } else {
                    sink->AppendFmt(
                        "  %s[%u] type=%s(%u) name=\"%s\"\r\n",
                        label,
                        count,
                        DredAllocationTypeName(node->AllocationType),
                        static_cast<unsigned>(node->AllocationType),
                        objName);
                }
            } else {
                sink->AppendFmt(
                    "  %s[%u] type=%s(%u) name=\"%s\"\r\n",
                    label,
                    count,
                    DredAllocationTypeName(node->AllocationType),
                    static_cast<unsigned>(node->AllocationType),
                    objName);
            }
            node = node->pNext;
            ++count;
        }
        if (node != nullptr && opts.reportTruncation) {
            sink->AppendFmt("  %s truncated after %u nodes\r\n", label, maxNodes);
        } else if (count == 0u) {
            sink->AppendFmt("  %s count=0\r\n", label);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sink->AppendFmt("  %s exception after %u nodes\r\n", label, count);
    }
}

template<class BreadcrumbNodeT, class SinkT>
__declspec(noinline) void SafeDumpDredBreadcrumbsList(
    const BreadcrumbNodeT* head,
    SinkT* sink,
    const DredDumpOptions& opts) noexcept
{
    if (!sink) {
        return;
    }
    if (!head) {
        sink->AppendFmt("DRED_BREADCRUMB nodes=0\r\n");
        return;
    }
    constexpr uint32_t kHardMaxBreadcrumbNodes = 16u;
    const uint32_t maxSelected = (opts.maxSelectedNodes <= kHardMaxBreadcrumbNodes)
        ? opts.maxSelectedNodes
        : kHardMaxBreadcrumbNodes;
    const uint32_t maxFallback = (opts.maxFallbackNodes <= maxSelected)
        ? opts.maxFallbackNodes
        : maxSelected;
    const uint32_t maxScan = opts.maxScanNodes;
    const UINT32 windowHalf = opts.breadcrumbWindowHalf;
    const BreadcrumbNodeT* selected[kHardMaxBreadcrumbNodes]{};
    uint32_t selectedCount = 0u;
    uint32_t scanned = 0u;
    __try {
        const BreadcrumbNodeT* node = head;
        for (; node && scanned < maxScan; node = node->pNext, ++scanned) {
            const UINT32 done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
            if (done > 0u && done < node->BreadcrumbCount && selectedCount < maxSelected) {
                selected[selectedCount++] = node;
            }
        }
        if (selectedCount == 0u) {
            for (node = head; node && selectedCount < maxFallback; node = node->pNext) {
                selected[selectedCount++] = node;
            }
        }
        sink->AppendFmt("DRED_BREADCRUMB scanned=%u selected=%u\r\n", scanned, selectedCount);
        for (uint32_t nodeIndex = 0u; nodeIndex < selectedCount; ++nodeIndex) {
            node = selected[nodeIndex];
            char listName[128]{};
            char queueName[128]{};
            SafeFormatDebugName(
                node->pCommandListDebugNameA, node->pCommandListDebugNameW,
                listName, sizeof(listName));
            SafeFormatDebugName(
                node->pCommandQueueDebugNameA, node->pCommandQueueDebugNameW,
                queueName, sizeof(queueName));
            const UINT32 count = node->BreadcrumbCount;
            const bool hasLast = (node->pLastBreadcrumbValue != nullptr);
            const UINT32 lastVal = hasLast ? *node->pLastBreadcrumbValue : 0u;
            sink->AppendFmt(
                "DRED_BREADCRUMB node[%u] list=\"%s\" (0x%p) queue=\"%s\" (0x%p) count=%u lastVal=%u%s\r\n",
                nodeIndex,
                listName,
                static_cast<const void*>(node->pCommandList),
                queueName,
                static_cast<const void*>(node->pCommandQueue),
                static_cast<unsigned>(count),
                static_cast<unsigned>(lastVal),
                hasLast ? "" : " (null-ptr)");
            const UINT32 pivot = hasLast ? ((lastVal <= count) ? lastVal : count) : 0u;
            const UINT32 winStart = (pivot > windowHalf) ? (pivot - windowHalf) : 0u;
            const UINT32 winEnd = (count - pivot > windowHalf) ? (pivot + windowHalf) : count;
            if (node->pCommandHistory && count > 0u) {
                if (opts.emitPivotSummary && hasLast && pivot < count) {
                    const D3D12_AUTO_BREADCRUMB_OP pivotOp = node->pCommandHistory[pivot];
                    UINT32 dispatches = 0u;
                    UINT32 dispatchOrdinal = 0u;
                    UINT32 indirects = 0u;
                    UINT32 indirectOrdinal = 0u;
                    UINT32 meshDispatches = 0u;
                    UINT32 meshOrdinal = 0u;
                    UINT32 legacyBarriers = 0u;
                    UINT32 enhancedBarriers = 0u;
                    for (UINT32 i = 0u; i < count; ++i) {
                        const auto op = node->pCommandHistory[i];
                        if (op == D3D12_AUTO_BREADCRUMB_OP_DISPATCH) {
                            dispatches += 1u;
                            if (i == pivot) {
                                dispatchOrdinal = dispatches;
                            }
                        } else if (op == D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT) {
                            indirects += 1u;
                            if (i == pivot) {
                                indirectOrdinal = indirects;
                            }
                        } else if (op == D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH) {
                            meshDispatches += 1u;
                            if (i == pivot) {
                                meshOrdinal = meshDispatches;
                            }
                        } else if (op == D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER) {
                            legacyBarriers += 1u;
                        } else if (op == D3D12_AUTO_BREADCRUMB_OP_BARRIER) {
                            enhancedBarriers += 1u;
                        }
                    }
                    if (pivotOp == D3D12_AUTO_BREADCRUMB_OP_DISPATCH ||
                        pivotOp == D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT ||
                        pivotOp == D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH ||
                        enhancedBarriers != 0u) {
                        sink->AppendFmt(
                            "  summary pivot=%s(%u) dispatch=%u/%u indirect=%u/%u mesh=%u/%u barriers(leg=%u enh=%u)\r\n",
                            AutoBreadcrumbOpName(pivotOp),
                            static_cast<unsigned>(pivotOp),
                            dispatchOrdinal, dispatches,
                            indirectOrdinal, indirects,
                            meshOrdinal, meshDispatches,
                            legacyBarriers, enhancedBarriers);
                    }
                }
                for (UINT32 i = winStart; i < winEnd; ++i) {
                    const D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[i];
                    const char* stateTag = !hasLast ? "OP"
                        : ((i < pivot) ? "DONE" : ((i == pivot) ? "NEXT" : "PEND"));
                    sink->AppendFmt(
                        "  op[%u] %s %s(%u)\r\n",
                        static_cast<unsigned>(i),
                        stateTag,
                        AutoBreadcrumbOpName(op),
                        static_cast<unsigned>(op));
                }
            }
            if (opts.emitBreadcrumbContexts) {
                if constexpr (requires(const BreadcrumbNodeT* n) { n->BreadcrumbContextsCount; n->pBreadcrumbContexts; }) {
                    if (node->pBreadcrumbContexts && node->BreadcrumbContextsCount > 0u) {
                        constexpr UINT32 kMaxContexts = 16u;
                        UINT32 emitted = 0u;
                        for (UINT32 c = 0u; c < node->BreadcrumbContextsCount && emitted < kMaxContexts; ++c) {
                            const D3D12_DRED_BREADCRUMB_CONTEXT& ctx = node->pBreadcrumbContexts[c];
                            if (ctx.BreadcrumbIndex >= winStart && ctx.BreadcrumbIndex <= winEnd) {
                                char ctxStr[128]{};
                                SafeFormatDebugName(nullptr, ctx.pContextString, ctxStr, sizeof(ctxStr));
                                sink->AppendFmt(
                                    "  ctx op[%u] \"%s\"\r\n",
                                    static_cast<unsigned>(ctx.BreadcrumbIndex),
                                    ctxStr);
                                ++emitted;
                            }
                        }
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sink->AppendFmt("DRED_BREADCRUMB exception_during_walk\r\n");
    }
}

template<class SinkT>
__declspec(noinline) void SafeDumpDredData(
    ID3D12Device* dev,
    SinkT* sink,
    const DredDumpOptions& opts = {}) noexcept
{
    if (!dev || !sink) {
        return;
    }
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
    ID3D12DeviceRemovedExtendedData1* dred1 = nullptr;
#endif
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
    ID3D12DeviceRemovedExtendedData2* dred2 = nullptr;
#endif
    __try {
        HRESULT qiHr = E_NOINTERFACE;
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        qiHr = dev->QueryInterface(
            __uuidof(ID3D12DeviceRemovedExtendedData2),
            reinterpret_cast<void**>(&dred2));
        if (SUCCEEDED(qiHr) && dred2) {
            dred1 = dred2;
            dred = dred2;
        }
#endif
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (!dred) {
            qiHr = dev->QueryInterface(
                __uuidof(ID3D12DeviceRemovedExtendedData1),
                reinterpret_cast<void**>(&dred1));
            if (SUCCEEDED(qiHr) && dred1) {
                dred = dred1;
            }
        }
#endif
        if (!dred) {
            qiHr = dev->QueryInterface(
                __uuidof(ID3D12DeviceRemovedExtendedData),
                reinterpret_cast<void**>(&dred));
        }
        if (FAILED(qiHr) || !dred) {
            sink->AppendFmt("DRED unavailable qiHr=0x%08lX\r\n", static_cast<DWORD>(qiHr));
            return;
        }

#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        if (dred2) {
            const D3D12_DRED_DEVICE_STATE devState = dred2->GetDeviceState();
            sink->AppendFmt(
                "DRED_DEVICE_STATE state=%s(%u)\r\n",
                DredDeviceStateName(devState),
                static_cast<unsigned>(devState));
        }
#endif

        bool abDumped = false;
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (dred1) {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 abOut1{};
            const HRESULT ab1Hr = dred1->GetAutoBreadcrumbsOutput1(&abOut1);
            if (SUCCEEDED(ab1Hr)) {
                SafeDumpDredBreadcrumbsList(abOut1.pHeadAutoBreadcrumbNode, sink, opts);
                abDumped = true;
            }
        }
#endif
        if (!abDumped) {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT abOut{};
            const HRESULT abHr = dred->GetAutoBreadcrumbsOutput(&abOut);
            if (FAILED(abHr)) {
                sink->AppendFmt("DRED_BREADCRUMB unavailable hr=0x%08lX\r\n", static_cast<DWORD>(abHr));
            } else {
                SafeDumpDredBreadcrumbsList(abOut.pHeadAutoBreadcrumbNode, sink, opts);
            }
        }

        bool pfDumped = false;
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        if (dred2) {
            D3D12_DRED_PAGE_FAULT_OUTPUT2 pfOut2{};
            const HRESULT pf2Hr = dred2->GetPageFaultAllocationOutput2(&pfOut2);
            if (SUCCEEDED(pf2Hr)) {
                sink->AppendFmt(
                    "DRED_PAGE_FAULT va=0x%016llX flags=0x%X api=v2\r\n",
                    static_cast<unsigned long long>(pfOut2.PageFaultVA),
                    static_cast<unsigned>(pfOut2.PageFaultFlags));
                SafeDumpDredAllocNodeList("existing", pfOut2.pHeadExistingAllocationNode, sink, opts);
                SafeDumpDredAllocNodeList("recentFreed", pfOut2.pHeadRecentFreedAllocationNode, sink, opts);
                pfDumped = true;
            }
        }
#endif
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (!pfDumped && dred1) {
            D3D12_DRED_PAGE_FAULT_OUTPUT1 pfOut1{};
            const HRESULT pf1Hr = dred1->GetPageFaultAllocationOutput1(&pfOut1);
            if (SUCCEEDED(pf1Hr)) {
                sink->AppendFmt(
                    "DRED_PAGE_FAULT va=0x%016llX api=v1\r\n",
                    static_cast<unsigned long long>(pfOut1.PageFaultVA));
                SafeDumpDredAllocNodeList("existing", pfOut1.pHeadExistingAllocationNode, sink, opts);
                SafeDumpDredAllocNodeList("recentFreed", pfOut1.pHeadRecentFreedAllocationNode, sink, opts);
                pfDumped = true;
            }
        }
#endif
        if (!pfDumped) {
            D3D12_DRED_PAGE_FAULT_OUTPUT pfOut{};
            const HRESULT pfHr = dred->GetPageFaultAllocationOutput(&pfOut);
            if (FAILED(pfHr)) {
                sink->AppendFmt("DRED_PAGE_FAULT unavailable hr=0x%08lX\r\n", static_cast<DWORD>(pfHr));
            } else {
                sink->AppendFmt(
                    "DRED_PAGE_FAULT va=0x%016llX api=v0\r\n",
                    static_cast<unsigned long long>(pfOut.PageFaultVA));
                SafeDumpDredAllocNodeList("existing", pfOut.pHeadExistingAllocationNode, sink, opts);
                SafeDumpDredAllocNodeList("recentFreed", pfOut.pHeadRecentFreedAllocationNode, sink, opts);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sink->AppendFmt("DRED exception caught while reading DRED buffers\r\n");
    }
    if (dred) {
        __try {
            dred->Release();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}
#endif

} // namespace pc_compat::d3d12_internal::dred_dump
