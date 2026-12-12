#pragma once

#include "queue_state_internal.h"
#include "queue_submission_packet.h"
#include "queue_recorded_sync.h"
#include "queue_value_index.h"
#include "../uma/uma_buffer_refresh.h"
#include "../../memory/scarlett_texture_readback.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::queue_sync_detail {

// Only native device-removal evidence poisons the process-wide device state.
// An expired wait budget is a caller-local timeout.
HRESULT WaitFenceBoundedOrDeviceRemoved(
    ID3D12Fence* fence,
    UINT64 targetValue,
    ID3D12Device* dev,
    UINT32 hardTimeoutMs = 12000u,
    const std::atomic<HRESULT>* publicationStatus = nullptr) noexcept;

struct RequiredCrossQueueFenceWait {
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0ull;
};

void AddRequiredFenceWait(
    std::vector<RequiredCrossQueueFenceWait>& outWaits,
    ID3D12Fence* fence,
    UINT64 value);

// Preserve the first failed dependency across asynchronous dispatch. Never
// let a later title Signal advertise a skipped Execute as completed.
void RecordQueueDependencyFailure(
    ScarlettCommandQueue* queue,
    HRESULT hr) noexcept;

HRESULT EnqueueRequiredFenceWaits(
    ScarlettCommandQueue* queue,
    std::span<const RequiredCrossQueueFenceWait> waits);

void InvalidateRecordedValueProducers(UINT64 begin, UINT64 end) noexcept;

// NEW-Q-9 supply-side snapshot: values of the admission counters defined in
// queue_async_sync.cpp (plus the packet comparison counter from
// queue_submission_packet.h). OrderedAsyncSubmitTelemetry lives in
// queue_state_internal.h, outside this file's ownership, so the snapshot
// owner copies these fields in when integrating.
struct QueueAdmissionTelemetry {
    uint64_t packetReferenceComparisons = 0ull;
    uint64_t orderedExecPreCaptureRejects = 0ull;
    uint64_t orderedExecPostCaptureRejects = 0ull;
    uint64_t heldExecPreCaptureRejects = 0ull;
    uint64_t orderedAdmissionMutexHoldTicks = 0ull;
};

QueueAdmissionTelemetry SnapshotQueueAdmissionTelemetry() noexcept;

// Tracks synchronous native PSO compilations (e.g. title threads inside
// nvgpucomp64.dll via device_pso_creation.cpp) so HeldQueueHub::WaitForRetained
// and OrderedAsyncSubmitLane do not mistake heavy shader compilation for a hang.
inline std::atomic<uint32_t> g_activeNativePsoCompiles{0u};
inline std::atomic<uint64_t> g_nativePsoCompileActivityEpoch{0ull};

struct ScopedNativePsoCompileActivity final {
    ScopedNativePsoCompileActivity() noexcept
    {
        g_activeNativePsoCompiles.fetch_add(1u, std::memory_order_acq_rel);
        g_nativePsoCompileActivityEpoch.fetch_add(1ull, std::memory_order_release);
    }
    ~ScopedNativePsoCompileActivity() noexcept
    {
        g_nativePsoCompileActivityEpoch.fetch_add(1ull, std::memory_order_release);
        g_activeNativePsoCompiles.fetch_sub(1u, std::memory_order_acq_rel);
    }
    ScopedNativePsoCompileActivity(const ScopedNativePsoCompileActivity&) = delete;
    ScopedNativePsoCompileActivity& operator=(const ScopedNativePsoCompileActivity&) = delete;
};

// Immediate and synchronous queue dispatch entry points implemented in
// queue_exec_present.cpp and invoked by HeldQueueHub and OrderedAsyncSubmitLane.
HRESULT SignalImmediate(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
// A title wait can leave the held lane only after actual completion or when
// an immutable marker proves that the qualifying producer already submitted.
HRESULT CheckTitleFenceWait(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value,
                            RequiredCrossQueueFenceWait& outWait) noexcept;
void ExecuteCommandListsImmediate(
    ScarlettCommandQueue* self, UINT count, void* const* lists, UINT64 frameToken, UINT flags);
HRESULT SignalSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
HRESULT WaitSynchronousDispatch(ScarlettCommandQueue* self, ID3D12Fence* fence, UINT64 value);
void ExecuteCommandListsSynchronousDispatch(
    ScarlettCommandQueue* self, UINT count, void* const* lists, UINT64 frameToken, UINT flags);

class GpuValueSyncHub final {
public:
    static GpuValueSyncHub& Instance() noexcept;

    void RecordBatchWrites(
        ScarlettCommandQueue* producerQueue,
        ID3D12Fence* producerFence,
        UINT64 producerFenceValue,
        const pc_compat::DeferredPublicationPoint& publication,
        const std::vector<ScarlettRecordedValueWrite>& writes) noexcept;

    void ForgetQueue(ScarlettCommandQueue* deadQueue) noexcept;
    void CollectCompleted() noexcept;
    void Invalidate(UINT64 begin, UINT64 end) noexcept;

    // S_OK: satisfied, S_FALSE: pending, failure: the dependency cannot be used.
    HRESULT CheckValueWait(
        ScarlettCommandQueue* consumerQueue,
        const ScarlettRecordedValueWait& wait,
        std::vector<RequiredCrossQueueFenceWait>& outFenceWaits) noexcept;

private:
    struct Producer {
        ScarlettCommandQueue* queue = nullptr;
        ComPtr<ID3D12Fence> nativeFence;
        UINT64 nativeValue = 0;
        pc_compat::DeferredPublicationPoint cpuPublication;

        // A deferred write has no native command that writes the value.
        // Native completion can start publication, but cannot satisfy this wait.
        std::pair<ID3D12Fence*, UINT64> ReadinessPoint() const noexcept
        {
            if (cpuPublication) return {cpuPublication.fence.Get(), cpuPublication.value};
            return {nativeFence.Get(), nativeValue};
        }
    };

    static bool IsRetired(const Producer& producer) noexcept;
    // Same predicate with a per-sweep completed-value cache keyed by fence
    // identity. Fence completed values are monotonic within one sweep, so a
    // cached observation for the same fence cannot change the verdict.
    static bool IsRetired(const Producer& producer, ID3D12Fence*& lastFence,
        UINT64& completed) noexcept;

    SRWLOCK lock_ = SRWLOCK_INIT;
    queue_state_detail::QueueValueIndex<Producer> index_;
    HRESULT trackingFailure_ = S_OK;
};

struct HeldQueueOp : queue_state_detail::QueueSubmissionPacket {
    std::vector<ScarlettRecordedValueWait> waits;
};

struct HeldQueueState {
    std::deque<HeldQueueOp> ops;
    // Borrowed only under mutex_; the drain owner keeps the packet alive.
    const queue_state_detail::QueueSubmissionPacket* inFlight = nullptr;
    bool holdsQueueRef = false;
    bool draining = false;
    UINT64 drainDeadline = 0; // only explicit lifetime/sync boundaries set a deadline
    UINT64 lastBlockedLog = 0;
    size_t lastBlockedDepth = 0;
    bool recheckNeeded = false;
};

class HeldQueueHub final {
public:
    static constexpr size_t kMaxHeldOpsPerQueue = 4096u;
    static constexpr UINT64 kMandatoryDrainMs = 15000u;
    static constexpr UINT64 kRetainedIdleTimeoutMs = 15000u;
    static constexpr UINT64 kRetainedHardTimeoutMs = 60000u;

    static HeldQueueHub& Instance() noexcept;

    bool HasAnyHeld() const noexcept;
    bool HasRetainedWorkFor(ScarlettCommandQueue* queue) noexcept;
    void NotifyNativeSignalSubmitted() noexcept;
    void NoteProgress() noexcept;

    bool TryEnqueueIfQueueHeldOrDraining(
        ScarlettCommandQueue* queue,
        HeldQueueOp&& op,
        bool requireHeld = true) noexcept;

    // Keep wait boundaries intact when a queue is held. A producer in an
    // earlier packet must be allowed to submit before its consumer is tested.
    bool TryEnqueueExecBatch(
        ScarlettCommandQueue* queue,
        UINT count,
        void* const* lists,
        UINT64 frameToken,
        UINT flags,
        bool requireHeld) noexcept;

    // A normal API synchronization boundary must never discard the retained
    // recording just because its producer has not been submitted yet.
    HRESULT WaitForRetained(
        const ScarlettCommandQueue* queue = nullptr,
        const ScarlettCommandList* list = nullptr,
        const pc_compat::ScarlettCommandAllocator* allocator = nullptr) noexcept;

    void ReleaseReadyQueues(bool forceAll) noexcept;

    void FlushQueue(
        ScarlettCommandQueue* queue,
        bool eraseAfter,
        UINT64 deadline = 0,
        const ScarlettCommandList* list = nullptr,
        const ID3D12CommandAllocator* allocator = nullptr) noexcept;

private:
    friend struct HeldQueueHubTestAccess;
    // A global discard passes no queue. Only the current drain owner may
    // finish draining a targeted state before extracting it.
    void DiscardHeldOnDeviceRemoved(ScarlettCommandQueue* queue = nullptr,
        bool eraseWhenIdle = true, bool finishOwnedDrain = false) noexcept;
    void DrainQueueOwned(ScarlettCommandQueue* queue) noexcept;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::unordered_map<ScarlettCommandQueue*, std::unique_ptr<HeldQueueState>> queues_;
    // Queued and in-flight packets share one count across ownership transfers.
    std::atomic<uint64_t> totalHeldOps_{0ull};
    std::atomic<uint64_t> activeDrainingCount_{0ull};
    std::atomic<uint64_t> progressEpoch_{0ull};
};

// Opt-in ordered asynchronous submission lane for closed independent command lists
// (PC_COMPAT_D3D12_ASYNC_SUBMIT=1, default OFF).
// Preserves strict FIFO ordering for Exec/Signal/Wait, delegates value-wait stalls
// to HeldQueueHub, and drains synchronously on PresentX, SuspendX, FlushGpuPageTableX,
// UMA range invalidation, list Reset/Release, and fallback batches.
struct OrderedAsyncOp : queue_state_detail::QueueSubmissionPacket {
    uint64_t seq = 0ull;
    ScarlettCommandQueue* queue = nullptr;
    bool isPresent = false;
    std::function<HRESULT()> presentTask;

    OrderedAsyncOp() = default;
    OrderedAsyncOp(OrderedAsyncOp&& other) noexcept;
    OrderedAsyncOp& operator=(OrderedAsyncOp&& other) noexcept;
    OrderedAsyncOp(const OrderedAsyncOp&) = delete;
    OrderedAsyncOp& operator=(const OrderedAsyncOp&) = delete;
    ~OrderedAsyncOp() noexcept;

private:
    void Swap(OrderedAsyncOp& other) noexcept;
};

class OrderedAsyncSubmitLane final {
public:
    static constexpr uint32_t kMaxInFlightPresents = 2u;
    enum class DrainReason : uint8_t { PageTable, Fallback };

    static OrderedAsyncSubmitLane* Instance() noexcept;
    static bool IsOnWorkerThread() noexcept;

    bool HasPendingOrInFlight() const noexcept;
    bool EnsureHeldPolling() noexcept;
    void SetQueueSuspended(const ScarlettCommandQueue* queue, bool suspended) noexcept;

    bool TryEnqueueExec(
        ScarlettCommandQueue* self,
        UINT count,
        void* const* lists,
        UINT64 frameToken,
        UINT flags) noexcept;

    bool TryEnqueueFenceOpIfQueueActive(
        OrderedAsyncOp::Kind kind,
        ScarlettCommandQueue* self,
        ID3D12Fence* fence,
        UINT64 value) noexcept;

    // Enqueues an ordered Present task behind prior Exec/Signal/Wait packets
    // (gated by PC_COMPAT_D3D12_ASYNC_PRESENT=1, bounded to <=2 in-flight presents).
    bool TryEnqueuePresent(
        ScarlettCommandQueue* self,
        std::function<HRESULT()> presentTask) noexcept;

    HRESULT DrainAll(DrainReason reason, DWORD timeoutMs = INFINITE) noexcept;
    HRESULT FlushQueue(const ScarlettCommandQueue* queue, bool eraseAfter, DWORD timeoutMs = INFINITE) noexcept;
    HRESULT FlushForCommandList(const ScarlettCommandList* list) noexcept;
    HRESULT FlushForAllocator(const ID3D12CommandAllocator* allocator) noexcept;
    queue_state_detail::OrderedAsyncSubmitTelemetry SnapshotTelemetry() const noexcept;

private:
    static bool& OnWorkerFlag() noexcept;
    static uint64_t QueryTicks() noexcept;

    void RecordMaxDepth(uint64_t depth) noexcept;
    bool HasQueueOpsLocked(const ScarlettCommandQueue* queue) const noexcept;

    template <typename Object>
    HRESULT FlushReferencing(const Object* object) noexcept;

    bool HasAnyListActiveLocked(const std::vector<void*>& candidateLists) const noexcept;
    bool EnsureWorkerStartedLocked(bool& outJustStarted) noexcept;
    static DWORD WINAPI WorkerEntry(LPVOID param) noexcept;
    void WorkerLoop() noexcept;

    HRESULT WaitForSeqLocked(
        std::unique_lock<std::mutex>& lock,
        uint64_t targetSeq,
        bool phaseProfile,
        DWORD timeoutMs = INFINITE) noexcept;

    std::mutex mutex_;
    std::condition_variable workerCv_;
    std::condition_variable spaceCv_;
    std::condition_variable doneCv_;
    std::deque<OrderedAsyncOp> ops_;
    uint64_t nextSeq_ = 1ull;
    uint64_t completedSeq_ = 0ull;
    uint64_t inFlightSeq_ = 0ull;
    const ScarlettCommandQueue* inFlightQueue_ = nullptr;
    // The worker owns the immutable packet while it is visible under mutex_.
    const queue_state_detail::QueueSubmissionPacket* inFlightPacket_ = nullptr;
    std::unordered_set<const ScarlettCommandQueue*> suspendedQueues_;
    bool workerStarted_ = false;
    bool workerInitAttempted_ = false;
    bool workerFailed_ = false;
    uint32_t pendingPresents_ = 0u;
    std::atomic<uint64_t> pendingOrInFlight_{0ull};
    std::atomic<uint64_t> enqueuedExec_{0ull};
    std::atomic<uint64_t> enqueuedSignal_{0ull};
    std::atomic<uint64_t> enqueuedWait_{0ull};
    std::atomic<uint64_t> syncFallback_{0ull};
    std::atomic<uint64_t> drainedByListFlush_{0ull};
    std::atomic<uint64_t> drainedByPageFlush_{0ull};
    std::atomic<uint64_t> drainedByQueueFlush_{0ull};
    std::atomic<uint64_t> drainedByFallback_{0ull};
    std::atomic<uint64_t> backpressureWaits_{0ull};
    std::atomic<uint64_t> maxObservedDepth_{0ull};
    std::atomic<uint64_t> callerEnqueueTicks_{0ull};
    std::atomic<uint64_t> callerWaitTicks_{0ull};
    std::atomic<uint64_t> workerBusyTicks_{0ull};
};

// Strict Direct <-> Compute cross-queue GPU fence serializer.
// Eliminates D3D12 ERROR #1047 concurrent write hazards when Xbox titles rely on
// implicit/in-memory synchronization between ScarlettQueue_Direct and ScarlettQueue_Compute.
class CrossQueueWriteSerializer final {
public:
    static CrossQueueWriteSerializer& Instance() noexcept;

    struct ScopedSubmit {
        CrossQueueWriteSerializer* owner = nullptr;
        ScarlettCommandQueue* queue = nullptr;
        std::unique_lock<std::mutex> lock;
        HRESULT status = S_OK;

        ScopedSubmit() = default;
        ScopedSubmit(ScopedSubmit&&) noexcept = default;

        HRESULT Finish(bool submitted, ID3D12Fence* fence, UINT64 value) noexcept;
        ~ScopedSubmit() noexcept;
    };

    ScopedSubmit BeginSubmit(
        ID3D12Device* device,
        ScarlettCommandQueue* queue,
        D3D12_COMMAND_LIST_TYPE queueType) noexcept;

    // Called after the queue submission destructor drains its native markers.
    // A completed last writer needs no global fence or device-lifetime hold.
    void ForgetQueue(ID3D12CommandQueue* queue) noexcept;

private:
    CrossQueueWriteSerializer() noexcept = default;

    std::mutex mutex_;
    ID3D12Device* device_ = nullptr;
    ComPtr<ID3D12Fence> fence_;
    ID3D12CommandQueue* lastWriterQueue_ = nullptr;
    UINT64 lastSignaledValue_ = 0ull;
    HRESULT orderingFailure_ = S_OK;
};

// A GPU marker only makes readback bytes available to the retirement worker.
// The title fence must also cover that worker's publication to title memory.
class QueueWritebackTimeline final {
public:
    using Point = pc_compat::DeferredPublicationPoint;

    static QueueWritebackTimeline& Instance();

    // Order CPU publications across retire workers and arena upload prologues.
    struct PendingReadbacks {
        ComPtr<ID3D12Device> device;
        Point point;
        std::vector<pc_compat::ReadbackPublicationRange> ranges;
        std::vector<DeferredUmaSyncRange> sourcedRanges;
        std::vector<pc_compat::ReadbackPublicationRange> nativeReads;
        std::vector<pc_compat::ReadbackPublicationRange> nativeOutputs;
        ComPtr<ID3D12Fence> nativeFence;
        UINT64 nativeValue = 0ull;
        HRESULT error = S_OK;
        Point NativePoint() const noexcept { return {nativeFence, nativeValue, {}}; }
        bool Completed() const noexcept;
    };

    struct ReadbackOrderGuard {
        QueueWritebackTimeline* owner = nullptr;
        std::unique_lock<std::mutex> lock;
        std::vector<RequiredCrossQueueFenceWait> nativeWaits;
        bool nativeExecuted = false;

        HRESULT Prepare(QueueWritebackTimeline& timeline, ID3D12Device* device,
            ID3D12Fence* nativeQueueFence, const Point& point,
            std::span<const pc_compat::PlacedBufferReadback> readbacks,
            bool consumesArenaUploads,
            std::span<const pc_compat::ReadbackPublicationRange> nativeCopyInputs = {},
            std::span<const pc_compat::ReadbackPublicationRange> nativeCopyOutputs = {},
            std::span<const pc_compat::DeferredCompletionWrite> scalarWrites = {});
        void Finish(bool attached, HRESULT status, ID3D12Fence* nativeFence = nullptr,
            UINT64 nativeValue = 0ull) noexcept;
        ~ReadbackOrderGuard();
    };

    // Fast lock-free check before collecting consumer ranges for deferred UMA sync.
    [[nodiscard]] bool HasPendingReadbacks() const noexcept
    {
        return pendingReadbackCount_.load(std::memory_order_acquire) != 0u;
    }
    void CollectCompletedReadbacks() noexcept;

    // Waits for any in-flight GPU->CPU readback publication on `device` (same-queue
    // OR cross-queue) produced by a DIFFERENT native resource whose physical/VA ranges
    // overlap `consumerRanges` (cross-resource overlap rule), without holding queue locks.
    HRESULT WaitForOverlappingReadbacks(
        ID3D12Device* device,
        std::span<const DeferredUmaSyncRange> consumerRanges) noexcept;

    // Serialize native Execute/attach and title Signal on the same queue. The
    // retirement worker never takes this lock, so it can finish publication independently.
    std::unique_lock<std::mutex> LockSubmission(const ScarlettCommandQueue* queue);

    HRESULT Reserve(ScarlettCommandQueue* queue, ID3D12Device* device, Point& point);

    void Commit(ScarlettCommandQueue* queue, const Point& point, HRESULT status,
                ID3D12Fence* gpuFence = nullptr, UINT64 gpuValue = 0);

    // S_FALSE means publication is pending, not a submission failure.
    HRESULT CheckSignalPublication(ScarlettCommandQueue* queue) noexcept;
    std::shared_ptr<std::atomic<HRESULT>> FindPublicationStatus(const ID3D12Fence* fence);

    void ForgetQueue(ScarlettCommandQueue* queue);

    // Wait on actual CPU publication, without holding registry or submission
    // locks. Present may choose a best-effort budget; remap callers must
    // propagate failure before modifying physical mappings.
    static HRESULT EnsureLanded(DWORD budgetMs) noexcept;

private:
    struct Entry {
        Point submitted;
        UINT64 nextValue = 0ull;
        UINT64 landedValue = 0ull;
        ComPtr<ID3D12Fence> diagnosticGpuFence;
        UINT64 diagnosticGpuValue = 0;
        UINT64 lastPendingLog = 0;
    };

    std::mutex readbackOrderMutex_;
    std::vector<PendingReadbacks> pendingReadbacks_;
    std::atomic<size_t> pendingReadbackCount_{0u};
    std::mutex mutex_;
    std::unordered_map<ScarlettCommandQueue*, Entry> entries_;
};

} // namespace pc_compat::d3d12_internal::queue_sync_detail
