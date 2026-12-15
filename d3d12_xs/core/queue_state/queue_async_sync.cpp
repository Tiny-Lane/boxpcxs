#include "queue_async_sync.h"
#include "../../../common/phase_profile_clock.h"
#include "../../scarlett_command_submission.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../scarlett_command_allocator.h"
#include "../../scarlett_fence.h"
#include "../../scarlett_translated_shader_cache.h"
#include "../../memory/scarlett_resource_pool_core.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <limits>
#include <new>
#include <utility>

namespace pc_compat::d3d12_internal {

using namespace queue_state_detail;
using namespace queue_sync_detail;

namespace {

struct SyncTimeoutPayload {
    const char* site = nullptr;
    UINT64 tickMs = 0ull;
    DWORD tid = 0u;
    DWORD pad = 0u;
    UINT64 elapsedMs = 0ull;
    UINT64 queuePtr = 0ull;
    UINT64 targetPtr = 0ull;
    UINT64 arg0 = 0ull;
    UINT64 arg1 = 0ull;
    UINT64 arg2 = 0ull;
    UINT64 arg3 = 0ull;
    UINT64 arg4 = 0ull;
    UINT64 arg5 = 0ull;
};

struct SyncTimeoutRecord {
    // Bounded CAS acquisition by readers and writers: odd = exclusive payload access.
    std::atomic<uint32_t> seq{0u};
    SyncTimeoutPayload payload{};
};

SyncTimeoutRecord g_lastSyncTimeout{};

// NEW-Q-3 / NEW-Q-9 measurement counters, following the atomic counter style
// of OrderedAsyncSubmitLane::syncFallback_. SnapshotQueueAdmissionTelemetry()
// below supplies their values to the snapshot owner; OrderedAsyncSubmitTelemetry
// itself lives in queue_state_internal.h, outside this file's ownership.
std::atomic<uint64_t> g_orderedExecPreCaptureRejects{0ull};
std::atomic<uint64_t> g_orderedExecPostCaptureRejects{0ull};
std::atomic<uint64_t> g_heldExecPreCaptureRejects{0ull};
std::atomic<uint64_t> g_orderedAdmissionMutexHoldTicks{0ull};

// Single scan implementation shared by the pre-capture screen in
// TryEnqueueExec and HasAnyListActiveLocked. Caller must hold the lane mutex.
bool HasAnyListActive(const std::deque<OrderedAsyncOp>& ops,
                      const queue_state_detail::QueueSubmissionPacket* inFlightPacket,
                      void* const* candidateLists,
                      size_t candidateCount) noexcept
{
    for (size_t i = 0u; i < candidateCount; ++i) {
        const auto* list = static_cast<const ScarlettCommandList*>(candidateLists[i]);
        if (inFlightPacket && inFlightPacket->References(list)) return true;
        for (const auto& op : ops) {
            if (op.References(list)) return true;
        }
    }
    return false;
}

void RecordSyncTimeout(const char* site, UINT64 elapsedMs, UINT64 queuePtr, UINT64 targetPtr,
                       UINT64 arg0 = 0ull, UINT64 arg1 = 0ull, UINT64 arg2 = 0ull,
                       UINT64 arg3 = 0ull, UINT64 arg4 = 0ull, UINT64 arg5 = 0ull) noexcept
{
    // Reuse sync_diag when enabled so .sync.bin captures every timeout site uniformly.
    sync_diag::Note(sync_diag::RetainedTimeout, queuePtr, targetPtr, elapsedMs, arg0, arg1, arg2, arg3);

    // Claim exclusive write access via CAS on even sequence; bounded spin avoids
    // indefinite blocking if another thread crashed mid-update.
    uint32_t expected = g_lastSyncTimeout.seq.load(std::memory_order_relaxed);
    bool claimed = false;
    for (int spin = 0; spin < 64; ++spin) {
        if ((expected & 1u) != 0u) {
            YieldProcessor();
            expected = g_lastSyncTimeout.seq.load(std::memory_order_relaxed);
            continue;
        }
        if (g_lastSyncTimeout.seq.compare_exchange_weak(
                expected, expected + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            claimed = true;
            break;
        }
    }
    if (!claimed) return;

    SyncTimeoutPayload next{};
    next.site = site;
    next.tickMs = GetTickCount64();
    next.tid = GetCurrentThreadId();
    next.elapsedMs = elapsedMs;
    next.queuePtr = queuePtr;
    next.targetPtr = targetPtr;
    next.arg0 = arg0;
    next.arg1 = arg1;
    next.arg2 = arg2;
    next.arg3 = arg3;
    next.arg4 = arg4;
    next.arg5 = arg5;
    g_lastSyncTimeout.payload = next;
    std::atomic_thread_fence(std::memory_order_release);
    uint32_t nextEven = expected + 2u;
    if (nextEven == 0u) nextEven = 2u;
    g_lastSyncTimeout.seq.store(nextEven, std::memory_order_release);
}

__declspec(noinline) bool TryReadSyncMemoryValue(UINT64 resolvedAddress, bool is64Bit, UINT64& outValue) noexcept
{
    outValue = 0ull;
    if (resolvedAddress == 0ull) {
        return false;
    }
    __try {
        if (is64Bit) {
            outValue = *reinterpret_cast<const volatile UINT64*>(static_cast<UINT_PTR>(resolvedAddress));
        } else {
            outValue = static_cast<UINT64>(
                *reinterpret_cast<const volatile UINT32*>(static_cast<UINT_PTR>(resolvedAddress)));
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool IsProcessShuttingDownForQueueWorkers() noexcept
{
    return pc_compat::pool_core::IsProcessShuttingDown();
}

bool EnsureHeldQueuePolling() noexcept
{
    auto* lane = OrderedAsyncSubmitLane::Instance();
    return lane && lane->EnsureHeldPolling();
}

HRESULT CheckSignalPublication(ScarlettCommandQueue* queue) noexcept
{
    return QueueWritebackTimeline::Instance().CheckSignalPublication(queue);
}

// Event-driven wake state for HeldQueueHub + OrderedAsyncSubmitLane::WorkerLoop.
// Replaces timed 1ms polling (which rounds up to the 15.625ms Windows clock tick
// under default timer resolution) with direct D3D12 SetEventOnCompletion waits
// for title fences, CPU writeback publication fences, and tracked GPU producers.
struct HeldQueueBlocker {
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0ull;
    bool hasStatus = false;
    bool needsPolling = false;
    UINT64 deadline = 0ull;
};

struct ThreadBlockerHint {
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0ull;
    bool hasStatus = false;
    // Set only for an opted-in sample of an address publication dependency.
    ComPtr<ID3D12Fence> nativeFence;
    UINT64 nativeValue = 0ull;

    void Reset() noexcept
    {
        fence.Reset();
        value = 0ull;
        hasStatus = false;
        nativeFence.Reset();
        nativeValue = 0ull;
    }
};

thread_local ThreadBlockerHint* g_tlActiveBlockerCapture = nullptr;

// Scoped capture ensures thread_local storage never retains a COM fence ref.
struct ScopedBlockerCapture {
    ThreadBlockerHint hint{};
    ThreadBlockerHint* previous = nullptr;

    ScopedBlockerCapture() noexcept
        : previous(g_tlActiveBlockerCapture)
    {
        g_tlActiveBlockerCapture = &hint;
    }

    ~ScopedBlockerCapture() noexcept
    {
        g_tlActiveBlockerCapture = previous;
    }

    void Reset() noexcept
    {
        hint.Reset();
    }
};

void RecordActiveBlockerHint(ID3D12Fence* fence, UINT64 value, bool hasStatus) noexcept
{
    if (!g_tlActiveBlockerCapture || !fence || value == 0ull) {
        return;
    }
    g_tlActiveBlockerCapture->fence = fence;
    g_tlActiveBlockerCapture->value = value;
    g_tlActiveBlockerCapture->hasStatus = hasStatus;
}

struct ArmedFenceWatch {
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0ull;
};

struct HeldQueueWakeState {
    HANDLE wakeEvent = nullptr;
    HANDLE fenceEvent = nullptr;
    HANDLE pollTimer = nullptr;
    std::atomic<bool> workerStarted{false};
    std::mutex blockerMutex;
    std::unordered_map<const ScarlettCommandQueue*, HeldQueueBlocker> blockers;

    HeldQueueWakeState() noexcept
    {
        wakeEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fenceEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
        constexpr DWORD kHighResTimerFlag = 0x00000002u;
#else
        constexpr DWORD kHighResTimerFlag = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif
        pollTimer = ::CreateWaitableTimerExW(nullptr, nullptr, kHighResTimerFlag, TIMER_ALL_ACCESS);
    }

    void SignalWake() const noexcept
    {
        if (wakeEvent) {
            ::SetEvent(wakeEvent);
        }
    }

    // Leaf lock: never acquires another lock or releases COM refs under blockerMutex.
    bool SetBlocker(
        const ScarlettCommandQueue* queue,
        ID3D12Fence* fence,
        UINT64 value,
        bool hasStatus,
        bool needsPolling,
        UINT64 deadline,
        ComPtr<ID3D12Fence>& outReleasedFence) noexcept
    {
        if (!queue) {
            return false;
        }
        std::lock_guard lock(blockerMutex);
        auto it = blockers.find(queue);
        if (it != blockers.end()) {
            auto& cur = it->second;
            if (cur.fence.Get() == fence &&
                cur.value == value &&
                cur.hasStatus == hasStatus &&
                cur.needsPolling == needsPolling &&
                cur.deadline == deadline) {
                return false;
            }
            outReleasedFence = std::move(cur.fence);
            cur.fence = fence;
            cur.value = value;
            cur.hasStatus = hasStatus;
            cur.needsPolling = needsPolling;
            cur.deadline = deadline;
            return true;
        }
        try {
            blockers.emplace(queue, HeldQueueBlocker{
                ComPtr<ID3D12Fence>(fence), value, hasStatus, needsPolling, deadline});
            return true;
        } catch (...) {
            return false;
        }
    }

    void ClearBlocker(const ScarlettCommandQueue* queue, ComPtr<ID3D12Fence>& outReleasedFence) noexcept
    {
        if (!queue) {
            return;
        }
        std::lock_guard lock(blockerMutex);
        const auto it = blockers.find(queue);
        if (it != blockers.end()) {
            outReleasedFence = std::move(it->second.fence);
            blockers.erase(it);
        }
    }

    void UpdateDeadline(const ScarlettCommandQueue* queue, UINT64 deadline) noexcept
    {
        if (!queue) {
            return;
        }
        std::lock_guard lock(blockerMutex);
        const auto it = blockers.find(queue);
        if (it != blockers.end()) {
            it->second.deadline = deadline;
        }
    }

    void SnapshotBlockers(std::vector<HeldQueueBlocker>& out) noexcept
    {
        out.clear();
        std::lock_guard lock(blockerMutex);
        try {
            out.reserve(blockers.size());
            for (const auto& [queue, blocker] : blockers) {
                (void)queue;
                out.push_back(blocker);
            }
        } catch (...) {
            out.clear();
        }
    }
};

HeldQueueWakeState& GetHeldQueueWakeState() noexcept
{
    // Process-lifetime singleton matching OrderedAsyncSubmitLane::Instance().
    static auto* s_state = new HeldQueueWakeState();
    return *s_state;
}

void PruneArmedWatches(
    std::vector<ArmedFenceWatch>& armed,
    const std::vector<HeldQueueBlocker>& activeBlockers) noexcept
{
    std::erase_if(armed, [&](const ArmedFenceWatch& watch) noexcept {
        if (!watch.fence) {
            return true;
        }
        const UINT64 completed = watch.fence->GetCompletedValue();
        if (completed == UINT64_MAX || completed >= watch.value) {
            return true;
        }
        for (const auto& b : activeBlockers) {
            if (b.fence.Get() == watch.fence.Get()) {
                return false;
            }
        }
        // Never pin COM lifetime for fences that no held queue still waits on.
        return true;
    });
}

// These points are internal monotonic GPU markers. Title fences and CPU
// publication points retain their separate scheduling rules.
HRESULT WaitForSubmittedProducer(ScarlettCommandQueue& queue, ID3D12Fence* fence, UINT64 value)
{
    const HRESULT progress = pc_compat::CheckFenceProgress(fence, value);
    if (progress == S_FALSE) return queue.submission.WaitExternalFence(fence, value);
    return progress;
}

} // namespace

namespace queue_sync_detail {

// Only native device-removal evidence poisons the process-wide device state.
// An expired wait budget is a caller-local timeout.
HRESULT WaitFenceBoundedOrDeviceRemoved(
    ID3D12Fence* fence,
    UINT64 targetValue,
    ID3D12Device* dev,
    UINT32 hardTimeoutMs,
    const std::atomic<HRESULT>* publicationStatus) noexcept
{
    HRESULT observed = S_OK;
    if (IsDeviceRemovedObserved(&observed)) return observed;
    const HRESULT hr = pc_compat::WaitForFenceProgress(
        fence, targetValue, hardTimeoutMs, dev, publicationStatus);
    if (IsDeviceRemovedHResult(hr)) MarkDeviceRemovedObserved(hr);
    return hr;
}

void AddRequiredFenceWait(
    std::vector<RequiredCrossQueueFenceWait>& outWaits,
    ID3D12Fence* fence,
    UINT64 value)
{
    if (!fence || value == 0ull) {
        return;
    }
    for (auto& existing : outWaits) {
        if (existing.fence.Get() == fence) {
            if (value > existing.value) {
                existing.value = value;
            }
            return;
        }
    }
    outWaits.push_back(RequiredCrossQueueFenceWait{ComPtr<ID3D12Fence>(fence), value});
}

// Preserve the first failed dependency across asynchronous dispatch. Never
// let a later title Signal advertise a skipped Execute as completed.
void RecordQueueDependencyFailure(ScarlettCommandQueue* queue, HRESULT hr) noexcept
{
    if (!queue || SUCCEEDED(hr)) return;
    HRESULT expected = S_OK;
    if (queue->dependencyFailure.compare_exchange_strong(expected, hr, std::memory_order_acq_rel)) {
        sync_diag::Note(sync_diag::DependencyFailure, sync_diag::Ptr(queue), static_cast<UINT32>(hr));
        pc_compat::Trace("[pc_compat] queue dependency failed queue=%p hr=0x%08lX",
                         static_cast<void*>(queue), static_cast<DWORD>(hr));
        LogDeviceRemovedOnce(queue, "QueueDependency", hr, 0u);
    }
}

HRESULT EnqueueRequiredFenceWaits(ScarlettCommandQueue* queue,
    std::span<const RequiredCrossQueueFenceWait> waits)
{
    HRESULT hr = queue->dependencyFailure.load(std::memory_order_acquire);
    if (FAILED(hr)) return hr;
    for (const auto& fw : waits) {
        if (!fw.fence || fw.value == 0ull) continue;
        // Only native GPU timeline points reach this path. CPU publications
        // remain held until their memory write and fence are actually visible.
        hr = WaitForSubmittedProducer(*queue, fw.fence.Get(), fw.value);
        if (FAILED(hr)) {
            RecordQueueDependencyFailure(queue, hr);
            return hr;
        }
    }
    return S_OK;
}

GpuValueSyncHub& GpuValueSyncHub::Instance() noexcept
{
    static GpuValueSyncHub s_hub;
    return s_hub;
}

void GpuValueSyncHub::RecordBatchWrites(
    ScarlettCommandQueue* producerQueue,
    ID3D12Fence* producerFence,
    UINT64 producerFenceValue,
    const pc_compat::DeferredPublicationPoint& publication,
    const std::vector<ScarlettRecordedValueWrite>& writes) noexcept
{
    if (writes.empty() || !producerQueue) return;
    HRESULT hr = producerFence && producerFenceValue != 0 ? S_OK : E_FAIL;
    AcquireSRWLockExclusive(&lock_);
    if (FAILED(trackingFailure_)) {
        hr = trackingFailure_;
    } else if (SUCCEEDED(hr)) {
        try {
            for (const auto& w : writes) {
                if (!w.resolvedAddress || (w.resolvedAddress & (w.is64Bit ? 7ull : 3ull))) {
                    hr = E_INVALIDARG;
                    break;
                }
                if (w.needsDeferredPublish && (!publication || !publication.status)) {
                    hr = E_FAIL;
                    break;
                }
                Producer producer{
                    producerQueue,
                    ComPtr<ID3D12Fence>(producerFence),
                    producerFenceValue,
                    w.needsDeferredPublish ? publication : pc_compat::DeferredPublicationPoint{}};
                index_.Record(w.resolvedAddress, w.value, w.is64Bit, producer);
                if (w.needsDeferredPublish) sync_diag::Note(sync_diag::Producer, sync_diag::Ptr(producerQueue), w.resolvedAddress, w.value,
                    sync_diag::Ptr(publication.fence.Get()), publication.value, w.is64Bit, w.needsDeferredPublish);
                if (w.needsDeferredPublish) sync_diag::Note(sync_diag::DeferredValueWrite,
                    static_cast<UINT64>(w.deferredReason), sync_diag::Ptr(producerQueue), w.resolvedAddress,
                    sync_diag::Ptr(publication.fence.Get()), publication.value, w.is64Bit ? 1ull : 0ull, 1ull);
            }
        } catch (...) {
            hr = E_OUTOFMEMORY;
        }
    }
    // Native submission already happened. A partially updated index
    // cannot safely resolve any future dependency.
    if (FAILED(hr)) trackingFailure_ = hr;
    // Reclaim at least as many cells as this batch can introduce, plus
    // a small amortized scan of older entries. Never evict by age alone.
    ID3D12Fence* sweepFence = nullptr;
    UINT64 sweepCompleted = 0;
    index_.Sweep(writes.size() * 2u + 64u, [&](const Producer& producer) {
        return IsRetired(producer, sweepFence, sweepCompleted);
    });
    ReleaseSRWLockExclusive(&lock_);
    if (FAILED(hr)) RecordQueueDependencyFailure(producerQueue, hr);
}

void GpuValueSyncHub::ForgetQueue(ScarlettCommandQueue* deadQueue) noexcept
{
    if (!deadQueue) return;
    AcquireSRWLockExclusive(&lock_);
    index_.EraseIf([deadQueue](Producer& producer) {
        if (producer.queue != deadQueue) return false;
        // The wrapper address can be reused before its native queue or
        // publication retires. Preserve the fence, not the dead identity.
        producer.queue = nullptr;
        return IsRetired(producer);
    });
    ReleaseSRWLockExclusive(&lock_);
}

void GpuValueSyncHub::CollectCompleted() noexcept
{
    AcquireSRWLockExclusive(&lock_);
    ID3D12Fence* sweepFence = nullptr;
    UINT64 sweepCompleted = 0;
    index_.Sweep(256u, [&](const Producer& producer) {
        return IsRetired(producer, sweepFence, sweepCompleted);
    });
    ReleaseSRWLockExclusive(&lock_);
}

void GpuValueSyncHub::Invalidate(UINT64 begin, UINT64 end) noexcept
{
    AcquireSRWLockExclusive(&lock_);
    index_.Invalidate(begin, end);
    ReleaseSRWLockExclusive(&lock_);
}

HRESULT GpuValueSyncHub::CheckValueWait(
    ScarlettCommandQueue* consumerQueue,
    const ScarlettRecordedValueWait& wait,
    std::vector<RequiredCrossQueueFenceWait>& outFenceWaits) noexcept
{
    const UINT64 waitInfo = wait.comparison | (wait.is64Bit ? 0x100u : 0u) |
        (static_cast<UINT64>(wait.engineFlags) << 16u);
    if (wait.comparison < D3D12_COMPARISON_FUNC_NEVER || wait.comparison > D3D12_COMPARISON_FUNC_ALWAYS)
        return E_INVALIDARG;
    if ((wait.engineFlags & ~3u) != 0u) return E_NOTIMPL;
    if (!wait.resolvedAddress || (wait.resolvedAddress & (wait.is64Bit ? 7ull : 3ull))) return E_INVALIDARG;
    if (wait.comparison == D3D12_COMPARISON_FUNC_ALWAYS) return S_OK;

    // Copy at most two producers under the index lock. Native fence calls
    // and memory probes must not serialize unrelated index operations.
    std::array<QueueValueIndex<Producer>::Cell, 2> cells{};
    std::array<bool, 2> known{};
    const size_t count = wait.is64Bit ? 2u : 1u;
    AcquireSRWLockShared(&lock_);
    const HRESULT trackingHr = trackingFailure_;
    for (size_t i = 0; i < count; ++i) {
        if (const auto* cell = index_.Find(wait.resolvedAddress + i * 4u)) {
            cells[i] = *cell;
            known[i] = true;
        }
    }
    ReleaseSRWLockShared(&lock_);
    if (FAILED(trackingHr)) return trackingHr;

    bool pending = false;
    std::array<bool, 2> pendingCell{};
    std::array<bool, 2> needsFence{};
    ID3D12Fence* lastFence = nullptr;
    UINT64 completed = 0;
    for (size_t i = 0; i < count; ++i) {
        if (known[i]) {
            const auto& cell = cells[i];
            const auto& producer = cell.producer;
            const auto& publication = producer.cpuPublication;
            const HRESULT status = publication.status
                ? publication.status->load(std::memory_order_acquire) : S_OK;
            if (FAILED(status)) return status;
            const auto [fence, target] = producer.ReadinessPoint();
            if (fence != lastFence) {
                lastFence = fence;
                completed = fence->GetCompletedValue();
            }
            if (completed == UINT64_MAX) {
                MarkDeviceRemovedObserved(DXGI_ERROR_DEVICE_REMOVED);
                return DXGI_ERROR_DEVICE_REMOVED;
            }
            if (completed < target) {
                if (publication) {
                    // Publication can fail and leave its fence unsignaled.
                    // Keep the consumer in the scheduler so it sees that failure.
                    RecordActiveBlockerHint(fence, target, /*hasStatus=*/true);
                    if (g_tlActiveBlockerCapture && sync_diag::ActiveRing()) {
                        g_tlActiveBlockerCapture->nativeFence = producer.nativeFence;
                        g_tlActiveBlockerCapture->nativeValue = producer.nativeValue;
                    }
                    return S_FALSE;
                }
                pending = true;
                pendingCell[i] = true;
                needsFence[i] = producer.queue != consumerQueue;
            }
        }
    }
    // Sample memory after observing completion, never before a publication fence.
    UINT64 memory = 0;
    const bool readable = TryReadSyncMemoryValue(wait.resolvedAddress, wait.is64Bit, memory);
    if (!readable && !pending) {
        // A failed load can be transient. Reject only a mapping that Windows
        // confirms cannot currently supply bytes, once no producer is pending.
        const auto* address = reinterpret_cast<const void*>(static_cast<UINT_PTR>(wait.resolvedAddress));
        MEMORY_BASIC_INFORMATION info{};
        const SIZE_T queried = VirtualQuery(address, &info, sizeof(info));
        if ((queried == sizeof(info) &&
             (info.State != MEM_COMMIT || (info.Protect & PAGE_NOACCESS) != 0u)) ||
            (queried == 0u && GetLastError() == ERROR_INVALID_PARAMETER)) {
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
    }
    UINT64 value = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!pendingCell[i] && !readable) {
            sync_diag::Note(sync_diag::CheckWait, sync_diag::Ptr(consumerQueue), wait.resolvedAddress,
                wait.referenceValue, memory, wait.maskValue, waitInfo, 0);
            return S_FALSE;
        }
        const UINT32 word = pendingCell[i] ? cells[i].value : static_cast<UINT32>(memory >> (i * 32u));
        value |= static_cast<UINT64>(word) << (i * 32u);
    }
    // Do not predict a mixed QWORD from a pending half and untracked bytes.
    const bool matched = !(pending && wait.is64Bit && (!known[0] || !known[1])) &&
        ValueWaitSatisfiedByValue(wait, value);
    if (!matched && sync_diag::ActiveRing()) {
        struct ProbeSample { UINT64 queue=0, address=0, reference=0, value=0, tick=0; };
        static thread_local std::array<ProbeSample, 64> samples{};
        auto& sample = samples[((wait.resolvedAddress >> 3) ^ (sync_diag::Ptr(consumerQueue) >> 4)) % samples.size()];
        const UINT64 now = GetTickCount64();
        if (sample.queue != sync_diag::Ptr(consumerQueue) || sample.address != wait.resolvedAddress ||
            sample.reference != wait.referenceValue || sample.value != value || now - sample.tick >= 100) {
            sample = {sync_diag::Ptr(consumerQueue), wait.resolvedAddress, wait.referenceValue, value, now};
            sync_diag::Note(sync_diag::CheckWait, sync_diag::Ptr(consumerQueue), wait.resolvedAddress,
                wait.referenceValue, value, wait.maskValue, waitInfo,
                (pending ? 2u : 0u) | (readable ? 4u : 0u));
        }
    }
    if (!matched) return S_FALSE;
    try {
        for (size_t i = 0; i < count; ++i) {
            if (!needsFence[i]) continue;
            const auto& producer = cells[i].producer;
            AddRequiredFenceWait(outFenceWaits, producer.nativeFence.Get(), producer.nativeValue);
        }
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

bool GpuValueSyncHub::IsRetired(const Producer& producer) noexcept
{
    ID3D12Fence* lastFence = nullptr;
    UINT64 completed = 0;
    return IsRetired(producer, lastFence, completed);
}

bool GpuValueSyncHub::IsRetired(const Producer& producer, ID3D12Fence*& lastFence,
    UINT64& completed) noexcept
{
    // Failed CPU publications remain a dependency failure, not a value that
    // can be satisfied using stale memory after dropping the cell. Checking
    // the status first avoids a fence query for cells that can never retire;
    // the status is re-read before retiring below, so the verdict is unchanged.
    const auto& status = producer.cpuPublication.status;
    if (status && FAILED(status->load(std::memory_order_acquire))) return false;
    const auto [fence, target] = producer.ReadinessPoint();
    if (!fence || !target) return false;
    if (fence != lastFence) {
        lastFence = fence;
        completed = fence->GetCompletedValue();
    }
    if (completed == UINT64_MAX || completed < target) return false;
    return !status || SUCCEEDED(status->load(std::memory_order_acquire));
}

void InvalidateRecordedValueProducers(UINT64 begin, UINT64 end) noexcept
{
    GpuValueSyncHub::Instance().Invalidate(begin, end);
}

HeldQueueHub& HeldQueueHub::Instance() noexcept
{
    static HeldQueueHub s_hub;
    return s_hub;
}

bool HeldQueueHub::HasAnyHeld() const noexcept
{
    return totalHeldOps_.load(std::memory_order_acquire) != 0ull;
}

bool HeldQueueHub::HasRetainedWorkFor(ScarlettCommandQueue* queue) noexcept
{
    if (!HasAnyHeld()) return false;
    std::lock_guard lock(mutex_);
    const auto it = queues_.find(queue);
    return it != queues_.end() && it->second &&
        (!it->second->ops.empty() || it->second->draining);
}

void HeldQueueHub::NotifyNativeSignalSubmitted() noexcept
{
    // A parked consumer can use a submitted producer before the title fence
    // reaches its target. Wake the scheduler independently of GPU completion.
    if (HasAnyHeld()) GetHeldQueueWakeState().SignalWake();
}

void HeldQueueHub::NoteProgress() noexcept
{
    progressEpoch_.fetch_add(1ull, std::memory_order_release);
}

bool HeldQueueHub::TryEnqueueIfQueueHeldOrDraining(
    ScarlettCommandQueue* queue,
    HeldQueueOp&& op,
    bool requireHeld) noexcept
{
    if (IsDeviceRemovedObserved()) {
        return false;
    }
    std::unique_lock lock(mutex_);
    auto it = queues_.find(queue);
    if (it == queues_.end() || !it->second || (it->second->ops.empty() && !it->second->draining)) {
        if (requireHeld) return false;
        try {
            if (it == queues_.end()) {
                // Initialize the wake registry before publishing the first
                // retained state so device-removal cleanup only looks it up.
                static_cast<void>(GetHeldQueueWakeState());
                it = queues_.emplace(queue, std::make_unique<HeldQueueState>()).first;
            }
            if (!it->second->holdsQueueRef) {
                ScarlettCommandQueue::AddRef(queue);
                it->second->holdsQueueRef = true;
            }
        } catch (...) {
            lock.unlock();
            RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
            return true;
        }
    }
    HeldQueueState& q = *it->second;
    if (q.ops.size() >= kMaxHeldOpsPerQueue) {
        lock.unlock();
        RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
        ReleaseReadyQueues(false);
        return true;
    }
    try {
        q.ops.push_back(std::move(op));
        totalHeldOps_.fetch_add(1ull, std::memory_order_release);
    } catch (...) {
        // Falling back inline would overtake earlier held operations.
        lock.unlock();
        RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
        return true;
    }
    const bool canDrainNow = !q.draining;
    if (canDrainNow) {
        q.draining = true;
    } else {
        q.recheckNeeded = true;
    }
    lock.unlock();
    if (canDrainNow) {
        DrainQueueOwned(queue);
    }
    if (!requireHeld && HasAnyHeld()) {
        auto& wakeState = GetHeldQueueWakeState();
        if (!wakeState.workerStarted.load(std::memory_order_acquire) && !EnsureHeldQueuePolling()) {
            RecordQueueDependencyFailure(queue, E_FAIL);
        }
    }
    return true;
}

// Keep wait boundaries intact when a queue is held. A producer in an
// earlier packet must be allowed to submit before its consumer is tested.
bool HeldQueueHub::TryEnqueueExecBatch(
    ScarlettCommandQueue* queue,
    UINT count,
    void* const* lists,
    UINT64 frameToken,
    UINT flags,
    bool requireHeld) noexcept
{
    if (IsDeviceRemovedObserved()) return true;
    const auto isHeld = [this, queue]() {
        const auto it = queues_.find(queue);
        return it != queues_.end() && it->second &&
            (!it->second->ops.empty() || it->second->draining);
    };
    // Sole requireHeld determination, linearized before capture under the
    // lock. If the queue becomes unheld during capture, the enqueue block
    // below recreates its state under the same lock and DrainQueueOwned
    // rechecks waits in FIFO order, so no earlier held op can be overtaken.
    if (requireHeld) {
        std::lock_guard lock(mutex_);
        if (!isHeld()) {
            g_heldExecPreCaptureRejects.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
    }

    std::vector<HeldQueueOp> prepared;
    HRESULT hr = S_OK;
    try {
        for (UINT start = 0; start < count;) {
            const auto* first = static_cast<const ScarlettCommandList*>(lists[start]);
            bool hasDeferredScalarWrites = first && IsScarlettCommandListVTable(
                *static_cast<const void* const*>(lists[start])) && !first->deferredCompletionWrites.empty();
            UINT end = start + 1u;
            while (end < count) {
                const void* vtable = lists[end] ? *static_cast<const void* const*>(lists[end]) : nullptr;
                if (!IsScarlettCommandListVTable(vtable)) break;
                const auto* next = static_cast<const ScarlettCommandList*>(lists[end]);
                if (!RecordedCmdListValueWaits(next).empty() || next->recordingOwner ||
                    !next->recordingPrefixes.empty() ||
                    (hasDeferredScalarWrites &&
                     queue_state_detail::NeedsScalarPublicationCut({lists + start, end - start}, *next))) break;
                hasDeferredScalarWrites |= !next->deferredCompletionWrites.empty();
                ++end;
            }
            auto& op = prepared.emplace_back();
            op.frameToken = frameToken;
            op.flags = flags;
            hr = op.CaptureLists(end - start, lists + start);
            if (FAILED(hr)) break;
            op.CaptureHeldAllocators();
            const auto waits = RecordedCmdListValueWaits(static_cast<const ScarlettCommandList*>(lists[start]));
            op.waits.assign(waits.begin(), waits.end());
            for (const auto& wait : op.waits) sync_diag::Note(sync_diag::Hold,
                sync_diag::Ptr(queue), sync_diag::Ptr(lists[start]), wait.resolvedAddress,
                wait.referenceValue, frameToken,
                wait.comparison | (wait.is64Bit ? 0x100u : 0u) |
                    (static_cast<UINT64>(wait.engineFlags) << 16u), 0);
            start = end;
        }
    } catch (...) {
        hr = E_OUTOFMEMORY;
    }
    if (FAILED(hr)) {
        RecordQueueDependencyFailure(queue, hr);
        return true;
    }

    pc_compat::ScarlettCommandAllocator::SetPreResetFlushCallback(&FlushOrderedAsyncSubmissionsForAllocator);
    bool shouldDrain = false;
    try {
        std::lock_guard lock(mutex_);
        auto it = queues_.find(queue);
        if (it == queues_.end()) {
            static_cast<void>(GetHeldQueueWakeState());
            auto state = std::make_unique<HeldQueueState>();
            it = queues_.emplace(queue, std::move(state)).first;
            ScarlettCommandQueue::AddRef(queue);
            it->second->holdsQueueRef = true;
        }
        auto& state = *it->second;
        if (prepared.size() > kMaxHeldOpsPerQueue - state.ops.size()) {
            throw std::bad_alloc{};
        }
        for (auto& op : prepared) {
            op.RetainHeldResetReferences();
            state.ops.push_back(std::move(op));
            totalHeldOps_.fetch_add(1ull, std::memory_order_release);
            if (sync_diag::ActiveRing()) {
                const auto& packet = state.ops.back();
                for (const auto* raw : packet.lists) {
                    const auto* list = static_cast<const ScarlettCommandList*>(raw);
                    for (const auto& write : RecordedCmdListValueWrites(list)) {
                        if (!write.needsDeferredPublish) continue;
                        sync_diag::Note(sync_diag::HeldProducer, sync_diag::Ptr(queue), sync_diag::Ptr(list),
                            write.resolvedAddress, write.value, packet.frameToken, write.is64Bit,
                            write.needsDeferredPublish);
                    }
                }
            }
        }
        if (!state.draining) {
            state.draining = true;
            shouldDrain = true;
        } else {
            state.recheckNeeded = true;
        }
    } catch (...) {
        RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
        FlushQueue(queue, /*eraseAfter=*/true);
        return true;
    }
    // Even synchronous submission needs a progress source: title memory
    // and deferred publications may change without another queue API call.
    if (shouldDrain) DrainQueueOwned(queue);
    if (HasAnyHeld()) {
        auto& wakeState = GetHeldQueueWakeState();
        if (!wakeState.workerStarted.load(std::memory_order_acquire) && !EnsureHeldQueuePolling()) {
            RecordQueueDependencyFailure(queue, E_FAIL);
        }
    }
    return true;
}

// A normal API synchronization boundary must never discard the retained
// recording just because its producer has not been submitted yet.
HRESULT HeldQueueHub::WaitForRetained(
    const ScarlettCommandQueue* queue,
    const ScarlettCommandList* list,
    const pc_compat::ScarlettCommandAllocator* allocator) noexcept
{
    const auto queueStatus = [queue]() noexcept {
        return queue ? queue->dependencyFailure.load(std::memory_order_acquire) : S_OK;
    };
    HRESULT removed = S_OK;
    if (IsDeviceRemovedObserved(&removed)) return removed;
    // The ordered lane has already flushed targeted Reset calls. Most
    // recordings do not use the held lane and need no scheduler scan.
    if ((list && list->heldPacketRefs.load(std::memory_order_acquire) == 0u) ||
        (allocator && !allocator->HasHeldPackets())) {
        return queueStatus();
    }
    if (!list && !allocator && !HasAnyHeld()) return queueStatus();
    if (!EnsureHeldQueuePolling()) return E_FAIL;
    // Wait with a 15s no-progress idle timeout (preserving deadlock detection
    // without false-positive timeouts during 5-12s P0 scene-cut GPU frames)
    // while extending up to 60s when other threads/queues actively make progress.
    const auto idleWindow = std::chrono::milliseconds(kRetainedIdleTimeoutMs);
    const auto startTime = std::chrono::steady_clock::now();
    const auto hardDeadline = startTime + std::chrono::milliseconds(kRetainedHardTimeoutMs);
    auto idleDeadline = (std::min)(startTime + idleWindow, hardDeadline);
    const uint64_t initialProgress = progressEpoch_.load(std::memory_order_acquire);
    uint64_t lastProgress = initialProgress;
    uint64_t lastPsoEpoch =
        pc_compat::translated_shader_cache::ColdPsoCompileActivityEpoch() +
        g_nativePsoCompileActivityEpoch.load(std::memory_order_acquire);
    const auto snapshotWorkActivity = []() noexcept -> uint64_t {
        const auto& phase = GetPhaseProfileCounters();
        const auto& subProf = pc_compat::GetScarlettSubmissionWaitProfile();
        const auto rbStats = pc_compat::SnapshotPlacedBufferReadbackStats();
        return phase.unconditionalWorkHeartbeat.load() +
               phase.closeCount.load() +
               phase.execListsCount.load(std::memory_order_relaxed) +
               phase.computeDispatchCount.load() +
               g_unconditionalQueueWorkEpoch.load(std::memory_order_relaxed) +
               subProf.workerRetiredBatches.load(std::memory_order_relaxed) +
               subProf.asyncCallbacksExecuted.load(std::memory_order_relaxed) +
               subProf.workerCompletionTicks.load(std::memory_order_relaxed) +
               rbStats.published +
               rbStats.droppedRemap +
               rbStats.failed;
    };
    uint64_t lastWorkActivity = snapshotWorkActivity();
    const auto references = [list, allocator](const QueueSubmissionPacket& packet) noexcept {
        return list ? packet.References(list) : allocator ? packet.References(allocator) : true;
    };
    const auto matches = [list, allocator, &references](const HeldQueueState& state) noexcept {
        if (!list && !allocator) return !state.ops.empty() || state.draining;
        return (state.inFlight && references(*state.inFlight)) ||
            std::any_of(state.ops.begin(), state.ops.end(), references);
    };
    std::unique_lock lock(mutex_);
    for (;;) {
        if (IsDeviceRemovedObserved(&removed)) return removed;
        if (IsProcessShuttingDownForQueueWorkers()) return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
        const HRESULT status = queueStatus();
        if (FAILED(status)) return status;
        bool pending = false;
        if (queue) {
            // A queue-scoped wait already has the exact map key. Only list
            // and allocator resets without a queue need a global scan.
            const auto it = queues_.find(const_cast<ScarlettCommandQueue*>(queue));
            pending = it != queues_.end() && it->second && matches(*it->second);
        } else {
            for (const auto& [candidate, state] : queues_) {
                if (!state || !matches(*state)) continue;
                const HRESULT failure = candidate->dependencyFailure.load(std::memory_order_acquire);
                if (FAILED(failure)) return failure;
                pending = true;
            }
        }
        if (!pending) return S_OK;
        const auto now = std::chrono::steady_clock::now();
        const uint64_t curProgress = progressEpoch_.load(std::memory_order_acquire);
        const uint64_t activeDrains = activeDrainingCount_.load(std::memory_order_acquire);
        const uint32_t activePsoCompiles =
            pc_compat::translated_shader_cache::ActiveColdPsoCompileCount() +
            g_activeNativePsoCompiles.load(std::memory_order_acquire);
        const uint64_t curPsoEpoch =
            pc_compat::translated_shader_cache::ColdPsoCompileActivityEpoch() +
            g_nativePsoCompileActivityEpoch.load(std::memory_order_acquire);
        const uint64_t curWorkActivity = snapshotWorkActivity();
        if (curProgress != lastProgress || activeDrains > 0ull ||
            activePsoCompiles > 0u || curPsoEpoch != lastPsoEpoch ||
            curWorkActivity != lastWorkActivity) {
            lastProgress = curProgress;
            lastPsoEpoch = curPsoEpoch;
            lastWorkActivity = curWorkActivity;
            idleDeadline = (std::min)(now + idleWindow, hardDeadline);
        }
        const auto waitDeadline = (std::min)(idleDeadline, hardDeadline);
        if (now >= waitDeadline) {
            UINT64 blockedKind = 0ull;
            UINT64 blockedWaitAddr = 0ull;
            UINT64 blockedWaitRef = 0ull;
            UINT64 blockedWaitCur = 0ull;
            UINT64 blockedQueuePtr = sync_diag::Ptr(queue);
            for (const auto& [candidate, state] : queues_) {
                if (!state || (queue && candidate != queue) || !matches(*state)) continue;
                // Name the queue actually retaining this object. Its head
                // can block the matching packet even if the head uses a
                // different allocator or command list.
                blockedQueuePtr = sync_diag::Ptr(candidate);
                if (state->inFlight) {
                    blockedKind = static_cast<UINT64>(state->inFlight->kind);
                    blockedWaitAddr = sync_diag::Ptr(state->inFlight->fence.Get());
                    blockedWaitRef = state->inFlight->fenceValue;
                    if (state->inFlight->fence) blockedWaitCur = state->inFlight->fence->GetCompletedValue();
                    break;
                }
                if (state->ops.empty()) break;
                const auto& front = state->ops.front();
                blockedKind = static_cast<UINT64>(front.kind);
                if (!front.waits.empty()) {
                    blockedWaitAddr = front.waits.front().resolvedAddress;
                    blockedWaitRef = front.waits.front().referenceValue;
                    (void)TryReadSyncMemoryValue(blockedWaitAddr, front.waits.front().is64Bit, blockedWaitCur);
                } else {
                    blockedWaitAddr = sync_diag::Ptr(front.fence.Get());
                    blockedWaitRef = front.fenceValue;
                    if (front.fence) blockedWaitCur = front.fence->GetCompletedValue();
                }
                break;
            }
            const UINT64 elapsedMs = static_cast<UINT64>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - startTime).count());
            RecordSyncTimeout(
                "WaitForRetained", elapsedMs, blockedQueuePtr,
                list ? sync_diag::Ptr(list) : sync_diag::Ptr(allocator),
                totalHeldOps_.load(std::memory_order_relaxed),
                curProgress - initialProgress,
                blockedKind, blockedWaitAddr, blockedWaitRef, blockedWaitCur);
            sync_diag::Note(sync_diag::RetainedTimeout, sync_diag::Ptr(queue),
                sync_diag::Ptr(list), sync_diag::Ptr(allocator),
                totalHeldOps_.load(std::memory_order_relaxed));
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        const auto wakeSlice = (std::min)(waitDeadline, now + std::chrono::milliseconds(500));
        cv_.wait_until(lock, wakeSlice);
    }
}

void HeldQueueHub::ReleaseReadyQueues(bool forceAll) noexcept
{
    if (!forceAll && !HasAnyHeld()) {
        return;
    }
    if (IsDeviceRemovedObserved()) {
        DiscardHeldOnDeviceRemoved();
        return;
    }
    if (forceAll) {
        const UINT64 deadline = GetTickCount64() + kMandatoryDrainMs;
        // Keep other queues runnable while waiting at a mandatory boundary.
        for (;;) {
            ReleaseReadyQueues(false);
            ScarlettCommandQueue* queue = nullptr;
            {
                std::lock_guard lock(mutex_);
                for (auto& [candidate, state] : queues_) {
                    if (state && (!state->ops.empty() || state->draining)) {
                        queue = candidate;
                        ScarlettCommandQueue::AddRef(queue);
                        break;
                    }
                }
            }
            if (!queue) return;
            FlushQueue(queue, false, deadline);
            ScarlettCommandQueue::Release(queue);
            if (IsProcessShuttingDownForQueueWorkers() || IsDeviceRemovedObserved()) return;
        }
    }
    std::vector<ScarlettCommandQueue*> toDrain;
    {
        std::lock_guard lock(mutex_);
        for (auto& [queue, state] : queues_) {
            if (!state || state->ops.empty()) {
                continue;
            }
            if (!state->draining) {
                state->draining = true;
                try {
                    toDrain.push_back(queue);
                    ScarlettCommandQueue::AddRef(queue);
                } catch (...) {
                    state->draining = false;
                }
            } else {
                state->recheckNeeded = true;
            }
        }
    }
    for (ScarlettCommandQueue* q : toDrain) {
        DrainQueueOwned(q);
        ScarlettCommandQueue::Release(q);
    }
}

void HeldQueueHub::FlushQueue(
    ScarlettCommandQueue* queue,
    bool eraseAfter,
    UINT64 deadline,
    const ScarlettCommandList* list,
    const ID3D12CommandAllocator* allocator) noexcept
{
    if (!queue) {
        return;
    }
    if (IsDeviceRemovedObserved()) {
        DiscardHeldOnDeviceRemoved(queue, eraseAfter);
        return;
    }
    if (!deadline) deadline = GetTickCount64() + kMandatoryDrainMs;
    const auto references = [list, allocator](const QueueSubmissionPacket& packet) noexcept {
        return list ? packet.References(list) : allocator ? packet.References(allocator) : true;
    };
    const auto needsDrain = [&](const HeldQueueState& state) noexcept {
        if (!list && !allocator) return !state.ops.empty() || state.draining;
        return (state.inFlight && references(*state.inFlight)) ||
            std::any_of(state.ops.begin(), state.ops.end(), references);
    };
    const bool pollingActive = EnsureHeldQueuePolling();
    sync_diag::Note(sync_diag::DrainBegin, sync_diag::Ptr(queue), deadline, eraseAfter,
        sync_diag::Ptr(list), sync_diag::Ptr(allocator));
    for (;;) {
        bool deadlineAssigned = false;
        {
            std::unique_lock lock(mutex_);
            auto it = queues_.find(queue);
            if (it == queues_.end() || !it->second || !needsDrain(*it->second)) break;
            auto& q = *it->second;
            // A targeted Reset must not impose a stale deadline on an
            // unrelated suffix after its recording has been submitted.
            if (GetTickCount64() >= deadline && !q.drainDeadline) {
                q.drainDeadline = deadline;
                GetHeldQueueWakeState().UpdateDeadline(queue, deadline);
                deadlineAssigned = true;
            }
        }
        if (deadlineAssigned && !OrderedAsyncSubmitLane::IsOnWorkerThread()) {
            GetHeldQueueWakeState().SignalWake();
        }
        // No scheduler lock is held while another queue submits or while
        // publication progresses. The producer may not yet be enqueued.
        ReleaseReadyQueues(false);
        std::unique_lock lock(mutex_);
        const auto it = queues_.find(queue);
        if (it == queues_.end() || !it->second || !needsDrain(*it->second)) break;
        if (IsProcessShuttingDownForQueueWorkers() || IsDeviceRemovedObserved()) break;
        DWORD waitMs = 1u;
        if (pollingActive && !OrderedAsyncSubmitLane::IsOnWorkerThread()) {
            const UINT64 now = GetTickCount64();
            const UINT64 remaining = now < deadline ? (deadline - now) : 0ull;
            waitMs = remaining == 0ull
                ? 1u
                : static_cast<DWORD>((std::min)(remaining, UINT64{50ull}));
        }
        // Ignore notifications from unsuccessful probes. Otherwise several
        // Reset callers can repeatedly wake one another without progress.
        cv_.wait_for(lock, std::chrono::milliseconds(waitMs), [&] {
            const auto current = queues_.find(queue);
            return current == queues_.end() || !current->second || !needsDrain(*current->second);
        });
    }
    sync_diag::Note(sync_diag::DrainEnd, sync_diag::Ptr(queue),
        static_cast<UINT32>(queue->dependencyFailure.load(std::memory_order_acquire)));
    if (eraseAfter) {
        ScarlettCommandQueue* queueToRelease = nullptr;
        {
            std::lock_guard lock(mutex_);
            auto it = queues_.find(queue);
            if (it != queues_.end() && it->second && !it->second->draining && it->second->ops.empty()) {
                if (it->second->holdsQueueRef) {
                    queueToRelease = it->first;
                    it->second->holdsQueueRef = false;
                }
                queues_.erase(it);
            }
        }
        if (queueToRelease) {
            ScarlettCommandQueue::Release(queueToRelease);
        }
    }
}

void HeldQueueHub::DiscardHeldOnDeviceRemoved(ScarlettCommandQueue* queue,
    bool eraseWhenIdle, bool finishOwnedDrain) noexcept
{
    for (;;) {
        decltype(queues_)::node_type idleState;
        HeldQueueOp dropped;
        ComPtr<ID3D12Fence> releasedBlockerFence;
        bool droppedPacket = false;
        {
            std::lock_guard lock(mutex_);
            for (auto it = queue ? queues_.find(queue) : queues_.begin(); it != queues_.end(); ++it) {
                auto& state = it->second;
                if (state) {
                    state->drainDeadline = 0;
                    if (finishOwnedDrain) {
                        state->draining = false;
                        state->inFlight = nullptr;
                    }
                }
                // Extract the entire idle state without allocating another
                // container. An active drain still owns its in-flight packet.
                const bool extractIdle = eraseWhenIdle && (!state || !state->draining);
                const bool hasQueuedPacket = state && !state->ops.empty();
                if (!extractIdle && !hasQueuedPacket && !queue) continue;
                GetHeldQueueWakeState().ClearBlocker(it->first, releasedBlockerFence);
                if (extractIdle) {
                    if (hasQueuedPacket) {
                        totalHeldOps_.fetch_sub(static_cast<uint64_t>(state->ops.size()), std::memory_order_acq_rel);
                    }
                    idleState = queues_.extract(it);
                } else if (hasQueuedPacket) {
                    dropped = std::move(state->ops.front());
                    state->ops.pop_front();
                    totalHeldOps_.fetch_sub(1ull, std::memory_order_acq_rel);
                    droppedPacket = true;
                }
                break;
            }
            cv_.notify_all();
        }
        // Native queue and packet destruction can call back into the hub.
        // Release the queue reference before destroying its discarded packets.
        if (idleState && idleState.mapped() && idleState.mapped()->holdsQueueRef) {
            ScarlettCommandQueue::Release(idleState.key());
        }
        if (!idleState && !droppedPacket) break;
    }
}

void HeldQueueHub::DrainQueueOwned(ScarlettCommandQueue* queue) noexcept
{
    std::vector<RequiredCrossQueueFenceWait> fenceWaits;
    auto& wakeState = GetHeldQueueWakeState();
    for (;;) {
        if (IsDeviceRemovedObserved()) {
            DiscardHeldOnDeviceRemoved(queue, /*eraseWhenIdle=*/true, /*finishOwnedDrain=*/true);
            return;
        }
        HeldQueueOp op{};
        bool hasOp = false;
        bool unresolvedForcedWait = false;
        ScarlettCommandQueue* queueToRelease = nullptr;
        ComPtr<ID3D12Fence> releasedBlockerFence;
        bool shouldWakeWorker = false;
        bool parkedBlocked = false;
        RequiredCrossQueueFenceWait titleFenceWait{};
        ThreadBlockerHint publicationSample;
        fenceWaits.clear();
        {
            ScopedBlockerCapture blockerCapture;
            std::lock_guard lock(mutex_);
            const auto it = queues_.find(queue);
            if (it == queues_.end() || !it->second) {
                wakeState.ClearBlocker(queue, releasedBlockerFence);
                cv_.notify_all();
                parkedBlocked = true;
            } else {
                HeldQueueState& q = *it->second;
                q.recheckNeeded = false;
                if (q.ops.empty()) {
                    q.draining = false;
                    q.drainDeadline = 0;
                    wakeState.ClearBlocker(queue, releasedBlockerFence);
                    if (q.holdsQueueRef) {
                        queueToRelease = it->first;
                        q.holdsQueueRef = false;
                    }
                    queues_.erase(it);
                    cv_.notify_all();
                } else {
                    HeldQueueOp& front = q.ops.front();
                    const bool failed = FAILED(queue->dependencyFailure.load(std::memory_order_acquire));
                    bool ready = failed;
                    if (!failed && front.kind == HeldQueueOp::Kind::Wait) {
                        const HRESULT status = CheckTitleFenceWait(
                            queue, front.fence.Get(), front.fenceValue, titleFenceWait);
                        if (FAILED(status)) RecordQueueDependencyFailure(queue, status);
                        ready = status != S_FALSE;
                    } else if (!failed && front.kind == HeldQueueOp::Kind::Signal) {
                        ready = CheckSignalPublication(queue) != S_FALSE;
                    }
                    if (!ready && front.kind == HeldQueueOp::Kind::Exec) {
                        ready = true;
                        for (const auto& w : front.waits) {
                            blockerCapture.Reset();
                            const HRESULT status = GpuValueSyncHub::Instance().CheckValueWait(queue, w, fenceWaits);
                            if (status != S_OK) {
                                RecordQueueDependencyFailure(queue, status);
                                ready = FAILED(status);
                                break;
                            }
                        }
                    }
                    const bool expired = q.drainDeadline && GetTickCount64() >= q.drainDeadline;
                    if (!ready && !expired) {
                        const UINT64 now = GetTickCount64();
                        const bool logBlocked = q.lastBlockedLog == 0 || now - q.lastBlockedLog >= 100 ||
                            q.lastBlockedDepth != q.ops.size();
                        if (logBlocked) {
                            q.lastBlockedLog = now;
                            q.lastBlockedDepth = q.ops.size();
                            sync_diag::Note(sync_diag::HeldBlocked, sync_diag::Ptr(queue), q.ops.size(),
                                front.waits.size(), front.frameToken, totalHeldOps_.load(std::memory_order_relaxed));
                            sync_diag::Note(sync_diag::HeldFront, sync_diag::Ptr(queue),
                                static_cast<UINT64>(front.kind), sync_diag::Ptr(front.fence.Get()),
                                front.fenceValue, front.lists.empty() ? 0 : sync_diag::Ptr(front.lists.front()));
                        }
                        if (q.recheckNeeded) continue;
                        ComPtr<ID3D12Fence> watchFence;
                        UINT64 watchValue = 0ull;
                        bool watchHasStatus = false;
                        bool watchNeedsPolling = false;
                        if (front.kind == HeldQueueOp::Kind::Wait) {
                            watchFence = pc_compat::ScarlettFence::NativeReference(front.fence.Get());
                            watchValue = front.fenceValue;
                            watchNeedsPolling = !watchFence || watchValue == 0ull;
                        } else {
                            watchFence = blockerCapture.hint.fence;
                            watchValue = blockerCapture.hint.value;
                            watchHasStatus = blockerCapture.hint.hasStatus;
                            watchNeedsPolling = !watchFence || watchValue == 0ull;
                        }
                        const bool changed = wakeState.SetBlocker(
                            queue, watchFence.Get(), watchValue, watchHasStatus,
                            watchNeedsPolling, q.drainDeadline, releasedBlockerFence);
                        if (logBlocked && blockerCapture.hint.nativeFence) {
                            publicationSample = std::move(blockerCapture.hint);
                        }
                        shouldWakeWorker = changed && !OrderedAsyncSubmitLane::IsOnWorkerThread();
                        q.draining = false;
                        cv_.notify_all();
                        parkedBlocked = true;
                    } else {
                        // Only an actual expired mandatory drain can reject an
                        // unresolved wait. Never run the consumer speculatively.
                        unresolvedForcedWait = !ready;
                        sync_diag::Note(sync_diag::HeldReady, sync_diag::Ptr(queue), q.ops.size(),
                            front.waits.size(), front.frameToken, ready, static_cast<UINT64>(front.kind));
                        op = std::move(front);
                        q.ops.pop_front();
                        activeDrainingCount_.fetch_add(1ull, std::memory_order_acq_rel);
                        if (q.ops.empty()) {
                            q.drainDeadline = 0;
                            wakeState.ClearBlocker(queue, releasedBlockerFence);
                        }
                        q.inFlight = &op;
                        hasOp = true;
                    }
                }
            }
        }
        releasedBlockerFence.Reset();
        if (publicationSample.nativeFence) {
            // Read GPU first so a later CPU sample can prove the GPU finished
            // while publication was still pending. Both samples are diagnostic.
            const UINT64 nativeCompleted = publicationSample.nativeFence->GetCompletedValue();
            const UINT64 publicationCompleted = publicationSample.fence->GetCompletedValue();
            sync_diag::Note(sync_diag::ValuePublicationPending,
                sync_diag::Ptr(queue), sync_diag::Ptr(publicationSample.fence.Get()), publicationSample.value,
                publicationCompleted, sync_diag::Ptr(publicationSample.nativeFence.Get()),
                publicationSample.nativeValue, nativeCompleted);
        }
        if (shouldWakeWorker) {
            wakeState.SignalWake();
        }
        if (parkedBlocked) {
            return;
        }
        if (queueToRelease) {
            ScarlettCommandQueue::Release(queueToRelease);
            return;
        }
        if (!hasOp) {
            return;
        }
        bool retrySignal = false;
        ComPtr<ID3D12Fence> retryFence;
        UINT64 retryValue = 0ull;
        bool retryHasStatus = false;
        if (unresolvedForcedWait) {
            UINT64 waitAddr = 0ull;
            UINT64 waitRef = 0ull;
            UINT64 waitCur = 0ull;
            if (!op.waits.empty()) {
                waitAddr = op.waits.front().resolvedAddress;
                waitRef = op.waits.front().referenceValue;
                (void)TryReadSyncMemoryValue(waitAddr, op.waits.front().is64Bit, waitCur);
            } else {
                waitAddr = sync_diag::Ptr(op.fence.Get());
                waitRef = op.fenceValue;
                if (op.fence) waitCur = op.fence->GetCompletedValue();
            }
            RecordSyncTimeout(
                "DrainForcedWait", kMandatoryDrainMs, sync_diag::Ptr(queue),
                op.lists.empty() ? 0ull : sync_diag::Ptr(op.lists.front()),
                totalHeldOps_.load(std::memory_order_relaxed),
                static_cast<UINT64>(op.kind),
                static_cast<UINT64>(op.waits.size()),
                waitAddr, waitRef, waitCur);
            RecordQueueDependencyFailure(queue, HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        } else if (op.kind == HeldQueueOp::Kind::Signal) {
            ScopedBlockerCapture signalCapture;
            const HRESULT hr = SignalImmediate(queue, op.fence.Get(), op.fenceValue);
            retrySignal = hr == S_FALSE;
            if (retrySignal) {
                retryFence = signalCapture.hint.fence;
                retryValue = signalCapture.hint.value;
                retryHasStatus = signalCapture.hint.hasStatus;
            }
            if (!retrySignal) RecordQueueDependencyFailure(queue, hr);
        } else if (op.kind == HeldQueueOp::Kind::Wait) {
            const HRESULT hr = EnqueueRequiredFenceWaits(queue, {&titleFenceWait, 1u});
            sync_diag::Note(sync_diag::TitleFenceWait, sync_diag::Ptr(queue),
                sync_diag::Ptr(op.fence.Get()), op.fenceValue, SUCCEEDED(hr), static_cast<UINT32>(hr));
        } else if (SUCCEEDED(EnqueueRequiredFenceWaits(queue, fenceWaits))) {
            if (!op.lists.empty()) {
                queue_state_detail::ExecuteCommandListsImmediateFromPacket(queue, op);
            }
        }
        if (!retrySignal && !unresolvedForcedWait) {
            NoteProgress();
        }
        bool wakeForRetry = false;
        {
            std::lock_guard lock(mutex_);
            bool requeuedRetry = false;
            const auto it = queues_.find(queue);
            if (it != queues_.end() && it->second) {
                it->second->inFlight = nullptr;
                if (retrySignal) {
                    // Publication changed between the readiness check and
                    // native submission. Preserve FIFO and retry later.
                    try {
                        it->second->ops.push_front(std::move(op));
                        requeuedRetry = true;
                        it->second->draining = false;
                        const bool changed = wakeState.SetBlocker(
                            queue, retryFence.Get(), retryValue, retryHasStatus,
                            !retryFence || retryValue == 0ull, it->second->drainDeadline,
                            releasedBlockerFence);
                        wakeForRetry = changed && !OrderedAsyncSubmitLane::IsOnWorkerThread();
                    } catch (...) {
                        retrySignal = false;
                        RecordQueueDependencyFailure(queue, E_OUTOFMEMORY);
                    }
                }
            }
            if (!requeuedRetry) {
                totalHeldOps_.fetch_sub(1ull, std::memory_order_acq_rel);
            }
            activeDrainingCount_.fetch_sub(1ull, std::memory_order_acq_rel);
            cv_.notify_all();
        }
        releasedBlockerFence.Reset();
        if (wakeForRetry) {
            wakeState.SignalWake();
        }
        if (retrySignal) return;
    }
}

OrderedAsyncOp::OrderedAsyncOp(OrderedAsyncOp&& other) noexcept
{
    Swap(other);
}

OrderedAsyncOp& OrderedAsyncOp::operator=(OrderedAsyncOp&& other) noexcept
{
    OrderedAsyncOp replaced(std::move(other));
    Swap(replaced);
    return *this;
}

OrderedAsyncOp::~OrderedAsyncOp() noexcept
{
    presentTask = nullptr;
    ReleaseReferences();
    if (queue) {
        ScarlettCommandQueue::Release(queue);
    }
}

void OrderedAsyncOp::Swap(OrderedAsyncOp& other) noexcept
{
    using std::swap;
    QueueSubmissionPacket::Swap(other);
    swap(seq, other.seq);
    swap(queue, other.queue);
    swap(isPresent, other.isPresent);
    presentTask.swap(other.presentTask);
}

OrderedAsyncSubmitLane* OrderedAsyncSubmitLane::Instance() noexcept
{
    // Intentionally leaked process-lifetime singleton so DLL teardown never joins under loader lock.
    static auto* s_instance = []() noexcept -> OrderedAsyncSubmitLane* {
        try {
            return new OrderedAsyncSubmitLane();
        } catch (...) {
            return nullptr;
        }
    }();
    return s_instance;
}

bool OrderedAsyncSubmitLane::IsOnWorkerThread() noexcept
{
    return OnWorkerFlag();
}

bool OrderedAsyncSubmitLane::HasPendingOrInFlight() const noexcept
{
    return pendingOrInFlight_.load(std::memory_order_acquire) != 0ull;
}

bool OrderedAsyncSubmitLane::EnsureHeldPolling() noexcept
{
    bool justStarted = false;
    {
        std::lock_guard lock(mutex_);
        if (!EnsureWorkerStartedLocked(justStarted)) return false;
    }
    GetHeldQueueWakeState().SignalWake();
    workerCv_.notify_one();
    return true;
}

void OrderedAsyncSubmitLane::SetQueueSuspended(const ScarlettCommandQueue* queue, bool suspended) noexcept
{
    if (!queue) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (suspended) {
        try {
            suspendedQueues_.insert(queue);
        } catch (...) {
        }
    } else {
        suspendedQueues_.erase(queue);
    }
}

bool OrderedAsyncSubmitLane::TryEnqueueExec(
    ScarlettCommandQueue* self,
    UINT count,
    void* const* lists,
    UINT64 frameToken,
    UINT flags) noexcept
{
    if (!self || !self->desktop || !lists || count == 0u ||
        (flags & ~3u) != 0u ||
        IsProcessShuttingDownForQueueWorkers() ||
        IsDeviceRemovedObserved()) {
        syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    const bool phaseProfile = PhaseProfileEnabled();
    const uint64_t enqueueStart = phaseProfile ? QueryTicks() : 0ull;

    for (UINT i = 0u; i < count; ++i) {
        void* const raw = lists[i];
        const void* const vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
        if (!IsScarlettCommandListVTable(vtable)) {
            syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        const auto* list = static_cast<const ScarlettCommandList*>(raw);
        if (!list->desktop || !list->closed || FAILED(list->recordingStatus)) {
            syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        std::span<const std::uint32_t> packets;
        if (!list->stream.Recorded(packets) || !packets.empty()) {
            syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        for (UINT prev = 0u; prev < i; ++prev) {
            if (lists[prev] == raw) {
                syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
                return false;
            }
        }
    }

    // Ensure any deferred-open empty gen-1 list is natively closed before returning.
    for (UINT i = 0u; i < count; ++i) {
        static_cast<void>(RecordedPlacedBufferReadbacks(
            static_cast<const ScarlettCommandList*>(lists[i])));
    }

    // Advisory pre-capture screen only: brief locked read, released before
    // CaptureLists. The locked section below rechecks suspended/active and
    // post-backpressure state as the final admission determination, so a
    // transition after this screen passes is still caught there.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (suspendedQueues_.find(self) != suspendedQueues_.end() ||
            HasAnyListActive(ops_, inFlightPacket_, lists, count)) {
            g_orderedExecPreCaptureRejects.fetch_add(1ull, std::memory_order_relaxed);
            syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
    }

    OrderedAsyncOp op{};
    op.kind = OrderedAsyncOp::Kind::Exec;
    op.frameToken = frameToken;
    op.flags = flags;
    if (FAILED(op.CaptureLists(count, lists))) {
        syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    ScarlettCommandQueue::AddRef(self);
    op.queue = self;

    const uint32_t maxDepth = OrderedAsyncSubmitMaxDepth();
    bool enqueued = false;
    bool logWorkerStarted = false;
    uint64_t backpressureWaitTicks = 0ull;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        uint64_t holdStart = QueryTicks();
        auto accumulateHold = [&]() {
            const uint64_t holdEnd = QueryTicks();
            if (holdEnd > holdStart) {
                g_orderedAdmissionMutexHoldTicks.fetch_add(holdEnd - holdStart, std::memory_order_relaxed);
            }
            holdStart = holdEnd;
        };
        if (suspendedQueues_.find(self) != suspendedQueues_.end() ||
            !EnsureWorkerStartedLocked(logWorkerStarted)) {
            accumulateHold();
            lock.unlock();
            g_orderedExecPostCaptureRejects.fetch_add(1ull, std::memory_order_relaxed);
            syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        // If any list in this batch is already pending or in-flight in the async lane,
        // fall back to ordered synchronous submission. Preparation still uses
        // mutable per-list state and must not overlap another execution of it.
        if (HasAnyListActiveLocked(op.lists)) {
            accumulateHold();
            lock.unlock();
            g_orderedExecPostCaptureRejects.fetch_add(1ull, std::memory_order_relaxed);
            syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        if (ops_.size() >= static_cast<size_t>(maxDepth)) {
            backpressureWaits_.fetch_add(1ull, std::memory_order_relaxed);
            accumulateHold();
            const uint64_t waitStart = phaseProfile ? QueryTicks() : 0ull;
            while (ops_.size() >= static_cast<size_t>(maxDepth) &&
                   !IsDeviceRemovedObserved() &&
                   !IsProcessShuttingDownForQueueWorkers() &&
                   !workerFailed_) {
                spaceCv_.wait_for(lock, std::chrono::milliseconds(250));
            }
            holdStart = QueryTicks();
            if (phaseProfile) {
                const uint64_t waitEnd = QueryTicks();
                if (waitEnd > waitStart) {
                    backpressureWaitTicks = waitEnd - waitStart;
                }
            }
            if (IsDeviceRemovedObserved() ||
                IsProcessShuttingDownForQueueWorkers() ||
                workerFailed_ ||
                suspendedQueues_.find(self) != suspendedQueues_.end() ||
                HasAnyListActiveLocked(op.lists)) {
                accumulateHold();
                lock.unlock();
                g_orderedExecPostCaptureRejects.fetch_add(1ull, std::memory_order_relaxed);
                syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
                return false;
            }
        }
        try {
            const uint64_t assignedSeq = nextSeq_;
            ops_.push_back(std::move(op));
            ops_.back().seq = assignedSeq;
            ++nextSeq_;
            const uint64_t curDepth =
                pendingOrInFlight_.fetch_add(1ull, std::memory_order_release) + 1ull;
            RecordMaxDepth(curDepth);
            enqueued = true;
        } catch (...) {
            enqueued = false;
        }
        accumulateHold();
    }
    if (logWorkerStarted) {
        pc_compat::Trace("[pc_compat] Scarlett ordered async submit worker started (maxDepth=%u)", maxDepth);
    }
    if (!enqueued) {
        syncFallback_.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    GetHeldQueueWakeState().SignalWake();
    workerCv_.notify_one();
    enqueuedExec_.fetch_add(1ull, std::memory_order_relaxed);
    if (phaseProfile) {
        const uint64_t enqueueEnd = QueryTicks();
        if (enqueueEnd > enqueueStart) {
            const uint64_t totalTicks = enqueueEnd - enqueueStart;
            const uint64_t pureEnqueue =
                (totalTicks > backpressureWaitTicks) ? (totalTicks - backpressureWaitTicks) : 0ull;
            callerEnqueueTicks_.fetch_add(pureEnqueue, std::memory_order_relaxed);
        }
        if (backpressureWaitTicks > 0ull) {
            callerWaitTicks_.fetch_add(backpressureWaitTicks, std::memory_order_relaxed);
        }
    }
    return true;
}

bool OrderedAsyncSubmitLane::TryEnqueueFenceOpIfQueueActive(
    OrderedAsyncOp::Kind kind,
    ScarlettCommandQueue* self,
    ID3D12Fence* fence,
    UINT64 value) noexcept
{
    if (!self || !fence || IsProcessShuttingDownForQueueWorkers() || IsDeviceRemovedObserved()) {
        return false;
    }
    const bool phaseProfile = PhaseProfileEnabled();
    const uint64_t startTicks = phaseProfile ? QueryTicks() : 0ull;
    bool enqueued = false;
    bool needFlushQueue = false;
    bool logWorkerStarted = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // For Signal, only queue when this queue has prior queued/in-flight ops so an idle
        // queue signals immediately. For Wait, queue whenever ANY queue has pending/in-flight
        // ops to preserve strict global FIFO order across cross-queue Signal -> Wait pairs.
        const bool mustOrder = (kind == OrderedAsyncOp::Kind::Wait)
            ? (!ops_.empty() || inFlightSeq_ != 0ull)
            : HasQueueOpsLocked(self);
        if (!mustOrder) {
            return false;
        }
        if (suspendedQueues_.find(self) != suspendedQueues_.end() ||
            !EnsureWorkerStartedLocked(logWorkerStarted) ||
            ops_.size() >= static_cast<size_t>(OrderedAsyncSubmitMaxDepth())) {
            // Fence operations share the same bound as command packets.
            needFlushQueue = true;
        } else {
            try {
                ops_.emplace_back();
                OrderedAsyncOp& slot = ops_.back();
                slot.seq = nextSeq_++;
                slot.kind = kind;
                slot.fence = fence;
                slot.fenceValue = value;
                ScarlettCommandQueue::AddRef(self);
                slot.queue = self;
                const uint64_t curDepth =
                    pendingOrInFlight_.fetch_add(1ull, std::memory_order_release) + 1ull;
                RecordMaxDepth(curDepth);
                enqueued = true;
            } catch (...) {
                needFlushQueue = true;
            }
        }
    }
    if (logWorkerStarted) {
        pc_compat::Trace(
            "[pc_compat] Scarlett ordered async submit worker started (maxDepth=%u)",
            OrderedAsyncSubmitMaxDepth());
    }
    if (enqueued) {
        GetHeldQueueWakeState().SignalWake();
        workerCv_.notify_one();
        if (kind == OrderedAsyncOp::Kind::Signal) {
            enqueuedSignal_.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            enqueuedWait_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (phaseProfile) {
            const uint64_t endTicks = QueryTicks();
            if (endTicks > startTicks) {
                callerEnqueueTicks_.fetch_add(endTicks - startTicks, std::memory_order_relaxed);
            }
        }
        return true;
    }
    if (needFlushQueue) {
        // Wait may depend on a different queue's earlier Signal. A
        // per-queue drain alone does not preserve the global lane order.
        if (kind == OrderedAsyncOp::Kind::Wait) DrainAll(DrainReason::Fallback);
        else FlushQueue(self, /*eraseAfter=*/false);
    }
    return false;
}

bool OrderedAsyncSubmitLane::TryEnqueuePresent(
    ScarlettCommandQueue* self,
    std::function<HRESULT()> presentTask) noexcept
{
    const auto presentAsyncEnabled = []() noexcept -> bool {
        const auto readEnv = []() noexcept -> bool {
            wchar_t value[2]{};
            return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_ASYNC_PRESENT", value, 2u) == 1u &&
                   value[0] == L'1';
        };
        static const bool s_cached = readEnv();
        return s_cached;
    };
    if (!self || !presentTask || !OrderedAsyncSubmitEnabled() || !presentAsyncEnabled() ||
        IsOnWorkerThread() || IsProcessShuttingDownForQueueWorkers() || IsDeviceRemovedObserved()) {
        return false;
    }

    OrderedAsyncOp op{};
    op.isPresent = true;
    op.presentTask = std::move(presentTask);
    ScarlettCommandQueue::AddRef(self);
    op.queue = self;

    bool enqueued = false;
    bool logWorkerStarted = false;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (suspendedQueues_.find(self) != suspendedQueues_.end() ||
            !EnsureWorkerStartedLocked(logWorkerStarted)) {
            lock.unlock();
            return false;
        }
        while (pendingPresents_ >= kMaxInFlightPresents &&
               !IsDeviceRemovedObserved() &&
               !IsProcessShuttingDownForQueueWorkers() &&
               !workerFailed_) {
            spaceCv_.wait_for(lock, std::chrono::milliseconds(100));
        }
        if (IsDeviceRemovedObserved() ||
            IsProcessShuttingDownForQueueWorkers() ||
            workerFailed_ ||
            suspendedQueues_.find(self) != suspendedQueues_.end()) {
            lock.unlock();
            return false;
        }
        try {
            const uint64_t assignedSeq = nextSeq_;
            ops_.push_back(std::move(op));
            ops_.back().seq = assignedSeq;
            ++nextSeq_;
            ++pendingPresents_;
            const uint64_t curDepth =
                pendingOrInFlight_.fetch_add(1ull, std::memory_order_release) + 1ull;
            RecordMaxDepth(curDepth);
            enqueued = true;
        } catch (...) {
            enqueued = false;
        }
    }
    if (logWorkerStarted) {
        pc_compat::Trace("[pc_compat] Scarlett ordered async submit worker started (maxDepth=%u)",
                         OrderedAsyncSubmitMaxDepth());
    }
    if (!enqueued) {
        return false;
    }
    GetHeldQueueWakeState().SignalWake();
    workerCv_.notify_one();
    return true;
}

HRESULT OrderedAsyncSubmitLane::DrainAll(DrainReason reason, DWORD timeoutMs) noexcept
{
    if (IsOnWorkerThread() || !HasPendingOrInFlight()) {
        return S_OK;
    }
    const bool phaseProfile = PhaseProfileEnabled();
    std::unique_lock<std::mutex> lock(mutex_);
    if (ops_.empty() && inFlightSeq_ == 0ull) {
        return S_OK;
    }
    const uint64_t targetSeq = !ops_.empty() ? ops_.back().seq : inFlightSeq_;
    switch (reason) {
    case DrainReason::PageTable:
        drainedByPageFlush_.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case DrainReason::Fallback:
        drainedByFallback_.fetch_add(1ull, std::memory_order_relaxed);
        break;
    }
    return WaitForSeqLocked(lock, targetSeq, phaseProfile, timeoutMs);
}

HRESULT OrderedAsyncSubmitLane::FlushQueue(const ScarlettCommandQueue* queue, bool eraseAfter, DWORD timeoutMs) noexcept
{
    if (!queue) {
        return E_INVALIDARG;
    }
    if (IsOnWorkerThread()) {
        if (eraseAfter) {
            std::lock_guard<std::mutex> lock(mutex_);
            suspendedQueues_.erase(queue);
        }
        return S_OK;
    }
    if (!eraseAfter && !HasPendingOrInFlight()) {
        return S_OK;
    }
    const bool phaseProfile = PhaseProfileEnabled();
    std::unique_lock<std::mutex> lock(mutex_);
    uint64_t targetSeq = (inFlightQueue_ == queue) ? inFlightSeq_ : 0ull;
    for (const auto& op : ops_) {
        if (op.queue == queue) {
            targetSeq = op.seq;
        }
    }
    if (targetSeq != 0ull) {
        drainedByQueueFlush_.fetch_add(1ull, std::memory_order_relaxed);
        const HRESULT hr = WaitForSeqLocked(lock, targetSeq, phaseProfile, timeoutMs);
        if (FAILED(hr) && !eraseAfter) return hr;
    }
    if (eraseAfter) {
        suspendedQueues_.erase(queue);
    }
    return S_OK;
}

template <typename Object>
HRESULT OrderedAsyncSubmitLane::FlushReferencing(const Object* object) noexcept
{
    const bool phaseProfile = PhaseProfileEnabled();
    std::unique_lock<std::mutex> lock(mutex_);
    uint64_t targetSeq = inFlightPacket_ && inFlightPacket_->References(object) ? inFlightSeq_ : 0ull;
    for (const auto& op : ops_) {
        if (op.References(object)) targetSeq = op.seq;
    }
    if (targetSeq == 0ull) return S_OK;
    drainedByListFlush_.fetch_add(1ull, std::memory_order_relaxed);
    return WaitForSeqLocked(lock, targetSeq, phaseProfile, 5000u);
}

HRESULT OrderedAsyncSubmitLane::FlushForCommandList(const ScarlettCommandList* list) noexcept
{
    if (!list || IsOnWorkerThread() || !HasPendingOrInFlight()) return S_OK;
    return FlushReferencing(list);
}

HRESULT OrderedAsyncSubmitLane::FlushForAllocator(const ID3D12CommandAllocator* allocator) noexcept
{
    if (!allocator || IsOnWorkerThread() || !HasPendingOrInFlight()) return S_OK;
    return FlushReferencing(allocator);
}

QueueAdmissionTelemetry SnapshotQueueAdmissionTelemetry() noexcept
{
    QueueAdmissionTelemetry snap{};
    snap.packetReferenceComparisons =
        queue_state_detail::g_packetReferenceComparisons.load(std::memory_order_relaxed);
    snap.orderedExecPreCaptureRejects = g_orderedExecPreCaptureRejects.load(std::memory_order_relaxed);
    snap.orderedExecPostCaptureRejects = g_orderedExecPostCaptureRejects.load(std::memory_order_relaxed);
    snap.heldExecPreCaptureRejects = g_heldExecPreCaptureRejects.load(std::memory_order_relaxed);
    snap.orderedAdmissionMutexHoldTicks = g_orderedAdmissionMutexHoldTicks.load(std::memory_order_relaxed);
    return snap;
}

queue_state_detail::OrderedAsyncSubmitTelemetry OrderedAsyncSubmitLane::SnapshotTelemetry() const noexcept
{
    OrderedAsyncSubmitTelemetry snap{};
    snap.enqueuedExec = enqueuedExec_.load(std::memory_order_relaxed);
    snap.enqueuedSignal = enqueuedSignal_.load(std::memory_order_relaxed);
    snap.enqueuedWait = enqueuedWait_.load(std::memory_order_relaxed);
    snap.syncFallback = syncFallback_.load(std::memory_order_relaxed);
    snap.drainedByListFlush = drainedByListFlush_.load(std::memory_order_relaxed);
    snap.drainedByPageFlush = drainedByPageFlush_.load(std::memory_order_relaxed);
    snap.drainedByQueueFlush = drainedByQueueFlush_.load(std::memory_order_relaxed);
    snap.drainedByFallback = drainedByFallback_.load(std::memory_order_relaxed);
    snap.backpressureWaits = backpressureWaits_.load(std::memory_order_relaxed);
    snap.maxObservedDepth = maxObservedDepth_.load(std::memory_order_relaxed);
    snap.callerEnqueueTicks = callerEnqueueTicks_.load(std::memory_order_relaxed);
    snap.callerWaitTicks = callerWaitTicks_.load(std::memory_order_relaxed);
    snap.workerBusyTicks = workerBusyTicks_.load(std::memory_order_relaxed);
    const QueueAdmissionTelemetry admission = SnapshotQueueAdmissionTelemetry();
    snap.packetReferenceComparisons = admission.packetReferenceComparisons;
    snap.orderedExecPreCaptureRejects = admission.orderedExecPreCaptureRejects;
    snap.orderedExecPostCaptureRejects = admission.orderedExecPostCaptureRejects;
    snap.heldExecPreCaptureRejects = admission.heldExecPreCaptureRejects;
    snap.orderedAdmissionMutexHoldTicks = admission.orderedAdmissionMutexHoldTicks;
    return snap;
}

bool& OrderedAsyncSubmitLane::OnWorkerFlag() noexcept
{
    static thread_local bool s_onWorker = false;
    return s_onWorker;
}

uint64_t OrderedAsyncSubmitLane::QueryTicks() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart > 0 ? static_cast<uint64_t>(now.QuadPart) : 0ull;
}

void OrderedAsyncSubmitLane::RecordMaxDepth(uint64_t depth) noexcept
{
    uint64_t prev = maxObservedDepth_.load(std::memory_order_relaxed);
    while (prev < depth &&
           !maxObservedDepth_.compare_exchange_weak(
               prev, depth, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

bool OrderedAsyncSubmitLane::HasQueueOpsLocked(const ScarlettCommandQueue* queue) const noexcept
{
    if (inFlightQueue_ == queue) {
        return true;
    }
    for (const auto& op : ops_) {
        if (op.queue == queue) {
            return true;
        }
    }
    return false;
}

bool OrderedAsyncSubmitLane::HasAnyListActiveLocked(const std::vector<void*>& candidateLists) const noexcept
{
    return HasAnyListActive(ops_, inFlightPacket_, candidateLists.data(), candidateLists.size());
}

bool OrderedAsyncSubmitLane::EnsureWorkerStartedLocked(bool& outJustStarted) noexcept
{
    outJustStarted = false;
    if (workerStarted_) {
        return true;
    }
    if (workerInitAttempted_ || IsProcessShuttingDownForQueueWorkers()) {
        return false;
    }
    workerInitAttempted_ = true;
    pc_compat::ScarlettCommandAllocator::SetPreResetFlushCallback(&FlushOrderedAsyncSubmissionsForAllocator);
    HANDLE thread = CreateThread(nullptr, 0u, &WorkerEntry, this, 0u, nullptr);
    if (!thread) {
        workerFailed_ = true;
        return false;
    }
    SetThreadPriority(thread, THREAD_PRIORITY_NORMAL);
    CloseHandle(thread);
    workerStarted_ = true;
    GetHeldQueueWakeState().workerStarted.store(true, std::memory_order_release);
    outJustStarted = true;
    return true;
}

DWORD WINAPI OrderedAsyncSubmitLane::WorkerEntry(LPVOID param) noexcept
{
    static_cast<OrderedAsyncSubmitLane*>(param)->WorkerLoop();
    return 0u;
}

HRESULT OrderedAsyncSubmitLane::WaitForSeqLocked(
    std::unique_lock<std::mutex>& lock,
    uint64_t targetSeq,
    bool phaseProfile,
    DWORD timeoutMs) noexcept
{
    if (completedSeq_ >= targetSeq) return S_OK;
    const uint64_t waitStart = phaseProfile ? QueryTicks() : 0ull;
    const UINT64 start = GetTickCount64();
    UINT64 idleStart = start;
    uint64_t lastCompletedSeq = completedSeq_;
    uint64_t lastPsoEpoch =
        pc_compat::translated_shader_cache::ColdPsoCompileActivityEpoch() +
        g_nativePsoCompileActivityEpoch.load(std::memory_order_acquire);
    const auto snapshotRetireWorkActivity = []() noexcept -> uint64_t {
        const auto& phase = GetPhaseProfileCounters();
        const auto& subProf = pc_compat::GetScarlettSubmissionWaitProfile();
        const auto rbStats = pc_compat::SnapshotPlacedBufferReadbackStats();
        return phase.unconditionalWorkHeartbeat.load() +
               phase.closeCount.load() +
               phase.execListsCount.load(std::memory_order_relaxed) +
               phase.computeDispatchCount.load() +
               g_unconditionalQueueWorkEpoch.load(std::memory_order_relaxed) +
               subProf.workerRetiredBatches.load(std::memory_order_relaxed) +
               subProf.asyncCallbacksExecuted.load(std::memory_order_relaxed) +
               subProf.workerCompletionTicks.load(std::memory_order_relaxed) +
               rbStats.published +
               rbStats.droppedRemap +
               rbStats.failed;
    };
    uint64_t lastWorkActivity = snapshotRetireWorkActivity();
    const UINT64 hardCapMs = (timeoutMs == INFINITE)
        ? 0ull
        : (std::max)(static_cast<UINT64>(timeoutMs), HeldQueueHub::kRetainedHardTimeoutMs);
    HRESULT result = S_OK;
    while (completedSeq_ < targetSeq) {
        if (workerFailed_ || IsProcessShuttingDownForQueueWorkers()) {
            result = HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
            break;
        }
        DWORD slice = 250u;
        if (timeoutMs != INFINITE) {
            const UINT64 now = GetTickCount64();
            const uint32_t activePsoCompiles =
                pc_compat::translated_shader_cache::ActiveColdPsoCompileCount() +
                g_activeNativePsoCompiles.load(std::memory_order_acquire);
            const uint64_t curPsoEpoch =
                pc_compat::translated_shader_cache::ColdPsoCompileActivityEpoch() +
                g_nativePsoCompileActivityEpoch.load(std::memory_order_acquire);
            const uint64_t curWorkActivity = snapshotRetireWorkActivity();
            if (completedSeq_ != lastCompletedSeq ||
                activePsoCompiles > 0u ||
                curPsoEpoch != lastPsoEpoch ||
                curWorkActivity != lastWorkActivity) {
                lastCompletedSeq = completedSeq_;
                lastPsoEpoch = curPsoEpoch;
                lastWorkActivity = curWorkActivity;
                idleStart = now;
            }
            const UINT64 totalElapsed = now - start;
            const UINT64 idleElapsed = now - idleStart;
            if (idleElapsed >= timeoutMs || totalElapsed >= hardCapMs) {
                RecordSyncTimeout(
                    "AsyncLaneWaitSeq", totalElapsed, sync_diag::Ptr(inFlightQueue_),
                    sync_diag::Ptr(inFlightPacket_),
                    targetSeq, completedSeq_, inFlightSeq_,
                    static_cast<UINT64>(ops_.size()),
                    HeldQueueHub::Instance().HasAnyHeld() ? 1ull : 0ull);
                result = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                break;
            }
            const UINT64 remIdle = static_cast<UINT64>(timeoutMs) - idleElapsed;
            const UINT64 remHard = hardCapMs - totalElapsed;
            const UINT64 rem = (std::min)(remIdle, remHard);
            slice = (std::min)(slice, static_cast<DWORD>(rem));
        }
        doneCv_.wait_for(lock, std::chrono::milliseconds(slice));
    }
    if (phaseProfile) {
        const uint64_t waitEnd = QueryTicks();
        if (waitEnd > waitStart) {
            callerWaitTicks_.fetch_add(waitEnd - waitStart, std::memory_order_relaxed);
        }
    }
    return result;
}

void OrderedAsyncSubmitLane::WorkerLoop() noexcept
{
    OnWorkerFlag() = true;
    auto& wakeState = GetHeldQueueWakeState();
    std::vector<HeldQueueBlocker> activeBlockers;
    std::vector<ArmedFenceWatch> armedWatches;
    uint32_t opsSinceHeldPoll = 0u;
    for (;;) {
        if (IsProcessShuttingDownForQueueWorkers()) {
            armedWatches.clear();
            activeBlockers.clear();
            std::lock_guard<std::mutex> lock(mutex_);
            workerFailed_ = true;
            spaceCv_.notify_all();
            doneCv_.notify_all();
            return;
        }
        OrderedAsyncOp op{};
        std::vector<OrderedAsyncOp> coalescedShells;
        std::deque<OrderedAsyncOp> dropped;
        uint64_t coalescedCount = 1ull;
        bool hasOp = false;
        bool shouldPollHeld = false;
        bool shouldDiscardHeld = false;
        bool needWaitIdle = false;
        bool needWaitHeld = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (ops_.empty()) {
                if (HeldQueueHub::Instance().HasAnyHeld()) {
                    if (IsDeviceRemovedObserved()) {
                        shouldDiscardHeld = true;
                    } else if (wakeState.wakeEvent) {
                        needWaitHeld = true;
                    } else {
                        workerCv_.wait_for(lock, std::chrono::milliseconds(1), [&]() {
                            return !ops_.empty() || IsProcessShuttingDownForQueueWorkers();
                        });
                        if (ops_.empty() && !IsProcessShuttingDownForQueueWorkers()) {
                            shouldPollHeld = true;
                        }
                    }
                } else if (wakeState.wakeEvent) {
                    needWaitIdle = true;
                } else {
                    workerCv_.wait_for(lock, std::chrono::milliseconds(500), [&]() {
                        return !ops_.empty() || HeldQueueHub::Instance().HasAnyHeld() ||
                            IsProcessShuttingDownForQueueWorkers();
                    });
                }
            }
            if (!needWaitIdle && !needWaitHeld && !ops_.empty()) {
                if (IsDeviceRemovedObserved()) {
                    const uint64_t lastDroppedSeq = ops_.back().seq;
                    const uint64_t dropCount = static_cast<uint64_t>(ops_.size());
                    dropped.swap(ops_);
                    pendingPresents_ = 0u;
                    completedSeq_ = lastDroppedSeq;
                    pendingOrInFlight_.fetch_sub(dropCount, std::memory_order_acq_rel);
                    spaceCv_.notify_all();
                    doneCv_.notify_all();
                    shouldDiscardHeld = HeldQueueHub::Instance().HasAnyHeld();
                } else {
                    op = std::move(ops_.front());
                    ops_.pop_front();

                    // Coalesce consecutive same-queue Exec packets with compatible
                    // flags/frameToken, distinct lists, and zero GPU value waits so
                    // back-to-back submissions share a single native dispatch batch.
                    // Uses pre-captured QueueSubmissionPacket wait flags (zero guest-list walk).
                    constexpr size_t kMaxCoalescedLists = 64u;
                    if (!op.isPresent && op.kind == OrderedAsyncOp::Kind::Exec &&
                        !op.lists.empty() && op.lists.size() < kMaxCoalescedLists &&
                        !op.hasValueWaits) {
                        while (!ops_.empty()) {
                            const auto& next = ops_.front();
                            if (next.isPresent ||
                                next.kind != OrderedAsyncOp::Kind::Exec ||
                                next.queue != op.queue ||
                                next.flags != op.flags ||
                                next.lists.empty() ||
                                op.lists.size() + next.lists.size() > kMaxCoalescedLists) {
                                break;
                            }
                            if (op.frameToken != 0ull && next.frameToken != 0ull &&
                                next.frameToken != op.frameToken) {
                                break;
                            }
                            if (next.hasValueWaits || !op.CanCoalescePublicationsWith(next)) {
                                break;
                            }
                            // TryEnqueueExec admits disjoint list identities under this mutex,
                            // including revalidation after a backpressure wait.
#if defined(_DEBUG)
                            assert(std::none_of(next.lists.begin(), next.lists.end(), [&](void* list) {
                                return std::find(op.lists.begin(), op.lists.end(), list) != op.lists.end();
                            }));
#endif
                            try {
                                coalescedShells.reserve(coalescedShells.size() + 1u);
                            } catch (...) {
                                break;
                            }
                            OrderedAsyncOp merged = std::move(ops_.front());
                            ops_.pop_front();
                            if (!op.MergeOrderedAsync(std::move(merged))) {
                                ops_.push_front(std::move(merged));
                                break;
                            }
                            if (op.frameToken == 0ull) {
                                op.frameToken = merged.frameToken;
                            }
                            op.seq = merged.seq;
                            coalescedShells.push_back(std::move(merged));
                            ++coalescedCount;
                        }
                    }

                    inFlightSeq_ = op.seq;
                    inFlightQueue_ = op.queue;
                    inFlightPacket_ = &op;
                    if (coalescedCount > 1ull) {
                        spaceCv_.notify_all();
                    } else {
                        spaceCv_.notify_one();
                    }
                    hasOp = true;
                }
            }
        }
        if (needWaitIdle) {
            if (!armedWatches.empty()) {
                armedWatches.clear();
            }
            if (pendingOrInFlight_.load(std::memory_order_acquire) == 0ull &&
                !HeldQueueHub::Instance().HasAnyHeld() &&
                !IsProcessShuttingDownForQueueWorkers()) {
                ::WaitForSingleObject(wakeState.wakeEvent, 500u);
            }
            continue;
        }
        if (needWaitHeld) {
            wakeState.SnapshotBlockers(activeBlockers);
            PruneArmedWatches(armedWatches, activeBlockers);
            bool alreadyReady = false;
            bool hasArmedFence = false;
            bool needsPolling = false;
            bool hasStatus = false;
            DWORD waitTimeoutMs = 250u;
            const UINT64 nowTick = GetTickCount64();
            if (wakeState.fenceEvent && !activeBlockers.empty()) {
                ::ResetEvent(wakeState.fenceEvent);
                for (const auto& b : activeBlockers) {
                    if (b.deadline != 0ull) {
                        if (nowTick >= b.deadline) {
                            alreadyReady = true;
                            break;
                        }
                        const UINT64 rem = b.deadline - nowTick;
                        waitTimeoutMs = (std::min)(waitTimeoutMs,
                            static_cast<DWORD>((std::min)(rem, UINT64{250ull})));
                    }
                    needsPolling |= b.needsPolling;
                    hasStatus |= b.hasStatus;
                    if (b.fence && b.value != 0ull) {
                        // Check after ResetEvent(fenceEvent) so an already-armed
                        // fence that retired before ResetEvent cannot lose a wake.
                        const UINT64 completed = b.fence->GetCompletedValue();
                        if (completed == UINT64_MAX || completed >= b.value) {
                            alreadyReady = true;
                            break;
                        }
                        bool alreadyArmed = false;
                        for (const auto& w : armedWatches) {
                            if (w.fence.Get() == b.fence.Get() && completed < w.value && w.value <= b.value) {
                                alreadyArmed = true;
                                break;
                            }
                        }
                        if (!alreadyArmed) {
                            const HRESULT armHr =
                                b.fence->SetEventOnCompletion(b.value, wakeState.fenceEvent);
                            if (FAILED(armHr)) {
                                // Keep the held work parked and use the bounded
                                // timer path when a fence cannot register a wake.
                                needsPolling = true;
                                break;
                            }
                            try {
                                armedWatches.push_back(ArmedFenceWatch{b.fence, b.value});
                            } catch (...) {
                            }
                        }
                        hasArmedFence = true;
                    }
                }
            }
            activeBlockers.clear();
            if (alreadyReady) {
                shouldPollHeld = true;
            } else if (pendingOrInFlight_.load(std::memory_order_acquire) == 0ull &&
                       HeldQueueHub::Instance().HasAnyHeld() &&
                       !IsProcessShuttingDownForQueueWorkers() &&
                       !IsDeviceRemovedObserved()) {
                if (hasStatus) {
                    waitTimeoutMs = (std::min)(waitTimeoutMs, DWORD{10u});
                }
                if (!hasArmedFence && !needsPolling) {
                    // Held queue is still parking its blocker on the submitting thread.
                    waitTimeoutMs = (std::min)(waitTimeoutMs, DWORD{5u});
                }
                HANDLE handles[3]{};
                DWORD handleCount = 0u;
                handles[handleCount++] = wakeState.wakeEvent;
                if (hasArmedFence && wakeState.fenceEvent) {
                    handles[handleCount++] = wakeState.fenceEvent;
                }
                bool timerArmed = false;
                if (needsPolling) {
                    if (wakeState.pollTimer) {
                        LARGE_INTEGER dueTime{};
                        dueTime.QuadPart = -5000LL; // 500 us relative high-resolution poll
                        if (::SetWaitableTimer(wakeState.pollTimer, &dueTime, 0, nullptr, nullptr, FALSE)) {
                            handles[handleCount++] = wakeState.pollTimer;
                            timerArmed = true;
                        }
                    }
                    if (!timerArmed) {
                        waitTimeoutMs = (std::min)(waitTimeoutMs, DWORD{1u});
                    }
                }
                const DWORD waitRes = ::WaitForMultipleObjects(handleCount, handles, FALSE, waitTimeoutMs);
                if (timerArmed) {
                    ::CancelWaitableTimer(wakeState.pollTimer);
                }
                if (waitRes == WAIT_OBJECT_0 && !hasArmedFence && !needsPolling) {
                    // Woken right after a queue parked its blocker; re-enter to arm fenceEvent directly.
                    continue;
                }
                if (waitRes != WAIT_FAILED &&
                    pendingOrInFlight_.load(std::memory_order_acquire) == 0ull &&
                    !IsProcessShuttingDownForQueueWorkers()) {
                    shouldPollHeld = true;
                }
            } else {
                continue;
            }
        }
        if (!dropped.empty()) {
            dropped.clear();
        }
        if (shouldDiscardHeld) {
            HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/true);
            opsSinceHeldPoll = 0u;
        }
        if (!hasOp) {
            if (shouldPollHeld) {
                HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/false);
                opsSinceHeldPoll = 0u;
            }
            continue;
        }
        if (HeldQueueHub::Instance().HasAnyHeld()) {
            if (++opsSinceHeldPoll >= 4u) {
                opsSinceHeldPoll = 0u;
                HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/false);
            }
        } else {
            opsSinceHeldPoll = 0u;
        }

        const bool phaseProfile = PhaseProfileEnabled();
        const uint64_t busyStart = phaseProfile ? QueryTicks() : 0ull;
        const uint64_t finishedSeq = op.seq;
        const bool wasPresent = op.isPresent;
        if (op.queue) {
            if (op.isPresent) {
                if (op.presentTask) {
                    const HRESULT presentHr = op.presentTask();
                    if (FAILED(presentHr)) {
                        RecordQueueDependencyFailure(op.queue, presentHr);
                    }
                }
            } else {
                switch (op.kind) {
                case OrderedAsyncOp::Kind::Exec:
                    if (!op.lists.empty()) {
                        queue_state_detail::ExecuteCommandListsSynchronousDispatchFromPacket(
                            op.queue, op);
                    }
                    break;
                case OrderedAsyncOp::Kind::Signal:
                    if (op.fence) {
                        RecordQueueDependencyFailure(op.queue, SignalSynchronousDispatch(
                            op.queue, op.fence.Get(), op.fenceValue));
                    }
                    break;
                case OrderedAsyncOp::Kind::Wait:
                    if (op.fence) {
                        RecordQueueDependencyFailure(op.queue, WaitSynchronousDispatch(
                            op.queue, op.fence.Get(), op.fenceValue));
                    }
                    break;
                }
            }
        }
        if (phaseProfile) {
            const uint64_t busyEnd = QueryTicks();
            if (busyEnd > busyStart) {
                workerBusyTicks_.fetch_add(busyEnd - busyStart, std::memory_order_relaxed);
            }
        }

        // Native submission and its fence tracking have finished. Stop exposing
        // the packet before releasing references, which may reenter the scheduler.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            inFlightPacket_ = nullptr;
        }
        op = OrderedAsyncOp{};
        coalescedShells.clear();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (wasPresent && pendingPresents_ > 0u) {
                --pendingPresents_;
                spaceCv_.notify_all();
            }
            completedSeq_ = finishedSeq;
            inFlightSeq_ = 0ull;
            inFlightQueue_ = nullptr;
            pendingOrInFlight_.fetch_sub(coalescedCount, std::memory_order_acq_rel);
            doneCv_.notify_all();
        }
    }
}

namespace {

// Lock-free solo-queue fast-path tracker for CrossQueueWriteSerializer.
// Only BeginSubmit/ForgetQueue (holding CrossQueueWriteSerializer::mutex_)
// mutate device/soloQueue/multiQueueActive/soloBlocked/soloDrainPending.
// TryBeginCrossQueueSoloFastPath is a pure lock-free reader of the established
// solo queue: once BeginSubmit establishes a solo Direct/Compute queue on a
// device, subsequent non-slotMemory batches on that exact queue bypass mutex_
// whenever multiQueueActive, soloBlocked, and orderingFailed are all false.
// Any BeginSubmit (slotMemory or second queue) sets soloBlocked=true and drains
// soloInFlight before proceeding, and keeps soloDrainPending sticky until all
// active Direct/Compute producer fences are waited on and Finish(true) lands.
struct CrossQueueSoloTracker {
    std::atomic<ID3D12Device*> device{nullptr};
    std::atomic<ID3D12CommandQueue*> soloQueue{nullptr};
    std::atomic<bool> multiQueueActive{false};
    std::atomic<bool> soloBlocked{false};
    std::atomic<bool> soloEverSubmitted{false};
    std::atomic<uint32_t> soloInFlight{0u};
    std::atomic<bool> orderingFailed{false};
    bool soloDrainPending = false; // Guarded by CrossQueueWriteSerializer::mutex_.
};

CrossQueueSoloTracker& GetCrossQueueSoloTracker() noexcept
{
    static CrossQueueSoloTracker s_tracker{};
    return s_tracker;
}

void WaitForSoloFastPathDrain(CrossQueueSoloTracker& tracker) noexcept
{
    while (tracker.soloInFlight.load(std::memory_order_acquire) != 0u) {
        ::SwitchToThread();
    }
}

} // namespace

CrossQueueWriteSerializer& CrossQueueWriteSerializer::Instance() noexcept
{
    static CrossQueueWriteSerializer* s_inst = new CrossQueueWriteSerializer();
    return *s_inst;
}

HRESULT CrossQueueWriteSerializer::ScopedSubmit::Finish(bool submitted, ID3D12Fence* fence, UINT64 value) noexcept
{
    if (!lock.owns_lock()) {
        return status;
    }
    auto& tracker = GetCrossQueueSoloTracker();
    ComPtr<ID3D12Fence> oldFence;
    if (submitted) {
        if (fence && value) {
            // The queue's retirement marker already covers the same GPU
            // writes. CPU writeback publication has its own timeline.
            if (owner->fence_.Get() != fence) {
                oldFence = std::move(owner->fence_);
                owner->fence_ = fence;
            }
            owner->lastSignaledValue_ = value;
            owner->lastWriterQueue_ = queue->desktop.Get();
            tracker.soloDrainPending = false;
        } else {
            status = E_FAIL;
            owner->orderingFailure_ = status;
            tracker.orderingFailed.store(true, std::memory_order_release);
        }
    }
    tracker.soloBlocked.store(false, std::memory_order_release);
    lock.unlock();
    return status;
}

CrossQueueWriteSerializer::ScopedSubmit::~ScopedSubmit() noexcept
{
    Finish(false, nullptr, 0);
}

CrossQueueWriteSerializer::ScopedSubmit CrossQueueWriteSerializer::BeginSubmit(
    ID3D12Device* device,
    ScarlettCommandQueue* queue,
    D3D12_COMMAND_LIST_TYPE queueType) noexcept
{
    ScopedSubmit guard{};
    if (!device || !queue || !queue->desktop) {
        return guard;
    }
    if (queueType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        queueType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return guard;
    }
    std::unique_lock lock(mutex_);
    auto& tracker = GetCrossQueueSoloTracker();
    // Block new solo fast-path entries across the entire BeginSubmit..Finish
    // window and drain any in-flight solo submissions before touching queue
    // fences or slot-memory state.
    tracker.soloBlocked.store(true, std::memory_order_seq_cst);
    struct SoloBlockGuard {
        CrossQueueSoloTracker* t = nullptr;
        void Dismiss() noexcept { t = nullptr; }
        ~SoloBlockGuard() noexcept
        {
            if (t) {
                t->soloBlocked.store(false, std::memory_order_release);
            }
        }
    } soloBlockGuard{&tracker};
    WaitForSoloFastPathDrain(tracker);

    if (tracker.soloEverSubmitted.exchange(false, std::memory_order_acq_rel)) {
        tracker.soloDrainPending = true;
    }
    if (device_ != device) {
        fence_.Reset();
        device_ = device;
        lastWriterQueue_ = nullptr;
        lastSignaledValue_ = 0ull;
        orderingFailure_ = S_OK;
        tracker.orderingFailed.store(false, std::memory_order_release);
        const ID3D12Device* const prevTrackedDev = tracker.device.load(std::memory_order_acquire);
        const ID3D12CommandQueue* const prevSoloQ = tracker.soloQueue.load(std::memory_order_acquire);
        if (prevTrackedDev == device && prevSoloQ != nullptr && prevSoloQ != queue->desktop.Get()) {
            tracker.multiQueueActive.store(true, std::memory_order_seq_cst);
            tracker.soloDrainPending = true;
        } else {
            tracker.device.store(device, std::memory_order_release);
            tracker.soloQueue.store(queue->desktop.Get(), std::memory_order_release);
            tracker.multiQueueActive.store(false, std::memory_order_release);
            tracker.soloDrainPending = false;
        }
    } else {
        const ID3D12CommandQueue* const prevSoloQ = tracker.soloQueue.load(std::memory_order_acquire);
        if (prevSoloQ == nullptr) {
            tracker.soloQueue.store(queue->desktop.Get(), std::memory_order_release);
        } else if (prevSoloQ != queue->desktop.Get()) {
            if (!tracker.multiQueueActive.exchange(true, std::memory_order_seq_cst)) {
                tracker.soloDrainPending = true;
            }
        }
    }
    if (FAILED(orderingFailure_)) {
        guard.status = orderingFailure_;
        return guard;
    }
    if (tracker.soloDrainPending) {
        // Prior work submitted under the lock-free solo fast path without
        // populating lastWriterQueue_/fence_. Wait on every other active
        // Direct/Compute queue on this device; keep soloDrainPending true
        // until a serialized submit completes Finish(true) so a failed wait
        // never drops cross-queue ordering on retry.
        std::vector<pc_compat::ActiveQueueFenceSnapshot> snaps;
        pc_compat::ScarlettCommandSubmission::SnapshotActiveQueueFences(device, snaps);
        for (const auto& snap : snaps) {
            if (!snap.fence || snap.lastSubmittedFence == 0ull || snap.queue == queue->desktop.Get()) {
                continue;
            }
            if (snap.queueType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
                snap.queueType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
                continue;
            }
            if (!snap.isDeviceRemoved && snap.completedFence >= snap.lastSubmittedFence) {
                continue;
            }
            guard.status = WaitForSubmittedProducer(*queue, snap.fence.Get(), snap.lastSubmittedFence);
            if (FAILED(guard.status)) {
                return guard;
            }
        }
    }
    if (lastWriterQueue_ != queue->desktop.Get() &&
        lastSignaledValue_ > 0ull) {
        guard.status = WaitForSubmittedProducer(*queue, fence_.Get(), lastSignaledValue_);
        if (FAILED(guard.status)) {
            return guard;
        }
    }
    soloBlockGuard.Dismiss();
    guard.owner = this;
    guard.queue = queue;
    guard.lock = std::move(lock);
    return guard;
}

// Called after the queue submission destructor drains its native markers.
// A completed last writer needs no global fence or device-lifetime hold.
void CrossQueueWriteSerializer::ForgetQueue(ID3D12CommandQueue* queue) noexcept
{
    ComPtr<ID3D12Fence> retired;
    {
        std::lock_guard lock(mutex_);
        auto& tracker = GetCrossQueueSoloTracker();
        tracker.soloBlocked.store(true, std::memory_order_seq_cst);
        struct SoloBlockGuard {
            CrossQueueSoloTracker* t = nullptr;
            ~SoloBlockGuard() noexcept
            {
                if (t) {
                    t->soloBlocked.store(false, std::memory_order_release);
                }
            }
        } soloBlockGuard{&tracker};
        WaitForSoloFastPathDrain(tracker);

        if (queue && lastWriterQueue_ == queue) {
            // Do not confuse a later queue allocated at the same address with
            // the old writer, even on an unsuccessful teardown.
            lastWriterQueue_ = nullptr;
            if (fence_ && SUCCEEDED(orderingFailure_)) {
                const UINT64 completed = fence_->GetCompletedValue();
                if (completed != UINT64_MAX && completed >= lastSignaledValue_) {
                    retired = std::move(fence_);
                    device_ = nullptr;
                    lastSignaledValue_ = 0;
                }
            }
        }
        ID3D12Device* const trackedDev = tracker.device.load(std::memory_order_acquire);
        if (queue && trackedDev) {
            bool otherLiveDirectCompute = false;
            std::vector<pc_compat::ActiveQueueFenceSnapshot> snaps;
            pc_compat::ScarlettCommandSubmission::SnapshotActiveQueueFences(trackedDev, snaps);
            for (const auto& snap : snaps) {
                if (snap.queue != queue &&
                    (snap.queueType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                     snap.queueType == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
                    otherLiveDirectCompute = true;
                    break;
                }
            }
            if (!otherLiveDirectCompute && !fence_ && device_ == nullptr) {
                tracker.device.store(nullptr, std::memory_order_release);
                tracker.soloQueue.store(nullptr, std::memory_order_release);
                tracker.multiQueueActive.store(false, std::memory_order_release);
                tracker.soloEverSubmitted.store(false, std::memory_order_release);
                tracker.soloDrainPending = false;
            } else if (tracker.soloQueue.load(std::memory_order_acquire) == queue) {
                tracker.multiQueueActive.store(true, std::memory_order_seq_cst);
                tracker.soloQueue.store(nullptr, std::memory_order_release);
                if (tracker.soloEverSubmitted.exchange(false, std::memory_order_acq_rel)) {
                    tracker.soloDrainPending = true;
                }
            }
        }
    }
    // Release the COM fence outside the ordering lock.
}

QueueWritebackTimeline& QueueWritebackTimeline::Instance()
{
    static auto* instance = new QueueWritebackTimeline();
    return *instance;
}

HRESULT QueueWritebackTimeline::ReadbackOrderGuard::Prepare(
    QueueWritebackTimeline& timeline,
    ID3D12Device* device,
    ID3D12Fence* nativeQueueFence,
    const Point& point,
    std::span<const pc_compat::PlacedBufferReadback> readbacks,
    bool consumesArenaUploads,
    std::span<const pc_compat::ReadbackPublicationRange> nativeCopyInputs,
    std::span<const pc_compat::ReadbackPublicationRange> nativeCopyOutputs,
    std::span<const pc_compat::DeferredCompletionWrite> scalarWrites)
{
    // Internal fault snapshots retire on the same publication fence but
    // have no guest VA or PFN to order against CPU memory accesses.
    const bool publishesCpu = !scalarWrites.empty() || std::any_of(readbacks.begin(),readbacks.end(),
        [](const auto& rb){return !rb.IsRegisterFault();});
    if (!device || (publishesCpu && !point.fence)) return E_INVALIDARG;
    PendingReadbacks next{};
    if (publishesCpu) next.point = point;
    next.device = device;
    next.nativeFence = nativeQueueFence;
    HRESULT hr = S_OK;
    for (const auto& rb : readbacks) {
        if (rb.IsRegisterFault()) {
            if (!point.fence || !rb.deferAfterCopyToSubmit || !rb.source || !rb.readback ||
                !rb.scratch || rb.titleBacking || rb.destination || rb.rowBytes!=sizeof(UINT))
                return E_INVALIDARG;
            continue;
        }
        const size_t beforeCount = next.ranges.size();
        rb.AppendPublicationRanges(next.ranges);
        const ID3D12Resource* const srcNative = rb.source.Get();
        for (size_t ri = beforeCount; ri < next.ranges.size(); ++ri) {
            next.sourcedRanges.push_back(DeferredUmaSyncRange{next.ranges[ri], srcNative});
        }
    }
    for (const auto& write : scalarWrites) {
        const UINT64 bytes = write.isDword ? sizeof(UINT32) : sizeof(UINT64);
        if (!write.address || bytes > UINT64_MAX - write.address) return E_INVALIDARG;
        const pc_compat::ReadbackPublicationRange range{write.address, write.address + bytes};
        next.ranges.push_back(range);
        next.sourcedRanges.push_back(DeferredUmaSyncRange{range, nullptr});
    }
    if (!nativeCopyInputs.empty()) next.nativeReads.assign(nativeCopyInputs.begin(), nativeCopyInputs.end());
    if (!nativeCopyOutputs.empty()) next.nativeOutputs.assign(nativeCopyOutputs.begin(), nativeCopyOutputs.end());
    if (publishesCpu && next.sourcedRanges.empty()) return E_INVALIDARG;
    std::sort(next.ranges.begin(), next.ranges.end(), [](const auto& a, const auto& b) {
        return a.begin < b.begin;
    });
    size_t used = 0;
    for (const auto range : next.ranges) {
        if (used && range.begin <= next.ranges[used - 1].end)
            next.ranges[used - 1].end = (std::max)(next.ranges[used - 1].end, range.end);
        else next.ranges[used++] = range;
    }
    next.ranges.resize(used);
    if (next.sourcedRanges.size() > 1u) {
        std::sort(next.sourcedRanges.begin(), next.sourcedRanges.end(),
            [](const DeferredUmaSyncRange& a, const DeferredUmaSyncRange& b) noexcept {
                if (a.range.begin != b.range.begin) return a.range.begin < b.range.begin;
                return a.nativeBuffer < b.nativeBuffer;
            });
        size_t sUsed = 0u;
        for (const auto& sr : next.sourcedRanges) {
            if (sUsed > 0u &&
                next.sourcedRanges[sUsed - 1u].nativeBuffer == sr.nativeBuffer &&
                sr.range.begin <= next.sourcedRanges[sUsed - 1u].range.end) {
                next.sourcedRanges[sUsed - 1u].range.end =
                    (std::max)(next.sourcedRanges[sUsed - 1u].range.end, sr.range.end);
            } else {
                next.sourcedRanges[sUsed++] = sr;
            }
        }
        next.sourcedRanges.resize(sUsed);
    }
    lock = std::unique_lock<std::mutex>(timeline.readbackOrderMutex_);
    auto& pending = timeline.pendingReadbacks_;
    const UINT64 deadline = GetTickCount64() + 12000u;
    const auto intersects = [](auto first, auto second) noexcept {
        return std::any_of(first.begin(), first.end(), [&](const auto& range) {
            return std::any_of(second.begin(), second.end(),
                [&](const auto& prior) { return range.Overlaps(prior); });
        });
    };
    for (;;) {
        nativeWaits.clear();
        std::erase_if(pending, [](const auto& item) { return item.Completed(); });
        timeline.pendingReadbackCount_.store(pending.size(), std::memory_order_release);
        // Arena upload currently covers any dirty page. Other
        // readbacks need only wait for overlapping physical ranges.
        Point waitPoint;
        for (const auto& item : pending) {
            if (item.device.Get() != next.device.Get()) continue;
            // An imported copy accesses the CPU-visible bytes on the GPU.
            // Earlier CPU publications must land before that access starts,
            // even when their native producer was on this same queue.
            const bool overlapsCopy = intersects(nativeCopyInputs, std::span(item.ranges)) ||
                intersects(nativeCopyOutputs, std::span(item.ranges));
            const bool sameQueue = nativeQueueFence && item.nativeFence.Get() == nativeQueueFence;
            const auto olderOutputs = std::span(item.nativeOutputs);
            const auto olderReads = std::span(item.nativeReads);
            const bool overlapsNative = (!olderOutputs.empty() &&
                (consumesArenaUploads || intersects(std::span(next.ranges), olderOutputs))) ||
                intersects(std::span(next.ranges), olderReads);
            if (!sameQueue && (intersects(nativeCopyInputs, olderOutputs) ||
                    intersects(nativeCopyOutputs, olderOutputs) || intersects(nativeCopyOutputs, olderReads))) {
                if (FAILED(item.error)) {
                    lock.unlock();
                    return item.error;
                }
                if (!item.nativeFence || !item.nativeValue) return E_UNEXPECTED;
                AddRequiredFenceWait(nativeWaits, item.nativeFence.Get(), item.nativeValue);
            }
            // Same-queue overlapping readbacks execute and publish strictly in
            // FIFO order on that queue's single submission/retirement timeline;
            // only cross-queue overlaps or arena-upload consumers need a CPU wait.
            if (!consumesArenaUploads && !overlapsCopy && sameQueue) {
                if (FAILED(item.error)) {
                    const HRESULT error = item.error;
                    lock.unlock();
                    return error;
                }
                continue;
            }
            bool overlaps = (consumesArenaUploads && item.point) || overlapsCopy;
            size_t a = 0, b = 0;
            while (!overlaps && a < item.ranges.size() && b < next.ranges.size()) {
                const auto& old = item.ranges[a];
                const auto& now = next.ranges[b];
                if (old.Overlaps(now)) overlaps = true;
                else if (old.end <= now.begin) ++a;
                else ++b;
            }
            if (!overlaps && !overlapsNative) continue;
            if (FAILED(item.error)) {
                const HRESULT error = item.error;
                lock.unlock();
                return error;
            }
            Point wait = overlaps ? item.point : item.NativePoint();
            hr = pc_compat::CheckFenceProgress(wait.fence.Get(), wait.value, next.device.Get(), wait.status.get());
            if (IsDeviceRemovedHResult(hr)) MarkDeviceRemovedObserved(hr);
            if (FAILED(hr)) {
                lock.unlock();
                return hr;
            }
            if (hr == S_FALSE) {
                waitPoint = std::move(wait);
                break;
            }
        }
        if (!waitPoint) break;

        // Retain the point, not a reference into the mutable ledger.
        // Other queues can submit and retire while we await publication.
        lock.unlock();
        const UINT64 now = GetTickCount64();
        if (now >= deadline) {
            RecordSyncTimeout("ReadbackOrderWait", 5000ull, 0ull, 0ull,
                waitPoint.value, static_cast<UINT64>(consumesArenaUploads));
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        hr = WaitFenceBoundedOrDeviceRemoved(waitPoint.fence.Get(), waitPoint.value,
            next.device.Get(), static_cast<DWORD>(deadline - now), waitPoint.status.get());
        if (FAILED(hr)) return hr;
        lock.lock();
        // Re-scan for conflicting publications inserted during the wait.
    }
    // A read-only consumer holds the ordering lock through submission
    // but has no publication point of its own to insert in the ledger.
    if (publishesCpu || !nativeCopyOutputs.empty()) {
        pending.push_back(std::move(next));
        timeline.pendingReadbackCount_.store(pending.size(), std::memory_order_release);
        owner = &timeline;
    }
    return S_OK;
}

bool QueueWritebackTimeline::PendingReadbacks::Completed() const noexcept
{
    if (FAILED(error)) return false;
    if (point) return pc_compat::CheckFenceProgress(point.fence.Get(), point.value, device.Get(), point.status.get()) == S_OK;
    return pc_compat::CheckFenceProgress(nativeFence.Get(), nativeValue, device.Get()) == S_OK;
}

void QueueWritebackTimeline::CollectCompletedReadbacks() noexcept
{
    if (!HasPendingReadbacks()) return;
    std::lock_guard lock(readbackOrderMutex_);
    std::erase_if(pendingReadbacks_, [](const auto& item) { return item.Completed(); });
    pendingReadbackCount_.store(pendingReadbacks_.size(), std::memory_order_release);
}

HRESULT QueueWritebackTimeline::WaitForOverlappingReadbacks(
    ID3D12Device* device,
    std::span<const DeferredUmaSyncRange> consumerRanges) noexcept
{
    if (!device || consumerRanges.empty() || !HasPendingReadbacks()) {
        return S_OK;
    }
    std::unique_lock<std::mutex> lock(readbackOrderMutex_);
    const UINT64 deadline = GetTickCount64() + 12000u;
    for (;;) {
        std::erase_if(pendingReadbacks_, [](const auto& item) { return item.Completed(); });
        pendingReadbackCount_.store(pendingReadbacks_.size(), std::memory_order_release);
        Point waitPoint;
        for (const auto& item : pendingReadbacks_) {
            ID3D12Device* const itemDev = item.device.Get();
            if (itemDev != device) {
                ComPtr<IUnknown> uItem;
                ComPtr<IUnknown> uDev;
                if (!itemDev ||
                    FAILED(itemDev->QueryInterface(IID_PPV_ARGS(uItem.GetAddressOf()))) ||
                    FAILED(device->QueryInterface(IID_PPV_ARGS(uDev.GetAddressOf()))) ||
                    uItem.Get() != uDev.Get()) {
                    continue;
                }
            }
            // Cross-resource overlap rule: a deferred UMA refresh of consumerNative only
            // conflicts with an in-flight readback produced by a DIFFERENT native resource
            // (cross-resource/cross-alias GPU->CPU->GPU). Same-resource readbacks never
            // need re-uploading onto the resource that already holds those GPU bytes.
            bool overlaps = false;
            for (const auto& now : consumerRanges) {
                for (const auto& old : item.sourcedRanges) {
                    if (old.range.begin >= now.range.end) {
                        break;
                    }
                    if (old.range.end > now.range.begin &&
                        (old.nativeBuffer == nullptr || now.nativeBuffer == nullptr ||
                         old.nativeBuffer != now.nativeBuffer)) {
                        overlaps = true;
                        break;
                    }
                }
                if (overlaps) {
                    break;
                }
            }
            const bool overlapsNative = !overlaps && !item.nativeOutputs.empty() &&
                std::any_of(consumerRanges.begin(), consumerRanges.end(), [&](const auto& now) {
                    return std::any_of(item.nativeOutputs.begin(), item.nativeOutputs.end(),
                        [&](const auto& old) { return now.range.Overlaps(old); });
                });
            if (!overlaps && !overlapsNative) continue;
            if (FAILED(item.error)) {
                return item.error;
            }
            Point wait = overlaps ? item.point : item.NativePoint();
            const HRESULT hr = pc_compat::CheckFenceProgress(wait.fence.Get(), wait.value, device, wait.status.get());
            if (IsDeviceRemovedHResult(hr)) {
                MarkDeviceRemovedObserved(hr);
            }
            if (FAILED(hr)) {
                return hr;
            }
            if (hr == S_FALSE) {
                waitPoint = std::move(wait);
                break;
            }
        }
        if (!waitPoint) {
            return S_OK;
        }
        lock.unlock();
        const UINT64 now = GetTickCount64();
        if (now >= deadline) {
            RecordSyncTimeout("DeferredUmaReadbackWait", 12000ull, 0ull, 0ull,
                waitPoint.value, static_cast<UINT64>(consumerRanges.size()));
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        const HRESULT waitHr = WaitFenceBoundedOrDeviceRemoved(
            waitPoint.fence.Get(), waitPoint.value, device,
            static_cast<DWORD>(deadline - now), waitPoint.status.get());
        if (FAILED(waitHr)) {
            return waitHr;
        }
        lock.lock();
    }
}

void QueueWritebackTimeline::ReadbackOrderGuard::Finish(bool attached, HRESULT status,
    ID3D12Fence* nativeFence, UINT64 nativeValue) noexcept
{
    if (owner) {
        if (attached) {
            auto& pending = owner->pendingReadbacks_.back();
            // Execute creates the completion fence lazily on the first batch.
            pending.nativeFence = nativeFence;
            pending.nativeValue = nativeValue;
        } else {
            if (nativeExecuted) owner->pendingReadbacks_.back().error = FAILED(status) ? status : E_FAIL;
            else owner->pendingReadbacks_.pop_back();
            owner->pendingReadbackCount_.store(owner->pendingReadbacks_.size(), std::memory_order_release);
        }
        owner = nullptr;
    }
    if (lock.owns_lock()) lock.unlock();
}

QueueWritebackTimeline::ReadbackOrderGuard::~ReadbackOrderGuard()
{
    Finish(false, E_FAIL);
}

// Serialize native Execute/attach and title Signal on the same queue. The
// retirement worker never takes this lock, so it can finish publication independently.
std::unique_lock<std::mutex> QueueWritebackTimeline::LockSubmission(const ScarlettCommandQueue* queue)
{
    return std::unique_lock<std::mutex>(queue->publicationSubmitMutex);
}

HRESULT QueueWritebackTimeline::Reserve(ScarlettCommandQueue* queue, ID3D12Device* device, Point& point)
{
    ComPtr<ID3D12Device> deviceRef;
    if (!device) {
        const HRESULT hr = queue->desktop->GetDevice(IID_PPV_ARGS(deviceRef.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        device = deviceRef.Get();
    }
    std::lock_guard lock(mutex_);
    auto& entry = entries_[queue];
    if (!entry.submitted.status) entry.submitted.status = std::make_shared<std::atomic<HRESULT>>(S_OK);
    const HRESULT publicationHr = entry.submitted.status->load(std::memory_order_acquire);
    if (FAILED(publicationHr)) return publicationHr;
    if (!entry.submitted.fence) {
        const HRESULT hr = device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(entry.submitted.fence.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
    }
    if (entry.nextValue == (std::numeric_limits<UINT64>::max)() - 1ull) {
        return E_BOUNDS;
    }
    point = {entry.submitted.fence, ++entry.nextValue, entry.submitted.status};
    return S_OK;
}

void QueueWritebackTimeline::Commit(
    ScarlettCommandQueue* queue,
    const Point& point,
    HRESULT status,
    ID3D12Fence* gpuFence,
    UINT64 gpuValue)
{
    std::lock_guard lock(mutex_);
    auto& entry = entries_.at(queue);
    if (SUCCEEDED(status)) {
        entry.submitted.value = point.value;
        if (sync_diag::ActiveRing()) {
            entry.diagnosticGpuFence = gpuFence;
            entry.diagnosticGpuValue = gpuValue;
            entry.lastPendingLog = 0;
            sync_diag::Note(sync_diag::PublicationCommit, sync_diag::Ptr(queue),
                sync_diag::Ptr(point.fence.Get()), point.value,
                sync_diag::Ptr(gpuFence), gpuValue);
        }
    } else {
        HRESULT expected = S_OK;
        entry.submitted.status->compare_exchange_strong(expected, status, std::memory_order_acq_rel);
    }
}

// S_FALSE means publication is pending, not a submission failure.
HRESULT QueueWritebackTimeline::CheckSignalPublication(ScarlettCommandQueue* queue) noexcept
{
    Point pending;
    ComPtr<ID3D12Fence> gpuFence;
    UINT64 gpuValue = 0;
    bool sample = false;
    {
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(queue);
        if (it == entries_.end()) {
            return S_OK;
        }
        auto& entry = it->second;
        if (entry.submitted.status) {
            const HRESULT hr = entry.submitted.status->load(std::memory_order_acquire);
            if (FAILED(hr)) return hr;
        }
        if (entry.submitted.value <= entry.landedValue) {
            return S_OK;
        }
        pending = entry.submitted;
        if (sync_diag::ActiveRing()) {
            const UINT64 now = GetTickCount64();
            if (!entry.lastPendingLog || now - entry.lastPendingLog >= 100) {
                entry.lastPendingLog = now;
                gpuFence = entry.diagnosticGpuFence;
                gpuValue = entry.diagnosticGpuValue;
                sample = true;
            }
        }
    }
    const HRESULT hr = pc_compat::CheckFenceProgress(
        pending.fence.Get(), pending.value, nullptr, pending.status.get());
    if (IsDeviceRemovedHResult(hr)) MarkDeviceRemovedObserved(hr);
    if (hr == S_OK) {
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(queue);
        if (it != entries_.end() && it->second.submitted.fence.Get() == pending.fence.Get()) {
            it->second.landedValue = (std::max)(it->second.landedValue, pending.value);
        }
    }
    if (hr == S_FALSE && sample) {
        const UINT64 gpuCompleted = gpuFence ? gpuFence->GetCompletedValue() : 0ull;
        const UINT64 publicationCompleted = pending.fence->GetCompletedValue();
        sync_diag::Note(sync_diag::PublicationPending,
            sync_diag::Ptr(queue), sync_diag::Ptr(pending.fence.Get()), pending.value,
            publicationCompleted, sync_diag::Ptr(gpuFence.Get()), gpuValue, gpuCompleted);
        queue->submission.SampleDiagnosticProgress();
    }
    if (hr == S_FALSE) {
        RecordActiveBlockerHint(pending.fence.Get(), pending.value, pending.status != nullptr);
    }
    return hr;
}

void QueueWritebackTimeline::ForgetQueue(ScarlettCommandQueue* queue)
{
    std::lock_guard lock(mutex_);
    entries_.erase(queue);
}

std::shared_ptr<std::atomic<HRESULT>> QueueWritebackTimeline::FindPublicationStatus(
    const ID3D12Fence* fence)
{
    {
        std::lock_guard lock(mutex_);
        for (const auto& item : entries_) {
            const auto& point = item.second.submitted;
            if (point.fence.Get() == fence) return point.status;
        }
    }
    // A replay can outlive the producer queue. Its unlanded readback point
    // remains in the range ledger even after the per-queue entry is gone.
    std::lock_guard lock(readbackOrderMutex_);
    for (const auto& readback : pendingReadbacks_) {
        if (readback.point.fence.Get() == fence) return readback.point.status;
    }
    return {};
}

HRESULT QueueWritebackTimeline::EnsureLanded(DWORD budgetMs) noexcept try
{
    if (IsProcessShuttingDownForQueueWorkers()) {
        return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
    }
    HRESULT removed = S_OK;
    if (IsDeviceRemovedObserved(&removed)) return removed;
    auto& timeline = Instance();
    std::vector<Point> pending;
    {
        std::lock_guard lock(timeline.mutex_);
        for (auto& [queue, entry] : timeline.entries_) {
            (void)queue;
            const HRESULT status = entry.submitted.status
                ? entry.submitted.status->load(std::memory_order_acquire) : S_OK;
            if (IsDeviceRemovedHResult(status)) {
                MarkDeviceRemovedObserved(status);
                return status;
            }
            if (FAILED(status)) return status;
            if (entry.submitted.value <= entry.landedValue) continue;
            const HRESULT hr = pc_compat::CheckFenceProgress(entry.submitted.fence.Get(),
                entry.submitted.value, nullptr, entry.submitted.status.get());
            if (IsDeviceRemovedHResult(hr)) {
                MarkDeviceRemovedObserved(hr);
                return hr;
            }
            if (FAILED(hr)) return hr;
            if (hr == S_FALSE) pending.push_back(entry.submitted);
            else if (hr == S_OK) entry.landedValue = entry.submitted.value;
        }
    }
    const UINT64 deadline = GetTickCount64() + budgetMs;
    for (const auto& point : pending) {
        const UINT64 now = GetTickCount64();
        if (now >= deadline) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        const HRESULT hr = WaitFenceBoundedOrDeviceRemoved(point.fence.Get(), point.value, nullptr,
            static_cast<DWORD>(deadline - now), point.status.get());
        if (FAILED(hr)) return hr;
        if (hr == S_OK) {
            // Record the landed watermark now instead of paying a second
            // fence-progress check on the next call. Re-verify fence and
            // publication identity under the lock; a superseded point with
            // the same fence and status still proves this value landed.
            std::lock_guard lock(timeline.mutex_);
            for (auto& [queue, entry] : timeline.entries_) {
                (void)queue;
                if (entry.submitted.fence.Get() == point.fence.Get() &&
                    entry.submitted.status == point.status &&
                    point.value <= entry.submitted.value &&
                    point.value > entry.landedValue) {
                    entry.landedValue = point.value;
                }
            }
        }
    }
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}

} // namespace queue_sync_detail

HRESULT FlushHeldSubmissionsForCommandList(const ScarlettCommandList* list) noexcept
{
    if (!list) return E_INVALIDARG;
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            const HRESULT hr = asyncLane->FlushForCommandList(list);
            if (FAILED(hr)) return hr;
        }
    }
    return HeldQueueHub::Instance().WaitForRetained(nullptr, list);
}

void NoteHeldQueueProgress() noexcept
{
    HeldQueueHub::Instance().NoteProgress();
}

HRESULT FlushOrderedAsyncSubmissionsForAllocator(const pc_compat::ScarlettCommandAllocator* allocator) noexcept
{
    if (!allocator) return E_INVALIDARG;
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            const HRESULT hr = asyncLane->FlushForAllocator(allocator);
            if (FAILED(hr)) return hr;
        }
    }
    return HeldQueueHub::Instance().WaitForRetained(nullptr, nullptr, allocator);
}

void DrainOrderedAsyncSubmitLaneForGlobalSync() noexcept
{
    if (!OrderedAsyncSubmitLane::IsOnWorkerThread()) {
        if (auto* asyncLane = OrderedAsyncSubmitLane::Instance();
            asyncLane && asyncLane->HasPendingOrInFlight()) {
            asyncLane->DrainAll(OrderedAsyncSubmitLane::DrainReason::Fallback);
        }
    }
    if (HeldQueueHub::Instance().HasAnyHeld()) {
        HeldQueueHub::Instance().ReleaseReadyQueues(/*forceAll=*/true);
    }
}

size_t FormatLastSyncTimeoutForCrash(char* out, size_t capacity) noexcept
{
    if (!out || capacity == 0u) return 0u;
    SyncTimeoutPayload snap{};
    bool valid = false;
    // A sequence check alone does not legalize concurrent reads of plain C++
    // payload fields. Claim the same slot as writers, with bounded retries so
    // a VEH handler interrupted inside a writer never waits indefinitely.
    for (int attempt = 0; attempt < 16; ++attempt) {
        uint32_t stable = g_lastSyncTimeout.seq.load(std::memory_order_acquire);
        if (stable == 0u) return 0u;
        if ((stable & 1u) != 0u || !g_lastSyncTimeout.seq.compare_exchange_weak(
                stable, stable + 1u, std::memory_order_acquire, std::memory_order_relaxed)) {
            YieldProcessor();
            continue;
        }
        snap = g_lastSyncTimeout.payload;
        g_lastSyncTimeout.seq.store(stable, std::memory_order_release);
        valid = snap.site != nullptr;
        break;
    }
    if (!valid) return 0u;
    const int n = std::snprintf(
        out, capacity,
        "SYNC_TIMEOUT site=%s tid=%lu elapsed=%llums age=%llums q=0x%llX target=0x%llX "
        "a0=%llu a1=%llu a2=%llu a3=0x%llX a4=0x%llX a5=0x%llX\r\n",
        snap.site,
        static_cast<unsigned long>(snap.tid),
        static_cast<unsigned long long>(snap.elapsedMs),
        static_cast<unsigned long long>(GetTickCount64() - snap.tickMs),
        static_cast<unsigned long long>(snap.queuePtr),
        static_cast<unsigned long long>(snap.targetPtr),
        static_cast<unsigned long long>(snap.arg0),
        static_cast<unsigned long long>(snap.arg1),
        static_cast<unsigned long long>(snap.arg2),
        static_cast<unsigned long long>(snap.arg3),
        static_cast<unsigned long long>(snap.arg4),
        static_cast<unsigned long long>(snap.arg5));
    if (n <= 0) return 0u;
    return static_cast<size_t>(n) >= capacity ? (capacity - 1u) : static_cast<size_t>(n);
}

bool HasObservedMultiQueueDirectCompute(ID3D12Device* device) noexcept
{
    const auto& tracker = queue_sync_detail::GetCrossQueueSoloTracker();
    if (!device) {
        return tracker.multiQueueActive.load(std::memory_order_acquire);
    }
    if (tracker.device.load(std::memory_order_acquire) != device) {
        return false;
    }
    return tracker.multiQueueActive.load(std::memory_order_acquire);
}

bool TryBeginCrossQueueSoloFastPath(
    ID3D12Device* device,
    ID3D12CommandQueue* nativeQueue,
    D3D12_COMMAND_LIST_TYPE queueType) noexcept
{
    if (!device || !nativeQueue) {
        return false;
    }
    if (queueType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        queueType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return false;
    }
    auto& tracker = queue_sync_detail::GetCrossQueueSoloTracker();
    // Pure lock-free reader: only BeginSubmit/ForgetQueue (holding mutex_)
    // establish or clear device/soloQueue, eliminating concurrent CAS races.
    if (tracker.multiQueueActive.load(std::memory_order_acquire) ||
        tracker.soloBlocked.load(std::memory_order_acquire) ||
        tracker.orderingFailed.load(std::memory_order_acquire) ||
        tracker.device.load(std::memory_order_acquire) != device ||
        tracker.soloQueue.load(std::memory_order_acquire) != nativeQueue) {
        return false;
    }
    tracker.soloInFlight.fetch_add(1u, std::memory_order_seq_cst);
    if (tracker.multiQueueActive.load(std::memory_order_seq_cst) ||
        tracker.soloBlocked.load(std::memory_order_seq_cst) ||
        tracker.orderingFailed.load(std::memory_order_acquire) ||
        tracker.device.load(std::memory_order_acquire) != device ||
        tracker.soloQueue.load(std::memory_order_acquire) != nativeQueue) {
        tracker.soloInFlight.fetch_sub(1u, std::memory_order_acq_rel);
        return false;
    }
    tracker.soloEverSubmitted.store(true, std::memory_order_release);
    return true;
}

void EndCrossQueueSoloFastPath() noexcept
{
    auto& tracker = queue_sync_detail::GetCrossQueueSoloTracker();
    tracker.soloInFlight.fetch_sub(1u, std::memory_order_acq_rel);
}

} // namespace pc_compat::d3d12_internal
