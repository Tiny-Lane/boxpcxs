#pragma once

#include <Windows.h>

#include <atomic>
#include <cstdint>

namespace pc_compat::memory::sparse_copy_detail {

// One atomic snapshot distinguishes idle (a complete batch's fence) from
// outstanding work, including work detached for submission and failed work.
// All producer methods are serialized by SparseCopyQueue's queue mutex.
class SparseCopyPublication final {
public:
    [[nodiscard]] bool TryReadIdleFence(UINT64& outFence) const noexcept
    {
        const UINT64 value = idleFenceOrOutstanding_.load(std::memory_order_acquire);
        if (value == UINT64_MAX) return false;
        outFence = value;
        return true;
    }

    void MarkOutstandingLocked() noexcept
    {
        idleFenceOrOutstanding_.store(UINT64_MAX, std::memory_order_release);
    }

    [[nodiscard]] HRESULT FailureLocked() const noexcept { return failure_; }

    template <typename Submit>
    HRESULT SubmitLocked(const std::atomic<UINT64>& lastNativeSignal, Submit&& submit) noexcept
    {
        if (FAILED(failure_)) return failure_;
        MarkOutstandingLocked();
        const HRESULT hr = submit();
        if (FAILED(hr)) {
            // A detached batch may already have emitted a prefix and lost its
            // suffix. A later success cannot stand in for the missing work.
            failure_ = hr;
        } else {
            idleFenceOrOutstanding_.store(lastNativeSignal.load(std::memory_order_relaxed),
                                          std::memory_order_release);
        }
        return hr;
    }

    void ResetLocked() noexcept
    {
        failure_ = S_OK;
        idleFenceOrOutstanding_.store(0ull, std::memory_order_release);
    }

private:
    std::atomic<UINT64> idleFenceOrOutstanding_{0ull};
    HRESULT failure_ = S_OK;
};

} // namespace pc_compat::memory::sparse_copy_detail
