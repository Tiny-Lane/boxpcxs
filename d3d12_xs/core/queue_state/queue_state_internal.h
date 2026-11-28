#pragma once

#include "../d3d12_xs_internal.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <memory>

namespace pc_compat::d3d12_internal::queue_state_detail {

inline bool SafeCopyUmaAddrZeroExcept(
    UINT64 addr,
    void* dst,
    SIZE_T bytes) noexcept
{
    if (!dst || addr < 0x10000ull) {
        return false;
    }
    if (bytes == 0u) {
        return true;
    }
    return pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
        static_cast<uint64_t>(addr),
        dst,
        static_cast<size_t>(bytes));
}

std::shared_ptr<pc_compat::ScarlettVramBudget> LookupVramBudgetForSharedState(
    const ActivePassSharedState* shared) noexcept;

inline bool OrderedAsyncSubmitEnabledUncached() noexcept
{
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_ASYNC_SUBMIT", value, 2u) == 1u &&
           value[0] == L'1';
}

inline bool OrderedAsyncSubmitEnabled() noexcept
{
    if (ShouldBypassEnvVarCache()) {
        return OrderedAsyncSubmitEnabledUncached();
    }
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
    if (ShouldBypassEnvVarCache()) {
        return OrderedAsyncSubmitMaxDepthUncached();
    }
    static const uint32_t s_cached = OrderedAsyncSubmitMaxDepthUncached();
    return s_cached;
}

struct OrderedAsyncSubmitTelemetry {
    uint64_t enqueuedExec = 0ull;
    uint64_t enqueuedSignal = 0ull;
    uint64_t enqueuedWait = 0ull;
    uint64_t syncFallback = 0ull;
    uint64_t drainedByPresent = 0ull;
    uint64_t drainedByListFlush = 0ull;
    uint64_t drainedByPageFlush = 0ull;
    uint64_t drainedByQueueFlush = 0ull;
    uint64_t drainedByFallback = 0ull;
    uint64_t backpressureWaits = 0ull;
    uint64_t maxObservedDepth = 0ull;
    uint64_t callerEnqueueTicks = 0ull;
    uint64_t callerWaitTicks = 0ull;
    uint64_t workerBusyTicks = 0ull;
};

OrderedAsyncSubmitTelemetry SnapshotOrderedAsyncSubmitTelemetry() noexcept;

} // namespace pc_compat::d3d12_internal::queue_state_detail
