#pragma once

#include <d3d12.h>

#include "../../common/srw_lock.h"

#include <array>
#include <atomic>
#include <cstddef>

namespace pc_compat::uma_upload {

using AuxiliaryQueueWaitFn = HRESULT (*)(ID3D12CommandQueue* consumerQueue) noexcept;
using AsyncSubmitNotifyFn = void (*)() noexcept;

// Process-wide fan-out registry for auxiliary GPU queues (async neutral-gray
// uploads, on-card CopyTextureRegion mip transitions, sparse buffer tile
// mappings) so title graphics/compute queues insert non-blocking GPU-side
// fence waits before consuming updated resources.
class UmaAuxiliaryQueueWaitRegistry final {
public:
    static constexpr size_t kMaxListeners = 16u;

    static UmaAuxiliaryQueueWaitRegistry& Instance() noexcept
    {
        static auto* s_inst = new UmaAuxiliaryQueueWaitRegistry();
        return *s_inst;
    }

    bool RegisterAuxiliaryQueueWait(AuxiliaryQueueWaitFn fn) noexcept
    {
        if (!fn) return false;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < waitCount_; ++i) {
            if (waitFns_[i] == fn) return true;
        }
        if (waitCount_ >= kMaxListeners) return false;
        waitFns_[waitCount_++] = fn;
        waitCountAtomic_.store(waitCount_, std::memory_order_release);
        return true;
    }

    void UnregisterAuxiliaryQueueWait(AuxiliaryQueueWaitFn fn) noexcept
    {
        if (!fn) return;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < waitCount_; ++i) {
            if (waitFns_[i] == fn) {
                waitFns_[i] = waitFns_[waitCount_ - 1u];
                waitFns_[waitCount_ - 1u] = nullptr;
                --waitCount_;
                waitCountAtomic_.store(waitCount_, std::memory_order_release);
                return;
            }
        }
    }

    bool RegisterAsyncSubmitNotify(AsyncSubmitNotifyFn fn) noexcept
    {
        if (!fn) return false;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < submitCount_; ++i) {
            if (submitFns_[i] == fn) return true;
        }
        if (submitCount_ >= kMaxListeners) return false;
        submitFns_[submitCount_++] = fn;
        submitCountAtomic_.store(submitCount_, std::memory_order_release);
        return true;
    }

    void UnregisterAsyncSubmitNotify(AsyncSubmitNotifyFn fn) noexcept
    {
        if (!fn) return;
        SrwExclusiveGuard guard(lock_);
        for (size_t i = 0u; i < submitCount_; ++i) {
            if (submitFns_[i] == fn) {
                submitFns_[i] = submitFns_[submitCount_ - 1u];
                submitFns_[submitCount_ - 1u] = nullptr;
                --submitCount_;
                submitCountAtomic_.store(submitCount_, std::memory_order_release);
                return;
            }
        }
    }

    void NotifyAsyncSubmit() const noexcept
    {
        if (submitCountAtomic_.load(std::memory_order_acquire) == 0u) return;
        std::array<AsyncSubmitNotifyFn, kMaxListeners> snap{};
        size_t n = 0u;
        {
            SrwSharedGuard guard(lock_);
            n = submitCount_;
            for (size_t i = 0u; i < n; ++i) snap[i] = submitFns_[i];
        }
        for (size_t i = 0u; i < n; ++i) {
            if (snap[i]) snap[i]();
        }
    }

    HRESULT QueueGpuWaitLatest(ID3D12CommandQueue* consumerQueue) const noexcept
    {
        if (!consumerQueue || waitCountAtomic_.load(std::memory_order_acquire) == 0u) {
            return S_OK;
        }
        std::array<AuxiliaryQueueWaitFn, kMaxListeners> snap{};
        size_t n = 0u;
        {
            SrwSharedGuard guard(lock_);
            n = waitCount_;
            for (size_t i = 0u; i < n; ++i) snap[i] = waitFns_[i];
        }
        for (size_t i = 0u; i < n; ++i) {
            if (!snap[i]) continue;
            const HRESULT hr = snap[i](consumerQueue);
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }

private:
    UmaAuxiliaryQueueWaitRegistry() noexcept = default;

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::array<AuxiliaryQueueWaitFn, kMaxListeners> waitFns_{};
    std::array<AsyncSubmitNotifyFn, kMaxListeners> submitFns_{};
    size_t waitCount_ = 0u;
    size_t submitCount_ = 0u;
    std::atomic<size_t> waitCountAtomic_{0u};
    std::atomic<size_t> submitCountAtomic_{0u};
};

} // namespace pc_compat::uma_upload
