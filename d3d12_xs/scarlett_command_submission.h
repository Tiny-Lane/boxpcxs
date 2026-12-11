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

struct XMemCompatPhysicalLayoutLease;

namespace pc_compat {

class WritableBufferMigrationReservation;
struct WritableBufferQueueFence;
struct WritableBufferOwnershipChange;
struct WritableBufferPredicateExecution;

// A new reserved buffer's initial mapping. The submission retains the buffer
// and its heap and enqueues this before the first list under the same lease.
struct InitialBufferTileMapping {
    ID3D12Resource* buffer = nullptr;
    ID3D12Heap* heap = nullptr;
    std::span<const UINT> heapStarts;
    std::span<const UINT> tileCounts;
    UINT virtualTileCount = 0u;
};

// Captures live dependencies after any replay wait and keeps their publication
// guard active through native enqueue. Both callbacks run under the queue lock.
struct SubmissionLayoutAdmission {
    void* context = nullptr;
    HRESULT (*capture)(void*, std::vector<Microsoft::WRL::ComPtr<IUnknown>>&,
        std::vector<std::shared_ptr<XMemCompatPhysicalLayoutLease>>&) noexcept = nullptr;
    void (*release)(void*) noexcept = nullptr;
    std::span<IUnknown* const> extraWritableBufferUses{};
    std::span<const WritableBufferOwnershipChange> writableBufferOwnership{};
    const WritableBufferMigrationReservation* migration = nullptr;
    std::span<const WritableBufferPredicateExecution> writableBufferPredicates{};
    const InitialBufferTileMapping* initialTiles = nullptr;
    // Optional registration guard outside the XMem layout guard. Registry
    // writers can acquire XMem while publishing a new physical binding.
    HRESULT (*withBindings)(void*, HRESULT (*)(void*) noexcept, void*) noexcept = nullptr;
    // Invoked immediately before ExecuteCommandLists, with any XMem layout
    // guards held. The caller can recheck previously observed epochs here.
    HRESULT (*validateUnderLayouts)(void*) noexcept = nullptr;
};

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

struct DeferredCompletionWrite {
    UINT64 address = 0;
    UINT64 value = 0;
    bool isDword = false;

    bool operator==(const DeferredCompletionWrite&) const noexcept = default;
};

using DeferredCompletionWrite64 = DeferredCompletionWrite;
using DeferredCompletionPublishFn = bool (*)(UINT64 address, UINT64 value) noexcept;
using DeferredCompletionPublishDwordFn = bool (*)(UINT64 address, UINT32 value) noexcept;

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

    HRESULT Complete(HRESULT result) const noexcept;
};

struct DeferredCompletionOptions {
    std::span<const DeferredCompletionWrite> writes{};
    DeferredCompletionPublishFn publishWrite = nullptr;
    DeferredCompletionPublishDwordFn publishDword = nullptr;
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
    std::atomic<UINT64> asyncWritesCancelled{0};
    std::atomic<UINT64> asyncCallbacksExecuted{0};
    std::atomic<UINT64> proactiveRetireWakeups{0};
    std::atomic<UINT64> coalescedExternalFenceSignals{0};
    std::atomic<UINT64> layoutAdmissionRetries{0};
    std::atomic<UINT64> workerRetiredBatches{0};
    std::atomic<UINT64> workerRetiredObjects{0};
    std::atomic<UINT64> workerCompletionTicks{0};
    std::atomic<UINT64> workerReleaseTicks{0};
    std::atomic<UINT64> workerRecycleTicks{0};
    std::atomic<UINT64> workerRetirePeakChunks{0};
    std::atomic<UINT64> inlineRetiredBatches{0};
    std::atomic<UINT64> transientLeasesRetiredImmediate{0};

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

ScarlettSubmissionWaitProfile& GetScarlettSubmissionWaitProfile() noexcept;

struct ActiveQueueFenceSnapshot {
    ID3D12CommandQueue* queue = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    ID3D12Device* device = nullptr;
    D3D12_COMMAND_LIST_TYPE queueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    UINT64 lastSubmittedFence = 0ull;
    UINT64 completedFence = 0ull;
    UINT64 pendingBatches = 0ull;
    // Pending batches still carrying value 0 (executed but not yet stamped
    // by a successful SignalMarker). Their fence values exceed
    // lastSubmittedFence, so a completed watermark at or above
    // lastSubmittedFence does not prove them complete.
    UINT64 unmarkedPendingBatches = 0ull;
    bool isDeviceRemoved = false;
};

// Xbox GDK queue extensions:
//   0x118 ExecuteCommandListsX(count, lists, frameToken, flags)
//   0xB8  SuspendX(flags=0) / 0xC0 ResumeX()
// This helper takes translated native lists and owns its own completion fence.
class ScarlettCommandSubmission {
public:
    using SubmissionTimings = pc_compat::SubmissionTimings;
    using AlwaysOnSubmitObserverFn = void (*)(
        const void* queueNative,
        D3D12_COMMAND_LIST_TYPE queueType,
        UINT64 submittedFence,
        UINT64 completedFence,
        UINT listCount,
        ID3D12CommandList* const* lists) noexcept;

    explicit ScarlettCommandSubmission(ID3D12CommandQueue* queue, bool decayBetweenLists = false) noexcept;
    ~ScarlettCommandSubmission();

    // All lists must be closed, desktop lists created for this queue's type.
    // Supply any allocator/resource COM references whose ownership is handed
    // to this queue in keepAlive. A retained allocator must also stay unreset
    // until completion. The optional value belongs to this helper's fence.
    // transientLeases carries lightweight descriptor-table leases that can be
    // released immediately upon GPU fence retirement rather than waiting behind
    // heavy COM resource destruction on the background release worker.
    HRESULT Execute(UINT count, ID3D12CommandList* const* lists,
                    UINT64* completionValue = nullptr,
                    std::span<IUnknown* const> keepAlive = {},
                    bool listDevicesPrevalidated = false,
                    bool keepAliveAlreadyDeduplicated = false,
                    SubmissionTimings* timings = nullptr,
                    bool* nativeExecuted = nullptr,
                    UINT commonPrologueCount = 0,
                    std::span<const std::uint8_t> listNeedsDecayAfter = {},
                    std::span<const std::shared_ptr<XMemCompatPhysicalLayoutLease>> physicalLayouts = {},
                    SubmissionLayoutAdmission admission = {},
                    std::span<IUnknown* const> transientLeases = {});

    // Submit translated lists with optional GPU-completion callbacks and deferred
    // ordered writebacks. By default (waitForCpuVisibility == false), completion work
    // runs asynchronously on the fence-completion worker in strict submission FIFO
    // order after the GPU reaches this batch's fence marker, while keepAlive COM
    // objects remain alive. Callers that require immediate CPU visibility before
    // returning can set completion.waitForCpuVisibility = true.
    // A nonempty physicalLayouts set is validated at the native enqueue and
    // retained with the batch through the completion callback and fence.
    HRESULT ExecuteWithCompletion(UINT count, ID3D12CommandList* const* lists,
                                  DeferredCompletionOptions&& completion,
                                  UINT64* completionValue = nullptr,
                                  std::span<IUnknown* const> keepAlive = {},
                                  bool listDevicesPrevalidated = false,
                                  bool keepAliveAlreadyDeduplicated = false,
                                  SubmissionTimings* timings = nullptr,
                                  bool* nativeExecuted = nullptr,
                                  UINT commonPrologueCount = 0,
                                  std::span<const std::uint8_t> listNeedsDecayAfter = {},
                                  std::span<const std::shared_ptr<XMemCompatPhysicalLayoutLease>> physicalLayouts = {},
                                  SubmissionLayoutAdmission admission = {},
                                  std::span<IUnknown* const> transientLeases = {});

    // Attaches deferred GPU-completion work (callbacks and ordered writebacks) to an
    // already-submitted batch identified by completionValue (for example after
    // ScarlettTimestampReadback::SubmitAndPublish called Execute()). Preserves strict
    // submission FIFO order and avoids blocking the CPU unless waitForCpuVisibility is set.
    // Pass the same layouts used at enqueue when publication owns a physical
    // writeback. They also cover attachment after the original batch retired.
    HRESULT AttachDeferredCompletion(UINT64 completionValue,
                                     DeferredCompletionOptions&& completion,
                                     SubmissionTimings* timings = nullptr,
                                     std::span<const std::shared_ptr<XMemCompatPhysicalLayoutLease>> physicalLayouts = {});

    HRESULT Collect();

    // Atomically cancels any queued deferred completion writes whose
    // [address, address + sizeof(UINT64)) overlaps [startAddr, endAddr) and
    // serializes against any in-progress background completion write. Call before
    // unmapping or recycling title memory ranges to uphold address lifetime safety.
    UINT64 CancelDeferredWritesInRange(UINT64 startAddr, UINT64 endAddr) noexcept;

    // Cancels pending deferred completion writes overlapping [startAddr, endAddr)
    // across all live ScarlettCommandSubmission queues. Fast-path returns immediately
    // without locking when no deferred completion writes are in flight process-wide.
    static UINT64 CancelAllDeferredWritesInRange(UINT64 startAddr, UINT64 endAddr) noexcept;

    HRESULT Wait(UINT64 completionValue);

    // Wait for the given GPU marker without waiting for unrelated host COM
    // destruction. Later submission or explicit Collect retires the batches.
    HRESULT WaitForCompletion(UINT64 completionValue, UINT64* waitTicks = nullptr);

    // The published pointer remains valid for the submission object's
    // lifetime. Sampling from the scheduler must not acquire the queue lock.
    void SampleDiagnosticProgress() const noexcept;

    Microsoft::WRL::ComPtr<ID3D12Fence> ReferenceCompletionFence();

    // Lock-free borrowed accessors for write-once queue metadata initialized in
    // EnsureFence(). Callers must keep the owning ScarlettCommandSubmission alive.
    bool TryGetCachedDeviceAndType(ID3D12Device*& outDevice,
                                   D3D12_COMMAND_LIST_TYPE& outType) const noexcept
    {
        if (!deviceReady_.load(std::memory_order_acquire)) {
            return false;
        }
        outDevice = device_.Get();
        outType = queueType_;
        return outDevice != nullptr;
    }

    ID3D12Fence* CachedCompletionFenceRaw() const noexcept
    {
        return deviceReady_.load(std::memory_order_acquire) ? fence_.Get() : nullptr;
    }

    UINT64 LastSignaledValueSnapshot() const noexcept
    {
        return lastSignaledValueAtomic_.load(std::memory_order_acquire);
    }

    // Lock-free per-queue snapshot across all live ScarlettCommandSubmission instances
    // (Direct, Compute, Copy). Never acquires per-queue mutex_ so crash/DRED/C04
    // consumers cannot deadlock behind a stalled or hung queue.
    static void SnapshotActiveQueueFences(
        ID3D12Device* filterDevice,
        std::vector<ActiveQueueFenceSnapshot>& out) noexcept;

    // Returning false means the snapshot is incomplete (allocation failure or process shutting down); out must not be used as a
    // complete set; callers must treat it as failure.
    static bool TrySnapshotActiveQueueFences(
        ID3D12Device* filterDevice,
        std::vector<ActiveQueueFenceSnapshot>& out) noexcept;

    // Collect active Direct/Compute title queue fences for cross-subsystem
    // synchronization (e.g. sparse backing recycling). PointT carries fence and value.
    // TryCollectActiveTitleQueueFencePoints returning false means the set is incomplete;
    // outFences must not be used as a complete dependency set.
    template <typename PointT>
    static bool TryCollectActiveTitleQueueFencePoints(
        ID3D12Device* filterDevice,
        std::vector<PointT>& outFences) noexcept
    {
        std::vector<ActiveQueueFenceSnapshot> snaps;
        bool complete = TrySnapshotActiveQueueFences(filterDevice, snaps);
        for (auto& snap : snaps) {
            if (snap.queueType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
                snap.queueType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
                continue;
            }
            if (!snap.fence) {
                continue;
            }
            // Executed-but-unmarked batches (Signal failed after Execute)
            // carry no stamp yet: a zero last-signaled value with pending
            // batches is missing dependency proof, not an idle queue.
            if (snap.lastSubmittedFence == 0ull) {
                if (snap.pendingBatches > 0ull) {
                    complete = false;
                }
                continue;
            }
            // Unmarked tail batches sit above the last signaled watermark
            // with no assigned fence value yet; completion at the watermark
            // does not cover them, so the set stays incomplete until a later
            // successful marker stamps them and the fence passes that value.
            if (snap.unmarkedPendingBatches > 0ull) {
                complete = false;
            }
            if (!snap.isDeviceRemoved && snap.completedFence >= snap.lastSubmittedFence) {
                continue;
            }
            try {
                PointT pt{};
                pt.fence = std::move(snap.fence);
                pt.value = snap.lastSubmittedFence;
                outFences.push_back(std::move(pt));
            } catch (...) {
                return false;
            }
        }
        return complete;
    }

    static void SetAlwaysOnSubmitObserver(AlwaysOnSubmitObserverFn fn) noexcept;

    // ExecuteCommandLists is void: a failed marker does not undo execution.
    // Return the reserved retirement point even if Signal did not succeed.
    // A later successful marker covers it; until then callers must not reset
    // the allocator or resubmit this native list on another queue.
    Microsoft::WRL::ComPtr<ID3D12Fence> ReferencePendingListRetirement(
        ID3D12CommandList* list, UINT64& value);

    UINT64 TimestampFrequencyHz() const noexcept;

    HRESULT Drain();

    // Desktop suspension drains the queue, then gates further work through
    // this helper. Route the native parts of PresentX/Signal through
    // WithActiveQueue if they share this lifecycle.
    HRESULT Suspend(UINT flags);

    HRESULT Resume();

    // The callback runs under the queue lock and must not reenter this helper.
    template <typename Operation>
    HRESULT WithActiveQueue(Operation&& operation)
    {
        auto lock = LockQueue();
        WaitForEnqueueTurn(lock);
        const HRESULT hr = ActiveStatus();
        return FAILED(hr) ? hr : std::forward<Operation>(operation)(queue_.Get());
    }

    // Capture the marker issued directly after this signal while holding the
    // queue lock. A later queue-wide watermark may include unrelated waits.
    HRESULT SignalExternalFence(ID3D12Fence* fence, UINT64 value, UINT64* outMarker = nullptr);
    HRESULT WaitExternalFence(ID3D12Fence* fence, UINT64 value);

    // Harvest fence-tracked leases until the requesting pool can allocate, or
    // until pending work or the wait budget is exhausted. Without a predicate,
    // a completed retirement pass is sufficient.
    using DescriptorPoolCanSatisfyFn = bool (*)(void*) noexcept;
    static void DrainAllForDescriptorPoolPressure(
        UINT64 maxWaitMs = 500u, DescriptorPoolCanSatisfyFn canSatisfy = nullptr,
        void* canSatisfyCtx = nullptr, void (*evictCachedLeases)() noexcept = nullptr) noexcept;

private:
    struct Batch {
        UINT64 value = 0;
        UINT listCount = 0;
        HRESULT completionStatus = S_OK;
        Microsoft::WRL::ComPtr<IUnknown> singleObject;
        std::vector<Microsoft::WRL::ComPtr<IUnknown>> objects;
        std::vector<Microsoft::WRL::ComPtr<IUnknown>> transientLeases;
        std::vector<std::shared_ptr<XMemCompatPhysicalLayoutLease>> physicalLayouts;
        std::vector<DeferredCompletionWrite> deferredWrites;
        // Stamped when the batch enters the caller-owned inline fallback,
        // where range cancellation cannot strip it directly. Publication
        // rechecks cancellation ranges recorded after this generation.
        UINT64 inlineCancelGeneration = 0ull;
        bool deferredWritesInlineRetire = false;
        DeferredCompletionPublishFn publishWrite = nullptr;
        DeferredCompletionPublishDwordFn publishDword = nullptr;
        CompletionCallback onGpuComplete;
        DeferredPublicationPoint publication;

        bool HasCompletionWork() const noexcept
        {
            return !deferredWrites.empty() || static_cast<bool>(onGpuComplete) || static_cast<bool>(publication);
        }

        std::size_t KeepAliveCount() const noexcept
        {
            return objects.size() + transientLeases.size() + (singleObject ? 1u : 0u);
        }
    };

    struct AsyncRetireState;
    struct LiveRegistry;

    static constexpr UINT64 kRemovedFenceValue = (std::numeric_limits<UINT64>::max)();
    static constexpr UINT64 kMaxFenceValue = kRemovedFenceValue - 1;
    static constexpr std::size_t kMaxQueuedReleaseChunks = 256u;
    static constexpr std::size_t kMaxCoalescedExternalFences = 8u;
    static constexpr std::size_t kProactiveRetireKeepAliveThreshold = 256u;
    static constexpr std::size_t kProactiveRetireBatchThreshold = 8u;
    static constexpr std::size_t kMaxPooledObjectVectors = 64u;
    static constexpr std::size_t kMaxPooledObjectVectorCapacity = 2048u;

    template <auto Operation, bool kCoalesceMarker>
    HRESULT EnqueueExternalFence(ID3D12Fence* fence, UINT64 value, UINT64* outMarker = nullptr);

    void EraseUnsubmittedLists(UINT count, ID3D12CommandList* const* lists) noexcept;
    static uint64_t QueryTicks() noexcept;
    static bool WriteQwordSeh(UINT64 resolvedAddress, UINT64 value) noexcept;
    static bool DefaultPublishDeferredWrite64(UINT64 resolvedAddress, UINT64 value) noexcept;
    static HRESULT WaitForGpuMarker(ID3D12Fence* fence, UINT64 completionValue,
                                    UINT64* waitTicks = nullptr, DWORD timeout = INFINITE);
    std::unique_lock<std::mutex> LockQueue();
    void WaitForEnqueueTurn(std::unique_lock<std::mutex>& lock);
    static bool IsProcessShuttingDown() noexcept;
    static LiveRegistry& GetLiveRegistry() noexcept;
    static std::atomic<UINT64>& GlobalPendingDeferredWrites() noexcept;
    void RegisterLiveInstance() noexcept;
    void UnregisterLiveInstance(bool retirementUnproven) noexcept;
    void AddPendingDeferredWrites(std::size_t count) noexcept;
    void SubPendingDeferredWrites(std::size_t count) noexcept;
    void AcquirePooledObjectVector(std::vector<Microsoft::WRL::ComPtr<IUnknown>>& out) const noexcept;
    static bool RetireProfileEnabled() noexcept;
    static void RecycleObjectVectors(AsyncRetireState* st, std::vector<Batch>& chunk,
                                     bool profileWorker = false) noexcept;
    static void PublishBatchDeferredWritesLocked(ScarlettCommandSubmission* owner, Batch& batch) noexcept;
    static void CompleteBatch(ScarlettCommandSubmission* owner, AsyncRetireState* st, Batch& batch) noexcept;
    void ExecuteAndReleaseBatches(std::vector<Batch>& batches) noexcept;
    static bool EnsureWorkerStartedLocked(AsyncRetireState* st) noexcept;
    static bool EnsureReleaseWorkerStartedLocked(AsyncRetireState* st) noexcept;
    static void ReleaseWorkerLoop(AsyncRetireState* st) noexcept;
    static void EnqueueOrRecycleReleasedChunk(AsyncRetireState* st,
                                              std::vector<Batch>&& chunk,
                                              bool profileWorker) noexcept;
    void EnqueueRetiredInOrderLocked(std::vector<Batch>&& retired,
                                     std::vector<Batch>& inlineFallback,
                                     SubmissionTimings* timings = nullptr,
                                     std::vector<Microsoft::WRL::ComPtr<IUnknown>>* immediateTransientLeases = nullptr) noexcept;
    UINT64 ComputeDesiredWatchFenceLocked() const noexcept;
    bool SyncFenceWatcherLocked(bool isProactiveRetire) noexcept;
    void WakeFenceWatcher() noexcept;
    void HarvestCompletedFromWorker() noexcept;
    void HarvestCompletedDeferredRelease(std::vector<Batch>& outDeferredBatches,
                                         bool& outHarvestedAny) noexcept;
    static void DrainAsyncStateBounded(const std::shared_ptr<AsyncRetireState>& st,
                                       DWORD maxWaitMs) noexcept;
    static void RetireWorkerLoop(AsyncRetireState* st) noexcept;
    void DrainAsyncRetired() noexcept;
    void DrainAsyncRetiredBounded(DWORD maxWaitMs) noexcept;
    void StopRetireWorker() noexcept;
    HRESULT ActiveStatus() const noexcept;
    HRESULT PrepareBatch(UINT count, ID3D12CommandList* const* lists,
                         std::span<IUnknown* const> keepAlive, Batch& batch,
                         bool listDevicesPrevalidated,
                         bool keepAliveAlreadyDeduplicated,
                         std::span<const DeferredCompletionWrite> deferredWrites = {},
                         DeferredCompletionPublishFn publishWrite = nullptr,
                         std::span<IUnknown* const> transientLeases = {}) const noexcept;
    HRESULT EnsureFence();
    bool EnsureDiagnosticProgressFence() noexcept;
    HRESULT SignalMarker();
    void TraceMarker(UINT64 value, HRESULT hr) const noexcept;
    bool MoveBatchesToRetired(std::deque<Batch>& source,
                              std::deque<Batch>::iterator last,
                              std::vector<Batch>& retired,
                              HRESULT completionStatus = S_OK) noexcept;
    HRESULT CollectLocked(std::vector<Batch>& inlineFallback,
                          bool checkDeviceRemoved = true,
                          SubmissionTimings* timings = nullptr,
                          std::vector<Microsoft::WRL::ComPtr<IUnknown>>* immediateTransientLeases = nullptr,
                          bool includeCompletionWork = true);
    HRESULT DrainLocked(std::unique_lock<std::mutex>& lock, std::vector<Batch>& inlineFallback,
                        DWORD timeout = INFINITE);
    std::deque<Batch>& Pending();

    std::mutex mutex_;
    std::condition_variable enqueueTurnCv_;
    // The prepared batch retains its native order position while it waits for
    // admission. Existing fence waits and retirement can still take mutex_.
    bool enqueueTurnReserved_ = false;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    const bool decayBetweenLists_;
    mutable std::atomic<UINT64> timestampFrequencyHz_{0};
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<IUnknown> deviceIdentity_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    std::shared_ptr<WritableBufferQueueFence> writableBufferFence_;
    Microsoft::WRL::ComPtr<ID3D12Fence> diagnosticProgressFence_;
    std::atomic<ID3D12Fence*> diagnosticProgressPointer_{nullptr};
    UINT64 diagnosticProgressValue_ = 0;
    bool diagnosticProgressUnavailable_ = false;
    std::unique_ptr<std::deque<Batch>> pending_;
    std::unordered_map<IUnknown*, UINT64> inFlightLists_;
    UINT64 lastAttemptedValue_ = 0;
    UINT64 lastSignaledValue_ = 0;
    std::atomic<UINT64> lastSignaledValueAtomic_{0ull};
    std::atomic<UINT64> pendingBatchCountAtomic_{0ull};
    std::atomic<UINT64> unmarkedPendingBatchCountAtomic_{0ull};
    UINT64 lastSyncedDesiredFence_ = 0;
    std::size_t pendingKeepAliveObjects_ = 0;
    std::size_t unmarkedExternalFences_ = 0;
    std::atomic<UINT64> pendingDeferredWriteCount_{0ull};
    D3D12_COMMAND_LIST_TYPE queueType_ = D3D12_COMMAND_LIST_TYPE_DIRECT;
    std::atomic<bool> deviceReady_{false};
    std::atomic<bool> suspended_{false};
    bool suspendInProgress_ = false; // protected by mutex_
    std::shared_ptr<AsyncRetireState> asyncRetire_;
};

} // namespace pc_compat
