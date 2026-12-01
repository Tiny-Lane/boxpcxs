#pragma once

#include "../debug_trace.h"
#include "scarlett_fence_wait.h"
#include "scarlett_sync_diagnostics.h"

#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat {

struct SubmissionTimings {
    uint64_t prepTicks = 0;
    uint64_t lockWaitTicks = 0;
    uint64_t activeStatusTicks = 0;
    uint64_t collectTicks = 0;
    uint64_t nativeExecTicks = 0;
    uint64_t retireHandoffTicks = 0;
    uint64_t inlineRetireTicks = 0;
    uint64_t reuseFenceWaitTicks = 0;
    uint64_t signalTicks = 0;
    uint64_t nativeCalls = 0;
    uint64_t nativeBatches = 0;
    uint64_t drainedBatches = 0;
    uint64_t batchedPrologues = 0;
    uint64_t timestampPublishTicks = 0;
    uint64_t deferredCompletionTicks = 0;
};

struct DeferredCompletionWrite64 {
    UINT64 address = 0;
    UINT64 value = 0;
};

using DeferredCompletionPublishFn = bool (*)(UINT64 address, UINT64 value) noexcept;

struct CompletionCallback {
    using InvokeFn = HRESULT (*)(void* state, HRESULT completionStatus) noexcept;
    using DestroyFn = void (*)(void* state) noexcept;

    void* state = nullptr;
    InvokeFn invoke = nullptr;
    DestroyFn destroy = nullptr;

    CompletionCallback() noexcept = default;
    CompletionCallback(void* s, InvokeFn inv, DestroyFn dtor) noexcept
        : state(s), invoke(inv), destroy(dtor) {}
    CompletionCallback(const CompletionCallback&) = delete;
    CompletionCallback& operator=(const CompletionCallback&) = delete;
    CompletionCallback(CompletionCallback&& other) noexcept
        : state(other.state), invoke(other.invoke), destroy(other.destroy)
    {
        other.state = nullptr;
        other.invoke = nullptr;
        other.destroy = nullptr;
    }
    CompletionCallback& operator=(CompletionCallback&& other) noexcept
    {
        if (this != &other) {
            Reset();
            state = other.state;
            invoke = other.invoke;
            destroy = other.destroy;
            other.state = nullptr;
            other.invoke = nullptr;
            other.destroy = nullptr;
        }
        return *this;
    }
    ~CompletionCallback() noexcept { Reset(); }

    explicit operator bool() const noexcept { return invoke != nullptr; }

    HRESULT RunAndReset(HRESULT status) noexcept
    {
        void* const s = state;
        const InvokeFn inv = invoke;
        const DestroyFn dtor = destroy;
        state = nullptr;
        invoke = nullptr;
        destroy = nullptr;
        const HRESULT result = inv ? inv(s, status) : status;
        if (dtor) dtor(s);
        return FAILED(status) ? status : result;
    }

    void Reset() noexcept
    {
        void* const s = state;
        const DestroyFn dtor = destroy;
        state = nullptr;
        invoke = nullptr;
        destroy = nullptr;
        if (dtor) {
            dtor(s);
        }
    }

    template <typename Fn>
    static CompletionCallback Create(Fn&& fn)
    {
        using Decayed = std::decay_t<Fn>;
        auto* box = new Decayed(std::forward<Fn>(fn));
        return CompletionCallback(
            box,
            [](void* raw, HRESULT status) noexcept -> HRESULT {
                return (*static_cast<Decayed*>(raw))(status);
            },
            [](void* raw) noexcept {
                delete static_cast<Decayed*>(raw);
            });
    }
};

// A CPU publication marker is not a title address. Keep it out of range
// cancellation and write statistics; signal only after successful publication.
struct DeferredPublicationPoint {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 value = 0;
    std::shared_ptr<std::atomic<HRESULT>> status;

    explicit operator bool() const noexcept { return fence && value != 0; }

    HRESULT Complete(HRESULT result) const noexcept
    {
        if (!*this) return result;
        if (SUCCEEDED(result) && status) result = status->load(std::memory_order_acquire);
        if (SUCCEEDED(result)) {
            MemoryBarrier();
            result = fence->Signal(value);
        }
        if (FAILED(result)) sync_diag::Note(sync_diag::Publication, sync_diag::Ptr(fence.Get()), value, static_cast<UINT32>(result));
        if (FAILED(result) && status) {
            HRESULT expected = S_OK;
            status->compare_exchange_strong(expected, result, std::memory_order_acq_rel);
        }
        return result;
    }
};

struct DeferredCompletionOptions {
    std::span<const DeferredCompletionWrite64> writes{};
    DeferredCompletionPublishFn publishWrite = nullptr;
    CompletionCallback onGpuComplete{};
    DeferredPublicationPoint publication{};
    bool waitForCpuVisibility = false;
};

struct ScarlettSubmissionWaitProfile {
    std::atomic<UINT64> queueContentions{0};
    std::atomic<UINT64> queueWaitTicks{0};
    std::atomic<UINT64> maxQueueWaitTicks{0};
    std::atomic<UINT64> fenceWaits{0};
    std::atomic<UINT64> fenceWaitTicks{0};
    std::atomic<UINT64> maxFenceWaitTicks{0};
    std::atomic<UINT64> asyncCompletionBatches{0};
    std::atomic<UINT64> asyncWritesPublished{0};
    std::atomic<UINT64> asyncWritesCancelled{0};
    std::atomic<UINT64> asyncWritesFailed{0};
    std::atomic<UINT64> asyncCallbacksExecuted{0};
    std::atomic<UINT64> proactiveRetireWakeups{0};
    std::atomic<UINT64> coalescedExternalFenceSignals{0};
    std::atomic<UINT64> workerRetiredBatches{0};
    std::atomic<UINT64> workerRetiredObjects{0};
    std::atomic<UINT64> workerCompletionTicks{0};
    std::atomic<UINT64> workerReleaseTicks{0};
    std::atomic<UINT64> workerRecycleTicks{0};
    std::atomic<UINT64> workerRetirePeakChunks{0};
    std::atomic<UINT64> inlineRetiredBatches{0};

    static void Record(std::atomic<UINT64>& count, std::atomic<UINT64>& sum,
                       std::atomic<UINT64>& max, UINT64 elapsed) noexcept
    {
        count.fetch_add(1, std::memory_order_relaxed);
        sum.fetch_add(elapsed, std::memory_order_relaxed);
        UINT64 previous = max.load(std::memory_order_relaxed);
        while (previous < elapsed &&
               !max.compare_exchange_weak(previous, elapsed, std::memory_order_relaxed)) {
        }
    }
};

inline ScarlettSubmissionWaitProfile& GetScarlettSubmissionWaitProfile() noexcept
{
    static ScarlettSubmissionWaitProfile profile{};
    return profile;
}

// Xbox GDK queue extensions:
//   0x118 ExecuteCommandListsX(count, lists, frameToken, flags)
//   0xB8  SuspendX(flags=0) / 0xC0 ResumeX()
// This helper takes translated native lists and owns its own completion fence.
class ScarlettCommandSubmission {
public:
    using SubmissionTimings = pc_compat::SubmissionTimings;

    explicit ScarlettCommandSubmission(ID3D12CommandQueue* queue, bool decayBetweenLists = false) noexcept
        : queue_(queue), decayBetweenLists_(decayBetweenLists),
          asyncRetire_(new (std::nothrow) AsyncRetireState())
    {
        if (asyncRetire_) {
            asyncRetire_->owner = this;
            asyncRetire_->wakeEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            asyncRetire_->fenceEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }
        RegisterLiveInstance();
    }

    ~ScarlettCommandSubmission()
    {
        UnregisterLiveInstance();
        if (asyncRetire_) {
            std::lock_guard<std::mutex> rlock(asyncRetire_->retireMutex);
            asyncRetire_->harvestDisabled = true;
            if (asyncRetire_->wakeEvent) {
                ::SetEvent(asyncRetire_->wakeEvent);
            }
        }
        std::vector<Batch> inlineFallback;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (pending_ && !pending_->empty() && SUCCEEDED(CollectLocked(inlineFallback)) && !pending_->empty()) {
                HRESULT hr = pending_->back().value ? S_OK : SignalMarker();
                const UINT64 waitValue = pending_->back().value;
                Microsoft::WRL::ComPtr<ID3D12Fence> waitFence = fence_;
                if (SUCCEEDED(hr) && waitFence && waitValue != 0) {
                    lock.unlock();
                    hr = WaitForGpuMarker(waitFence.Get(), waitValue);
                    lock.lock();
                }
                const HRESULT collectHr = CollectLocked(inlineFallback);
                if ((FAILED(hr) || FAILED(collectHr)) && pending_ && !pending_->empty()) {
                    // A live queue may still use these references after an unsuccessful
                    // teardown. Leave them alive until process exit in this error path.
                    for (auto& batch : *pending_) {
                        SubPendingDeferredWrites(batch.deferredWrites.size());
                        batch.deferredWrites.clear();
                        batch.onGpuComplete.Reset();
                        batch.publication.Complete(FAILED(hr) ? hr : collectHr);
                        batch.publication = {};
                        static_cast<void>(batch.singleObject.Detach());
                        for (auto& object : batch.objects) {
                            static_cast<void>(object.Detach());
                        }
                    }
                    pendingKeepAliveObjects_ = 0;
                    unmarkedExternalFences_ = 0;
                    static_cast<void>(queue_.Detach());
                    static_cast<void>(fence_.Detach());
                    static_cast<void>(diagnosticProgressFence_.Detach());
                    OutputDebugStringA("ScarlettCommandSubmission: could not retire outstanding GPU work\n");
                }
            }
        }
        ExecuteAndReleaseBatches(inlineFallback);
        StopRetireWorker();
    }

    // All lists must be closed, desktop lists created for this queue's type.
    // Supply any allocator/resource COM references whose ownership is handed
    // to this queue in keepAlive. A retained allocator must also stay unreset
    // until completion. The optional value belongs to this helper's fence.
    HRESULT Execute(UINT count, ID3D12CommandList* const* lists,
                    UINT64* completionValue = nullptr,
                    std::span<IUnknown* const> keepAlive = {},
                    bool listDevicesPrevalidated = false,
                    bool keepAliveAlreadyDeduplicated = false,
                    SubmissionTimings* timings = nullptr,
                    bool* nativeExecuted = nullptr,
                    UINT commonPrologueCount = 0)
    {
        DeferredCompletionOptions noCompletion{};
        return ExecuteWithCompletion(
            count, lists, std::move(noCompletion), completionValue,
            keepAlive, listDevicesPrevalidated, keepAliveAlreadyDeduplicated, timings,
            nativeExecuted, commonPrologueCount);
    }

    // Submit translated lists with optional GPU-completion callbacks and deferred
    // 64-bit writebacks. By default (waitForCpuVisibility == false), completion work
    // runs asynchronously on the fence-completion worker in strict submission FIFO
    // order after the GPU reaches this batch's fence marker, while keepAlive COM
    // objects remain alive. Callers that require immediate CPU visibility before
    // returning can set completion.waitForCpuVisibility = true.
    HRESULT ExecuteWithCompletion(UINT count, ID3D12CommandList* const* lists,
                                  DeferredCompletionOptions&& completion,
                                  UINT64* completionValue = nullptr,
                                  std::span<IUnknown* const> keepAlive = {},
                                  bool listDevicesPrevalidated = false,
                                  bool keepAliveAlreadyDeduplicated = false,
                                  SubmissionTimings* timings = nullptr,
                                  bool* nativeExecuted = nullptr,
                                  UINT commonPrologueCount = 0)
    {
        if (nativeExecuted) *nativeExecuted = false;
        if (completionValue) {
            *completionValue = 0;
        }
        if (!count || !lists || commonPrologueCount >= count) {
            return E_INVALIDARG;
        }

        // Any batches that could not be handed off to the background worker are
        // processed and released after mutex_ is unlocked.
        std::vector<Batch> inlineFallback;
        Batch batch;
        const auto publicationStatus = completion.waitForCpuVisibility ? completion.publication.status : nullptr;
        const bool hasCompletionWork =
            !completion.writes.empty() || static_cast<bool>(completion.onGpuComplete) || static_cast<bool>(completion.publication);
        bool batchPrepared = false;

        // Once device identity and queue type are cached, validate lists and retain
        // keepAlive references outside mutex_ so GetDevice() and COM AddRefs do not
        // serialize concurrent submissions on this queue.
        if (deviceReady_.load(std::memory_order_acquire) &&
            !suspended_.load(std::memory_order_acquire)) {
            const uint64_t prepStart = timings ? QueryTicks() : 0ull;
            const HRESULT prepHr =
                PrepareBatch(count, lists, keepAlive, batch,
                             listDevicesPrevalidated, keepAliveAlreadyDeduplicated,
                             completion.writes, completion.publishWrite);
            if (timings) {
                const uint64_t prepEnd = QueryTicks();
                if (prepEnd >= prepStart) {
                    timings->prepTicks += (prepEnd - prepStart);
                }
            }
            if (FAILED(prepHr)) {
                const uint64_t lockStart = timings ? QueryTicks() : 0ull;
                const auto lock = LockQueue();
                if (timings) {
                    const uint64_t lockEnd = QueryTicks();
                    if (lockEnd >= lockStart) {
                        timings->lockWaitTicks += (lockEnd - lockStart);
                    }
                }
                const uint64_t statusStart = timings ? QueryTicks() : 0ull;
                const HRESULT activeHr = ActiveStatus();
                if (timings) {
                    const uint64_t statusEnd = QueryTicks();
                    if (statusEnd >= statusStart) {
                        timings->activeStatusTicks += (statusEnd - statusStart);
                    }
                }
                return FAILED(activeHr) ? activeHr : prepHr;
            }
            batchPrepared = true;
        }

        struct InlineFallbackGuard {
            ScarlettCommandSubmission* owner;
            std::vector<Batch>& batches;
            SubmissionTimings* timings;
            ~InlineFallbackGuard() noexcept
            {
                if (!batches.empty()) {
                    const auto start = timings ? QueryTicks() : 0ull;
                    owner->ExecuteAndReleaseBatches(batches);
                    if (timings) timings->inlineRetireTicks += QueryTicks() - start;
                }
            }
        } fallbackGuard{this, inlineFallback, timings};

        const uint64_t lockStart = timings ? QueryTicks() : 0ull;
        auto lock = LockQueue();
        if (timings) {
            const uint64_t lockEnd = QueryTicks();
            if (lockEnd >= lockStart) {
                timings->lockWaitTicks += (lockEnd - lockStart);
            }
        }
        const uint64_t statusStart = timings ? QueryTicks() : 0ull;
        HRESULT hr = ActiveStatus();
        if (timings) {
            const uint64_t statusEnd = QueryTicks();
            if (statusEnd >= statusStart) {
                timings->activeStatusTicks += (statusEnd - statusStart);
            }
        }
        if (FAILED(hr)) {
            return hr;
        }
        hr = EnsureFence();
        if (FAILED(hr)) {
            return hr;
        }
        hr = CollectLocked(inlineFallback, /*checkDeviceRemoved=*/false, timings);
        if (FAILED(hr)) {
            return hr;
        }
        if (lastAttemptedValue_ == kMaxFenceValue) {
            return E_BOUNDS;
        }

        if (!batchPrepared) {
            const uint64_t prepStart = timings ? QueryTicks() : 0ull;
            hr = PrepareBatch(count, lists, keepAlive, batch,
                              listDevicesPrevalidated, keepAliveAlreadyDeduplicated,
                              completion.writes, completion.publishWrite);
            if (timings) {
                const uint64_t prepEnd = QueryTicks();
                if (prepEnd >= prepStart) {
                    timings->prepTicks += (prepEnd - prepStart);
                }
            }
            if (FAILED(hr)) {
                return hr;
            }
        }

        // Reset permits recording while the previous execution is in flight,
        // but D3D12 requires that execution to finish before resubmission.
        // Release mutex_ while blocking on GPU so other threads on this queue
        // (PresentX, Signal, Wait, independent Execute) do not stall behind us.
        for (;;) {
            UINT64 reuseFence = 0;
            for (UINT i = 0; i < count; ++i) {
                const auto previous = inFlightLists_.find(lists[i]);
                if (previous != inFlightLists_.end()) {
                    reuseFence = (std::max)(reuseFence, previous->second);
                }
            }
            if (reuseFence == 0) {
                break;
            }
            // A failed Signal does not undo the ExecuteCommandLists call.
            // A new successful marker covers that earlier execution too.
            if (reuseFence > lastSignaledValue_) {
                hr = SignalMarker();
                if (FAILED(hr)) {
                    return hr;
                }
                reuseFence = lastSignaledValue_;
            }
            Microsoft::WRL::ComPtr<ID3D12Fence> waitFence = fence_;
            lock.unlock();
            UINT64 waitTicks = 0;
            hr = WaitForGpuMarker(waitFence.Get(), reuseFence, timings ? &waitTicks : nullptr);
            if (timings) timings->reuseFenceWaitTicks += waitTicks;
            if (FAILED(hr)) {
                return hr;
            }
            lock.lock();
            hr = ActiveStatus();
            if (FAILED(hr)) {
                return hr;
            }
            hr = CollectLocked(inlineFallback, /*checkDeviceRemoved=*/false, timings);
            if (FAILED(hr)) {
                return hr;
            }
            if (lastAttemptedValue_ == kMaxFenceValue) {
                return E_BOUNDS;
            }
        }

        // Collection has already sampled the native fence. An empty pending
        // queue means the tracked native work drained before this enqueue.
        const bool drainedBeforeSubmit = timings && lastSignaledValue_ != 0 &&
            (!pending_ || pending_->empty());
        batch.onGpuComplete = std::move(completion.onGpuComplete);
        batch.publication = std::move(completion.publication);
        const std::size_t addedKeepAlive = batch.KeepAliveCount();
        const std::size_t addedDeferredWrites = batch.deferredWrites.size();
        try {
            for (UINT i = 0; i < count; ++i) {
                inFlightLists_.try_emplace(lists[i], 0);
            }
            Pending().push_back(std::move(batch));
        } catch (const std::bad_alloc&) {
            completion.onGpuComplete = std::move(batch.onGpuComplete);
            completion.publication = std::move(batch.publication);
            EraseUnsubmittedLists(count, lists);
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            completion.onGpuComplete = std::move(batch.onGpuComplete);
            completion.publication = std::move(batch.publication);
            EraseUnsubmittedLists(count, lists);
            return E_OUTOFMEMORY;
        }
        pendingKeepAliveObjects_ += addedKeepAlive;
        AddPendingDeferredWrites(addedDeferredWrites);
        for (UINT i = 0; i < count; ++i) {
            inFlightLists_.find(lists[i])->second = lastAttemptedValue_ + 1;
        }

        sync_diag::Note(sync_diag::NativeSubmit, sync_diag::Ptr(queue_.Get()),
            sync_diag::Ptr(fence_.Get()), lastAttemptedValue_ + 1, count,
            sync_diag::Ptr(lists[0]), sync_diag::Ptr(lists[count - 1]), commonPrologueCount);
        const uint64_t execStart = timings ? QueryTicks() : 0ull;
        // Diagnostic markers have their own fence and never participate in
        // resource retirement, title signals or the global write ordering.
        const bool traceProgress = hasCompletionWork && count > 1u &&
            sync_diag::ActiveRing() && EnsureDiagnosticProgressFence();
        const auto progress = [&](UINT first, UINT length) noexcept {
            if (!traceProgress || diagnosticProgressValue_ == kMaxFenceValue) return;
            const UINT64 value = ++diagnosticProgressValue_;
            const HRESULT signal = queue_->Signal(diagnosticProgressFence_.Get(), value);
            if (SUCCEEDED(signal)) sync_diag::Note(sync_diag::NativeListProgress,
                sync_diag::Ptr(fence_.Get()), lastAttemptedValue_ + 1,
                sync_diag::Ptr(diagnosticProgressFence_.Get()), value,
                sync_diag::Ptr(lists[first + length - 1]), first, length);
        };
        UINT nativeCalls = 1;
        if (decayBetweenLists_ && count > 1u) {
            // Translated lists rely on implicit promotion from COMMON.
            // Only prologues that explicitly restore their buffers to COMMON
            // can share a native call with the first consumer.
            const UINT firstGroup = commonPrologueCount + 1;
            queue_->ExecuteCommandLists(firstGroup, lists);
            progress(0, firstGroup);
            for (UINT i = firstGroup; i < count; ++i) {
                queue_->ExecuteCommandLists(1u, lists + i);
                progress(i, 1);
            }
            nativeCalls = count - commonPrologueCount;
        } else {
            queue_->ExecuteCommandLists(count, lists);
            progress(0, count);
        }
        if (timings) {
            timings->nativeCalls += nativeCalls;
            ++timings->nativeBatches;
            timings->drainedBatches += drainedBeforeSubmit ? 1u : 0u;
            timings->batchedPrologues += commonPrologueCount;
            const uint64_t execEnd = QueryTicks();
            if (execEnd >= execStart) {
                timings->nativeExecTicks += (execEnd - execStart);
            }
        }
        if (nativeExecuted) *nativeExecuted = true;
        // ExecuteCommandLists is void. This status reports the fence enqueue,
        // or a device failure, rather than an independent execute HRESULT.
        // If Signal fails, the batch stays retained and the next successful
        // marker also covers it. Treat this batch as already handed off.
        const uint64_t sigStart = timings ? QueryTicks() : 0ull;
        hr = SignalMarker();
        if (timings) {
            const uint64_t sigEnd = QueryTicks();
            if (sigEnd >= sigStart) {
                timings->signalTicks += (sigEnd - sigStart);
            }
        }
        const UINT64 submittedValue = SUCCEEDED(hr) ? lastSignaledValue_ : 0ull;
        if (SUCCEEDED(hr) && completionValue) {
            *completionValue = submittedValue;
        }
        if (SUCCEEDED(hr) && hasCompletionWork && !completion.waitForCpuVisibility) {
            GetScarlettSubmissionWaitProfile().asyncCompletionBatches.fetch_add(
                1ull, std::memory_order_relaxed);
        }
        const bool needWakeWatcher = SyncFenceWatcherLocked(!hasCompletionWork);
        const UINT64 marker = lastAttemptedValue_;
        lock.unlock();
        if (needWakeWatcher) {
            WakeFenceWatcher();
        }
        if (SUCCEEDED(hr) && hasCompletionWork && completion.waitForCpuVisibility && submittedValue != 0) {
            const uint64_t defStart = timings ? QueryTicks() : 0ull;
            UINT64 waitTicks = 0;
            hr = WaitForCompletion(submittedValue, &waitTicks);
            if (SUCCEEDED(hr)) {
                hr = Collect();
            }
            if (SUCCEEDED(hr) && publicationStatus) {
                hr = publicationStatus->load(std::memory_order_acquire);
            }
            if (timings) {
                const uint64_t defEnd = QueryTicks();
                if (defEnd >= defStart) {
                    timings->deferredCompletionTicks += (defEnd - defStart);
                }
            }
        }
        static std::atomic<uint64_t> s_execTraceCount{0};
        if (ShouldSampleHotTrace(s_execTraceCount)) {
            Trace("[pc_compat] Scarlett native ExecuteCommandLists queue=%p count=%u first=%p",
                  queue_.Get(), count, lists[0]);
        }
        TraceMarker(marker, hr);
        return hr;
    }

    // Attaches deferred GPU-completion work (callbacks + 64-bit writebacks) to an
    // already-submitted batch identified by completionValue (for example after
    // ScarlettTimestampReadback::SubmitAndPublish called Execute()). Preserves strict
    // submission FIFO order and avoids blocking the CPU unless waitForCpuVisibility is set.
    HRESULT AttachDeferredCompletion(UINT64 completionValue,
                                     DeferredCompletionOptions&& completion,
                                     SubmissionTimings* timings = nullptr)
    {
        const auto publicationStatus = completion.waitForCpuVisibility ? completion.publication.status : nullptr;
        const bool hasCompletionWork =
            !completion.writes.empty() || static_cast<bool>(completion.onGpuComplete) || static_cast<bool>(completion.publication);
        if (!hasCompletionWork) {
            return S_OK;
        }
        if (!completionValue) {
            return E_INVALIDARG;
        }

        std::vector<Batch> inlineFallback;
        struct InlineFallbackGuard {
            ScarlettCommandSubmission* owner;
            std::vector<Batch>& batches;
            SubmissionTimings* timings;
            ~InlineFallbackGuard() noexcept
            {
                if (!batches.empty()) {
                    const auto start = timings ? QueryTicks() : 0ull;
                    owner->ExecuteAndReleaseBatches(batches);
                    if (timings) timings->inlineRetireTicks += QueryTicks() - start;
                }
            }
        } fallbackGuard{this, inlineFallback, timings};

        bool attachedToPending = false;
        bool needWakeWatcher = false;
        {
            auto lock = LockQueue();
            if (!fence_ || completionValue > lastSignaledValue_) {
                return E_INVALIDARG;
            }
            const auto attachToBatch = [&](Batch& dst) -> HRESULT {
                if (completion.publication && dst.publication) return E_INVALIDARG;
                try {
                    if (!completion.writes.empty()) {
                        dst.deferredWrites.insert(
                            dst.deferredWrites.end(),
                            completion.writes.begin(),
                            completion.writes.end());
                        if (completion.publishWrite) {
                            dst.publishWrite = completion.publishWrite;
                        }
                    }
                    if (completion.onGpuComplete) {
                        if (!dst.onGpuComplete) {
                            dst.onGpuComplete = std::move(completion.onGpuComplete);
                        } else {
                            CompletionCallback first = std::move(dst.onGpuComplete);
                            CompletionCallback second = std::move(completion.onGpuComplete);
                            dst.onGpuComplete = CompletionCallback::Create(
                                [f = std::move(first), s = std::move(second)](HRESULT status) mutable noexcept {
                                    return s.RunAndReset(f.RunAndReset(status));
                                });
                        }
                    }
                    if (completion.publication) dst.publication = std::move(completion.publication);
                } catch (const std::bad_alloc&) {
                    return E_OUTOFMEMORY;
                } catch (const std::length_error&) {
                    return E_OUTOFMEMORY;
                }
                return S_OK;
            };

            if (pending_) {
                for (auto it = pending_->rbegin(); it != pending_->rend(); ++it) {
                    if (it->value == completionValue) {
                        const HRESULT attachHr = attachToBatch(*it);
                        if (FAILED(attachHr)) {
                            return attachHr;
                        }
                        AddPendingDeferredWrites(completion.writes.size());
                        attachedToPending = true;
                        break;
                    }
                    if (it->value != 0 && it->value < completionValue) {
                        break;
                    }
                }
            }

            if (attachedToPending) {
                const HRESULT collectHr = CollectLocked(inlineFallback, /*checkDeviceRemoved=*/false, timings);
                needWakeWatcher = SyncFenceWatcherLocked(/*isProactiveRetire=*/false);
                if (FAILED(collectHr)) {
                    return collectHr;
                }
            } else {
                // The batch was already completed and retired out of pending_.
                const UINT64 completed = fence_->GetCompletedValue();
                const HRESULT completionStatus =
                    (completed == kRemovedFenceValue) ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
                if (completed != kRemovedFenceValue && completed < completionValue) {
                    return E_INVALIDARG;
                }
                Batch synthetic;
                synthetic.value = completionValue;
                synthetic.completionStatus = completionStatus;
                const HRESULT attachHr = attachToBatch(synthetic);
                if (FAILED(attachHr)) {
                    return attachHr;
                }
                AddPendingDeferredWrites(synthetic.deferredWrites.size());
                std::vector<Batch> retired;
                try {
                    retired.push_back(std::move(synthetic));
                } catch (const std::bad_alloc&) {
                    SubPendingDeferredWrites(synthetic.deferredWrites.size());
                    return E_OUTOFMEMORY;
                }
                EnqueueRetiredInOrderLocked(std::move(retired), inlineFallback, timings);
            }
        }

        if (!completion.waitForCpuVisibility) {
            GetScarlettSubmissionWaitProfile().asyncCompletionBatches.fetch_add(
                1ull, std::memory_order_relaxed);
            if (needWakeWatcher) {
                WakeFenceWatcher();
            }
            return S_OK;
        }

        const uint64_t defStart = timings ? QueryTicks() : 0ull;
        UINT64 waitTicks = 0;
        HRESULT hr = WaitForCompletion(completionValue, &waitTicks);
        if (SUCCEEDED(hr)) {
            hr = Collect();
        }
        if (SUCCEEDED(hr) && publicationStatus) {
            hr = publicationStatus->load(std::memory_order_acquire);
        }
        if (timings) {
            const uint64_t defEnd = QueryTicks();
            if (defEnd >= defStart) {
                timings->deferredCompletionTicks += (defEnd - defStart);
            }
        }
        return hr;
    }

    HRESULT Collect()
    {
        std::vector<Batch> inlineFallback;
        HRESULT hr = S_OK;
        {
            std::lock_guard lock(mutex_);
            if (!queue_) {
                return E_POINTER;
            }
            if (unmarkedExternalFences_ != 0 && pending_ && !pending_->empty() && !pending_->back().value) {
                const HRESULT sigHr = SignalMarker();
                if (FAILED(sigHr)) {
                    return sigHr;
                }
            }
            hr = CollectLocked(inlineFallback);
        }
        ExecuteAndReleaseBatches(inlineFallback);
        DrainAsyncRetired();
        return hr;
    }

    // Atomically cancels any queued deferred 64-bit completion writes whose
    // [address, address + sizeof(UINT64)) overlaps [startAddr, endAddr) and
    // serializes against any in-progress background completion write. Call before
    // unmapping or recycling title memory ranges to uphold address lifetime safety.
    UINT64 CancelDeferredWritesInRange(UINT64 startAddr, UINT64 endAddr) noexcept
    {
        if (startAddr >= endAddr ||
            pendingDeferredWriteCount_.load(std::memory_order_acquire) == 0ull) {
            return 0ull;
        }
        auto overlaps = [startAddr, endAddr](UINT64 addr) noexcept -> bool {
            if (addr > (std::numeric_limits<UINT64>::max)() - sizeof(UINT64)) {
                return addr < endAddr;
            }
            return addr < endAddr && (addr + sizeof(UINT64)) > startAddr;
        };
        auto stripBatch = [&](Batch& b) noexcept -> UINT64 {
            if (b.deferredWrites.empty()) {
                return 0ull;
            }
            const auto oldSize = b.deferredWrites.size();
            b.deferredWrites.erase(
                std::remove_if(b.deferredWrites.begin(), b.deferredWrites.end(),
                               [&](const DeferredCompletionWrite64& w) noexcept {
                                   return overlaps(w.address);
                               }),
                b.deferredWrites.end());
            return static_cast<UINT64>(oldSize - b.deferredWrites.size());
        };

        UINT64 cancelled = 0ull;
        AsyncRetireState* const st = asyncRetire_.get();
        std::unique_lock<std::mutex> execLock;
        if (st) {
            execLock = std::unique_lock<std::mutex>(st->completionExecMutex);
        }
        {
            std::lock_guard<std::mutex> qlock(mutex_);
            if (pending_) {
                for (auto& batch : *pending_) {
                    cancelled += stripBatch(batch);
                }
            }
        }
        if (st) {
            for (auto& batch : st->activeChunk) {
                cancelled += stripBatch(batch);
            }
            std::lock_guard<std::mutex> rlock(st->retireMutex);
            for (auto& chunk : st->retireQueue) {
                for (auto& batch : chunk) {
                    cancelled += stripBatch(batch);
                }
            }
        }
        if (cancelled != 0ull) {
            SubPendingDeferredWrites(static_cast<std::size_t>(cancelled));
            GetScarlettSubmissionWaitProfile().asyncWritesCancelled.fetch_add(
                cancelled, std::memory_order_relaxed);
        }
        return cancelled;
    }

    // Cancels pending deferred completion writes overlapping [startAddr, endAddr)
    // across all live ScarlettCommandSubmission queues. Fast-path returns immediately
    // without locking when no deferred completion writes are in flight process-wide.
    static UINT64 CancelAllDeferredWritesInRange(UINT64 startAddr, UINT64 endAddr) noexcept
    {
        if (startAddr >= endAddr ||
            GlobalPendingDeferredWrites().load(std::memory_order_acquire) == 0ull) {
            return 0ull;
        }
        auto& reg = GetLiveRegistry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        UINT64 total = 0ull;
        for (ScarlettCommandSubmission* instance : reg.instances) {
            if (instance) {
                total += instance->CancelDeferredWritesInRange(startAddr, endAddr);
            }
        }
        return total;
    }

    HRESULT Wait(UINT64 completionValue)
    {
        const HRESULT hr = WaitForCompletion(completionValue);
        return FAILED(hr) ? hr : Collect();
    }

    // Wait for the given GPU marker without waiting for unrelated host COM
    // destruction. Later submission or explicit Collect retires the batches.
    HRESULT WaitForCompletion(UINT64 completionValue, UINT64* waitTicks = nullptr)
    {
        if (waitTicks) {
            *waitTicks = 0;
        }
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        {
            const auto lock = LockQueue();
            if (!completionValue || completionValue > lastSignaledValue_) {
                return E_INVALIDARG;
            }
            fence = fence_;
        }
        return WaitForGpuMarker(fence.Get(), completionValue, waitTicks);
    }

    // The published pointer remains valid for the submission object's
    // lifetime. Sampling from the scheduler must not acquire the queue lock.
    void SampleDiagnosticProgress() const noexcept
    {
        if (auto* fence = diagnosticProgressPointer_.load(std::memory_order_acquire))
            sync_diag::Note(sync_diag::NativeProgressSample, sync_diag::Ptr(fence),
                fence->GetCompletedValue());
    }

    Microsoft::WRL::ComPtr<ID3D12Fence> ReferenceCompletionFence()
    {
        const auto lock = LockQueue();
        return fence_;
    }

    // ExecuteCommandLists is void: a failed marker does not undo execution.
    // Return the reserved retirement point even if Signal did not succeed.
    // A later successful marker covers it; until then callers must not reset
    // the allocator or resubmit this native list on another queue.
    Microsoft::WRL::ComPtr<ID3D12Fence> ReferencePendingListRetirement(
        ID3D12CommandList* list, UINT64& value)
    {
        const auto lock = LockQueue();
        const auto it = inFlightLists_.find(list);
        value = it == inFlightLists_.end() ? 0ull : it->second;
        if (!value) return {};
        return fence_;
    }

    UINT64 TimestampFrequencyHz() const noexcept
    {
        UINT64 frequency = timestampFrequencyHz_.load(std::memory_order_relaxed);
        if (!frequency && queue_) {
            if (FAILED(queue_->GetTimestampFrequency(&frequency))) {
                return 0;
            }
            timestampFrequencyHz_.store(frequency, std::memory_order_relaxed);
        }
        return frequency;
    }

    HRESULT Drain()
    {
        std::vector<Batch> inlineFallback;
        HRESULT hr = S_OK;
        {
            std::unique_lock lock(mutex_);
            hr = DrainLocked(lock, inlineFallback);
        }
        ExecuteAndReleaseBatches(inlineFallback);
        DrainAsyncRetired();
        return hr;
    }

    // Desktop suspension drains the queue, then gates further work through
    // this helper. Route the native parts of PresentX/Signal through
    // WithActiveQueue if they share this lifecycle.
    HRESULT Suspend(UINT flags)
    {
        if (flags) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        std::vector<Batch> inlineFallback;
        HRESULT hr = S_OK;
        {
            std::unique_lock lock(mutex_);
            if (suspendInProgress_) {
                return DXGI_ERROR_WAS_STILL_DRAWING;
            }
            if (!suspended_.load(std::memory_order_relaxed)) {
                // Gate new submissions before the drain releases mutex_.
                // Other queues and completion workers remain free to progress.
                suspendInProgress_ = true;
                suspended_.store(true, std::memory_order_release);
                hr = DrainLocked(lock, inlineFallback, 5000u);
                if (FAILED(hr)) {
                    suspended_.store(false, std::memory_order_release);
                }
                suspendInProgress_ = false;
            }
        }
        ExecuteAndReleaseBatches(inlineFallback);
        if (SUCCEEDED(hr)) DrainAsyncRetired();
        return hr;
    }

    HRESULT Resume()
    {
        std::lock_guard lock(mutex_);
        if (!queue_) {
            return E_POINTER;
        }
        if (suspendInProgress_) {
            return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        suspended_.store(false, std::memory_order_release);
        return device_ ? device_->GetDeviceRemovedReason() : S_OK;
    }

    // The callback runs under the queue lock and must not reenter this helper.
    template <typename Operation>
    HRESULT WithActiveQueue(Operation&& operation)
    {
        const auto lock = LockQueue();
        const HRESULT hr = ActiveStatus();
        return FAILED(hr) ? hr : std::forward<Operation>(operation)(queue_.Get());
    }

    HRESULT SignalExternalFence(ID3D12Fence* fence, UINT64 value)
    {
        return EnqueueExternalFence<&ID3D12CommandQueue::Signal, /*kCoalesceMarker=*/false>(fence, value);
    }

    HRESULT WaitExternalFence(ID3D12Fence* fence, UINT64 value)
    {
        return EnqueueExternalFence<&ID3D12CommandQueue::Wait, /*kCoalesceMarker=*/true>(fence, value);
    }

private:
    template <auto Operation, bool kCoalesceMarker>
    HRESULT EnqueueExternalFence(ID3D12Fence* fence, UINT64 value)
    {
        if (!fence) {
            return E_POINTER;
        }
        std::vector<Batch> inlineFallback;
        struct InlineFallbackGuard {
            ScarlettCommandSubmission* owner;
            std::vector<Batch>& batches;
            ~InlineFallbackGuard() noexcept
            {
                if (!batches.empty()) {
                    owner->ExecuteAndReleaseBatches(batches);
                }
            }
        } fallbackGuard{this, inlineFallback};
        auto lock = LockQueue();
        HRESULT hr = ActiveStatus();
        if (SUCCEEDED(hr)) {
            hr = EnsureFence();
        }
        if (SUCCEEDED(hr)) {
            hr = CollectLocked(inlineFallback, /*checkDeviceRemoved=*/false);
        }
        if (FAILED(hr)) {
            return hr;
        }
        if (lastAttemptedValue_ == kMaxFenceValue) {
            return E_BOUNDS;
        }
        try {
            Batch batch;
            batch.singleObject = fence;
            Pending().push_back(std::move(batch));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
        pendingKeepAliveObjects_ += 1u;
        if constexpr (kCoalesceMarker) {
            if (sync_diag::ActiveRing()) {
                const auto completed = fence->GetCompletedValue();
                if (completed < value || completed == kRemovedFenceValue)
                    sync_diag::Note(sync_diag::NativeWait, sync_diag::Ptr(queue_.Get()),
                        sync_diag::Ptr(fence_.Get()), lastAttemptedValue_ + 1,
                        sync_diag::Ptr(fence), value, completed);
            }
        }
        hr = (queue_.Get()->*Operation)(fence, value);
        if (FAILED(hr)) {
            Pending().pop_back();
            if (pendingKeepAliveObjects_ > 0u) {
                --pendingKeepAliveObjects_;
            }
            return hr;
        }
        if constexpr (kCoalesceMarker) {
            ++unmarkedExternalFences_;
            if (unmarkedExternalFences_ < kMaxCoalescedExternalFences) {
                GetScarlettSubmissionWaitProfile().coalescedExternalFenceSignals.fetch_add(
                    1ull, std::memory_order_relaxed);
                return S_OK;
            }
        }
        // Keep the fence operation enqueued even if its retirement marker fails.
        hr = SignalMarker();
        const bool needWakeWatcher = SyncFenceWatcherLocked(/*isProactiveRetire=*/true);
        const UINT64 marker = lastAttemptedValue_;
        lock.unlock();
        if (needWakeWatcher) {
            WakeFenceWatcher();
        }
        TraceMarker(marker, hr);
        return hr;
    }

    struct Batch {
        UINT64 value = 0;
        UINT listCount = 0;
        HRESULT completionStatus = S_OK;
        Microsoft::WRL::ComPtr<IUnknown> singleObject;
        std::vector<Microsoft::WRL::ComPtr<IUnknown>> objects;
        std::vector<DeferredCompletionWrite64> deferredWrites;
        DeferredCompletionPublishFn publishWrite = nullptr;
        CompletionCallback onGpuComplete;
        DeferredPublicationPoint publication;

        bool HasCompletionWork() const noexcept
        {
            return !deferredWrites.empty() || static_cast<bool>(onGpuComplete) || static_cast<bool>(publication);
        }

        std::size_t KeepAliveCount() const noexcept
        {
            return objects.size() + (singleObject ? 1u : 0u);
        }
    };

    void EraseUnsubmittedLists(UINT count, ID3D12CommandList* const* lists) noexcept
    {
        for (UINT i = 0; i < count; ++i) {
            const auto found = inFlightLists_.find(lists[i]);
            if (found != inFlightLists_.end() && found->second == 0) {
                inFlightLists_.erase(found);
            }
        }
    }

    struct AsyncRetireState {
        ScarlettCommandSubmission* owner = nullptr;
        std::mutex retireMutex;
        std::mutex completionExecMutex;
        std::condition_variable retireIdleCv;
        std::deque<std::vector<Batch>> retireQueue;
        std::vector<Batch> activeChunk;
        std::vector<std::vector<Microsoft::WRL::ComPtr<IUnknown>>> objectVecPool;
        HANDLE wakeEvent = nullptr;
        HANDLE fenceEvent = nullptr;
        UINT64 desiredFenceValue = 0;
        UINT64 armedFenceValue = 0;
        Microsoft::WRL::ComPtr<ID3D12Fence> watchFence;
        std::thread retireWorker;
        std::atomic<bool> retireWorkerStarted{false};
        bool retireStopping = false;
        bool retireInFlight = false;
        bool harvestDisabled = false;
        // Separate COM-release worker so heavy D3D12 resource destruction
        // never stalls GPU completion callbacks or title fence signaling.
        std::mutex releaseMutex;
        std::condition_variable releaseWorkCv;
        std::condition_variable releaseIdleCv;
        std::deque<std::vector<Batch>> releaseQueue;
        std::thread releaseWorker;
        std::atomic<bool> releaseWorkerStarted{false};
        bool releaseStopping = false;
        bool releaseInFlight = false;
    };

    static constexpr UINT64 kRemovedFenceValue = (std::numeric_limits<UINT64>::max)();
    static constexpr UINT64 kMaxFenceValue = kRemovedFenceValue - 1;
    static constexpr std::size_t kMaxQueuedRetiredChunks = 256u;
    static constexpr std::size_t kMaxQueuedReleaseChunks = 256u;
    static constexpr std::size_t kMaxCoalescedExternalFences = 8u;
    static constexpr std::size_t kProactiveRetireKeepAliveThreshold = 256u;
    static constexpr std::size_t kProactiveRetireBatchThreshold = 8u;
    static constexpr std::size_t kMaxPooledObjectVectors = 16u;
    static constexpr std::size_t kMaxPooledObjectVectorCapacity = 2048u;

    static uint64_t QueryTicks() noexcept
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart > 0 ? static_cast<uint64_t>(now.QuadPart) : 0ull;
    }

    static bool WriteQwordSeh(UINT64 resolvedAddress, UINT64 value) noexcept
    {
        __try {
            *reinterpret_cast<volatile UINT64*>(static_cast<UINT_PTR>(resolvedAddress)) = value;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool DefaultPublishDeferredWrite64(UINT64 resolvedAddress, UINT64 value) noexcept
    {
        if (!resolvedAddress || (resolvedAddress % alignof(UINT64)) != 0 ||
            resolvedAddress > (std::numeric_limits<UINT64>::max)() - (sizeof(UINT64) - 1u)) {
            return false;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        const auto* ptr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(resolvedAddress));
        if (!::VirtualQuery(ptr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0 || mbi.RegionSize < sizeof(UINT64)) {
            return false;
        }
        const DWORD baseProtect = mbi.Protect & 0xFFu;
        if (baseProtect != PAGE_READWRITE && baseProtect != PAGE_EXECUTE_READWRITE) {
            return false;
        }
        const auto base = reinterpret_cast<UINT64>(mbi.BaseAddress);
        if (resolvedAddress < base || (resolvedAddress - base) > (mbi.RegionSize - sizeof(UINT64))) {
            return false;
        }
        return WriteQwordSeh(resolvedAddress, value);
    }

    static HRESULT WaitForGpuMarker(ID3D12Fence* fence, UINT64 completionValue,
                                    UINT64* waitTicks = nullptr, DWORD timeout = INFINITE)
    {
        const HRESULT initial = CheckFenceProgress(fence, completionValue);
        if (initial != S_FALSE) return initial;
        const UINT64 start = QueryTicks();
        const HRESULT hr = WaitForFenceProgress(fence, completionValue, timeout);
        const UINT64 elapsed = QueryTicks() - start;
        auto& profile = GetScarlettSubmissionWaitProfile();
        ScarlettSubmissionWaitProfile::Record(profile.fenceWaits, profile.fenceWaitTicks,
                                              profile.maxFenceWaitTicks, elapsed);
        if (waitTicks) *waitTicks = elapsed;
        return hr;
    }

    std::unique_lock<std::mutex> LockQueue()
    {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) {
            const UINT64 start = QueryTicks();
            lock.lock();
            auto& profile = GetScarlettSubmissionWaitProfile();
            ScarlettSubmissionWaitProfile::Record(profile.queueContentions, profile.queueWaitTicks,
                                                  profile.maxQueueWaitTicks, QueryTicks() - start);
        }
        return lock;
    }

    static bool IsProcessShuttingDown() noexcept
    {
        using RtlDllShutdownInProgressFn = BOOLEAN(WINAPI*)();
        static const RtlDllShutdownInProgressFn s_fn = []() noexcept -> RtlDllShutdownInProgressFn {
            const HMODULE hNt = ::GetModuleHandleW(L"ntdll.dll");
            return hNt
                ? reinterpret_cast<RtlDllShutdownInProgressFn>(
                      ::GetProcAddress(hNt, "RtlDllShutdownInProgress"))
                : nullptr;
        }();
        return s_fn != nullptr && s_fn() != 0;
    }

    struct LiveRegistry {
        std::mutex mutex;
        std::vector<ScarlettCommandSubmission*> instances;
    };

    static LiveRegistry& GetLiveRegistry() noexcept
    {
        static LiveRegistry* const s_registry = new LiveRegistry();
        return *s_registry;
    }

    static std::atomic<UINT64>& GlobalPendingDeferredWrites() noexcept
    {
        static std::atomic<UINT64> s_total{0ull};
        return s_total;
    }

    void RegisterLiveInstance() noexcept
    {
        if (IsProcessShuttingDown()) {
            return;
        }
        auto& reg = GetLiveRegistry();
        try {
            std::lock_guard<std::mutex> lock(reg.mutex);
            reg.instances.push_back(this);
        } catch (...) {
        }
    }

    void UnregisterLiveInstance() noexcept
    {
        if (IsProcessShuttingDown()) {
            return;
        }
        auto& reg = GetLiveRegistry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        auto& v = reg.instances;
        v.erase(std::remove(v.begin(), v.end(), this), v.end());
    }

    void AddPendingDeferredWrites(std::size_t count) noexcept
    {
        if (count == 0u) {
            return;
        }
        const UINT64 delta = static_cast<UINT64>(count);
        pendingDeferredWriteCount_.fetch_add(delta, std::memory_order_release);
        GlobalPendingDeferredWrites().fetch_add(delta, std::memory_order_release);
    }

    void SubPendingDeferredWrites(std::size_t count) noexcept
    {
        if (count == 0u) {
            return;
        }
        const UINT64 delta = static_cast<UINT64>(count);
        auto subClamped = [delta](std::atomic<UINT64>& target) noexcept {
            UINT64 cur = target.load(std::memory_order_relaxed);
            for (;;) {
                const UINT64 next = (cur >= delta) ? (cur - delta) : 0ull;
                if (target.compare_exchange_weak(cur, next, std::memory_order_release, std::memory_order_relaxed)) {
                    break;
                }
            }
        };
        subClamped(pendingDeferredWriteCount_);
        subClamped(GlobalPendingDeferredWrites());
    }

    void AcquirePooledObjectVector(std::vector<Microsoft::WRL::ComPtr<IUnknown>>& out) const noexcept
    {
        AsyncRetireState* const st = asyncRetire_.get();
        if (!st || IsProcessShuttingDown()) {
            return;
        }
        std::lock_guard<std::mutex> lock(st->retireMutex);
        if (!st->objectVecPool.empty()) {
            out = std::move(st->objectVecPool.back());
            st->objectVecPool.pop_back();
            out.clear();
        }
    }

    static bool RetireProfileEnabled() noexcept
    {
        static const bool enabled = [] {
            const DWORD saved = ::GetLastError();
            wchar_t value[2]{};
            const bool result = ::GetEnvironmentVariableW(L"PC_COMPAT_D3D12_PHASE_PROFILE", value, 2) == 1 && value[0] == L'1';
            ::SetLastError(saved);
            return result;
        }();
        return enabled;
    }

    static void RecycleObjectVectors(AsyncRetireState* st, std::vector<Batch>& chunk,
                                     bool profileWorker = false) noexcept
    {
        if (!st || IsProcessShuttingDown()) {
            if (st && st->owner) {
                for (auto& batch : chunk) {
                    st->owner->SubPendingDeferredWrites(batch.deferredWrites.size());
                }
            }
            chunk.clear();
            return;
        }
        // At most sixteen vectors can enter the pool. Avoid a fresh heap allocation
        // for the temporary list of reusable vectors on every retired chunk.
        std::array<std::vector<Microsoft::WRL::ComPtr<IUnknown>>, kMaxPooledObjectVectors> recycled;
        size_t recycledCount = 0;
        UINT64 releaseTicks = 0;
        const UINT64 recycleStart = profileWorker ? QueryTicks() : 0ull;
        for (auto& batch : chunk) {
            const UINT64 releaseStart = profileWorker ? QueryTicks() : 0ull;
            batch.singleObject.Reset();
            if (profileWorker) releaseTicks += QueryTicks() - releaseStart;
            if (st->owner) {
                st->owner->SubPendingDeferredWrites(batch.deferredWrites.size());
            }
            batch.deferredWrites.clear();
            batch.onGpuComplete.Reset();
            batch.publication = {};
            const UINT64 objectsStart = profileWorker ? QueryTicks() : 0ull;
            batch.objects.clear();
            if (profileWorker) releaseTicks += QueryTicks() - objectsStart;
            if (batch.objects.capacity() > 0u &&
                batch.objects.capacity() <= kMaxPooledObjectVectorCapacity &&
                recycledCount < recycled.size()) {
                recycled[recycledCount++] = std::move(batch.objects);
            }
        }
        chunk.clear();
        if (recycledCount != 0) {
            std::lock_guard<std::mutex> lock(st->retireMutex);
            if (!st->retireStopping) {
                for (size_t i = 0; i < recycledCount; ++i) {
                    if (st->objectVecPool.size() >= kMaxPooledObjectVectors) {
                        break;
                    }
                    try {
                        st->objectVecPool.push_back(std::move(recycled[i]));
                    } catch (...) {
                        break;
                    }
                }
            }
        }
        if (profileWorker) {
            // Include freeing the unpooled vector allocations in recycle time.
            for (size_t i = 0; i < recycledCount; ++i) {
                std::vector<Microsoft::WRL::ComPtr<IUnknown>>{}.swap(recycled[i]);
            }
            const auto elapsed = QueryTicks() - recycleStart;
            auto& profile = GetScarlettSubmissionWaitProfile();
            profile.workerReleaseTicks.fetch_add(releaseTicks, std::memory_order_relaxed);
            profile.workerRecycleTicks.fetch_add(elapsed - (std::min)(elapsed, releaseTicks), std::memory_order_relaxed);
        }
    }

    static void PublishBatchDeferredWritesLocked(ScarlettCommandSubmission* owner, Batch& batch) noexcept
    {
        if (batch.deferredWrites.empty()) {
            return;
        }
        const std::size_t writeCount = batch.deferredWrites.size();
        if (FAILED(batch.completionStatus)) {
            batch.deferredWrites.clear();
            if (owner) {
                owner->SubPendingDeferredWrites(writeCount);
            }
            return;
        }
        const DeferredCompletionPublishFn publishFn =
            batch.publishWrite ? batch.publishWrite : &DefaultPublishDeferredWrite64;
        UINT64 published = 0ull;
        UINT64 failed = 0ull;
        for (const auto& item : batch.deferredWrites) {
            if (publishFn(item.address, item.value)) {
                ++published;
            } else {
                ++failed;
            }
        }
        MemoryBarrier();
        batch.deferredWrites.clear();
        if (owner) {
            owner->SubPendingDeferredWrites(writeCount);
        }
        auto& profile = GetScarlettSubmissionWaitProfile();
        if (published != 0ull) {
            profile.asyncWritesPublished.fetch_add(published, std::memory_order_relaxed);
        }
        if (failed != 0ull) {
            profile.asyncWritesFailed.fetch_add(failed, std::memory_order_relaxed);
            batch.completionStatus = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        }
    }

    // Both inline fallback and the retire worker use the same publication order.
    static void CompleteBatch(ScarlettCommandSubmission* owner, AsyncRetireState* st, Batch& batch) noexcept
    {
        if (batch.publication && sync_diag::ActiveRing()) {
            std::size_t writeCount = 0u;
            if (st) {
                std::lock_guard<std::mutex> execLock(st->completionExecMutex);
                writeCount = batch.deferredWrites.size();
            } else {
                writeCount = batch.deferredWrites.size();
            }
            sync_diag::Note(sync_diag::PublicationBegin,
                sync_diag::Ptr(batch.publication.fence.Get()), batch.publication.value,
                batch.value, writeCount, static_cast<bool>(batch.onGpuComplete));
        }
        if (batch.onGpuComplete) {
            batch.completionStatus = batch.onGpuComplete.RunAndReset(batch.completionStatus);
            GetScarlettSubmissionWaitProfile().asyncCallbacksExecuted.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (st) {
            std::lock_guard<std::mutex> execLock(st->completionExecMutex);
            PublishBatchDeferredWritesLocked(owner, batch);
        } else {
            PublishBatchDeferredWritesLocked(owner, batch);
        }
        batch.completionStatus = batch.publication.Complete(batch.completionStatus);
        if (batch.publication) sync_diag::Note(sync_diag::PublicationEnd,
            sync_diag::Ptr(batch.publication.fence.Get()), batch.publication.value,
            static_cast<UINT32>(batch.completionStatus), batch.value);
    }

    void ExecuteAndReleaseBatches(std::vector<Batch>& batches) noexcept
    {
        if (batches.empty()) {
            return;
        }
        AsyncRetireState* const st = asyncRetire_.get();
        for (auto& batch : batches) CompleteBatch(this, st, batch);
        RecycleObjectVectors(st, batches);
    }

    static bool EnsureWorkerStartedLocked(AsyncRetireState* st) noexcept
    {
        if (st->retireWorker.joinable()) {
            return true;
        }
        if (st->retireStopping || IsProcessShuttingDown() || !st->wakeEvent || !st->fenceEvent) {
            return false;
        }
        try {
            st->retireWorker = std::thread([st]() noexcept { RetireWorkerLoop(st); });
            st->retireWorkerStarted.store(true, std::memory_order_release);
            return true;
        } catch (...) {
            return false;
        }
    }

    static bool EnsureReleaseWorkerStartedLocked(AsyncRetireState* st) noexcept
    {
        if (st->releaseWorker.joinable()) {
            return true;
        }
        if (st->releaseStopping || IsProcessShuttingDown()) {
            return false;
        }
        try {
            st->releaseWorker = std::thread([st]() noexcept { ReleaseWorkerLoop(st); });
            st->releaseWorkerStarted.store(true, std::memory_order_release);
            return true;
        } catch (...) {
            return false;
        }
    }

    static void ReleaseWorkerLoop(AsyncRetireState* st) noexcept
    {
        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            std::vector<Batch> chunk;
            {
                std::unique_lock<std::mutex> lock(st->releaseMutex);
                st->releaseWorkCv.wait(lock, [st]() noexcept {
                    return !st->releaseQueue.empty() || st->releaseStopping;
                });
                if (st->releaseQueue.empty()) {
                    st->releaseInFlight = false;
                    st->releaseIdleCv.notify_all();
                    return;
                }
                chunk = std::move(st->releaseQueue.front());
                st->releaseQueue.pop_front();
                st->releaseInFlight = true;
            }
            RecycleObjectVectors(st, chunk, RetireProfileEnabled());
            {
                std::lock_guard<std::mutex> lock(st->releaseMutex);
                st->releaseInFlight = false;
                if (st->releaseQueue.empty()) {
                    st->releaseIdleCv.notify_all();
                }
            }
        }
    }

    static void EnqueueOrRecycleReleasedChunk(AsyncRetireState* st,
                                              std::vector<Batch>&& chunk,
                                              bool profileWorker) noexcept
    {
        bool hasComObjects = false;
        for (const auto& batch : chunk) {
            if (batch.singleObject || !batch.objects.empty()) {
                hasComObjects = true;
                break;
            }
        }
        if (!hasComObjects || !st || IsProcessShuttingDown()) {
            RecycleObjectVectors(st, chunk, profileWorker);
            return;
        }
        bool pushed = false;
        {
            std::lock_guard<std::mutex> lock(st->releaseMutex);
            if (!st->releaseStopping &&
                st->releaseQueue.size() < kMaxQueuedReleaseChunks &&
                EnsureReleaseWorkerStartedLocked(st)) {
                try {
                    st->releaseQueue.push_back(std::move(chunk));
                    pushed = true;
                } catch (...) {
                }
            }
        }
        if (pushed) {
            st->releaseWorkCv.notify_one();
        } else {
            RecycleObjectVectors(st, chunk, profileWorker);
        }
    }

    // Called while holding mutex_ so retired chunks enter retireQueue strictly in
    // submission FIFO order. Only acquires retireMutex briefly (never releases COM
    // refs or executes completion callbacks while holding either lock).
    void EnqueueRetiredInOrderLocked(std::vector<Batch>&& retired,
                                     std::vector<Batch>& inlineFallback,
                                     SubmissionTimings* timings = nullptr) noexcept
    {
        if (retired.empty()) {
            return;
        }
        const uint64_t handoffStart = timings ? QueryTicks() : 0ull;
        AsyncRetireState* st = asyncRetire_.get();
        bool pushedToWorker = false;
        bool hasCompletion = false;
        for (const auto& b : retired) {
            if (b.HasCompletionWork()) {
                hasCompletion = true;
                break;
            }
        }
        if (st && !IsProcessShuttingDown()) {
            std::lock_guard<std::mutex> lock(st->retireMutex);
            const bool queueHasRoom = hasCompletion || st->retireQueue.size() < kMaxQueuedRetiredChunks;
            if (!st->retireStopping && queueHasRoom && EnsureWorkerStartedLocked(st)) {
                try {
                    const bool wasEmpty = st->retireQueue.empty();
                    st->retireQueue.push_back(std::move(retired));
                    pushedToWorker = true;
                    if (RetireProfileEnabled()) {
                        auto& peak = GetScarlettSubmissionWaitProfile().workerRetirePeakChunks;
                        const UINT64 depth = static_cast<UINT64>(st->retireQueue.size());
                        UINT64 oldPeak = peak.load(std::memory_order_relaxed);
                        while (depth > oldPeak && !peak.compare_exchange_weak(oldPeak, depth, std::memory_order_relaxed)) {}
                    }
                    if (wasEmpty && st->wakeEvent) {
                        ::SetEvent(st->wakeEvent);
                    }
                } catch (...) {
                }
            }
        }
        if (!pushedToWorker) {
            if (RetireProfileEnabled()) {
                GetScarlettSubmissionWaitProfile().inlineRetiredBatches.fetch_add(retired.size(), std::memory_order_relaxed);
            }
            for (auto& b : retired) {
                try {
                    inlineFallback.push_back(std::move(b));
                } catch (...) {
                }
            }
        }
        if (timings) {
            const uint64_t handoffEnd = QueryTicks();
            if (handoffEnd >= handoffStart) {
                timings->retireHandoffTicks += (handoffEnd - handoffStart);
            }
        }
    }

    UINT64 ComputeDesiredWatchFenceLocked() const noexcept
    {
        if (!pending_ || pending_->empty()) {
            return 0ull;
        }
        for (const auto& batch : *pending_) {
            if (batch.value != 0 && batch.HasCompletionWork()) {
                return batch.value;
            }
        }
        if (pendingKeepAliveObjects_ >= kProactiveRetireKeepAliveThreshold ||
            pending_->size() >= kProactiveRetireBatchThreshold) {
            for (const auto& batch : *pending_) {
                if (batch.value != 0) {
                    return batch.value;
                }
            }
        }
        return 0ull;
    }

    // Synchronizes authoritative desiredFenceValue under mutex_ -> retireMutex.
    // Returns true if caller should wake/start the fence watcher after unlocking mutex_.
    bool SyncFenceWatcherLocked(bool isProactiveRetire) noexcept
    {
        AsyncRetireState* const st = asyncRetire_.get();
        if (!st || !fence_ || IsProcessShuttingDown()) {
            return false;
        }
        const UINT64 desired = ComputeDesiredWatchFenceLocked();
        std::lock_guard<std::mutex> rlock(st->retireMutex);
        if (st->retireStopping || st->harvestDisabled) {
            return false;
        }
        const UINT64 prevDesired = st->desiredFenceValue;
        st->desiredFenceValue = desired;
        if (desired == 0ull) {
            st->armedFenceValue = 0ull;
            return false;
        }
        st->watchFence = fence_;
        const bool needWake =
            (st->armedFenceValue == 0ull) || (desired != st->armedFenceValue) || (desired != prevDesired);
        if (needWake && isProactiveRetire) {
            GetScarlettSubmissionWaitProfile().proactiveRetireWakeups.fetch_add(
                1ull, std::memory_order_relaxed);
        }
        return needWake;
    }

    void WakeFenceWatcher() noexcept
    {
        AsyncRetireState* const st = asyncRetire_.get();
        if (!st || IsProcessShuttingDown()) {
            return;
        }
        std::lock_guard<std::mutex> rlock(st->retireMutex);
        if (st->retireStopping || st->harvestDisabled || st->desiredFenceValue == 0ull) {
            return;
        }
        if (EnsureWorkerStartedLocked(st) && st->wakeEvent) {
            ::SetEvent(st->wakeEvent);
        }
    }

    void HarvestCompletedFromWorker() noexcept
    {
        AsyncRetireState* const st = asyncRetire_.get();
        if (!st || IsProcessShuttingDown()) {
            return;
        }
        {
            std::lock_guard<std::mutex> rlock(st->retireMutex);
            if (st->harvestDisabled || st->retireStopping) {
                return;
            }
        }
        std::vector<Batch> inlineFallback;
        {
            std::lock_guard<std::mutex> qlock(mutex_);
            static_cast<void>(CollectLocked(inlineFallback, /*checkDeviceRemoved=*/false));
            static_cast<void>(SyncFenceWatcherLocked(/*isProactiveRetire=*/false));
        }
        if (!inlineFallback.empty()) {
            ExecuteAndReleaseBatches(inlineFallback);
        }
    }

public:
    // Descriptor-table leases are fence-tracked keepAlive objects: their
    // dynamicPool_ slots only return when their batch retires. When the
    // translated dynamic pool cannot satisfy a lease it invokes this drain
    // through DynamicTablePool's pressure callback: harvest every completed
    // batch immediately, then briefly wait for the oldest pending batch's
    // fence marker so GPU completion frees slots instead of failing the
    // resolve (which would bind an empty descriptor table and black out the
    // frame). Bounded to maxWaitMs so a stalled GPU degrades to the existing
    // OOM resolve failure path rather than hanging the recording thread.
    static void DrainAllForDescriptorPoolPressure(UINT64 maxWaitMs = 250u) noexcept
    {
        if (IsProcessShuttingDown()) {
            return;
        }
        LiveRegistry& reg = GetLiveRegistry();
        const UINT64 deadline = ::GetTickCount64() + maxWaitMs;
        std::lock_guard<std::mutex> regLock(reg.mutex);
        auto remainingMs = [deadline]() noexcept -> DWORD {
            const UINT64 now = ::GetTickCount64();
            return (now < deadline) ? static_cast<DWORD>((std::min)(deadline - now, UINT64{0xFFFFFFFEull})) : 0u;
        };
        for (ScarlettCommandSubmission* instance : reg.instances) {
            if (!instance) {
                continue;
            }
            instance->HarvestCompletedFromWorker();
            Microsoft::WRL::ComPtr<ID3D12Fence> fence;
            UINT64 target = 0ull;
            {
                std::lock_guard<std::mutex> qlock(instance->mutex_);
                if (instance->pending_ && !instance->pending_->empty()) {
                    for (const auto& batch : *instance->pending_) {
                        if (batch.value != 0ull) {
                            target = batch.value;
                            break;
                        }
                    }
                    fence = instance->fence_;
                }
            }
            if (!fence || target == 0ull) {
                // HarvestCompletedFromWorker may have just drained pending_ into retireQueue/releaseQueue;
                // wait for those workers to release DynamicTableLease refs before returning.
                instance->DrainAsyncRetiredBounded(remainingMs());
                continue;
            }
            UINT64 completed = fence->GetCompletedValue();
            if (completed == kRemovedFenceValue || completed >= target) {
                // Completion may have arrived after the initial harvest.
                instance->HarvestCompletedFromWorker();
                instance->DrainAsyncRetiredBounded(remainingMs());
                continue;
            }
            while (::GetTickCount64() < deadline) {
                ::Sleep(1u);
                completed = fence->GetCompletedValue();
                if (completed == kRemovedFenceValue || completed >= target) {
                    break;
                }
            }
            instance->HarvestCompletedFromWorker();
            instance->DrainAsyncRetiredBounded(remainingMs());
        }
    }

private:
    static void RetireWorkerLoop(AsyncRetireState* st) noexcept
    {
        // Keep normal priority: RetireWorkerLoop is on the critical latency path for
        // title fence signals and deferred completion writes; heavy COM destruction runs
        // on ReleaseWorkerLoop at THREAD_PRIORITY_BELOW_NORMAL.
        for (;;) {
            bool hasWork = false;
            bool shouldExit = false;
            {
                // Acquire completionExecMutex before retireMutex so CancelDeferredWritesInRange
                // observes zero limbo window between retireQueue and activeChunk.
                std::lock_guard<std::mutex> execLock(st->completionExecMutex);
                std::lock_guard<std::mutex> rlock(st->retireMutex);
                if (!st->retireQueue.empty()) {
                    st->activeChunk = std::move(st->retireQueue.front());
                    st->retireQueue.pop_front();
                    st->retireInFlight = true;
                    hasWork = true;
                } else if (st->retireStopping) {
                    st->retireInFlight = false;
                    st->retireIdleCv.notify_all();
                    shouldExit = true;
                }
            }
            if (shouldExit) {
                return;
            }
            if (hasWork) {
                const bool profileWorker = RetireProfileEnabled();
                const UINT64 completionStart = profileWorker ? QueryTicks() : 0ull;
                UINT64 objects = 0;
                for (auto& batch : st->activeChunk) {
                    if (profileWorker) objects += batch.KeepAliveCount();
                    CompleteBatch(st->owner, st, batch);
                }
                if (profileWorker) {
                    auto& profile = GetScarlettSubmissionWaitProfile();
                    profile.workerRetiredBatches.fetch_add(st->activeChunk.size(), std::memory_order_relaxed);
                    profile.workerRetiredObjects.fetch_add(objects, std::memory_order_relaxed);
                    profile.workerCompletionTicks.fetch_add(QueryTicks() - completionStart, std::memory_order_relaxed);
                }
                std::vector<Batch> toRelease;
                {
                    std::lock_guard<std::mutex> execLock(st->completionExecMutex);
                    toRelease.swap(st->activeChunk);
                }
                // Hand off COM keepAlive destruction before clearing retireInFlight so
                // DrainAsyncRetired observes zero limbo window between retireQueue and releaseQueue.
                EnqueueOrRecycleReleasedChunk(st, std::move(toRelease), profileWorker);
                {
                    std::lock_guard<std::mutex> rlock(st->retireMutex);
                    st->retireInFlight = false;
                    if (st->retireQueue.empty()) {
                        st->retireIdleCv.notify_all();
                    }
                }
                continue;
            }

            // Queue is empty: arm fenceEvent for the earliest pending batch requiring
            // async completion or proactive keepAlive retirement, if any.
            Microsoft::WRL::ComPtr<ID3D12Fence> fenceToArm;
            UINT64 targetToArm = 0ull;
            bool hasArmedFence = false;
            {
                std::lock_guard<std::mutex> rlock(st->retireMutex);
                if (!st->retireQueue.empty() || st->retireStopping) {
                    continue;
                }
                if (!st->harvestDisabled && st->desiredFenceValue != 0ull && st->watchFence) {
                    if (st->armedFenceValue == 0ull || st->desiredFenceValue != st->armedFenceValue) {
                        fenceToArm = st->watchFence;
                        targetToArm = st->desiredFenceValue;
                    } else {
                        hasArmedFence = true;
                    }
                }
            }
            if (fenceToArm && targetToArm != 0ull) {
                const UINT64 completed = fenceToArm->GetCompletedValue();
                if (completed == kRemovedFenceValue || completed >= targetToArm) {
                    if (st->owner) {
                        st->owner->HarvestCompletedFromWorker();
                    }
                    continue;
                }
                ::ResetEvent(st->fenceEvent);
                if (SUCCEEDED(fenceToArm->SetEventOnCompletion(targetToArm, st->fenceEvent))) {
                    std::lock_guard<std::mutex> rlock(st->retireMutex);
                    if (!st->retireStopping && !st->harvestDisabled) {
                        st->armedFenceValue = targetToArm;
                        hasArmedFence = true;
                    }
                } else if (st->owner) {
                    st->owner->HarvestCompletedFromWorker();
                    continue;
                }
            }

            if (hasArmedFence) {
                HANDLE handles[2]{st->wakeEvent, st->fenceEvent};
                const DWORD waitRes = ::WaitForMultipleObjects(2u, handles, FALSE, INFINITE);
                const bool fenceFired = (waitRes == WAIT_OBJECT_0 + 1u) ||
                    (::WaitForSingleObject(st->fenceEvent, 0u) == WAIT_OBJECT_0);
                if (fenceFired) {
                    ::ResetEvent(st->fenceEvent);
                    {
                        std::lock_guard<std::mutex> rlock(st->retireMutex);
                        st->armedFenceValue = 0ull;
                    }
                    if (st->owner) {
                        st->owner->HarvestCompletedFromWorker();
                    }
                }
            } else {
                ::WaitForSingleObject(st->wakeEvent, INFINITE);
            }
        }
    }

    void DrainAsyncRetired() noexcept
    {
        DrainAsyncRetiredBounded(INFINITE);
    }

    void DrainAsyncRetiredBounded(DWORD maxWaitMs) noexcept
    {
        AsyncRetireState* st = asyncRetire_.get();
        if (!st || IsProcessShuttingDown()) {
            return;
        }
        const bool bounded = (maxWaitMs != INFINITE);
        const UINT64 deadline = bounded ? (::GetTickCount64() + static_cast<UINT64>(maxWaitMs)) : 0ull;
        if (st->retireWorkerStarted.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lock(st->retireMutex);
            while (!st->retireQueue.empty() || st->retireInFlight) {
                if (!st->retireWorker.joinable() ||
                    ::WaitForSingleObject(static_cast<HANDLE>(st->retireWorker.native_handle()), 0) != WAIT_TIMEOUT) {
                    std::deque<std::vector<Batch>> leftover;
                    leftover.swap(st->retireQueue);
                    st->retireInFlight = false;
                    lock.unlock();
                    for (auto& chunk : leftover) {
                        ExecuteAndReleaseBatches(chunk);
                    }
                    break;
                }
                if (bounded) {
                    const UINT64 now = ::GetTickCount64();
                    if (now >= deadline) {
                        return;
                    }
                    const UINT64 stepMs = (std::min)(deadline - now, UINT64{50ull});
                    st->retireIdleCv.wait_for(lock, std::chrono::milliseconds(stepMs));
                } else {
                    st->retireIdleCv.wait_for(lock, std::chrono::milliseconds(50));
                }
            }
        }
        if (st->releaseWorkerStarted.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lock(st->releaseMutex);
            while (!st->releaseQueue.empty() || st->releaseInFlight) {
                if (!st->releaseWorker.joinable() ||
                    ::WaitForSingleObject(static_cast<HANDLE>(st->releaseWorker.native_handle()), 0) != WAIT_TIMEOUT) {
                    std::deque<std::vector<Batch>> leftover;
                    leftover.swap(st->releaseQueue);
                    st->releaseInFlight = false;
                    lock.unlock();
                    for (auto& chunk : leftover) {
                        RecycleObjectVectors(st, chunk);
                    }
                    break;
                }
                if (bounded) {
                    const UINT64 now = ::GetTickCount64();
                    if (now >= deadline) {
                        return;
                    }
                    const UINT64 stepMs = (std::min)(deadline - now, UINT64{50ull});
                    st->releaseIdleCv.wait_for(lock, std::chrono::milliseconds(stepMs));
                } else {
                    st->releaseIdleCv.wait_for(lock, std::chrono::milliseconds(50));
                }
            }
        }
    }

    void StopRetireWorker() noexcept
    {
        AsyncRetireState* st = asyncRetire_.get();
        if (!st) {
            return;
        }
        auto closeEvents = [st]() noexcept {
            if (st->wakeEvent) {
                ::CloseHandle(st->wakeEvent);
                st->wakeEvent = nullptr;
            }
            if (st->fenceEvent) {
                ::CloseHandle(st->fenceEvent);
                st->fenceEvent = nullptr;
            }
        };
        const bool retireStarted = st->retireWorkerStarted.load(std::memory_order_acquire);
        const bool releaseStarted = st->releaseWorkerStarted.load(std::memory_order_acquire);
        if (!retireStarted && !releaseStarted) {
            if (!IsProcessShuttingDown()) {
                closeEvents();
            }
            return;
        }
        if (IsProcessShuttingDown()) {
            if (st->retireWorker.joinable()) {
                st->retireWorker.detach();
            }
            if (st->releaseWorker.joinable()) {
                st->releaseWorker.detach();
            }
            return;
        }
        std::deque<std::vector<Batch>> leftover;
        std::thread workerToJoin;
        if (retireStarted) {
            std::lock_guard<std::mutex> lock(st->retireMutex);
            st->retireStopping = true;
            st->harvestDisabled = true;
            workerToJoin = std::move(st->retireWorker);
            if (st->wakeEvent) {
                ::SetEvent(st->wakeEvent);
            }
        }
        if (workerToJoin.joinable()) {
            if (workerToJoin.get_id() != std::this_thread::get_id()) {
                workerToJoin.join();
            } else {
                workerToJoin.detach();
            }
        }
        {
            std::lock_guard<std::mutex> lock(st->retireMutex);
            leftover.swap(st->retireQueue);
            st->retireInFlight = false;
            st->watchFence.Reset();
        }
        for (auto& chunk : leftover) {
            ExecuteAndReleaseBatches(chunk);
        }
        std::deque<std::vector<Batch>> releaseLeftover;
        std::thread releaseToJoin;
        {
            std::lock_guard<std::mutex> lock(st->releaseMutex);
            st->releaseStopping = true;
            releaseToJoin = std::move(st->releaseWorker);
        }
        st->releaseWorkCv.notify_all();
        if (releaseToJoin.joinable()) {
            if (releaseToJoin.get_id() != std::this_thread::get_id()) {
                releaseToJoin.join();
            } else {
                releaseToJoin.detach();
            }
        }
        {
            std::lock_guard<std::mutex> lock(st->releaseMutex);
            releaseLeftover.swap(st->releaseQueue);
            st->releaseInFlight = false;
        }
        for (auto& chunk : releaseLeftover) {
            RecycleObjectVectors(st, chunk);
        }
        {
            std::lock_guard<std::mutex> lock(st->retireMutex);
            st->objectVecPool.clear();
        }
        closeEvents();
    }

    HRESULT ActiveStatus() const noexcept
    {
        if (!queue_) {
            return E_POINTER;
        }
        if (suspended_.load(std::memory_order_relaxed)) {
            return DXGI_ERROR_INVALID_CALL;
        }
        return S_OK;
    }

    struct BatchPtrDedupSet {
        struct Slot {
            const IUnknown* ptr = nullptr;
            std::uint32_t gen = 0u;
        };
        std::vector<Slot> table;
        std::uint32_t curGen = 0u;
        std::size_t used = 0u;

        void Begin(std::size_t expectedCount)
        {
            std::size_t want = 256u;
            const std::size_t target = expectedCount * 2u + 16u;
            while (want < target && want < (std::size_t{1} << 20u)) {
                want <<= 1u;
            }
            if (table.size() < want) {
                table.assign(want, Slot{});
                curGen = 1u;
            } else if (++curGen == 0u) {
                for (auto& s : table) {
                    s.gen = 0u;
                }
                curGen = 1u;
            }
            used = 0u;
        }

        bool Insert(const IUnknown* ptr)
        {
            if (table.empty()) {
                Begin(64u);
            }
            if ((used + 1u) * 2u > table.size()) {
                if (table.size() < (std::size_t{1} << 20u)) {
                    std::vector<Slot> grown(table.size() * 2u);
                    const std::size_t newMask = grown.size() - 1u;
                    for (const auto& s : table) {
                        if (s.gen == curGen) {
                            std::size_t idx = HashPtr(s.ptr) & newMask;
                            while (grown[idx].gen == curGen) {
                                idx = (idx + 1u) & newMask;
                            }
                            grown[idx] = s;
                        }
                    }
                    table.swap(grown);
                } else if (used + 1u >= table.size()) {
                    return true;
                }
            }
            const std::size_t mask = table.size() - 1u;
            std::size_t idx = HashPtr(ptr) & mask;
            while (table[idx].gen == curGen) {
                if (table[idx].ptr == ptr) {
                    return false;
                }
                idx = (idx + 1u) & mask;
            }
            table[idx] = Slot{ptr, curGen};
            ++used;
            return true;
        }

        static std::size_t HashPtr(const IUnknown* ptr) noexcept
        {
            std::uintptr_t v = reinterpret_cast<std::uintptr_t>(ptr);
            v >>= 4u;
            v ^= v >> 30u;
            v *= std::uintptr_t{0xBF58476D1CE4E5B9ull};
            v ^= v >> 27u;
            v *= std::uintptr_t{0x94D049BB133111EBull};
            v ^= v >> 31u;
            return static_cast<std::size_t>(v);
        }
    };

    HRESULT PrepareBatch(UINT count, ID3D12CommandList* const* lists,
                         std::span<IUnknown* const> keepAlive, Batch& batch,
                         bool listDevicesPrevalidated,
                         bool keepAliveAlreadyDeduplicated,
                         std::span<const DeferredCompletionWrite64> deferredWrites = {},
                         DeferredCompletionPublishFn publishWrite = nullptr) const noexcept
    {
        try {
            const std::size_t totalInput = static_cast<std::size_t>(count) + keepAlive.size();
            AcquirePooledObjectVector(batch.objects);
            if (keepAliveAlreadyDeduplicated) {
                batch.objects.reserve(totalInput);
            } else {
                batch.objects.reserve((std::min)(totalInput, std::size_t{2048u}));
            }
            BatchPtrDedupSet* dedup = nullptr;
            if (!keepAliveAlreadyDeduplicated) {
                static thread_local BatchPtrDedupSet tlDedup;
                tlDedup.Begin((std::min)(totalInput, std::size_t{4096u}));
                dedup = &tlDedup;
            }
            for (UINT i = 0; i < count; ++i) {
                auto* list = lists[i];
                if (!list || list->GetType() != queueType_) {
                    return E_INVALIDARG;
                }
                if (!listDevicesPrevalidated) {
                    Microsoft::WRL::ComPtr<ID3D12Device> ownerDevice;
                    const HRESULT hr = list->GetDevice(IID_PPV_ARGS(ownerDevice.GetAddressOf()));
                    if (FAILED(hr)) {
                        return hr;
                    }
                    if (ownerDevice.Get() != device_.Get()) {
                        Microsoft::WRL::ComPtr<IUnknown> ownerIdentity;
                        if (FAILED(ownerDevice.As(&ownerIdentity)) ||
                            ownerIdentity.Get() != deviceIdentity_.Get()) {
                            return E_INVALIDARG;
                        }
                    }
                }
                if (dedup ? !dedup->Insert(list)
                          : std::find(lists, lists + i, list) != lists + i) {
                    return E_INVALIDARG;
                }
                batch.objects.emplace_back(list);
            }
            batch.listCount = count;
            for (auto* object : keepAlive) {
                if (!object) {
                    return E_POINTER;
                }
                if (!dedup || dedup->Insert(object)) {
                    batch.objects.emplace_back(object);
                }
            }
            if (!deferredWrites.empty()) {
                batch.deferredWrites.assign(deferredWrites.begin(), deferredWrites.end());
                batch.publishWrite = publishWrite;
            }
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    HRESULT EnsureFence()
    {
        if (fence_) {
            return S_OK;
        }
        if (!queue_) {
            return E_POINTER;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        HRESULT hr = queue_->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        Microsoft::WRL::ComPtr<IUnknown> identity;
        hr = device.As(&identity);
        if (FAILED(hr)) {
            return hr;
        }
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
        if (SUCCEEDED(hr)) {
            queueType_ = queue_->GetDesc().Type;
            device_ = std::move(device);
            deviceIdentity_ = std::move(identity);
            fence_ = std::move(fence);
            deviceReady_.store(true, std::memory_order_release);
        }
        return hr;
    }

    bool EnsureDiagnosticProgressFence() noexcept
    {
        if (diagnosticProgressFence_) return true;
        if (diagnosticProgressUnavailable_) return false;
        if (!device_ || FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                IID_PPV_ARGS(diagnosticProgressFence_.GetAddressOf())))) {
            diagnosticProgressUnavailable_ = true;
            return false;
        }
        diagnosticProgressPointer_.store(diagnosticProgressFence_.Get(), std::memory_order_release);
        return true;
    }

    HRESULT SignalMarker()
    {
        if (lastAttemptedValue_ == kMaxFenceValue) {
            return E_BOUNDS;
        }
        const UINT64 value = ++lastAttemptedValue_;
        const HRESULT hr = queue_->Signal(fence_.Get(), value);
        if (FAILED(hr)) {
            return hr;
        }
        lastSignaledValue_ = value;
        auto& pending = Pending();
        for (auto batch = pending.rbegin(); batch != pending.rend() && !batch->value; ++batch) {
            batch->value = value;
        }
        unmarkedExternalFences_ = 0u;
        return S_OK;
    }

    void TraceMarker(UINT64 value, HRESULT hr) const noexcept
    {
        static std::atomic<uint64_t> count{0};
        if (ShouldSampleHotTrace(count, FAILED(hr))) {
            Trace("[pc_compat] Scarlett native retirement fence queue=%p fence=%p value=%llu hr=0x%08lX",
                  queue_.Get(), fence_.Get(), static_cast<unsigned long long>(value), static_cast<DWORD>(hr));
        }
    }

    void MoveBatchesToRetired(std::deque<Batch>& source,
                              std::deque<Batch>::iterator last,
                              std::vector<Batch>& retired,
                              HRESULT completionStatus = S_OK) noexcept
    {
        if (last == source.begin()) {
            return;
        }
        const auto count = static_cast<std::size_t>(std::distance(source.begin(), last));
        try {
            retired.reserve(retired.size() + count);
        } catch (const std::bad_alloc&) {
        } catch (const std::length_error&) {
        }
        for (std::size_t i = 0; i < count && !source.empty(); ++i) {
            auto& front = source.front();
            const std::size_t ka = front.KeepAliveCount();
            pendingKeepAliveObjects_ = (pendingKeepAliveObjects_ >= ka) ? (pendingKeepAliveObjects_ - ka) : 0u;
            front.completionStatus = completionStatus;
            try {
                retired.push_back(std::move(front));
            } catch (const std::bad_alloc&) {
                // Fallback: pop_front destroys the batch under lock on OOM.
            } catch (const std::length_error&) {
            }
            source.pop_front();
        }
    }

    HRESULT CollectLocked(std::vector<Batch>& inlineFallback,
                          bool checkDeviceRemoved = true,
                          SubmissionTimings* timings = nullptr)
    {
        // Handoff is nested in collection: account only the exclusive collection time.
        struct CollectTimer {
            SubmissionTimings* t;
            uint64_t start;
            uint64_t handoffBefore;
            ~CollectTimer() noexcept {
                if (!t) return;
                const auto elapsed = QueryTicks() - start;
                const auto handoff = t->retireHandoffTicks - handoffBefore;
                t->collectTicks += elapsed - (std::min)(elapsed, handoff);
            }
        } timer{timings, timings ? QueryTicks() : 0ull, timings ? timings->retireHandoffTicks : 0ull};
        if (!fence_) {
            return S_OK;
        }
        if (checkDeviceRemoved) {
            const HRESULT deviceStatus = device_->GetDeviceRemovedReason();
            if (FAILED(deviceStatus)) {
                inFlightLists_.clear();
                unmarkedExternalFences_ = 0u;
                if (pending_) {
                    std::vector<Batch> retired;
                    MoveBatchesToRetired(*pending_, pending_->end(), retired, deviceStatus);
                    EnqueueRetiredInOrderLocked(std::move(retired), inlineFallback, timings);
                }
                return deviceStatus;
            }
        } else if (!pending_ || pending_->empty()) {
            return S_OK;
        }
        const UINT64 completed = fence_->GetCompletedValue();
        if (completed == kRemovedFenceValue) {
            inFlightLists_.clear();
            unmarkedExternalFences_ = 0u;
            if (pending_) {
                std::vector<Batch> retired;
                MoveBatchesToRetired(*pending_, pending_->end(), retired, DXGI_ERROR_DEVICE_REMOVED);
                EnqueueRetiredInOrderLocked(std::move(retired), inlineFallback, timings);
            }
            return DXGI_ERROR_DEVICE_REMOVED;
        }
        if (!pending_) {
            return S_OK;
        }
        const auto firstPending = std::find_if(pending_->begin(), pending_->end(), [completed](const Batch& batch) {
            return !batch.value || batch.value > completed;
        });
        for (auto batch = pending_->begin(); batch != firstPending; ++batch) {
            for (UINT i = 0; i < batch->listCount; ++i) {
                const auto found = inFlightLists_.find(batch->objects[i].Get());
                if (found != inFlightLists_.end() && found->second <= completed) {
                    inFlightLists_.erase(found);
                }
            }
        }
        std::vector<Batch> retired;
        MoveBatchesToRetired(*pending_, firstPending, retired, S_OK);
        EnqueueRetiredInOrderLocked(std::move(retired), inlineFallback, timings);
        return S_OK;
    }

    HRESULT DrainLocked(std::unique_lock<std::mutex>& lock, std::vector<Batch>& inlineFallback,
                        DWORD timeout = INFINITE)
    {
        HRESULT hr = EnsureFence();
        if (FAILED(hr)) {
            return hr;
        }
        hr = CollectLocked(inlineFallback);
        if (FAILED(hr)) {
            return hr;
        }
        hr = SignalMarker();
        if (FAILED(hr)) {
            return hr;
        }
        // Snapshot the marker under the queue lock; later submissions do not
        // extend this drain. Completion callbacks may unlock other GPU queues.
        const UINT64 target = lastSignaledValue_;
        Microsoft::WRL::ComPtr<ID3D12Fence> waitFence = fence_;
        const bool wake = SyncFenceWatcherLocked(true);
        lock.unlock();
        if (wake) WakeFenceWatcher();
        ExecuteAndReleaseBatches(inlineFallback);
        inlineFallback.clear();
        hr = WaitForGpuMarker(waitFence.Get(), target, nullptr, timeout);
        lock.lock();
        return FAILED(hr) ? hr : CollectLocked(inlineFallback);
    }

    std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    const bool decayBetweenLists_;
    mutable std::atomic<UINT64> timestampFrequencyHz_{0};
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<IUnknown> deviceIdentity_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    Microsoft::WRL::ComPtr<ID3D12Fence> diagnosticProgressFence_;
    std::atomic<ID3D12Fence*> diagnosticProgressPointer_{nullptr};
    UINT64 diagnosticProgressValue_ = 0;
    bool diagnosticProgressUnavailable_ = false;
    std::deque<Batch>& Pending()
    {
        if (!pending_) {
            pending_ = std::make_unique<std::deque<Batch>>();
        }
        return *pending_;
    }
    std::unique_ptr<std::deque<Batch>> pending_;
    std::unordered_map<IUnknown*, UINT64> inFlightLists_;
    UINT64 lastAttemptedValue_ = 0;
    UINT64 lastSignaledValue_ = 0;
    std::size_t pendingKeepAliveObjects_ = 0;
    std::size_t unmarkedExternalFences_ = 0;
    std::atomic<UINT64> pendingDeferredWriteCount_{0ull};
    D3D12_COMMAND_LIST_TYPE queueType_ = D3D12_COMMAND_LIST_TYPE_DIRECT;
    std::atomic<bool> deviceReady_{false};
    std::atomic<bool> suspended_{false};
    bool suspendInProgress_ = false; // protected by mutex_
    std::unique_ptr<AsyncRetireState> asyncRetire_;
};

} // namespace pc_compat
