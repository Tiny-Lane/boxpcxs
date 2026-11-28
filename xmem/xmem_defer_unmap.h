#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <vector>

namespace pc_compat::xmem {

struct SectionBlock;
struct XMemState;

// Default bounded backpressure threshold for background deferred unmaps (192 MiB).
// When pending deferred unmap bytes would exceed this cap, callers fall back to
// synchronous UnmapViewOfFile2 so VA / commit never balloons.
inline constexpr SIZE_T kDefaultDeferUnmapMaxPendingBytes = 192u * 1024u * 1024u;
inline constexpr SIZE_T kMinDeferUnmapMaxPendingBytes = 16u * 1024u * 1024u;
inline constexpr SIZE_T kMaxDeferUnmapMaxPendingBytes = 1024u * 1024u * 1024u;

struct DeferredUnmapReapEntry {
    uintptr_t ownerRegionBase = 0;
    uintptr_t viewAddr = 0;
    bool coalesceFreed = true;
};

struct DeferredUnmapStats {
    uint64_t enqueuedCount = 0;
    uint64_t enqueuedBytes = 0;
    uint64_t workerCompletedCount = 0;
    uint64_t workerCompletedBytes = 0;
    uint64_t stolenCount = 0;
    uint64_t syncBackpressureCount = 0;
    uint64_t drainWaitCount = 0;
    uint64_t peakPendingBytes = 0;
    uint64_t errorCount = 0;
};

// Background FIFO unmap queue (mapdefer pattern).
//
// Lock ordering invariant:
// - lock_ is a leaf lock strictly below XMemState::mappingLock.
// - The background worker thread NEVER acquires mappingLock, physicalLock,
//   heapShards, or writeWatchLock, and executes UnmapViewOfFile2 / SectionBlock
//   destruction completely outside lock_.
// - Every pending item covers a pairwise-disjoint VA interval [viewAddr, viewAddr + viewSize)
//   and remains registered in pendingByVa_ (with inFlight = true) until its OS unmap
//   completes, whether executed by the worker or stolen by a draining caller.
class DeferredUnmapQueue {
public:
    DeferredUnmapQueue() noexcept;
    ~DeferredUnmapQueue();

    DeferredUnmapQueue(const DeferredUnmapQueue&) = delete;
    DeferredUnmapQueue& operator=(const DeferredUnmapQueue&) = delete;

    bool HasPendingCount() const noexcept {
        return pendingCount_.load(std::memory_order_acquire) != 0ull;
    }

    bool HasPendingOrReap() const noexcept {
        return pendingCount_.load(std::memory_order_acquire) != 0ull ||
               completedReapCount_.load(std::memory_order_acquire) != 0ull;
    }

    uint64_t PendingBytes() const noexcept {
        return pendingBytes_.load(std::memory_order_acquire);
    }

    bool IsOutsidePendingBoundsLockFree(uintptr_t start, uintptr_t end) const noexcept;
    bool HasOverlappingPending(uintptr_t start, uintptr_t end) const noexcept;

    bool TryEnqueue(
        uintptr_t viewAddr,
        SIZE_T viewSize,
        uintptr_t ownerRegionBase,
        ULONG_PTR pfnStart,
        ULONG_PTR pfnEnd,
        bool placeholderBacked,
        bool coalesceFreed,
        const std::shared_ptr<SectionBlock>& section) noexcept;

    // Drain all pending deferred unmaps overlapping [start, end).
    // Safe to call with or without mappingLock held.
    void DrainRange(uintptr_t start, uintptr_t end) noexcept;

    // Drain all pending deferred unmaps backed by any of the given sections
    // (filtered by [minPfn, maxPfn] unless drainWholeSection is true).
    // Must be called without physicalLock held.
    void DrainMatchingSections(
        const SectionBlock* const* sections,
        size_t sectionCount,
        ULONG_PTR minPfn,
        ULONG_PTR maxPfn,
        bool drainWholeSection) noexcept;

    // Drain all pending deferred unmaps without shutting down the worker.
    void DrainAll() noexcept;

    // Atomically swap out completed reap entries for updating PlaceholderRegion::segments.
    void TakeCompletedReap(std::vector<DeferredUnmapReapEntry>& out) noexcept;

    // Stop the background worker safely (immune to DllMain loader-lock deadlock)
    // and synchronously drain any remaining pending unmaps.
    void Shutdown() noexcept;

    DeferredUnmapStats SnapshotStats() const noexcept;

private:
    struct PendingEntry {
        uintptr_t viewAddr = 0;
        SIZE_T viewSize = 0;
        uintptr_t ownerRegionBase = 0;
        ULONG_PTR pfnStart = 0;
        ULONG_PTR pfnEnd = 0;
        const SectionBlock* sectionRaw = nullptr;
        std::shared_ptr<SectionBlock> section;
        bool placeholderBacked = true;
        bool coalesceFreed = true;
        bool inFlight = false;
    };

    struct WorkItem {
        uintptr_t viewAddr = 0;
        SIZE_T viewSize = 0;
        uintptr_t ownerRegionBase = 0;
        std::shared_ptr<SectionBlock> section;
        bool placeholderBacked = true;
        bool coalesceFreed = true;
    };

    static VOID CALLBACK WorkCallbackStatic(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WORK work);
    void WorkLoop() noexcept;
    bool PopNextQueuedLocked(WorkItem& outItem) noexcept;
    void ExecuteOsUnmap(WorkItem& item) noexcept;
    void CompleteInFlightBatch(const WorkItem* items, size_t count, bool fromWorker) noexcept;
    void UpdatePendingBoundsLocked() noexcept;

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    CONDITION_VARIABLE workCv_ = CONDITION_VARIABLE_INIT;
    CONDITION_VARIABLE drainCv_ = CONDITION_VARIABLE_INIT;

    PTP_WORK tpWork_ = nullptr;
    bool shuttingDown_ = false;
    bool workerScheduledOrRunning_ = false;
    bool workerSleeping_ = false;
    uint32_t drainWaiters_ = 0u;

    std::map<uintptr_t, PendingEntry> pendingByVa_;
    std::deque<uintptr_t> fifoOrder_;
    std::vector<DeferredUnmapReapEntry> completedReap_;

    std::atomic<uint64_t> pendingCount_{0ull};
    std::atomic<uint64_t> pendingBytes_{0ull};
    std::atomic<uint64_t> completedReapCount_{0ull};

    // Lock-free seqlock envelope covering pendingByVa_.
    std::atomic<uint64_t> pendingBoundsSeq_{0ull};
    std::atomic<uint32_t> pendingBoundsNonEmpty_{0u};
    std::atomic<uintptr_t> pendingBoundsMin_{(std::numeric_limits<uintptr_t>::max)()};
    std::atomic<uintptr_t> pendingBoundsMax_{0u};

    std::atomic<uint64_t> enqueuedCount_{0ull};
    std::atomic<uint64_t> enqueuedBytes_{0ull};
    std::atomic<uint64_t> workerCompletedCount_{0ull};
    std::atomic<uint64_t> workerCompletedBytes_{0ull};
    std::atomic<uint64_t> stolenCount_{0ull};
    std::atomic<uint64_t> syncBackpressureCount_{0ull};
    std::atomic<uint64_t> drainWaitCount_{0ull};
    std::atomic<uint64_t> peakPendingBytes_{0ull};
    std::atomic<uint64_t> errorCount_{0ull};
};

// Helpers requiring XMemState::mappingLock exclusive:
void ReapCompletedDeferredUnmapsLocked(XMemState& state) noexcept;
void DrainDeferredUnmapsRangeLocked(XMemState& state, uintptr_t start, uintptr_t end) noexcept;
void DrainAllDeferredUnmapsLocked(XMemState& state) noexcept;
void FinalizeEmptyDeferredRegionsLocked(XMemState& state) noexcept;

} // namespace pc_compat::xmem
