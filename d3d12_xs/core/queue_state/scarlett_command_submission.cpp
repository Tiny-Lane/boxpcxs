#include "../../scarlett_command_submission.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../memory/scarlett_writable_buffer_use.h"

#include <windows.h>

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
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat {

namespace {

std::atomic<ScarlettCommandSubmission::AlwaysOnSubmitObserverFn>& AlwaysOnSubmitObserverStorage() noexcept
{
    static std::atomic<ScarlettCommandSubmission::AlwaysOnSubmitObserverFn> s_observer{nullptr};
    return s_observer;
}

template <typename Operation>
struct InlineRetirement {
    Operation retire;
    ~InlineRetirement() noexcept { retire(); }
};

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

} // namespace

// ---------------------------------------------------------------------------
// DeferredPublicationPoint & wait profile singleton
// ---------------------------------------------------------------------------

HRESULT DeferredPublicationPoint::Complete(HRESULT result) const noexcept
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

ScarlettSubmissionWaitProfile& GetScarlettSubmissionWaitProfile() noexcept
{
    static ScarlettSubmissionWaitProfile profile{};
    return profile;
}

// ---------------------------------------------------------------------------
// ScarlettCommandSubmission private nested types
// ---------------------------------------------------------------------------

struct ScarlettCommandSubmission::AsyncRetireState {
    ScarlettCommandSubmission* owner = nullptr;
    std::mutex retireMutex;
    std::mutex completionExecMutex;
    std::condition_variable retireIdleCv;
    std::deque<std::vector<Batch>> retireQueue;
    std::vector<Batch> activeChunk;
    // Cancellation ranges recorded after stripping pending_, activeChunk and
    // retireQueue. Inline-retired batches live in a caller-owned vector, so
    // publication rechecks ranges newer than the batch generation stamp.
    // The vector and deferredCancelAllGeneration are protected by
    // completionExecMutex. The generation counter and outstanding count are
    // atomic because stamping happens under mutex_, and acquiring
    // completionExecMutex there would invert the cancel lock order
    // (completionExecMutex -> mutex_).
    struct CancelledDeferredRange {
        UINT64 startAddr = 0;
        UINT64 endAddr = 0;
        UINT64 generation = 0;
    };
    std::vector<CancelledDeferredRange> cancelledDeferredRanges;
    UINT64 deferredCancelAllGeneration = 0;
    std::atomic<UINT64> deferredCancelGeneration{0};
    std::atomic<std::size_t> inlineDeferredBatches{0};
    std::mutex objectPoolMutex;
    bool objectPoolStopping = false;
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

struct ScarlettCommandSubmission::LiveRegistry {
    std::mutex mutex;
    std::vector<ScarlettCommandSubmission*> instances;
    // Failed destruction keeps the native submission alive. Its device
    // cannot later report a complete consumer snapshot without that queue.
    std::vector<Microsoft::WRL::ComPtr<ID3D12Device>> unprovenDevices;
    bool trackingFailed = false;
};

// ---------------------------------------------------------------------------
// ScarlettCommandSubmission lifecycle & public submission API
// ---------------------------------------------------------------------------

ScarlettCommandSubmission::ScarlettCommandSubmission(ID3D12CommandQueue* queue, bool decayBetweenLists) noexcept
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

ScarlettCommandSubmission::~ScarlettCommandSubmission()
{
    if (asyncRetire_) {
        std::lock_guard<std::mutex> rlock(asyncRetire_->retireMutex);
        asyncRetire_->harvestDisabled = true;
        if (asyncRetire_->wakeEvent) {
            ::SetEvent(asyncRetire_->wakeEvent);
        }
    }
    std::vector<Batch> inlineFallback;
    bool retirementUnproven = false;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (pending_ && !pending_->empty()) {
            HRESULT hr = CollectLocked(inlineFallback);
            if (SUCCEEDED(hr) && !pending_->empty()) {
                hr = pending_->back().value ? S_OK : SignalMarker();
                const UINT64 waitValue = pending_->back().value;
                Microsoft::WRL::ComPtr<ID3D12Fence> waitFence = fence_;
                if (SUCCEEDED(hr) && waitFence && waitValue != 0) {
                    lock.unlock();
                    hr = WaitForGpuMarker(waitFence.Get(), waitValue);
                    lock.lock();
                }
                const HRESULT collectHr = CollectLocked(inlineFallback);
                if (SUCCEEDED(hr)) hr = collectHr;
            }
            if (!pending_->empty()) {
                retirementUnproven = true;
                // A live queue may still use these references after an unsuccessful
                // teardown. Leave them alive until process exit in this error path.
                for (auto& batch : *pending_) {
                    SubPendingDeferredWrites(batch.deferredWrites.size());
                    batch.deferredWrites.clear();
                    batch.onGpuComplete.Reset();
                    batch.publication.Complete(FAILED(hr) ? hr : E_FAIL);
                    batch.publication = {};
                    static_cast<void>(batch.singleObject.Detach());
                    for (auto& object : batch.objects) {
                        static_cast<void>(object.Detach());
                    }
                    for (auto& lease : batch.transientLeases) {
                        static_cast<void>(lease.Detach());
                    }
                }
                pendingKeepAliveObjects_ = 0;
                unmarkedExternalFences_ = 0;
                OutputDebugStringA("ScarlettCommandSubmission: could not retire outstanding GPU work\n");
            }
        }
    }
    ExecuteAndReleaseBatches(inlineFallback);
    StopRetireWorker();
    UnregisterLiveInstance(retirementUnproven);
    if (retirementUnproven) {
        static_cast<void>(queue_.Detach());
        static_cast<void>(fence_.Detach());
        static_cast<void>(diagnosticProgressFence_.Detach());
    }
}

HRESULT ScarlettCommandSubmission::Execute(UINT count, ID3D12CommandList* const* lists,
                                           UINT64* completionValue,
                                           std::span<IUnknown* const> keepAlive,
                                           bool listDevicesPrevalidated,
                                           bool keepAliveAlreadyDeduplicated,
                                           SubmissionTimings* timings,
                                           bool* nativeExecuted,
                                           UINT commonPrologueCount,
                                           std::span<const std::uint8_t> listNeedsDecayAfter,
                                           std::span<const mapped_identity::PhysicalLayoutLease> physicalLayouts,
                                           SubmissionLayoutAdmission admission,
                                           std::span<IUnknown* const> transientLeases)
{
    DeferredCompletionOptions noCompletion{};
    return ExecuteWithCompletion(
        count, lists, std::move(noCompletion), completionValue,
        keepAlive, listDevicesPrevalidated, keepAliveAlreadyDeduplicated, timings,
        nativeExecuted, commonPrologueCount, listNeedsDecayAfter, physicalLayouts, admission,
        transientLeases);
}

HRESULT ScarlettCommandSubmission::ExecuteWithCompletion(UINT count, ID3D12CommandList* const* lists,
                                                         DeferredCompletionOptions&& completion,
                                                         UINT64* completionValue,
                                                         std::span<IUnknown* const> keepAlive,
                                                         bool listDevicesPrevalidated,
                                                         bool keepAliveAlreadyDeduplicated,
                                                         SubmissionTimings* timings,
                                                         bool* nativeExecuted,
                                                         UINT commonPrologueCount,
                                                         std::span<const std::uint8_t> listNeedsDecayAfter,
                                                         std::span<const mapped_identity::PhysicalLayoutLease> physicalLayouts,
                                                         SubmissionLayoutAdmission admission,
                                                         std::span<IUnknown* const> transientLeases)
{
    if (nativeExecuted) *nativeExecuted = false;
    if (completionValue) {
        *completionValue = 0;
    }
    if (!count || !lists || commonPrologueCount >= count ||
        (!listNeedsDecayAfter.empty() && listNeedsDecayAfter.size() != count)) {
        return E_INVALIDARG;
    }
    if (const auto* tiles = admission.initialTiles) {
        if (!tiles->buffer || !tiles->heap || physicalLayouts.empty() ||
            tiles->heapStarts.empty() || tiles->heapStarts.size() > UINT_MAX ||
            tiles->heapStarts.size() != tiles->tileCounts.size() || !tiles->virtualTileCount ||
            std::find(keepAlive.begin(), keepAlive.end(), tiles->buffer) == keepAlive.end() ||
            std::find(keepAlive.begin(), keepAlive.end(), tiles->heap) == keepAlive.end()) return E_INVALIDARG;
    }

    // Any batches that could not be handed off to the background worker are
    // processed and released after mutex_ is unlocked.
    // Transient descriptor leases from fence-completed batches without pending
    // completion work are released immediately outside mutex_ (bypassing heavy
    // resource COM destruction queued on ReleaseWorkerLoop).
    std::vector<Batch> inlineFallback;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> immediateTransientLeases;
    Batch batch;
    std::vector<const XMemCompatPhysicalLayoutLease*> layoutHandles;
    if (!physicalLayouts.empty()) {
        try {
            batch.physicalLayouts.assign(physicalLayouts.begin(), physicalLayouts.end());
            layoutHandles.reserve(batch.physicalLayouts.size());
            for (const auto& layout : batch.physicalLayouts) {
                if (!layout) return E_INVALIDARG;
                layoutHandles.push_back(layout.get());
            }
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
    }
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
                         completion.writes, completion.publishWrite, transientLeases);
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

    InlineRetirement fallbackGuard{[&]() noexcept {
        if (!immediateTransientLeases.empty()) {
            immediateTransientLeases.clear();
        }
        if (!inlineFallback.empty()) {
            const auto start = timings ? QueryTicks() : 0ull;
            ExecuteAndReleaseBatches(inlineFallback);
            if (timings) timings->inlineRetireTicks += QueryTicks() - start;
        }
    }};

    const uint64_t lockStart = timings ? QueryTicks() : 0ull;
    auto lock = LockQueue();
    WaitForEnqueueTurn(lock);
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
    hr = CollectLocked(inlineFallback, /*checkDeviceRemoved=*/false, timings, &immediateTransientLeases);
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
                          completion.writes, completion.publishWrite, transientLeases);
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
    if (!inFlightLists_.empty()) {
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
            WaitForEnqueueTurn(lock);
            hr = ActiveStatus();
            if (FAILED(hr)) {
                return hr;
            }
            hr = CollectLocked(inlineFallback, /*checkDeviceRemoved=*/false, timings, &immediateTransientLeases);
            if (FAILED(hr)) {
                return hr;
            }
            if (lastAttemptedValue_ == kMaxFenceValue) {
                return E_BOUNDS;
            }
            if (inFlightLists_.empty()) {
                break;
            }
        }
    }

    if (admission.capture && !admission.release) return E_INVALIDARG;
    bool admissionHeld = false;
    const auto releaseAdmission = [&]() noexcept {
        if (!admissionHeld) return;
        admission.release(admission.context);
        admissionHeld = false;
    };
    InlineRetirement admissionGuard{releaseAdmission};
    const auto captureAdmission = [&]() noexcept -> HRESULT {
        if (!admission.capture) return S_OK;
        admissionHeld = true;
        const HRESULT captureHr = admission.capture(admission.context, batch.objects, batch.physicalLayouts);
        if (FAILED(captureHr)) return captureHr;
        try {
            layoutHandles.reserve(batch.physicalLayouts.size());
            for (size_t i = layoutHandles.size(); i < batch.physicalLayouts.size(); ++i) {
                const auto& layout = batch.physicalLayouts[i];
                if (!layout) return E_INVALIDARG;
                layoutHandles.push_back(layout.get());
            }
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    };
    bool ownsEnqueueTurn = false;
    const auto releaseEnqueueTurn = [&]() noexcept {
        if (!ownsEnqueueTurn) return;
        ownsEnqueueTurn = false;
        enqueueTurnReserved_ = false;
        enqueueTurnCv_.notify_all();
    };
    InlineRetirement enqueueTurnGuard{releaseEnqueueTurn};
    batch.publishDword = completion.publishDword;
    batch.onGpuComplete = std::move(completion.onGpuComplete);
    batch.publication = std::move(completion.publication);
    const std::size_t addedDeferredWrites = batch.deferredWrites.size();
    const std::size_t recordedObjects = batch.objects.size();
    const std::size_t recordedLayouts = layoutHandles.size();
    constexpr UINT kInlineInFlightCache = 16u;
    std::array<UINT64*, kInlineInFlightCache> inFlightSlots{};
    const bool useInlineSlots = (count <= kInlineInFlightCache);
    UINT64 nextFenceValue = 0ull;
    bool drainedBeforeSubmit = false;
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
    UINT nativeCalls = 0;
    auto enqueueNative = [&]() noexcept -> HRESULT {
        if (admission.validateUnderLayouts) {
            const HRESULT validated = admission.validateUnderLayouts(admission.context);
            if (FAILED(validated)) return validated;
        }
        const auto uses = std::span(Pending().back().objects).subspan(count);
        const HRESULT hr = AdmitWritableBufferUses(uses, admission.extraWritableBufferUses,
            admission.writableBufferOwnership, *fence_.Get(), nextFenceValue, writableBufferFence_, admission.migration,
            admission.writableBufferPredicates);
        if (FAILED(hr)) return hr;
        if (const auto* tiles = admission.initialTiles) {
            // Batch retention and XMem validation are already in effect.
            // A rejected admission cannot change the native tile mappings.
            constexpr D3D12_TILED_RESOURCE_COORDINATE start{};
            const D3D12_TILE_REGION_SIZE region{tiles->virtualTileCount, FALSE, 0u, 0u, 0u};
            queue_->UpdateTileMappings(tiles->buffer, 1u, &start, &region, tiles->heap,
                static_cast<UINT>(tiles->heapStarts.size()), nullptr, tiles->heapStarts.data(),
                tiles->tileCounts.data(), D3D12_TILE_MAPPING_FLAG_NONE);
        }
        sync_diag::Note(sync_diag::NativeSubmit, sync_diag::Ptr(queue_.Get()),
            sync_diag::Ptr(fence_.Get()), nextFenceValue, count,
            sync_diag::Ptr(lists[0]), sync_diag::Ptr(lists[count - 1]), commonPrologueCount);
        if (decayBetweenLists_ && count > 1u) {
            if (!listNeedsDecayAfter.empty()) {
                // Coalesce maximal runs where every list before the tail provably
                // leaves no resources implicitly promoted out of COMMON.
                UINT groupStart = 0;
                while (groupStart < count) {
                    UINT groupEnd = groupStart;
                    while (groupEnd + 1u < count) {
                        const bool needsDecay =
                            (groupEnd >= commonPrologueCount) && (listNeedsDecayAfter[groupEnd] != 0u);
                        if (needsDecay) {
                            break;
                        }
                        ++groupEnd;
                    }
                    const UINT groupLen = (groupEnd - groupStart) + 1u;
                    queue_->ExecuteCommandLists(groupLen, lists + groupStart);
                    progress(groupStart, groupLen);
                    ++nativeCalls;
                    groupStart = groupEnd + 1u;
                }
            } else {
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
            }
        } else {
            queue_->ExecuteCommandLists(count, lists);
            progress(0, count);
            nativeCalls = 1;
        }
        return S_OK;
    };
    auto admitAndEnqueue = [&]() noexcept -> HRESULT {
        const HRESULT captureHr = captureAdmission();
        if (FAILED(captureHr)) return captureHr;
        // Collection sampled the native fence before this attempt.
        drainedBeforeSubmit = timings && lastSignaledValue_ != 0 && (!pending_ || pending_->empty());
        const size_t addedKeepAlive = batch.KeepAliveCount();
        try {
            for (UINT i = 0; i < count; ++i) {
                auto [it, inserted] = inFlightLists_.try_emplace(lists[i], 0);
                (void)inserted;
                if (useInlineSlots) inFlightSlots[i] = &it->second;
            }
            Pending().push_back(std::move(batch));
            unmarkedPendingBatchCountAtomic_.fetch_add(1ull, std::memory_order_relaxed);
            pendingBatchCountAtomic_.store(pending_->size(), std::memory_order_release);
        } catch (const std::bad_alloc&) {
            EraseUnsubmittedLists(count, lists);
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            EraseUnsubmittedLists(count, lists);
            return E_OUTOFMEMORY;
        }
        pendingKeepAliveObjects_ += addedKeepAlive;
        AddPendingDeferredWrites(addedDeferredWrites);
        nextFenceValue = lastAttemptedValue_ + 1ull;
        auto enqueueUnderLayouts = [&]() noexcept {
            return layoutHandles.empty() ? enqueueNative() :
                mapped_identity::WithPhysicalLayoutLeases(layoutHandles, [](void* context) noexcept -> HRESULT {
                    return (*static_cast<decltype(enqueueNative)*>(context))();
                }, &enqueueNative);
        };
        const HRESULT enqueueHr = admission.withBindings
            ? admission.withBindings(admission.context, [](void* context) noexcept {
                return (*static_cast<decltype(enqueueUnderLayouts)*>(context))();
            }, &enqueueUnderLayouts)
            : enqueueUnderLayouts();
        if (FAILED(enqueueHr)) {
            // The admission gate has not issued any native work. Put the
            // prepared batch back in local ownership before releasing mutex_.
            batch = std::move(Pending().back());
            Pending().pop_back();
            unmarkedPendingBatchCountAtomic_.fetch_sub(1ull, std::memory_order_relaxed);
            pendingBatchCountAtomic_.store(pending_ ? pending_->size() : 0ull, std::memory_order_release);
            pendingKeepAliveObjects_ -= addedKeepAlive;
            SubPendingDeferredWrites(addedDeferredWrites);
            EraseUnsubmittedLists(count, lists);
        }
        return enqueueHr;
    };

    ULONGLONG retryDeadline = 0ull;
    for (;;) {
        hr = admitAndEnqueue();
        releaseAdmission();
        if (hr != HRESULT_FROM_WIN32(ERROR_BUSY)) break;
        const ULONGLONG now = GetTickCount64();
        if (!ownsEnqueueTurn) {
            ownsEnqueueTurn = true;
            enqueueTurnReserved_ = true;
            retryDeadline = now + 5000ull;
        } else if (now >= retryDeadline) {
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            break;
        }
        GetScarlettSubmissionWaitProfile().layoutAdmissionRetries.fetch_add(1ull, std::memory_order_release);
        // Keep the prepared GPU prologue, output snapshot, completion and list
        // order. Only the live descriptor snapshot is recaptured on retry.
        lock.unlock();
        batch.objects.resize(recordedObjects);
        batch.physicalLayouts.resize(recordedLayouts);
        layoutHandles.resize(recordedLayouts);
        Sleep(1u);
        lock.lock();
        hr = ActiveStatus();
        if (SUCCEEDED(hr)) hr = CollectLocked(inlineFallback, /*checkDeviceRemoved=*/false, timings, &immediateTransientLeases);
        if (FAILED(hr)) break;
        if (lastAttemptedValue_ == kMaxFenceValue) {
            hr = E_BOUNDS;
            break;
        }
    }
    if (FAILED(hr)) {
        completion.onGpuComplete = std::move(batch.onGpuComplete);
        completion.publication = std::move(batch.publication);
        return hr;
    }
    if (useInlineSlots) {
        for (UINT i = 0; i < count; ++i) {
            *inFlightSlots[i] = nextFenceValue;
        }
    } else {
        for (UINT i = 0; i < count; ++i) {
            inFlightLists_.find(lists[i])->second = nextFenceValue;
        }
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
    const UINT64 observedCompleted = fence_ ? fence_->GetCompletedValue() : 0ull;
    const D3D12_COMMAND_LIST_TYPE observedQueueType = queueType_;
    const void* const observedQueuePtr = queue_.Get();
    releaseEnqueueTurn();
    lock.unlock();
    if (!immediateTransientLeases.empty()) {
        immediateTransientLeases.clear();
    }
    if (const auto observer = AlwaysOnSubmitObserverStorage().load(std::memory_order_acquire)) {
        observer(observedQueuePtr, observedQueueType, submittedValue ? submittedValue : marker,
                 observedCompleted, count, lists);
    }
    if (needWakeWatcher) {
        WakeFenceWatcher();
    }
    if (SUCCEEDED(hr) && hasCompletionWork && completion.waitForCpuVisibility && submittedValue != 0) {
        const uint64_t defStart = timings ? QueryTicks() : 0ull;
        fallbackGuard.retire();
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
    if (TraceEnabled()) {
        static std::atomic<uint64_t> s_execTraceCount{0};
        if (ShouldSampleHotTrace(s_execTraceCount)) {
            Trace("[pc_compat] Scarlett native ExecuteCommandLists queue=%p count=%u first=%p",
                  queue_.Get(), count, lists[0]);
        }
    }
    TraceMarker(marker, hr);
    return hr;
}

HRESULT ScarlettCommandSubmission::AttachDeferredCompletion(UINT64 completionValue,
                                                            DeferredCompletionOptions&& completion,
                                                            SubmissionTimings* timings,
                                                            std::span<const mapped_identity::PhysicalLayoutLease> physicalLayouts)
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
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> immediateTransientLeases;
    InlineRetirement fallbackGuard{[&]() noexcept {
        if (!immediateTransientLeases.empty()) {
            immediateTransientLeases.clear();
        }
        if (!inlineFallback.empty()) {
            const auto start = timings ? QueryTicks() : 0ull;
            ExecuteAndReleaseBatches(inlineFallback);
            if (timings) timings->inlineRetireTicks += QueryTicks() - start;
        }
    }};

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
                    if (completion.publishDword) {
                        dst.publishDword = completion.publishDword;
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
            const HRESULT collectHr = CollectLocked(
                inlineFallback, /*checkDeviceRemoved=*/false, timings, &immediateTransientLeases);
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
            // The timestamp wait can outlive GPU retirement. Keep the
            // admitted layouts alive until the late CPU publication completes.
            try {
                synthetic.physicalLayouts.assign(physicalLayouts.begin(), physicalLayouts.end());
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            } catch (const std::length_error&) {
                return E_OUTOFMEMORY;
            }
            const HRESULT attachHr = attachToBatch(synthetic);
            if (FAILED(attachHr)) {
                return attachHr;
            }
            AddPendingDeferredWrites(synthetic.deferredWrites.size());
            std::vector<Batch> retired;
            try {
                inlineFallback.reserve(inlineFallback.size() + 1u);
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
    // Attachment may already have retired inline. Publish before checking
    // the status of the point. Collect drains the worker path.
    fallbackGuard.retire();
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

HRESULT ScarlettCommandSubmission::Collect()
{
    std::vector<Batch> inlineFallback;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> immediateTransientLeases;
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
        hr = CollectLocked(inlineFallback, /*checkDeviceRemoved=*/true, nullptr, &immediateTransientLeases);
    }
    immediateTransientLeases.clear();
    ExecuteAndReleaseBatches(inlineFallback);
    DrainAsyncRetired();
    return hr;
}

UINT64 ScarlettCommandSubmission::CancelDeferredWritesInRange(UINT64 startAddr, UINT64 endAddr) noexcept
{
    if (startAddr >= endAddr ||
        pendingDeferredWriteCount_.load(std::memory_order_acquire) == 0ull) {
        return 0ull;
    }
    auto overlaps = [startAddr, endAddr](UINT64 addr, UINT64 bytes) noexcept -> bool {
        if (addr > (std::numeric_limits<UINT64>::max)() - bytes) {
            return addr < endAddr;
        }
        return addr < endAddr && (addr + bytes) > startAddr;
    };
    auto stripBatch = [&](Batch& b) noexcept -> UINT64 {
        if (b.deferredWrites.empty()) {
            return 0ull;
        }
        const auto oldSize = b.deferredWrites.size();
        b.deferredWrites.erase(
            std::remove_if(b.deferredWrites.begin(), b.deferredWrites.end(),
                           [&](const DeferredCompletionWrite& w) noexcept {
                               return overlaps(w.address, w.isDword ? sizeof(UINT32) : sizeof(UINT64));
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
        // Record after the visible strips, still under completionExecMutex:
        // batches stamped while mutex_ was held are already counted here, and
        // publication of inline batches waits for this mutex. Recording fails
        // only on allocation failure; then strip every write of batches
        // stamped before this generation instead of publishing any of them.
        if (st->inlineDeferredBatches.load(std::memory_order_acquire) != 0u) {
            const UINT64 generation =
                st->deferredCancelGeneration.fetch_add(1u, std::memory_order_acq_rel) + 1ull;
            try {
                AsyncRetireState::CancelledDeferredRange range;
                range.startAddr = startAddr;
                range.endAddr = endAddr;
                range.generation = generation;
                st->cancelledDeferredRanges.push_back(range);
            } catch (...) {
                st->deferredCancelAllGeneration = generation;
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

UINT64 ScarlettCommandSubmission::CancelAllDeferredWritesInRange(UINT64 startAddr, UINT64 endAddr) noexcept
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

HRESULT ScarlettCommandSubmission::Wait(UINT64 completionValue)
{
    const HRESULT hr = WaitForCompletion(completionValue);
    return FAILED(hr) ? hr : Collect();
}

HRESULT ScarlettCommandSubmission::WaitForCompletion(UINT64 completionValue, UINT64* waitTicks)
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

void ScarlettCommandSubmission::SampleDiagnosticProgress() const noexcept
{
    if (auto* fence = diagnosticProgressPointer_.load(std::memory_order_acquire))
        sync_diag::Note(sync_diag::NativeProgressSample, sync_diag::Ptr(fence),
            fence->GetCompletedValue());
}

Microsoft::WRL::ComPtr<ID3D12Fence> ScarlettCommandSubmission::ReferenceCompletionFence()
{
    const auto lock = LockQueue();
    return fence_;
}

Microsoft::WRL::ComPtr<ID3D12Fence> ScarlettCommandSubmission::ReferencePendingListRetirement(
    ID3D12CommandList* list, UINT64& value)
{
    const auto lock = LockQueue();
    const auto it = inFlightLists_.find(list);
    value = it == inFlightLists_.end() ? 0ull : it->second;
    if (!value) return {};
    return fence_;
}

UINT64 ScarlettCommandSubmission::TimestampFrequencyHz() const noexcept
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

HRESULT ScarlettCommandSubmission::Drain()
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

HRESULT ScarlettCommandSubmission::Suspend(UINT flags)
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

HRESULT ScarlettCommandSubmission::Resume()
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

template <auto Operation, bool kCoalesceMarker>
HRESULT ScarlettCommandSubmission::EnqueueExternalFence(ID3D12Fence* fence, UINT64 value, UINT64* outMarker)
{
    if (outMarker) *outMarker = 0ull;
    if (!fence) {
        return E_POINTER;
    }
    std::vector<Batch> inlineFallback;
    InlineRetirement fallbackGuard{[&]() noexcept { ExecuteAndReleaseBatches(inlineFallback); }};
    auto lock = LockQueue();
    WaitForEnqueueTurn(lock);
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
        unmarkedPendingBatchCountAtomic_.fetch_add(1ull, std::memory_order_relaxed);
        pendingBatchCountAtomic_.store(pending_->size(), std::memory_order_release);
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
        unmarkedPendingBatchCountAtomic_.fetch_sub(1ull, std::memory_order_relaxed);
        pendingBatchCountAtomic_.store(pending_ ? pending_->size() : 0ull, std::memory_order_release);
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
    if (outMarker && SUCCEEDED(hr)) *outMarker = marker;
    lock.unlock();
    if (needWakeWatcher) {
        WakeFenceWatcher();
    }
    TraceMarker(marker, hr);
    return hr;
}

HRESULT ScarlettCommandSubmission::SignalExternalFence(ID3D12Fence* fence, UINT64 value, UINT64* outMarker)
{
    return EnqueueExternalFence<&ID3D12CommandQueue::Signal, /*kCoalesceMarker=*/false>(fence, value, outMarker);
}

HRESULT ScarlettCommandSubmission::WaitExternalFence(ID3D12Fence* fence, UINT64 value)
{
    return EnqueueExternalFence<&ID3D12CommandQueue::Wait, /*kCoalesceMarker=*/true>(fence, value);
}

void ScarlettCommandSubmission::DrainAllForDescriptorPoolPressure(
    UINT64 maxWaitMs, DescriptorPoolCanSatisfyFn canSatisfy, void* canSatisfyCtx,
    void (*evictCachedLeases)() noexcept) noexcept
{
    if (IsProcessShuttingDown()) return;
    if (evictCachedLeases) evictCachedLeases();
    const auto satisfied = [&]() noexcept {
        return canSatisfy && canSatisfy(canSatisfyCtx);
    };
    if (satisfied()) return;

    LiveRegistry& reg = GetLiveRegistry();
    const UINT64 start = ::GetTickCount64();
    const auto remainingMs = [&]() noexcept -> DWORD {
        const UINT64 elapsed = ::GetTickCount64() - start;
        return elapsed < maxWaitMs
            ? static_cast<DWORD>((std::min)(maxWaitMs - elapsed, UINT64{0xFFFFFFFEull})) : 0u;
    };
    struct QueueSnapshot {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 target = 0ull;
        std::shared_ptr<AsyncRetireState> asyncState;
    };
    const auto workerBusy = [](const std::shared_ptr<AsyncRetireState>& st) noexcept {
        if (!st) return false;
        {
            std::lock_guard lock(st->retireMutex);
            if (!st->retireStopping && (!st->retireQueue.empty() || st->retireInFlight)) {
                return true;
            }
        }
        std::lock_guard lock(st->releaseMutex);
        return !st->releaseStopping && (!st->releaseQueue.empty() || st->releaseInFlight);
    };

    std::vector<QueueSnapshot> snapshots;
    std::vector<Batch> deferredBatches;
    do {
        // Release references outside reg.mutex. Completion work stays on its queue.
        // A keepAlive destructor can unregister another submission.
        snapshots.clear();
        bool harvested = false;
        {
            std::lock_guard regLock(reg.mutex);
            try {
                snapshots.reserve(reg.instances.size());
            } catch (...) {
                return;
            }
            for (ScarlettCommandSubmission* instance : reg.instances) {
                if (!instance) continue;
                bool harvestedQueue = false;
                instance->HarvestCompletedDeferredRelease(deferredBatches, harvestedQueue);
                harvested |= harvestedQueue;
                auto& snap = snapshots.emplace_back();
                snap.asyncState = instance->asyncRetire_;
                std::lock_guard qlock(instance->mutex_);
                if (!instance->pending_ || instance->pending_->empty()) continue;
                const auto& front = instance->pending_->front();
                // If the worker could not be started, do not spin on a completed
                // fence. A regular queue drain can retry completion outside reg.mutex.
                if (front.HasCompletionWork() &&
                    (!snap.asyncState || !snap.asyncState->retireWorkerStarted.load(std::memory_order_acquire))) {
                    continue;
                }
                const UINT64 next = front.value;
                if (next != 0ull) {
                    snap.target = next;
                    snap.fence = instance->fence_;
                }
            }
        }
        deferredBatches.clear();
        if (satisfied()) return;

        bool workersPending = false;
        bool anyRetirement = harvested;
        bool hasPendingFence = false;
        for (const auto& snap : snapshots) {
            if (workerBusy(snap.asyncState)) {
                anyRetirement = true;
                // Allow every queue's releases and fences to make progress
                // even when one worker is busy with an unrelated callback.
                DrainAsyncStateBounded(snap.asyncState, (std::min)(remainingMs(), DWORD{2u}));
                if (satisfied()) return;
                workersPending |= workerBusy(snap.asyncState);
            }
            hasPendingFence |= snap.fence != nullptr;
        }
        if ((!canSatisfy && anyRetirement && !workersPending) ||
            (!hasPendingFence && !workersPending)) {
            return;
        }

        // Wait on every queue's earliest pending fence via D3D12 event signaling
        // instead of Sleep(1), avoiding 15.625ms Windows clock-tick stalls while
        // never serializing behind a single blocked queue.
        if (!workersPending) {
            struct PressureWaitEvent {
                HANDLE handle = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
                ~PressureWaitEvent() { if (handle) ::CloseHandle(handle); }
            };
            static thread_local PressureWaitEvent tlPressureEvent;
            bool registrationAttempted = false;
            if (tlPressureEvent.handle) {
                ::ResetEvent(tlPressureEvent.handle);
            }
            while (remainingMs() != 0u && !IsProcessShuttingDown()) {
                if (satisfied()) return;
                bool fenceAdvanced = false;
                for (const auto& snap : snapshots) {
                    if (!snap.fence) continue;
                    const UINT64 completed = snap.fence->GetCompletedValue();
                    if (completed == kRemovedFenceValue || completed >= snap.target) {
                        fenceAdvanced = true;
                        break;
                    }
                }
                if (fenceAdvanced) break;
                if (tlPressureEvent.handle) {
                    if (!registrationAttempted) {
                        for (const auto& snap : snapshots) {
                            if (!snap.fence) continue;
                            if (FAILED(snap.fence->SetEventOnCompletion(snap.target, tlPressureEvent.handle))) {
                                break;
                            }
                        }
                        // A failed registration falls back to the bounded
                        // wait below, which rechecks every queue fence.
                        registrationAttempted = true;
                    }
                    const DWORD waitSlice = (std::min)(remainingMs(), DWORD{10u});
                    if (waitSlice == 0u) break;
                    const DWORD waitRes = ::WaitForSingleObject(tlPressureEvent.handle, waitSlice);
                    if (waitRes == WAIT_OBJECT_0) {
                        ::ResetEvent(tlPressureEvent.handle);
                    }
                } else {
                    ::Sleep(1u);
                }
            }
        }
    } while (remainingMs() != 0u && !IsProcessShuttingDown());
}

// ---------------------------------------------------------------------------
// ScarlettCommandSubmission private helpers
// ---------------------------------------------------------------------------

void ScarlettCommandSubmission::EraseUnsubmittedLists(UINT count, ID3D12CommandList* const* lists) noexcept
{
    for (UINT i = 0; i < count; ++i) {
        const auto found = inFlightLists_.find(lists[i]);
        if (found != inFlightLists_.end() && found->second == 0) {
            inFlightLists_.erase(found);
        }
    }
}

uint64_t ScarlettCommandSubmission::QueryTicks() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart > 0 ? static_cast<uint64_t>(now.QuadPart) : 0ull;
}

bool ScarlettCommandSubmission::WriteQwordSeh(UINT64 resolvedAddress, UINT64 value) noexcept
{
    __try {
        *reinterpret_cast<volatile UINT64*>(static_cast<UINT_PTR>(resolvedAddress)) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ScarlettCommandSubmission::DefaultPublishDeferredWrite64(UINT64 resolvedAddress, UINT64 value) noexcept
{
    if (!mapped_identity::VerifyDirectWritableQword(resolvedAddress)) {
        return false;
    }
    return WriteQwordSeh(resolvedAddress, value);
}

HRESULT ScarlettCommandSubmission::WaitForGpuMarker(ID3D12Fence* fence, UINT64 completionValue,
                                                    UINT64* waitTicks, DWORD timeout)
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

std::unique_lock<std::mutex> ScarlettCommandSubmission::LockQueue()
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

void ScarlettCommandSubmission::WaitForEnqueueTurn(std::unique_lock<std::mutex>& lock)
{
    enqueueTurnCv_.wait(lock, [this]() noexcept { return !enqueueTurnReserved_; });
}

bool ScarlettCommandSubmission::IsProcessShuttingDown() noexcept
{
    return pool_core::IsProcessShuttingDown();
}

ScarlettCommandSubmission::LiveRegistry& ScarlettCommandSubmission::GetLiveRegistry() noexcept
{
    static LiveRegistry* const s_registry = new LiveRegistry();
    return *s_registry;
}

void ScarlettCommandSubmission::SetAlwaysOnSubmitObserver(AlwaysOnSubmitObserverFn fn) noexcept
{
    AlwaysOnSubmitObserverStorage().store(fn, std::memory_order_release);
}

bool ScarlettCommandSubmission::TrySnapshotActiveQueueFences(
    ID3D12Device* filterDevice,
    std::vector<ActiveQueueFenceSnapshot>& out) noexcept
{
    if (IsProcessShuttingDown()) {
        return false;
    }
    auto& reg = GetLiveRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    const bool complete = !reg.trackingFailed &&
        std::none_of(reg.unprovenDevices.begin(), reg.unprovenDevices.end(),
            [filterDevice](const auto& device) { return !filterDevice || device.Get() == filterDevice; });
    try {
        out.reserve(out.size() + reg.instances.size());
    } catch (...) {
        return false;
    }
    for (ScarlettCommandSubmission* inst : reg.instances) {
        if (!inst) {
            continue;
        }
        if (!inst->deviceReady_.load(std::memory_order_acquire)) {
            continue;
        }
        ID3D12Device* const dev = inst->device_.Get();
        if (filterDevice && dev != filterDevice) {
            continue;
        }
        ID3D12Fence* const rawFence = inst->fence_.Get();
        if (!rawFence) {
            continue;
        }
        ActiveQueueFenceSnapshot snap{};
        snap.queue = inst->queue_.Get();
        snap.fence = rawFence;
        snap.device = dev;
        snap.queueType = inst->queueType_;
        snap.pendingBatches = inst->pendingBatchCountAtomic_.load(std::memory_order_acquire);
        snap.unmarkedPendingBatches = inst->unmarkedPendingBatchCountAtomic_.load(std::memory_order_acquire);
        snap.lastSubmittedFence = inst->lastSignaledValueAtomic_.load(std::memory_order_acquire);
        snap.completedFence = rawFence->GetCompletedValue();
        snap.isDeviceRemoved = (snap.completedFence == kRemovedFenceValue);
        try {
            out.push_back(std::move(snap));
        } catch (...) {
            return false;
        }
    }
    return complete;
}

void ScarlettCommandSubmission::SnapshotActiveQueueFences(
    ID3D12Device* filterDevice,
    std::vector<ActiveQueueFenceSnapshot>& out) noexcept
{
    static_cast<void>(TrySnapshotActiveQueueFences(filterDevice, out));
}

std::atomic<UINT64>& ScarlettCommandSubmission::GlobalPendingDeferredWrites() noexcept
{
    static std::atomic<UINT64> s_total{0ull};
    return s_total;
}

void ScarlettCommandSubmission::RegisterLiveInstance() noexcept
{
    if (IsProcessShuttingDown()) {
        return;
    }
    auto& reg = GetLiveRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    try {
        reg.instances.push_back(this);
    } catch (...) {
        reg.trackingFailed = true;
    }
}

void ScarlettCommandSubmission::UnregisterLiveInstance(bool retirementUnproven) noexcept
{
    if (IsProcessShuttingDown()) {
        return;
    }
    auto& reg = GetLiveRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    if (retirementUnproven &&
        (queueType_ == D3D12_COMMAND_LIST_TYPE_DIRECT || queueType_ == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
        if (!device_) {
            reg.trackingFailed = true;
        } else if (std::none_of(reg.unprovenDevices.begin(), reg.unprovenDevices.end(),
                       [this](const auto& device) { return device.Get() == device_.Get(); })) {
            try {
                reg.unprovenDevices.push_back(device_);
            } catch (...) {
                reg.trackingFailed = true;
            }
        }
    }
    auto& v = reg.instances;
    v.erase(std::remove(v.begin(), v.end(), this), v.end());
}

void ScarlettCommandSubmission::AddPendingDeferredWrites(std::size_t count) noexcept
{
    if (count == 0u) {
        return;
    }
    const UINT64 delta = static_cast<UINT64>(count);
    pendingDeferredWriteCount_.fetch_add(delta, std::memory_order_release);
    GlobalPendingDeferredWrites().fetch_add(delta, std::memory_order_release);
}

void ScarlettCommandSubmission::SubPendingDeferredWrites(std::size_t count) noexcept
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

void ScarlettCommandSubmission::AcquirePooledObjectVector(std::vector<Microsoft::WRL::ComPtr<IUnknown>>& out) const noexcept
{
    AsyncRetireState* const st = asyncRetire_.get();
    if (!st || IsProcessShuttingDown()) {
        return;
    }
    std::lock_guard<std::mutex> lock(st->objectPoolMutex);
    if (!st->objectVecPool.empty()) {
        out = std::move(st->objectVecPool.back());
        st->objectVecPool.pop_back();
        out.clear();
    }
}

bool ScarlettCommandSubmission::RetireProfileEnabled() noexcept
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

void ScarlettCommandSubmission::RecycleObjectVectors(AsyncRetireState* st, std::vector<Batch>& chunk,
                                                     bool profileWorker) noexcept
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
    // At most kMaxPooledObjectVectors can enter the pool. Avoid a fresh heap
    // allocation for the temporary list of reusable vectors on every chunk.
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
        if (!batch.transientLeases.empty()) {
            batch.transientLeases.clear();
        }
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
        std::lock_guard<std::mutex> lock(st->objectPoolMutex);
        if (!st->objectPoolStopping) {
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

void ScarlettCommandSubmission::PublishBatchDeferredWritesLocked(ScarlettCommandSubmission* owner, Batch& batch) noexcept
{
    if (batch.deferredWrites.empty()) {
        return;
    }
    const std::size_t writeCount = batch.deferredWrites.size();
    // CompleteBatch holds completionExecMutex on this path, so the recorded
    // ranges are stable. Inline batches were stamped at retire time; strip
    // only writes covered by ranges recorded after that stamp. Stripped and
    // published writes share the single SubPendingDeferredWrites below.
    if (batch.deferredWritesInlineRetire && owner) {
        if (AsyncRetireState* st = owner->asyncRetire_.get()) {
            const auto overlaps = [](UINT64 addr, UINT64 bytes, UINT64 start, UINT64 end) noexcept -> bool {
                if (addr > (std::numeric_limits<UINT64>::max)() - bytes) {
                    return addr < end;
                }
                return addr < end && (addr + bytes) > start;
            };
            const bool cancelAll = st->deferredCancelAllGeneration > batch.inlineCancelGeneration;
            const std::size_t before = batch.deferredWrites.size();
            batch.deferredWrites.erase(
                std::remove_if(batch.deferredWrites.begin(), batch.deferredWrites.end(),
                               [&](const DeferredCompletionWrite& w) noexcept {
                                   if (cancelAll) {
                                       return true;
                                   }
                                   const UINT64 bytes = w.isDword ? sizeof(UINT32) : sizeof(UINT64);
                                   for (const auto& range : st->cancelledDeferredRanges) {
                                       if (range.generation > batch.inlineCancelGeneration &&
                                           overlaps(w.address, bytes, range.startAddr, range.endAddr)) {
                                           return true;
                                       }
                                   }
                                   return false;
                               }),
                batch.deferredWrites.end());
            const std::size_t cancelledHere = before - batch.deferredWrites.size();
            if (cancelledHere != 0u) {
                GetScarlettSubmissionWaitProfile().asyncWritesCancelled.fetch_add(
                    static_cast<UINT64>(cancelledHere), std::memory_order_relaxed);
            }
        }
    }
    if (FAILED(batch.completionStatus)) {
        batch.deferredWrites.clear();
        if (owner) {
            owner->SubPendingDeferredWrites(writeCount);
        }
        return;
    }
    const DeferredCompletionPublishFn publishFn =
        batch.publishWrite ? batch.publishWrite : &DefaultPublishDeferredWrite64;
    bool anyFailed = false;
    for (const auto& item : batch.deferredWrites) {
        const bool published = item.isDword
            ? batch.publishDword && batch.publishDword(item.address, static_cast<UINT32>(item.value))
            : publishFn(item.address, item.value);
        if (!published) {
            anyFailed = true;
        }
    }
    MemoryBarrier();
    batch.deferredWrites.clear();
    if (owner) {
        owner->SubPendingDeferredWrites(writeCount);
    }
    if (anyFailed) {
        batch.completionStatus = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    }
}

// Both inline fallback and the retire worker use the same publication order.
void ScarlettCommandSubmission::CompleteBatch(ScarlettCommandSubmission* owner, AsyncRetireState* st, Batch& batch) noexcept
{
    const bool mayHaveDeferredWrites =
        !owner || owner->pendingDeferredWriteCount_.load(std::memory_order_acquire) != 0ull;
    if (!mayHaveDeferredWrites && !batch.onGpuComplete && !batch.publication) {
        return;
    }
    if (batch.publication && sync_diag::ActiveRing()) {
        std::size_t writeCount = 0u;
        if (st && mayHaveDeferredWrites) {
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
    if (mayHaveDeferredWrites) {
        if (st) {
            std::lock_guard<std::mutex> execLock(st->completionExecMutex);
            PublishBatchDeferredWritesLocked(owner, batch);
        } else {
            PublishBatchDeferredWritesLocked(owner, batch);
        }
    }
    batch.completionStatus = batch.publication.Complete(batch.completionStatus);
    if (batch.publication) sync_diag::Note(sync_diag::PublicationEnd,
        sync_diag::Ptr(batch.publication.fence.Get()), batch.publication.value,
        static_cast<UINT32>(batch.completionStatus), batch.value);
    if (!batch.transientLeases.empty()) {
        const UINT64 retiredCount = static_cast<UINT64>(batch.transientLeases.size());
        batch.transientLeases.clear();
        GetScarlettSubmissionWaitProfile().transientLeasesRetiredImmediate.fetch_add(
            retiredCount, std::memory_order_relaxed);
    }
}

void ScarlettCommandSubmission::ExecuteAndReleaseBatches(std::vector<Batch>& batches) noexcept
{
    if (batches.empty()) {
        return;
    }
    AsyncRetireState* const st = asyncRetire_.get();
    for (auto& batch : batches) {
        CompleteBatch(this, st, batch);
        if (st && batch.deferredWritesInlineRetire) {
            batch.deferredWritesInlineRetire = false;
            if (st->inlineDeferredBatches.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                std::lock_guard<std::mutex> execLock(st->completionExecMutex);
                // Another inline batch may have acquired a cancellation since the last decrement.
                if (st->inlineDeferredBatches.load(std::memory_order_acquire) == 0u) {
                    st->cancelledDeferredRanges.clear();
                    st->deferredCancelAllGeneration = 0ull;
                }
            }
        }
    }
    RecycleObjectVectors(st, batches);
}

bool ScarlettCommandSubmission::EnsureWorkerStartedLocked(AsyncRetireState* st) noexcept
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

bool ScarlettCommandSubmission::EnsureReleaseWorkerStartedLocked(AsyncRetireState* st) noexcept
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

void ScarlettCommandSubmission::ReleaseWorkerLoop(AsyncRetireState* st) noexcept
{
    // Keep normal priority so DynamicTableLease retirement keeps up with
    // concurrent PSO compilation and command recording under heavy 3D load.
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    std::deque<std::vector<Batch>> localChunks;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(st->releaseMutex);
            if (st->releaseQueue.empty()) {
                if (st->releaseInFlight) {
                    st->releaseInFlight = false;
                    st->releaseIdleCv.notify_all();
                }
                st->releaseWorkCv.wait(lock, [st]() noexcept {
                    return !st->releaseQueue.empty() || st->releaseStopping;
                });
                if (st->releaseQueue.empty()) {
                    return;
                }
            }
            localChunks.swap(st->releaseQueue);
            st->releaseInFlight = true;
        }
        const bool profileWorker = RetireProfileEnabled();
        for (auto& chunk : localChunks) {
            RecycleObjectVectors(st, chunk, profileWorker);
        }
        localChunks.clear();
    }
}

void ScarlettCommandSubmission::EnqueueOrRecycleReleasedChunk(AsyncRetireState* st,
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
    bool shouldNotify = false;
    {
        std::lock_guard<std::mutex> lock(st->releaseMutex);
        if (!st->releaseStopping &&
            st->releaseQueue.size() < kMaxQueuedReleaseChunks &&
            EnsureReleaseWorkerStartedLocked(st)) {
            try {
                shouldNotify = st->releaseQueue.empty() && !st->releaseInFlight;
                st->releaseQueue.push_back(std::move(chunk));
                pushed = true;
            } catch (...) {
            }
        }
    }
    if (pushed) {
        if (shouldNotify) {
            st->releaseWorkCv.notify_one();
        }
    } else {
        RecycleObjectVectors(st, chunk, profileWorker);
    }
}

// Called while holding mutex_ so retired chunks enter retireQueue strictly in
// submission FIFO order. Only acquires retireMutex briefly (never releases COM
// refs or executes completion callbacks while holding either lock).
void ScarlettCommandSubmission::EnqueueRetiredInOrderLocked(
    std::vector<Batch>&& retired,
    std::vector<Batch>& inlineFallback,
    SubmissionTimings* timings,
    std::vector<Microsoft::WRL::ComPtr<IUnknown>>* immediateTransientLeases) noexcept
{
    if (retired.empty()) {
        return;
    }
    const uint64_t handoffStart = timings ? QueryTicks() : 0ull;
    AsyncRetireState* st = asyncRetire_.get();
    bool pushedToWorker = false;
    bool hasCompletion = false;
    bool hasComObjects = false;
    UINT64 retiredObjects = 0ull;
    UINT64 extractedTransientLeases = 0ull;
    const bool profileWorker = RetireProfileEnabled();
    for (auto& b : retired) {
        if (profileWorker) {
            retiredObjects += b.KeepAliveCount();
        }
        const bool batchHasCompletion = b.HasCompletionWork();
        if (batchHasCompletion) {
            hasCompletion = true;
        } else if (immediateTransientLeases && !b.transientLeases.empty()) {
            // Immediately extract fence-completed transient descriptor leases so
            // they are released outside mutex_ without waiting behind heavy COM
            // resource destruction queued on ReleaseWorkerLoop.
            try {
                immediateTransientLeases->reserve(
                    immediateTransientLeases->size() + b.transientLeases.size());
                for (auto& lease : b.transientLeases) {
                    immediateTransientLeases->push_back(std::move(lease));
                }
                extractedTransientLeases += static_cast<UINT64>(b.transientLeases.size());
                b.transientLeases.clear();
            } catch (...) {
            }
        }
        if (b.singleObject || !b.objects.empty() || !b.transientLeases.empty()) {
            hasComObjects = true;
        }
    }
    if (extractedTransientLeases != 0ull) {
        GetScarlettSubmissionWaitProfile().transientLeasesRetiredImmediate.fetch_add(
            extractedTransientLeases, std::memory_order_relaxed);
    }
    if (st && !IsProcessShuttingDown()) {
        if (!hasCompletion) {
            if (!hasComObjects) {
                // Pure marker chunk with no callbacks, writes, or COM refs.
                if (profileWorker) {
                    GetScarlettSubmissionWaitProfile().workerRetiredBatches.fetch_add(
                        retired.size(), std::memory_order_relaxed);
                }
                retired.clear();
                pushedToWorker = true;
            } else {
                // Bypass RetireWorkerLoop when there is no completion work and
                // hand COM keepAlive destruction straight to ReleaseWorkerLoop.
                bool shouldNotify = false;
                const UINT64 batchCount = static_cast<UINT64>(retired.size());
                {
                    std::lock_guard<std::mutex> lock(st->releaseMutex);
                    if (!st->releaseStopping &&
                        st->releaseQueue.size() < kMaxQueuedReleaseChunks &&
                        EnsureReleaseWorkerStartedLocked(st)) {
                        try {
                            shouldNotify = st->releaseQueue.empty() && !st->releaseInFlight;
                            st->releaseQueue.push_back(std::move(retired));
                            pushedToWorker = true;
                            if (profileWorker) {
                                auto& profile = GetScarlettSubmissionWaitProfile();
                                profile.workerRetiredBatches.fetch_add(batchCount, std::memory_order_relaxed);
                                profile.workerRetiredObjects.fetch_add(retiredObjects, std::memory_order_relaxed);
                                const UINT64 depth = static_cast<UINT64>(st->releaseQueue.size());
                                UINT64 oldPeak = profile.workerRetirePeakChunks.load(std::memory_order_relaxed);
                                while (depth > oldPeak && !profile.workerRetirePeakChunks.compare_exchange_weak(
                                    oldPeak, depth, std::memory_order_relaxed)) {}
                            }
                        } catch (...) {
                        }
                    }
                }
                if (pushedToWorker && shouldNotify) {
                    st->releaseWorkCv.notify_one();
                }
            }
        } else {
            std::lock_guard<std::mutex> lock(st->retireMutex);
            if (!st->retireStopping && EnsureWorkerStartedLocked(st)) {
                try {
                    const bool wasEmpty = st->retireQueue.empty();
                    st->retireQueue.push_back(std::move(retired));
                    pushedToWorker = true;
                    if (profileWorker) {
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
    }
    if (!pushedToWorker) {
        if (RetireProfileEnabled()) {
            GetScarlettSubmissionWaitProfile().inlineRetiredBatches.fetch_add(retired.size(), std::memory_order_relaxed);
        }
        for (auto& b : retired) {
            if (st && !b.deferredWrites.empty()) {
                b.inlineCancelGeneration =
                    st->deferredCancelGeneration.load(std::memory_order_acquire);
                b.deferredWritesInlineRetire = true;
                st->inlineDeferredBatches.fetch_add(1u, std::memory_order_relaxed);
            }
            try {
                inlineFallback.push_back(std::move(b));
            } catch (...) {
                // Reserve-ahead before extraction (CollectLocked and
                // AttachDeferredCompletion) makes allocation here impossible.
                // Complete in place rather than destroying a batch that still
                // owns a publication point or completion callback.
                CompleteBatch(this, st, b);
                if (st && b.deferredWritesInlineRetire) {
                    b.deferredWritesInlineRetire = false;
                    st->inlineDeferredBatches.fetch_sub(1u, std::memory_order_relaxed);
                }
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

UINT64 ScarlettCommandSubmission::ComputeDesiredWatchFenceLocked() const noexcept
{
    if (!pending_ || pending_->empty()) {
        return 0ull;
    }
    if (pending_->size() == 1u) {
        const auto& batch = (*pending_)[0];
        if (batch.value == 0ull) {
            return 0ull;
        }
        if (batch.HasCompletionWork() || !batch.physicalLayouts.empty() ||
            !batch.transientLeases.empty() ||
            pendingKeepAliveObjects_ >= kProactiveRetireKeepAliveThreshold ||
            1u >= kProactiveRetireBatchThreshold) {
            return batch.value;
        }
        return 0ull;
    }
    for (const auto& batch : *pending_) {
        if (batch.value != 0 &&
            (batch.HasCompletionWork() || !batch.physicalLayouts.empty() || !batch.transientLeases.empty())) {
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
bool ScarlettCommandSubmission::SyncFenceWatcherLocked(bool isProactiveRetire) noexcept
{
    AsyncRetireState* const st = asyncRetire_.get();
    if (!st || !fence_ || IsProcessShuttingDown()) {
        return false;
    }
    const UINT64 desired = ComputeDesiredWatchFenceLocked();
    if (desired == 0ull && lastSyncedDesiredFence_ == 0ull) {
        return false;
    }
    std::lock_guard<std::mutex> rlock(st->retireMutex);
    if (st->retireStopping || st->harvestDisabled) {
        return false;
    }
    const UINT64 prevDesired = st->desiredFenceValue;
    st->desiredFenceValue = desired;
    lastSyncedDesiredFence_ = desired;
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

void ScarlettCommandSubmission::WakeFenceWatcher() noexcept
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

void ScarlettCommandSubmission::HarvestCompletedFromWorker() noexcept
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
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> immediateTransientLeases;
    {
        std::lock_guard<std::mutex> qlock(mutex_);
        static_cast<void>(CollectLocked(
            inlineFallback, /*checkDeviceRemoved=*/false, nullptr, &immediateTransientLeases));
        static_cast<void>(SyncFenceWatcherLocked(/*isProactiveRetire=*/false));
    }
    immediateTransientLeases.clear();
    if (!inlineFallback.empty()) {
        ExecuteAndReleaseBatches(inlineFallback);
    }
}

void ScarlettCommandSubmission::HarvestCompletedDeferredRelease(
    std::vector<Batch>& outDeferredBatches, bool& outHarvestedAny) noexcept
{
    outHarvestedAny = false;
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
    const std::size_t deferredBefore = outDeferredBatches.size();
    bool needWakeWatcher = false;
    {
        std::lock_guard qlock(mutex_);
        const std::size_t pendingBefore = pending_ ? pending_->size() : 0u;
        try {
            // Reserve before collecting so handing off an inline fallback
            // cannot drop its keepAlive references under reg.mutex.
            outDeferredBatches.reserve(deferredBefore + pendingBefore);
        } catch (...) {
            return;
        }
        // Completion can publish CPU readbacks into remappable backing and must run
        // before any tail write. The global registry lock cannot span those callbacks.
        // Keep the first such batch and its successors in FIFO order for the worker.
        static_cast<void>(CollectLocked(outDeferredBatches, /*checkDeviceRemoved=*/false,
            nullptr, nullptr, /*includeCompletionWork=*/false));
        needWakeWatcher = SyncFenceWatcherLocked(/*isProactiveRetire=*/false);
        const std::size_t pendingAfter = pending_ ? pending_->size() : 0u;
        outHarvestedAny = pendingAfter < pendingBefore;
    }
    if (needWakeWatcher) {
        WakeFenceWatcher();
    }
}

void ScarlettCommandSubmission::DrainAsyncStateBounded(
    const std::shared_ptr<AsyncRetireState>& st, DWORD maxWaitMs) noexcept
{
    if (!st || IsProcessShuttingDown()) {
        return;
    }
    const bool bounded = (maxWaitMs != INFINITE);
    const UINT64 deadline = bounded ? (::GetTickCount64() + static_cast<UINT64>(maxWaitMs)) : 0ull;
    if (st->retireWorkerStarted.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lock(st->retireMutex);
        while ((!st->retireQueue.empty() || st->retireInFlight) && !st->retireStopping) {
            if (!st->retireWorker.joinable() ||
                ::WaitForSingleObject(static_cast<HANDLE>(st->retireWorker.native_handle()), 0) != WAIT_TIMEOUT) {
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
        while ((!st->releaseQueue.empty() || st->releaseInFlight) && !st->releaseStopping) {
            if (!st->releaseWorker.joinable() ||
                ::WaitForSingleObject(static_cast<HANDLE>(st->releaseWorker.native_handle()), 0) != WAIT_TIMEOUT) {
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

void ScarlettCommandSubmission::RetireWorkerLoop(AsyncRetireState* st) noexcept
{
    // Keep normal priority: RetireWorkerLoop is on the critical latency path for
    // title fence signals and deferred completion writes; COM destruction runs
    // asynchronously on ReleaseWorkerLoop at normal priority.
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
            bool retryArm = false;
            if (SUCCEEDED(fenceToArm->SetEventOnCompletion(targetToArm, st->fenceEvent))) {
                std::lock_guard<std::mutex> rlock(st->retireMutex);
                if (!st->retireStopping && !st->harvestDisabled) {
                    if (st->desiredFenceValue == targetToArm) {
                        st->armedFenceValue = targetToArm;
                        hasArmedFence = true;
                    } else if (st->desiredFenceValue != 0ull) {
                        retryArm = true;
                    }
                }
            } else if (st->owner) {
                st->owner->HarvestCompletedFromWorker();
                continue;
            }
            if (retryArm) {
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

void ScarlettCommandSubmission::DrainAsyncRetired() noexcept
{
    DrainAsyncRetiredBounded(INFINITE);
}

void ScarlettCommandSubmission::DrainAsyncRetiredBounded(DWORD maxWaitMs) noexcept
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

void ScarlettCommandSubmission::StopRetireWorker() noexcept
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
            {
                std::lock_guard<std::mutex> lock(st->objectPoolMutex);
                st->objectPoolStopping = true;
                st->objectVecPool.clear();
            }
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
        st->owner = nullptr;
    }
    st->retireIdleCv.notify_all();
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
    st->releaseIdleCv.notify_all();
    for (auto& chunk : releaseLeftover) {
        RecycleObjectVectors(st, chunk);
    }
    {
        std::lock_guard<std::mutex> lock(st->objectPoolMutex);
        st->objectPoolStopping = true;
        st->objectVecPool.clear();
    }
    closeEvents();
}

HRESULT ScarlettCommandSubmission::ActiveStatus() const noexcept
{
    if (!queue_) {
        return E_POINTER;
    }
    if (suspended_.load(std::memory_order_relaxed)) {
        return DXGI_ERROR_INVALID_CALL;
    }
    return S_OK;
}

HRESULT ScarlettCommandSubmission::PrepareBatch(UINT count, ID3D12CommandList* const* lists,
                                                std::span<IUnknown* const> keepAlive, Batch& batch,
                                                bool listDevicesPrevalidated,
                                                bool keepAliveAlreadyDeduplicated,
                                                std::span<const DeferredCompletionWrite> deferredWrites,
                                                DeferredCompletionPublishFn publishWrite,
                                                std::span<IUnknown* const> transientLeases) const noexcept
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
        if (!transientLeases.empty()) {
            batch.transientLeases.clear();
            batch.transientLeases.reserve(transientLeases.size());
            for (auto* lease : transientLeases) {
                if (!lease) {
                    return E_POINTER;
                }
                batch.transientLeases.emplace_back(lease);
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

HRESULT ScarlettCommandSubmission::EnsureFence()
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

bool ScarlettCommandSubmission::EnsureDiagnosticProgressFence() noexcept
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

HRESULT ScarlettCommandSubmission::SignalMarker()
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
    lastSignaledValueAtomic_.store(value, std::memory_order_release);
    if (writableBufferFence_) {
        writableBufferFence_->lastSignalEnqueued.store(value, std::memory_order_release);
    }
    auto& pending = Pending();
    for (auto batch = pending.rbegin(); batch != pending.rend() && !batch->value; ++batch) {
        batch->value = value;
        unmarkedPendingBatchCountAtomic_.fetch_sub(1ull, std::memory_order_relaxed);
    }
    unmarkedExternalFences_ = 0u;
    return S_OK;
}

void ScarlettCommandSubmission::TraceMarker(UINT64 value, HRESULT hr) const noexcept
{
    static std::atomic<uint64_t> count{0};
    if (ShouldSampleHotTrace(count, FAILED(hr))) {
        Trace("[pc_compat] Scarlett native retirement fence queue=%p fence=%p value=%llu hr=0x%08lX",
              queue_.Get(), fence_.Get(), static_cast<unsigned long long>(value), static_cast<DWORD>(hr));
    }
}

bool ScarlettCommandSubmission::MoveBatchesToRetired(std::deque<Batch>& source,
                                                     std::deque<Batch>::iterator last,
                                                     std::vector<Batch>& retired,
                                                     HRESULT completionStatus) noexcept
{
    if (last == source.begin()) {
        return true;
    }
    const auto count = static_cast<std::size_t>(std::distance(source.begin(), last));
    try {
        retired.reserve(retired.size() + count);
    } catch (...) {
        // Leave the batches queued so another harvest can retire their callbacks,
        // sync and keepAlive objects without destroying them under the locks.
        return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
        auto& front = source.front();
        if (!front.value) unmarkedPendingBatchCountAtomic_.fetch_sub(1ull, std::memory_order_relaxed);
        const std::size_t ka = front.KeepAliveCount();
        pendingKeepAliveObjects_ = (pendingKeepAliveObjects_ >= ka) ? (pendingKeepAliveObjects_ - ka) : 0u;
        front.completionStatus = completionStatus;
        retired.push_back(std::move(front));
        source.pop_front();
    }
    pendingBatchCountAtomic_.store(source.size(), std::memory_order_release);
    return true;
}

HRESULT ScarlettCommandSubmission::CollectLocked(
    std::vector<Batch>& inlineFallback,
    bool checkDeviceRemoved,
    SubmissionTimings* timings,
    std::vector<Microsoft::WRL::ComPtr<IUnknown>>* immediateTransientLeases,
    bool includeCompletionWork)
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
                // Reserve the inline destination before extraction so the
                // fallback push cannot allocate. On failure the batches stay
                // queued and the removal reason remains the visible result.
                try {
                    inlineFallback.reserve(inlineFallback.size() + pending_->size());
                } catch (...) {
                    return deviceStatus;
                }
                std::vector<Batch> retired;
                MoveBatchesToRetired(*pending_, pending_->end(), retired, deviceStatus);
                EnqueueRetiredInOrderLocked(
                    std::move(retired), inlineFallback, timings, immediateTransientLeases);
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
            const auto firstCompletion = includeCompletionWork ? pending_->end()
                : std::find_if(pending_->begin(), pending_->end(),
                    [](const Batch& batch) { return batch.HasCompletionWork(); });
            try {
                inlineFallback.reserve(inlineFallback.size() +
                    static_cast<std::size_t>(std::distance(pending_->begin(), firstCompletion)));
            } catch (...) {
                return DXGI_ERROR_DEVICE_REMOVED;
            }
            std::vector<Batch> retired;
            MoveBatchesToRetired(*pending_, firstCompletion, retired, DXGI_ERROR_DEVICE_REMOVED);
            EnqueueRetiredInOrderLocked(
                std::move(retired), inlineFallback, timings, immediateTransientLeases);
        }
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (!pending_) {
        return S_OK;
    }
    const auto firstPending = std::find_if(pending_->begin(), pending_->end(),
        [completed, includeCompletionWork](const Batch& batch) {
            return !batch.value || batch.value > completed ||
                   (!includeCompletionWork && batch.HasCompletionWork());
        });
    try {
        inlineFallback.reserve(inlineFallback.size() +
            static_cast<std::size_t>(std::distance(pending_->begin(), firstPending)));
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    std::vector<Batch> retired;
    if (!MoveBatchesToRetired(*pending_, firstPending, retired, S_OK)) {
        return E_OUTOFMEMORY;
    }
    for (const auto& batch : retired) {
        for (UINT i = 0; i < batch.listCount; ++i) {
            const auto found = inFlightLists_.find(batch.objects[i].Get());
            if (found != inFlightLists_.end() && found->second <= completed) {
                inFlightLists_.erase(found);
            }
        }
    }
    EnqueueRetiredInOrderLocked(std::move(retired), inlineFallback, timings, immediateTransientLeases);
    return S_OK;
}

HRESULT ScarlettCommandSubmission::DrainLocked(std::unique_lock<std::mutex>& lock, std::vector<Batch>& inlineFallback,
                                               DWORD timeout)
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

std::deque<ScarlettCommandSubmission::Batch>& ScarlettCommandSubmission::Pending()
{
    if (!pending_) {
        pending_ = std::make_unique<std::deque<Batch>>();
    }
    return *pending_;
}

} // namespace pc_compat
