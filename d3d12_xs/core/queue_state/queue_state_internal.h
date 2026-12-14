#pragma once

#include "../d3d12_xs_internal.h"
#include "../../memory/scarlett_readback_ranges.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <memory>

namespace pc_compat { class ScarlettCommandAllocator; }

namespace pc_compat::d3d12_internal::queue_state_detail {

// The writeback timeline orders the exact VA aliases and physical byte
// ranges observed here. Those dependencies are immutable after Prepare.
struct ImportedCopyProof {
    ScarlettTranslatedPageDirectory* directory = nullptr;
    const ScarlettResourceAddressRegistry* registry = nullptr;
    std::vector<ReadbackPublicationRange> windows, reads;
    UINT64 mappingGeneration = 0ull;
    UINT64 registryEpoch = 0ull;

    HRESULT Capture(std::span<ScarlettCommandList* const> lists) noexcept;
    HRESULT Refresh(std::span<ScarlettCommandList* const> lists) noexcept;
};

inline std::atomic<HRESULT> g_observedDeviceRemovedReason{S_OK};

inline bool IsDeviceRemovedHResult(HRESULT hr) noexcept
{
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

// Inclusive variant: base device-removed set plus E_OUTOFMEMORY.
inline bool IsDeviceRemovedOrOutOfMemoryHResult(HRESULT hr) noexcept
{
    return hr == E_OUTOFMEMORY || IsDeviceRemovedHResult(hr);
}

inline bool IsDeviceRemovedObserved(HRESULT* outReason = nullptr) noexcept
{
    const HRESULT reason = g_observedDeviceRemovedReason.load(std::memory_order_acquire);
    if (FAILED(reason)) {
        if (outReason) {
            *outReason = reason;
        }
        return true;
    }
    return false;
}

inline void MarkDeviceRemovedObserved(HRESULT reason) noexcept
{
    if (!FAILED(reason)) {
        reason = DXGI_ERROR_DEVICE_REMOVED;
    }
    HRESULT expected = S_OK;
    static_cast<void>(g_observedDeviceRemovedReason.compare_exchange_strong(
        expected, reason, std::memory_order_acq_rel, std::memory_order_acquire));
}

inline std::atomic<bool> g_firstExecDeviceRemovedTrapped{false};
inline std::atomic<uint64_t> g_unconditionalQueueWorkEpoch{0ull};

inline void NoteUnconditionalQueueWork(uint64_t delta = 1ull) noexcept
{
    g_unconditionalQueueWorkEpoch.fetch_add(delta, std::memory_order_relaxed);
}

void RecordQueueSubmission(
    const ScarlettCommandQueue* queue, D3D12_COMMAND_LIST_TYPE type,
    UINT count, void* const* lists, UINT64 frameToken, UINT flags) noexcept;
void LogFirstExecuteDeviceRemovedTrap(
    ScarlettCommandQueue* queue, ID3D12Device* device, HRESULT submitHr,
    HRESULT removedReason, UINT count, void* const* lists, UINT64 frameToken) noexcept;
void LogDeviceRemovedOnce(
    ScarlettCommandQueue* queue, const char* operation, HRESULT hr,
    UINT count, const char* valueField = nullptr, UINT64 value = 0) noexcept;

std::shared_ptr<pc_compat::PhysicalMemoryAccount> LookupPhysicalAccountForSharedState(
    const ActivePassSharedState* shared) noexcept;

inline bool OrderedAsyncSubmitEnabledUncached() noexcept
{
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_ASYNC_SUBMIT", value, 2u) == 1u &&
           value[0] == L'1';
}

inline bool OrderedAsyncSubmitEnabled() noexcept
{
    static const bool s_cached = OrderedAsyncSubmitEnabledUncached();
    return s_cached;
}

inline uint32_t OrderedAsyncSubmitMaxDepthUncached() noexcept
{
    constexpr uint32_t kDefaultDepth = 32u;
    constexpr uint32_t kMinDepth = 4u;
    constexpr uint32_t kMaxDepth = 256u;
    wchar_t buf[32]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_ASYNC_SUBMIT_MAX_DEPTH", buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0u || len >= std::size(buf)) {
        return kDefaultDepth;
    }
    uint32_t parsed = 0u;
    for (DWORD i = 0u; i < len; ++i) {
        if (buf[i] < L'0' || buf[i] > L'9') {
            return kDefaultDepth;
        }
        const uint32_t digit = static_cast<uint32_t>(buf[i] - L'0');
        if (parsed > (kMaxDepth - digit) / 10u) {
            return kMaxDepth;
        }
        parsed = parsed * 10u + digit;
    }
    return parsed < kMinDepth ? kMinDepth : parsed;
}

inline uint32_t OrderedAsyncSubmitMaxDepth() noexcept
{
    static const uint32_t s_cached = OrderedAsyncSubmitMaxDepthUncached();
    return s_cached;
}

struct OrderedAsyncSubmitTelemetry {
    uint64_t enqueuedExec = 0ull;
    uint64_t enqueuedSignal = 0ull;
    uint64_t enqueuedWait = 0ull;
    uint64_t syncFallback = 0ull;
    uint64_t drainedByListFlush = 0ull;
    uint64_t drainedByPageFlush = 0ull;
    uint64_t drainedByQueueFlush = 0ull;
    uint64_t drainedByFallback = 0ull;
    uint64_t backpressureWaits = 0ull;
    uint64_t maxObservedDepth = 0ull;
    uint64_t callerEnqueueTicks = 0ull;
    uint64_t callerWaitTicks = 0ull;
    uint64_t workerBusyTicks = 0ull;
    uint64_t packetReferenceComparisons = 0ull;
    uint64_t orderedExecPreCaptureRejects = 0ull;
    uint64_t orderedExecPostCaptureRejects = 0ull;
    uint64_t heldExecPreCaptureRejects = 0ull;
    uint64_t orderedAdmissionMutexHoldTicks = 0ull;
};

OrderedAsyncSubmitTelemetry SnapshotOrderedAsyncSubmitTelemetry() noexcept;

} // namespace pc_compat::d3d12_internal::queue_state_detail

namespace pc_compat::d3d12_internal {
HRESULT FlushOrderedAsyncSubmissionsForAllocator(const pc_compat::ScarlettCommandAllocator* allocator) noexcept;
void DrainOrderedAsyncSubmitLaneForGlobalSync() noexcept;
} // namespace pc_compat::d3d12_internal
