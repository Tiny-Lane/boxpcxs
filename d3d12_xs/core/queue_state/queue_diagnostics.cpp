#include "queue_state_internal.h"

#include <cstdarg>

namespace pc_compat::d3d12_internal {

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept;
void GetTranslatedGraphicsTelemetrySnapshot(
    UINT64& execIndexed, UINT64& execInstanced, UINT64& execMesh, UINT64& skipped, UINT64& noOverlay) noexcept;
void GetClearUavTelemetrySnapshot(
    UINT64& outUint, UINT64& outFloat, UINT64& outFloatRaw, UINT64& outSkipped) noexcept;

} // namespace pc_compat::d3d12_internal

namespace pc_compat::d3d12_internal::queue_state_detail {
namespace {

HANDLE OpenDeviceFailFile() noexcept
{
    wchar_t telPath[1024]{};
    const DWORD tlen = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 24u));
    if (tlen == 0u || tlen >= std::size(telPath) - 24u) {
        return INVALID_HANDLE_VALUE;
    }
    wchar_t failPath[1056]{};
    std::swprintf(failPath, std::size(failPath), L"%ls.device_fail.txt", telPath);
    return CreateFileW(
        failPath,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr);
}

void AppendToDeviceFailFile(const char* data, size_t len) noexcept
{
    if (!data || len == 0u) {
        return;
    }
    HANDLE fh = OpenDeviceFailFile();
    if (fh != INVALID_HANDLE_VALUE) {
        DWORD written = 0u;
        WriteFile(fh, data, static_cast<DWORD>(len), &written, nullptr);
        CloseHandle(fh);
    }
}

const char* RecentOpKindName(UINT8 kind) noexcept
{
    switch (kind) {
    case 1u: return "CS_DISP";
    case 2u: return "CS_IND";
    case 3u: return "GFX_DRAW";
    case 4u: return "GFX_IND";
    case 5u: return "GFX_MESH";
    case 6u: return "CLR_UAV";
    default: return "OP";
    }
}

const char* TrapDeviceRemovedReasonName(HRESULT hr) noexcept
{
    switch (hr) {
    case S_OK: return "S_OK";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
    default: return "HRESULT_OTHER";
    }
}

const char* TrapBreadcrumbOpName(D3D12_AUTO_BREADCRUMB_OP op) noexcept
{
    switch (static_cast<UINT>(op)) {
    case 0u: return "SetMarker";
    case 1u: return "BeginEvent";
    case 2u: return "EndEvent";
    case 3u: return "DrawInstanced";
    case 4u: return "DrawIndexedInstanced";
    case 5u: return "ExecuteIndirect";
    case 6u: return "Dispatch";
    case 7u: return "CopyBufferRegion";
    case 8u: return "CopyTextureRegion";
    case 9u: return "CopyResource";
    case 10u: return "CopyTiles";
    case 11u: return "ResolveSubresource";
    case 12u: return "ClearRenderTargetView";
    case 13u: return "ClearUnorderedAccessView";
    case 14u: return "ClearDepthStencilView";
    case 15u: return "ResourceBarrier";
    case 16u: return "ExecuteBundle";
    case 17u: return "Present";
    case 18u: return "ResolveQueryData";
    case 19u: return "BeginSubmission";
    case 20u: return "EndSubmission";
    case 26u: return "WriteBufferImmediate";
    case 31u: return "BuildRaytracingAS";
    case 32u: return "EmitRaytracingASPostbuildInfo";
    case 33u: return "CopyRaytracingAS";
    case 34u: return "DispatchRays";
    case 42u: return "DispatchMesh";
    case 45u: return "Barrier";
    case 46u: return "BeginCommandList";
    case 47u: return "DispatchGraph";
    default: return "Op";
    }
}

struct TrapTextBuffer {
    char* data = nullptr;
    size_t cap = 0u;
    size_t pos = 0u;

    void AppendFmt(const char* fmt, ...) noexcept
    {
        if (!data || cap == 0u || pos >= cap - 1u) {
            return;
        }
        va_list args;
        va_start(args, fmt);
        const int n = std::vsnprintf(data + pos, cap - pos, fmt, args);
        va_end(args);
        if (n > 0) {
            const size_t avail = (cap - 1u) - pos;
            pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
        }
    }
};

__declspec(noinline) void SafeFormatTrapDebugName(
    const char* nameA, const wchar_t* nameW, char* out, size_t outCap) noexcept
{
    if (!out || outCap == 0u) {
        return;
    }
    out[0] = '\0';
    __try {
        if (nameA && nameA[0] != '\0') {
            size_t i = 0u;
            for (; i + 1u < outCap && nameA[i] != '\0'; ++i) {
                const unsigned char ch = static_cast<unsigned char>(nameA[i]);
                out[i] = (ch >= 0x20u && ch < 0x7Fu) ? static_cast<char>(ch) : '?';
            }
            out[i] = '\0';
            return;
        }
        if (nameW && nameW[0] != L'\0') {
            size_t i = 0u;
            for (; i + 1u < outCap && nameW[i] != L'\0'; ++i) {
                const wchar_t ch = nameW[i];
                out[i] = (ch >= 0x20 && ch < 0x7F) ? static_cast<char>(ch) : '?';
            }
            out[i] = '\0';
            return;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = '\0';
    }
    std::snprintf(out, outCap, "<unnamed>");
}

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
template <class BreadcrumbNodeT>
__declspec(noinline) void SafeAppendTrapDredBreadcrumbs(
    const BreadcrumbNodeT* head, TrapTextBuffer* out) noexcept
{
    if (!out) {
        return;
    }
    if (!head) {
        out->AppendFmt("DRED_BREADCRUMBS nodes=0\r\n");
        return;
    }
    constexpr uint32_t kMaxSelected = 8u;
    constexpr uint32_t kMaxScan = 16384u;
    constexpr UINT32 kWindowHalf = 8u;
    const BreadcrumbNodeT* selected[kMaxSelected]{};
    uint32_t selectedCount = 0u;
    uint32_t scanned = 0u;
    __try {
        for (const BreadcrumbNodeT* node = head; node && scanned < kMaxScan; node = node->pNext, ++scanned) {
            const UINT32 done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
            if (done > 0u && done < node->BreadcrumbCount && selectedCount < kMaxSelected) {
                selected[selectedCount++] = node;
            }
        }
        if (selectedCount == 0u) {
            for (const BreadcrumbNodeT* node = head; node && selectedCount < 4u; node = node->pNext) {
                selected[selectedCount++] = node;
            }
        }
        out->AppendFmt("DRED_BREADCRUMBS scanned=%u selected=%u\r\n", scanned, selectedCount);
        for (uint32_t idx = 0u; idx < selectedCount; ++idx) {
            const BreadcrumbNodeT* node = selected[idx];
            char listName[128]{};
            char queueName[128]{};
            SafeFormatTrapDebugName(node->pCommandListDebugNameA, node->pCommandListDebugNameW, listName, sizeof(listName));
            SafeFormatTrapDebugName(node->pCommandQueueDebugNameA, node->pCommandQueueDebugNameW, queueName, sizeof(queueName));
            const UINT32 cnt = node->BreadcrumbCount;
            const bool hasLast = (node->pLastBreadcrumbValue != nullptr);
            const UINT32 lastVal = hasLast ? *node->pLastBreadcrumbValue : 0u;
            out->AppendFmt("  node[%u] list=\"%s\" (%p) queue=\"%s\" (%p) count=%u lastVal=%u\r\n",
                           idx, listName, static_cast<const void*>(node->pCommandList),
                           queueName, static_cast<const void*>(node->pCommandQueue),
                           static_cast<unsigned>(cnt), static_cast<unsigned>(lastVal));
            const UINT32 pivot = hasLast ? ((lastVal <= cnt) ? lastVal : cnt) : 0u;
            const UINT32 winStart = (pivot > kWindowHalf) ? (pivot - kWindowHalf) : 0u;
            const UINT32 winEnd = (cnt - pivot > kWindowHalf) ? (pivot + kWindowHalf) : cnt;
            if (node->pCommandHistory && cnt > 0u) {
                for (UINT32 i = winStart; i < winEnd; ++i) {
                    const D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[i];
                    const char* tag = !hasLast ? "OP" : ((i < pivot) ? "DONE" : ((i == pivot) ? "NEXT" : "PEND"));
                    out->AppendFmt("    op[%u] %s %s(%u)\r\n",
                                   static_cast<unsigned>(i), tag,
                                   TrapBreadcrumbOpName(op), static_cast<unsigned>(op));
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->AppendFmt("DRED_BREADCRUMBS exception_during_walk\r\n");
    }
}

template <class AllocNodeT>
__declspec(noinline) void SafeAppendTrapDredAllocList(
    const char* label, const AllocNodeT* head, TrapTextBuffer* out) noexcept
{
    if (!out) {
        return;
    }
    uint32_t count = 0u;
    __try {
        for (const AllocNodeT* n = head; n && count < 16u; n = n->pNext, ++count) {
            char objName[128]{};
            SafeFormatTrapDebugName(n->ObjectNameA, n->ObjectNameW, objName, sizeof(objName));
            out->AppendFmt("  %s[%u] type=%u name=\"%s\"\r\n",
                           label, count, static_cast<unsigned>(n->AllocationType), objName);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->AppendFmt("  %s exception_during_walk\r\n", label);
    }
    if (count == 0u) {
        out->AppendFmt("  %s count=0\r\n", label);
    }
}

__declspec(noinline) void SafeAppendTrapDredSummary(ID3D12Device* dev, TrapTextBuffer* out) noexcept
{
    if (!dev || !out) {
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
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData2),
                                          reinterpret_cast<void**>(&dred2))) && dred2) {
            dred1 = dred2;
            dred = dred2;
            out->AppendFmt("DRED_DEVICE_STATE state=%u\r\n",
                           static_cast<unsigned>(dred2->GetDeviceState()));
        }
#endif
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (!dred && SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData1),
                                                   reinterpret_cast<void**>(&dred1))) && dred1) {
            dred = dred1;
        }
#endif
        if (!dred) {
            static_cast<void>(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData),
                                                  reinterpret_cast<void**>(&dred)));
        }
        if (!dred) {
            out->AppendFmt("DRED unavailable\r\n");
            return;
        }
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (dred1) {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 ab1{};
            if (SUCCEEDED(dred1->GetAutoBreadcrumbsOutput1(&ab1))) {
                SafeAppendTrapDredBreadcrumbs(ab1.pHeadAutoBreadcrumbNode, out);
            } else {
                out->AppendFmt("DRED_BREADCRUMBS query_failed\r\n");
            }
        } else
#endif
        {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT ab0{};
            if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&ab0))) {
                SafeAppendTrapDredBreadcrumbs(ab0.pHeadAutoBreadcrumbNode, out);
            } else {
                out->AppendFmt("DRED_BREADCRUMBS query_failed\r\n");
            }
        }
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        if (dred2) {
            D3D12_DRED_PAGE_FAULT_OUTPUT2 pf2{};
            if (SUCCEEDED(dred2->GetPageFaultAllocationOutput2(&pf2))) {
                out->AppendFmt("DRED_PAGE_FAULT va=0x%016llX flags=0x%X api=v2\r\n",
                               static_cast<unsigned long long>(pf2.PageFaultVA),
                               static_cast<unsigned>(pf2.PageFaultFlags));
                SafeAppendTrapDredAllocList("existing", pf2.pHeadExistingAllocationNode, out);
                SafeAppendTrapDredAllocList("recentFreed", pf2.pHeadRecentFreedAllocationNode, out);
            }
        } else
#endif
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (dred1) {
            D3D12_DRED_PAGE_FAULT_OUTPUT1 pf1{};
            if (SUCCEEDED(dred1->GetPageFaultAllocationOutput1(&pf1))) {
                out->AppendFmt("DRED_PAGE_FAULT va=0x%016llX api=v1\r\n",
                               static_cast<unsigned long long>(pf1.PageFaultVA));
                SafeAppendTrapDredAllocList("existing", pf1.pHeadExistingAllocationNode, out);
                SafeAppendTrapDredAllocList("recentFreed", pf1.pHeadRecentFreedAllocationNode, out);
            }
        } else
#endif
        {
            D3D12_DRED_PAGE_FAULT_OUTPUT pf0{};
            if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf0))) {
                out->AppendFmt("DRED_PAGE_FAULT va=0x%016llX api=v0\r\n",
                               static_cast<unsigned long long>(pf0.PageFaultVA));
                SafeAppendTrapDredAllocList("existing", pf0.pHeadExistingAllocationNode, out);
                SafeAppendTrapDredAllocList("recentFreed", pf0.pHeadRecentFreedAllocationNode, out);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->AppendFmt("DRED exception_during_query\r\n");
    }
    if (dred) {
        dred->Release();
    }
}
#endif

void WriteDeviceRemovedTrapFile(const char* data, size_t len) noexcept
{
    if (!data || len == 0u) {
        return;
    }
    wchar_t telPath[1024]{};
    const DWORD tlen = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 32u));
    if (tlen == 0u || tlen >= std::size(telPath) - 32u) {
        return;
    }
    wchar_t trapPath[1088]{};
    const wchar_t* lastSlash = nullptr;
    for (DWORD i = 0u; i < tlen; ++i) {
        if (telPath[i] == L'\\' || telPath[i] == L'/') {
            lastSlash = &telPath[i];
        }
    }
    if (lastSlash) {
        const size_t dirLen = static_cast<size_t>(lastSlash - telPath) + 1u;
        if (dirLen + 24u >= std::size(trapPath)) {
            return;
        }
        std::memcpy(trapPath, telPath, dirLen * sizeof(wchar_t));
        std::swprintf(trapPath + dirLen, std::size(trapPath) - dirLen, L"device_removed_trap.txt");
    } else {
        std::swprintf(trapPath, std::size(trapPath), L"device_removed_trap.txt");
    }
    HANDLE fh = CreateFileW(
        trapPath,
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr);
    if (fh != INVALID_HANDLE_VALUE) {
        DWORD written = 0u;
        WriteFile(fh, data, static_cast<DWORD>(len), &written, nullptr);
        CloseHandle(fh);
    }
}

const char* CommandListTypeTag(UINT listType) noexcept
{
    switch (listType) {
    case static_cast<UINT>(D3D12_COMMAND_LIST_TYPE_DIRECT): return "Direct";
    case static_cast<UINT>(D3D12_COMMAND_LIST_TYPE_COMPUTE): return "Compute";
    case static_cast<UINT>(D3D12_COMMAND_LIST_TYPE_COPY): return "Copy";
    default: return "Other";
    }
}

constexpr size_t kDirectSubmitHistoryCapacity = 6u;
constexpr size_t kDirectSubmitHistoryMaxLists = 32u;
constexpr size_t kDirectSubmitHistoryMaxOps = 128u;
constexpr size_t kComputeSubmitHistoryCapacity = 8u;
constexpr size_t kComputeSubmitHistoryMaxLists = 16u;
constexpr size_t kComputeSubmitHistoryMaxOps = 96u;

static_assert(std::is_trivially_copyable_v<ScarlettCommandList::RecentOpTrace>,
              "RecentOpTrace must stay trivially copyable for fast history ring snapshots");

template<size_t kMaxOps>
struct SubmitListSnapshot {
    const void* listPtr = nullptr;
    const void* nativePtr = nullptr;
    UINT listType = 99u;
    UINT64 recGen = 0ull;
    UINT32 gbufferDraws = 0u;
    UINT32 clearDraws = 0u;
    UINT execProbeFlags = 0u;
    size_t leasesCount = 0u;
    bool lastCs = false;
    UINT32 recentOpTotal = 0u;
    UINT32 capturedOps = 0u;
    std::array<ScarlettCommandList::RecentOpTrace, kMaxOps> ops{};
};

template<size_t kMaxLists, size_t kMaxOps>
struct SubmitRecord {
    uint64_t submitSeq = 0ull;
    DWORD tid = 0u;
    UINT64 tickMs = 0ull;
    const void* queueWrapperPtr = nullptr;
    const void* queueNativePtr = nullptr;
    UINT queueType = 99u;
    UINT64 frameToken = 0ull;
    UINT flags = 0u;
    UINT totalLists = 0u;
    UINT capturedLists = 0u;
    std::array<SubmitListSnapshot<kMaxOps>, kMaxLists> lists{};
};

template<size_t kCapacity, size_t kMaxLists, size_t kMaxOps>
struct SubmitHistoryRing {
    std::mutex mutex;
    uint64_t totalSubmits = 0ull;
    size_t writeIndex = 0u;
    size_t count = 0u;
    std::array<SubmitRecord<kMaxLists, kMaxOps>, kCapacity> slots{};
};

using DirectSubmitHistoryRing = SubmitHistoryRing<
    kDirectSubmitHistoryCapacity, kDirectSubmitHistoryMaxLists, kDirectSubmitHistoryMaxOps>;
using ComputeSubmitHistoryRing = SubmitHistoryRing<
    kComputeSubmitHistoryCapacity, kComputeSubmitHistoryMaxLists, kComputeSubmitHistoryMaxOps>;

std::atomic<bool> g_submissionHistoryDumped{false};

template<typename RingT>
RingT* GetSubmitHistoryRing(bool createIfMissing) noexcept
{
    static std::atomic<RingT*> s_ring{nullptr};
    static SRWLOCK s_initLock = SRWLOCK_INIT;
    RingT* ring = s_ring.load(std::memory_order_acquire);
    if (ring || !createIfMissing) {
        return ring;
    }
    AcquireSRWLockExclusive(&s_initLock);
    ring = s_ring.load(std::memory_order_relaxed);
    if (!ring) {
        // Keep the ring immortal across DLL teardown to avoid loader-lock dtor hazards.
        ring = new (std::nothrow) RingT();
        if (ring) {
            s_ring.store(ring, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&s_initLock);
    return ring;
}

template<size_t kCapacity, size_t kMaxLists, size_t kMaxOps>
void RecordQueueSubmissionImpl(
    const ScarlettCommandQueue* self,
    D3D12_COMMAND_LIST_TYPE queueType,
    UINT count,
    void* const* lists,
    UINT64 frameToken,
    UINT flags) noexcept
{
    using RingT = SubmitHistoryRing<kCapacity, kMaxLists, kMaxOps>;
    RingT* ring = GetSubmitHistoryRing<RingT>(/*createIfMissing=*/true);
    if (!ring) {
        return;
    }
    std::lock_guard<std::mutex> lock(ring->mutex);
    auto& rec = ring->slots[ring->writeIndex];
    ring->writeIndex = (ring->writeIndex + 1u) % kCapacity;
    if (ring->count < kCapacity) {
        ++ring->count;
    }
    rec.submitSeq = ++ring->totalSubmits;
    rec.tid = GetCurrentThreadId();
    rec.tickMs = ::GetTickCount64();
    rec.queueWrapperPtr = static_cast<const void*>(self);
    rec.queueNativePtr = (self && self->desktop) ? static_cast<const void*>(self->desktop.Get()) : nullptr;
    rec.queueType = static_cast<UINT>(queueType);
    rec.frameToken = frameToken;
    rec.flags = flags;
    rec.totalLists = count;
    const UINT capLists = (count < static_cast<UINT>(kMaxLists))
        ? count
        : static_cast<UINT>(kMaxLists);
    rec.capturedLists = capLists;
    for (UINT i = 0u; i < capLists; ++i) {
        auto& snap = rec.lists[i];
        void* raw = lists ? lists[i] : nullptr;
        snap.listPtr = raw;
        snap.nativePtr = nullptr;
        snap.listType = 99u;
        snap.recGen = 0ull;
        snap.gbufferDraws = 0u;
        snap.clearDraws = 0u;
        snap.execProbeFlags = 0u;
        snap.leasesCount = 0u;
        snap.lastCs = false;
        snap.recentOpTotal = 0u;
        snap.capturedOps = 0u;
        const void* vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
        if (!raw || !IsScarlettCommandListVTable(vtable)) {
            continue;
        }
        const auto* list = static_cast<const ScarlettCommandList*>(raw);
        snap.nativePtr = static_cast<const void*>(list->desktop.Get());
        snap.listType = list->desktop ? static_cast<UINT>(list->desktop->GetType()) : 99u;
        snap.recGen = list->recordingGeneration;
        snap.gbufferDraws = list->recordedGBufferDraws;
        snap.clearDraws = list->recordedClearDraws;
        snap.execProbeFlags = list->execProbeFlags;
        snap.leasesCount = list->dynamicTableLeases.size();
        snap.lastCs = list->lastPipelineWasCompute;
        snap.recentOpTotal = list->recentOpTotal;
        if (list->recentOpTotal > 0u) {
            constexpr UINT32 kListCap = static_cast<UINT32>(ScarlettCommandList::kRecentOpTraceCapacity);
            const UINT32 availOps = (list->recentOpTotal < kListCap) ? list->recentOpTotal : kListCap;
            const UINT32 keep = (availOps < static_cast<UINT32>(kMaxOps))
                ? availOps
                : static_cast<UINT32>(kMaxOps);
            if (availOps > keep && keep >= 4u) {
                // Preserve both oldest available ops (head of the ring, often where early DRED
                // breadcrumbs hang) and newest ops (tail of the ring).
                const UINT32 headKeep = keep / 2u;
                const UINT32 tailKeep = keep - headKeep;
                const UINT32 oldestSeq = list->recentOpTotal - availOps;
                for (UINT32 oi = 0u; oi < headKeep; ++oi) {
                    snap.ops[oi] = list->recentOps[(oldestSeq + oi) % kListCap];
                }
                const UINT32 tailStartSeq = list->recentOpTotal - tailKeep;
                for (UINT32 oi = 0u; oi < tailKeep; ++oi) {
                    snap.ops[headKeep + oi] = list->recentOps[(tailStartSeq + oi) % kListCap];
                }
            } else {
                const UINT32 startSeq = list->recentOpTotal - keep;
                const UINT32 startIdx = startSeq % kListCap;
                const UINT32 firstPart = (std::min)(keep, kListCap - startIdx);
                std::memcpy(
                    snap.ops.data(),
                    &list->recentOps[startIdx],
                    static_cast<size_t>(firstPart) * sizeof(ScarlettCommandList::RecentOpTrace));
                if (firstPart < keep) {
                    std::memcpy(
                        snap.ops.data() + firstPart,
                        list->recentOps.data(),
                        static_cast<size_t>(keep - firstPart) * sizeof(ScarlettCommandList::RecentOpTrace));
                }
            }
            snap.capturedOps = keep;
        }
    }
}

class DeviceFailChunkWriter final {
public:
    DeviceFailChunkWriter() noexcept
        : fileHandle_(OpenDeviceFailFile()), traceEnabled_(pc_compat::TraceEnabled())
    {
    }

    ~DeviceFailChunkWriter() noexcept
    {
        Flush();
        if (fileHandle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(fileHandle_);
            fileHandle_ = INVALID_HANDLE_VALUE;
        }
    }

    void Flush() noexcept
    {
        if (pos_ == 0u) {
            return;
        }
        buf_[pos_] = '\0';
        if (fileHandle_ != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fileHandle_, buf_, static_cast<DWORD>(pos_), &written, nullptr);
        }
        OutputDebugStringA(buf_);
        if (traceEnabled_) {
            pc_compat::Trace("%s", buf_);
        }
        pos_ = 0u;
    }

    void AppendFmt(const char* fmt, auto... args) noexcept
    {
        char line[512]{};
        const int n = std::snprintf(line, sizeof(line), fmt, args...);
        if (n <= 0) {
            return;
        }
        const size_t lineLen = (static_cast<size_t>(n) < sizeof(line) - 1u)
            ? static_cast<size_t>(n)
            : (sizeof(line) - 1u);
        if (pos_ + lineLen >= sizeof(buf_)) {
            Flush();
        }
        const size_t copyLen = (lineLen < sizeof(buf_) - 1u) ? lineLen : (sizeof(buf_) - 1u);
        std::memcpy(buf_ + pos_, line, copyLen);
        pos_ += copyLen;
    }

private:
    HANDLE fileHandle_ = INVALID_HANDLE_VALUE;
    bool traceEnabled_ = false;
    size_t pos_ = 0u;
    char buf_[4096]{};
};

template<size_t kMaxLists, size_t kMaxOps>
void FormatSingleSubmitRecord(
    DeviceFailChunkWriter& writer,
    size_t submitIndex,
    const SubmitRecord<kMaxLists, kMaxOps>& rec) noexcept
{
    writer.AppendFmt(
        "  submit[%zu] seq=%llu tid=%lu tickMs=%llu queue=%p queueWrap=%p qType=%u token=%llu flags=0x%X lists=%u/%u\r\n",
        submitIndex,
        static_cast<unsigned long long>(rec.submitSeq),
        static_cast<unsigned long>(rec.tid),
        static_cast<unsigned long long>(rec.tickMs),
        rec.queueNativePtr,
        rec.queueWrapperPtr,
        rec.queueType,
        static_cast<unsigned long long>(rec.frameToken),
        rec.flags,
        rec.capturedLists,
        rec.totalLists);
    for (UINT li = 0u; li < rec.capturedLists; ++li) {
        const auto& snap = rec.lists[li];
        writer.AppendFmt(
            "    list[%u]=%p native=%p dredName=ScarlettList_%s_%p type=%u recGen=%llu gb=%u clr=%u flags=0x%X leases=%zu lastCs=%u recentOps=%u captured=%u\r\n",
            li,
            snap.listPtr,
            snap.nativePtr,
            CommandListTypeTag(snap.listType),
            snap.listPtr,
            snap.listType,
            static_cast<unsigned long long>(snap.recGen),
            snap.gbufferDraws,
            snap.clearDraws,
            snap.execProbeFlags,
            snap.leasesCount,
            snap.lastCs ? 1u : 0u,
            snap.recentOpTotal,
            snap.capturedOps);
        for (UINT32 oi = 0u; oi < snap.capturedOps; ++oi) {
            const auto& op = snap.ops[oi];
            writer.AppendFmt(
                "      op[%u] %s sha=%02x%02x%02x%02x%02x%02x%02x%02x args=(%u,%u,%u) det=0x%llX\r\n",
                op.seq,
                RecentOpKindName(op.kind),
                static_cast<unsigned>(op.shaPrefix[0]), static_cast<unsigned>(op.shaPrefix[1]),
                static_cast<unsigned>(op.shaPrefix[2]), static_cast<unsigned>(op.shaPrefix[3]),
                static_cast<unsigned>(op.shaPrefix[4]), static_cast<unsigned>(op.shaPrefix[5]),
                static_cast<unsigned>(op.shaPrefix[6]), static_cast<unsigned>(op.shaPrefix[7]),
                op.x, op.y, op.z,
                static_cast<unsigned long long>(op.detail));
        }
    }
}

template<size_t kCapacity, size_t kMaxLists, size_t kMaxOps>
void DumpSingleSubmitHistoryRing(DeviceFailChunkWriter& writer, const char* sectionTag) noexcept
{
    using RingT = SubmitHistoryRing<kCapacity, kMaxLists, kMaxOps>;
    using RecordT = SubmitRecord<kMaxLists, kMaxOps>;
    RingT* ring = GetSubmitHistoryRing<RingT>(/*createIfMissing=*/false);
    if (!ring) {
        writer.AppendFmt(
            "[pc_compat][%s] totalSubmits=0 saved=0 capacity=%zu\r\n",
            sectionTag,
            kCapacity);
        return;
    }
    uint64_t totalSubmits = 0ull;
    size_t savedCount = 0u;
    std::unique_ptr<RecordT[]> copyBuf;
    {
        std::lock_guard<std::mutex> lock(ring->mutex);
        totalSubmits = ring->totalSubmits;
        savedCount = ring->count;
        if (savedCount > 0u) {
            copyBuf.reset(new (std::nothrow) RecordT[savedCount]);
            const size_t oldestIdx = (ring->count == kCapacity) ? ring->writeIndex : 0u;
            if (copyBuf) {
                for (size_t i = 0u; i < savedCount; ++i) {
                    copyBuf[i] = ring->slots[(oldestIdx + i) % kCapacity];
                }
            } else {
                // Fallback if heap allocation fails under OOM: stream directly while locked.
                writer.AppendFmt(
                    "[pc_compat][%s] totalSubmits=%llu saved=%zu capacity=%zu\r\n",
                    sectionTag,
                    static_cast<unsigned long long>(totalSubmits),
                    savedCount,
                    kCapacity);
                for (size_t i = 0u; i < savedCount; ++i) {
                    const auto& rec = ring->slots[(oldestIdx + i) % kCapacity];
                    FormatSingleSubmitRecord(writer, i, rec);
                }
                return;
            }
        }
    }
    writer.AppendFmt(
        "[pc_compat][%s] totalSubmits=%llu saved=%zu capacity=%zu\r\n",
        sectionTag,
        static_cast<unsigned long long>(totalSubmits),
        savedCount,
        kCapacity);
    for (size_t i = 0u; i < savedCount; ++i) {
        FormatSingleSubmitRecord(writer, i, copyBuf[i]);
    }
}

void DumpSubmissionHistoryOnce() noexcept
{
    if (g_submissionHistoryDumped.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    DeviceFailChunkWriter writer;
    DumpSingleSubmitHistoryRing<
        kDirectSubmitHistoryCapacity, kDirectSubmitHistoryMaxLists, kDirectSubmitHistoryMaxOps>(
        writer, "exec_device_removed_direct_history");
    DumpSingleSubmitHistoryRing<
        kComputeSubmitHistoryCapacity, kComputeSubmitHistoryMaxLists, kComputeSubmitHistoryMaxOps>(
        writer, "exec_device_removed_compute_history");
}

} // namespace

void RecordQueueSubmission(
    const ScarlettCommandQueue* queue, D3D12_COMMAND_LIST_TYPE type,
    UINT count, void* const* lists, UINT64 frameToken, UINT flags) noexcept
{
    if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        RecordQueueSubmissionImpl<
            kDirectSubmitHistoryCapacity, kDirectSubmitHistoryMaxLists, kDirectSubmitHistoryMaxOps>(
            queue, type, count, lists, frameToken, flags);
    } else if (type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        RecordQueueSubmissionImpl<
            kComputeSubmitHistoryCapacity, kComputeSubmitHistoryMaxLists, kComputeSubmitHistoryMaxOps>(
            queue, type, count, lists, frameToken, flags);
    }
}

void LogFirstExecuteDeviceRemovedTrap(
    ScarlettCommandQueue* self,
    ID3D12Device* queueDesktopDevice,
    HRESULT submitHr,
    HRESULT removedReason,
    UINT count,
    void* const* lists,
    UINT64 frameToken) noexcept
{
    ComPtr<ID3D12Device> fallbackDev;
    ID3D12Device* effectiveDev = queueDesktopDevice;
    if (!effectiveDev && self && self->desktop) {
        if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf()))) && fallbackDev) {
            effectiveDev = fallbackDev.Get();
            if (SUCCEEDED(removedReason)) {
                removedReason = effectiveDev->GetDeviceRemovedReason();
            }
        }
    }
    if (FAILED(removedReason)) {
        MarkDeviceRemovedObserved(removedReason);
    } else if (IsDeviceRemovedHResult(submitHr)) {
        MarkDeviceRemovedObserved(submitHr);
    }
    const uint64_t framesPresented = (self && self->activePassShared)
        ? static_cast<uint64_t>(self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed))
        : 0ull;
    const uint64_t frameCounter = (self && self->activePassShared)
        ? static_cast<uint64_t>(self->activePassShared->frameCounter.load(std::memory_order_relaxed))
        : 0ull;
    UINT64 gfxIdx = 0ull, gfxInst = 0ull, gfxMesh = 0ull, gfxSkip = 0ull, gfxNoOv = 0ull;
    GetTranslatedGraphicsTelemetrySnapshot(gfxIdx, gfxInst, gfxMesh, gfxSkip, gfxNoOv);
    UINT64 indDraw = 0ull, indIdx = 0ull, indDisp = 0ull, indMesh = 0ull, indSkip = 0ull;
    GetTranslatedIndirectTelemetrySnapshot(indDraw, indIdx, indDisp, indMesh, indSkip);
    const auto& csCounters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
    const UINT64 csRec = csCounters.recorded.load(std::memory_order_relaxed);
    const UINT64 csSkip = csCounters.skipped.load(std::memory_order_relaxed);
    UINT64 clrUavUint = 0ull, clrUavFloat = 0ull, clrUavFloatRaw = 0ull, clrUavSkip = 0ull;
    GetClearUavTelemetrySnapshot(clrUavUint, clrUavFloat, clrUavFloatRaw, clrUavSkip);

    char buf[32768]{};
    size_t pos = 0u;
    auto appendFmt = [&](const char* fmt, auto... args) noexcept {
        if (pos >= sizeof(buf) - 1u) {
            return;
        }
        const int n = std::snprintf(buf + pos, sizeof(buf) - pos, fmt, args...);
        if (n > 0) {
            const size_t avail = (sizeof(buf) - 1u) - pos;
            pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
        }
    };

    appendFmt(
        "[pc_compat][exec_device_removed_trap] tid=%lu queue=%p dev=%p submitHr=0x%08lX "
        "removedReason=0x%08lX(%s) token=%llu count=%u frames3d=%llu presents=%llu "
        "gfx(idx=%llu inst=%llu mesh=%llu skip=%llu noOv=%llu) "
        "ind(draw=%llu idx=%llu disp=%llu mesh=%llu skip=%llu) "
        "cs(rec=%llu skip=%llu) clearUav(u=%llu f=%llu fRaw=%llu skip=%llu)\r\n",
        static_cast<unsigned long>(GetCurrentThreadId()),
        static_cast<void*>(self ? self->desktop.Get() : nullptr),
        static_cast<void*>(effectiveDev),
        static_cast<DWORD>(submitHr),
        static_cast<DWORD>(removedReason),
        TrapDeviceRemovedReasonName(removedReason),
        static_cast<unsigned long long>(frameToken),
        count,
        static_cast<unsigned long long>(framesPresented),
        static_cast<unsigned long long>(frameCounter),
        static_cast<unsigned long long>(gfxIdx),
        static_cast<unsigned long long>(gfxInst),
        static_cast<unsigned long long>(gfxMesh),
        static_cast<unsigned long long>(gfxSkip),
        static_cast<unsigned long long>(gfxNoOv),
        static_cast<unsigned long long>(indDraw),
        static_cast<unsigned long long>(indIdx),
        static_cast<unsigned long long>(indDisp),
        static_cast<unsigned long long>(indMesh),
        static_cast<unsigned long long>(indSkip),
        static_cast<unsigned long long>(csRec),
        static_cast<unsigned long long>(csSkip),
        static_cast<unsigned long long>(clrUavUint),
        static_cast<unsigned long long>(clrUavFloat),
        static_cast<unsigned long long>(clrUavFloatRaw),
        static_cast<unsigned long long>(clrUavSkip));

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
    {
        TrapTextBuffer dredBuf{buf, sizeof(buf), pos};
        SafeAppendTrapDredSummary(effectiveDev, &dredBuf);
        pos = dredBuf.pos;
    }
#endif

    const UINT dumpCount = (count < 16u) ? count : 16u;
    for (UINT i = 0u; i < dumpCount; ++i) {
        void* raw = lists ? lists[i] : nullptr;
        const void* vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
        if (raw && IsScarlettCommandListVTable(vtable)) {
            const auto* list = static_cast<const ScarlettCommandList*>(raw);
            const UINT listType = list->desktop ? static_cast<UINT>(list->desktop->GetType()) : 99u;
            appendFmt(
                "  list[%u]=%p native=%p dredName=ScarlettList_%s_%p type=%u recGen=%llu gb=%u clr=%u flags=0x%X leases=%zu lastCs=%u recentOps=%u\r\n",
                i,
                static_cast<const void*>(list),
                static_cast<const void*>(list->desktop.Get()),
                CommandListTypeTag(listType),
                static_cast<const void*>(list),
                listType,
                static_cast<unsigned long long>(list->recordingGeneration),
                list->recordedGBufferDraws,
                list->recordedClearDraws,
                list->execProbeFlags,
                list->dynamicTableLeases.size(),
                list->lastPipelineWasCompute ? 1u : 0u,
                list->recentOpTotal);
            const UINT32 totalOps = list->recentOpTotal;
            const UINT32 keep = (totalOps < ScarlettCommandList::kRecentOpTraceCapacity)
                ? totalOps
                : static_cast<UINT32>(ScarlettCommandList::kRecentOpTraceCapacity);
            const UINT32 startSeq = totalOps - keep;
            for (UINT32 oi = 0u; oi < keep; ++oi) {
                const auto& op = list->recentOps[(startSeq + oi) % ScarlettCommandList::kRecentOpTraceCapacity];
                appendFmt(
                    "    op[%u] %s sha=%02x%02x%02x%02x%02x%02x%02x%02x args=(%u,%u,%u) det=0x%llX\r\n",
                    op.seq, RecentOpKindName(op.kind),
                    unsigned(op.shaPrefix[0]), unsigned(op.shaPrefix[1]),
                    unsigned(op.shaPrefix[2]), unsigned(op.shaPrefix[3]),
                    unsigned(op.shaPrefix[4]), unsigned(op.shaPrefix[5]),
                    unsigned(op.shaPrefix[6]), unsigned(op.shaPrefix[7]),
                    op.x, op.y, op.z,
                    static_cast<unsigned long long>(op.detail));
            }
        } else {
            appendFmt("  list[%u]=%p non-scarlett\r\n", i, raw);
        }
    }

    WriteDeviceRemovedTrapFile(buf, pos);
    AppendToDeviceFailFile(buf, pos);
    OutputDebugStringA(buf);
    if (pc_compat::TraceEnabled()) {
        pc_compat::Trace("%s", buf);
    }
    DumpSubmissionHistoryOnce();
    DumpDeviceRemovedForensics(effectiveDev, "execute_command_lists");
}

void LogDeviceRemovedOnce(
    ScarlettCommandQueue* self,
    const char* op,
    HRESULT opHr,
    UINT count,
    UINT64 frameToken) noexcept
{
    if (!self || !self->desktop) {
        return;
    }
    static std::atomic<bool> s_logged{false};
    if (s_logged.load(std::memory_order_acquire)) {
        return;
    }
    HRESULT reason = S_OK;
    ComPtr<ID3D12Device> dev;
    if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
        reason = dev->GetDeviceRemovedReason();
    }
    const bool isDeviceRemoved =
        FAILED(reason) ||
        opHr == DXGI_ERROR_DEVICE_REMOVED ||
        opHr == DXGI_ERROR_DEVICE_HUNG ||
        opHr == DXGI_ERROR_DEVICE_RESET ||
        opHr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    if (!isDeviceRemoved) {
        return;
    }
    MarkDeviceRemovedObserved(FAILED(reason) ? reason : opHr);
    if (s_logged.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const uint64_t framesPresented = self->activePassShared
        ? static_cast<uint64_t>(self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed))
        : 0ull;
    const uint64_t frameCounter = self->activePassShared
        ? static_cast<uint64_t>(self->activePassShared->frameCounter.load(std::memory_order_relaxed))
        : 0ull;
    char msg[320]{};
    std::snprintf(
        msg,
        sizeof(msg),
        "[pc_compat][device_removed] op=%s hr=0x%08lX reason=0x%08lX queue=%p count=%u token=%llu frames3d=%llu presents=%llu\n",
        op ? op : "unknown",
        static_cast<DWORD>(opHr),
        static_cast<DWORD>(reason),
        static_cast<void*>(self->desktop.Get()),
        count,
        static_cast<unsigned long long>(frameToken),
        static_cast<unsigned long long>(framesPresented),
        static_cast<unsigned long long>(frameCounter));
    pc_compat::Trace("%s", msg);
    if (!pc_compat::TraceEnabled()) {
        OutputDebugStringA(msg);
    }
    if (!op || std::strcmp(op, "ExecuteCommandListsX") != 0) {
        DumpSubmissionHistoryOnce();
    }
}

} // namespace pc_compat::d3d12_internal::queue_state_detail
