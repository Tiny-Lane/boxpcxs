#include "xmem_internal.h"

#include <emmintrin.h>

#include <algorithm>
#include <utility>

namespace pc_compat::xmem {

namespace {

constexpr DWORD kDeferUnmapWorkerIdleTimeoutMs = 50u;
constexpr size_t kSmallStolenCap = 16u;

bool ContainsSectionPtr(
    const SectionBlock* const* sections,
    size_t sectionCount,
    const SectionBlock* target) noexcept {
    if (!target || !sections) {
        return false;
    }
    for (size_t i = 0u; i < sectionCount; ++i) {
        if (sections[i] == target) {
            return true;
        }
    }
    return false;
}

} // namespace

DeferredUnmapQueue::DeferredUnmapQueue() noexcept = default;

DeferredUnmapQueue::~DeferredUnmapQueue() {
    Shutdown();
}

void DeferredUnmapQueue::UpdatePendingBoundsLocked() noexcept {
    uintptr_t minVa = (std::numeric_limits<uintptr_t>::max)();
    uintptr_t maxEnd = 0u;
    const bool nonEmpty = !pendingByVa_.empty();
    if (nonEmpty) {
        minVa = pendingByVa_.begin()->first;
        const auto& last = *pendingByVa_.rbegin();
        maxEnd = last.first + last.second.viewSize;
    }
    const uint64_t seq = pendingBoundsSeq_.load(std::memory_order_relaxed);
    pendingBoundsSeq_.store(seq + 1ull, std::memory_order_release);
    pendingBoundsNonEmpty_.store(nonEmpty ? 1u : 0u, std::memory_order_relaxed);
    pendingBoundsMin_.store(minVa, std::memory_order_relaxed);
    pendingBoundsMax_.store(maxEnd, std::memory_order_relaxed);
    pendingBoundsSeq_.store(seq + 2ull, std::memory_order_release);
}

bool DeferredUnmapQueue::IsOutsidePendingBoundsLockFree(uintptr_t start, uintptr_t end) const noexcept {
    if (start >= end) {
        return true;
    }
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        const uint64_t seq1 = pendingBoundsSeq_.load(std::memory_order_acquire);
        if ((seq1 & 1ull) != 0ull) {
            _mm_pause();
            continue;
        }
        const uint32_t nonEmpty = pendingBoundsNonEmpty_.load(std::memory_order_relaxed);
        const uintptr_t minB = pendingBoundsMin_.load(std::memory_order_relaxed);
        const uintptr_t maxE = pendingBoundsMax_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (pendingBoundsSeq_.load(std::memory_order_acquire) != seq1) {
            continue;
        }
        if (nonEmpty == 0u) {
            return true;
        }
        return end <= minB || start >= maxE;
    }
    return false;
}

bool DeferredUnmapQueue::HasOverlappingPending(uintptr_t start, uintptr_t end) const noexcept {
    if (start >= end || !HasPendingCount() || IsOutsidePendingBoundsLockFree(start, end)) {
        return false;
    }
    AcquireSRWLockShared(&lock_);
    bool overlap = false;
    auto it = pendingByVa_.upper_bound(start);
    if (it != pendingByVa_.begin()) {
        --it;
    }
    while (it != pendingByVa_.end() && it->first < end) {
        if (it->first + it->second.viewSize > start) {
            overlap = true;
            break;
        }
        ++it;
    }
    ReleaseSRWLockShared(&lock_);
    return overlap;
}

bool DeferredUnmapQueue::TryEnqueue(
    uintptr_t viewAddr,
    SIZE_T viewSize,
    uintptr_t ownerRegionBase,
    ULONG_PTR pfnStart,
    ULONG_PTR pfnEnd,
    bool placeholderBacked,
    bool coalesceFreed,
    const std::shared_ptr<SectionBlock>& section) noexcept {
    if (viewAddr == 0u || viewSize == 0u ||
        viewAddr > (std::numeric_limits<uintptr_t>::max)() - viewSize) {
        return false;
    }

    const SIZE_T maxPendingBytes = XMemDeferUnmapMaxBytes();
    if (viewSize > maxPendingBytes) {
        syncBackpressureCount_.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    bool needWake = false;
    AcquireSRWLockExclusive(&lock_);
    if (shuttingDown_) {
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }
    const uint64_t curBytes = pendingBytes_.load(std::memory_order_relaxed);
    if (curBytes > static_cast<uint64_t>(maxPendingBytes) - static_cast<uint64_t>(viewSize)) {
        ReleaseSRWLockExclusive(&lock_);
        syncBackpressureCount_.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    if (!tpWork_) {
        tpWork_ = CreateThreadpoolWork(&DeferredUnmapQueue::WorkCallbackStatic, this, nullptr);
        if (!tpWork_) {
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }
    }

    // Pairwise-disjoint VA invariant: never overwrite an existing pending entry.
    auto overlapIt = pendingByVa_.upper_bound(viewAddr);
    if (overlapIt != pendingByVa_.begin()) {
        auto prev = std::prev(overlapIt);
        if (prev->first + prev->second.viewSize > viewAddr) {
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }
    }
    if (overlapIt != pendingByVa_.end() && overlapIt->first < viewAddr + viewSize) {
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    try {
        PendingEntry entry{};
        entry.viewAddr = viewAddr;
        entry.viewSize = viewSize;
        entry.ownerRegionBase = ownerRegionBase;
        entry.pfnStart = pfnStart;
        entry.pfnEnd = pfnEnd;
        entry.sectionRaw = section.get();
        entry.section = section;
        entry.placeholderBacked = placeholderBacked;
        entry.coalesceFreed = coalesceFreed;
        entry.inFlight = false;

        auto [it, inserted] = pendingByVa_.emplace(viewAddr, std::move(entry));
        if (!inserted) {
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }
        try {
            fifoOrder_.push_back(viewAddr);
        } catch (...) {
            pendingByVa_.erase(it);
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }
    } catch (...) {
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    const uint64_t nextBytes = curBytes + static_cast<uint64_t>(viewSize);
    pendingBytes_.store(nextBytes, std::memory_order_release);
    pendingCount_.fetch_add(1ull, std::memory_order_release);
    const uint64_t enqIdx = enqueuedCount_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    UpdatePendingBoundsLocked();

    if (!workerScheduledOrRunning_) {
        workerScheduledOrRunning_ = true;
        SubmitThreadpoolWork(tpWork_);
    } else if (workerSleeping_) {
        needWake = true;
    }
    ReleaseSRWLockExclusive(&lock_);

    if (needWake) {
        WakeConditionVariable(&workCv_);
    }

    if (IsXMemTraceEnabled() && (enqIdx <= 8ull || (enqIdx & (enqIdx - 1ull)) == 0ull)) {
        pc_compat::Trace(
            "[pc_compat][xmem] DEFER_UNMAP enqueue #%llu va=0x%llX bytes=0x%zX pendingBytes=%llu MiB stolen=%llu backpressure=%llu",
            static_cast<unsigned long long>(enqIdx),
            static_cast<unsigned long long>(viewAddr),
            viewSize,
            static_cast<unsigned long long>(nextBytes / (1024ull * 1024ull)),
            static_cast<unsigned long long>(stolenCount_.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(syncBackpressureCount_.load(std::memory_order_relaxed)));
    }
    return true;
}

VOID CALLBACK DeferredUnmapQueue::WorkCallbackStatic(
    PTP_CALLBACK_INSTANCE instance,
    PVOID context,
    PTP_WORK work) {
    (void)instance;
    (void)work;
    if (context) {
        static_cast<DeferredUnmapQueue*>(context)->WorkLoop();
    }
}

bool DeferredUnmapQueue::PopNextQueuedLocked(WorkItem& outItem) noexcept {
    while (!fifoOrder_.empty()) {
        const uintptr_t addr = fifoOrder_.front();
        fifoOrder_.pop_front();
        auto it = pendingByVa_.find(addr);
        if (it == pendingByVa_.end() || it->second.inFlight) {
            continue;
        }
        auto& entry = it->second;
        entry.inFlight = true;
        outItem.viewAddr = entry.viewAddr;
        outItem.viewSize = entry.viewSize;
        outItem.ownerRegionBase = entry.ownerRegionBase;
        outItem.section = std::move(entry.section);
        outItem.placeholderBacked = entry.placeholderBacked;
        outItem.coalesceFreed = entry.coalesceFreed;
        return true;
    }
    return false;
}

void DeferredUnmapQueue::WorkLoop() noexcept {
    for (;;) {
        WorkItem item{};
        bool haveItem = false;

        AcquireSRWLockExclusive(&lock_);
        for (;;) {
            if (shuttingDown_) {
                workerScheduledOrRunning_ = false;
                workerSleeping_ = false;
                ReleaseSRWLockExclusive(&lock_);
                return;
            }
            if (PopNextQueuedLocked(item)) {
                haveItem = true;
                break;
            }
            workerSleeping_ = true;
            const BOOL woken = SleepConditionVariableSRW(
                &workCv_, &lock_, kDeferUnmapWorkerIdleTimeoutMs, 0u);
            workerSleeping_ = false;
            if (shuttingDown_) {
                workerScheduledOrRunning_ = false;
                ReleaseSRWLockExclusive(&lock_);
                return;
            }
            if (PopNextQueuedLocked(item)) {
                haveItem = true;
                break;
            }
            if (!woken && GetLastError() == ERROR_TIMEOUT) {
                workerScheduledOrRunning_ = false;
                ReleaseSRWLockExclusive(&lock_);
                return;
            }
        }
        ReleaseSRWLockExclusive(&lock_);

        if (haveItem) {
            ExecuteOsUnmap(item);
            CompleteInFlightBatch(&item, 1u, /*fromWorker=*/true);
        }
    }
}

void DeferredUnmapQueue::ExecuteOsUnmap(WorkItem& item) noexcept {
    const auto& api = Api();
    BOOL ok = FALSE;
    if (item.placeholderBacked && api.unmapViewOfFile2) {
        ok = api.unmapViewOfFile2(
            GetCurrentProcess(),
            reinterpret_cast<void*>(item.viewAddr),
            MEM_PRESERVE_PLACEHOLDER);
    } else {
        ok = UnmapViewOfFile(reinterpret_cast<void*>(item.viewAddr));
    }
    if (!ok) {
        const DWORD err = GetLastError();
        const uint64_t errIdx = errorCount_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        if (IsXMemTraceEnabled() && (errIdx <= 16ull || (errIdx & (errIdx - 1ull)) == 0ull)) {
            pc_compat::Trace(
                "[pc_compat][xmem] DEFER_UNMAP os-unmap failed #%llu va=0x%llX bytes=0x%zX ph=%d Win32=%lu",
                static_cast<unsigned long long>(errIdx),
                static_cast<unsigned long long>(item.viewAddr),
                item.viewSize,
                item.placeholderBacked ? 1 : 0,
                err);
        }
    }
    // Always drop SectionBlock outside lock_ so CloseHandle never executes under deferLock.
    item.section.reset();
}

void DeferredUnmapQueue::CompleteInFlightBatch(
    const WorkItem* items,
    size_t count,
    bool fromWorker) noexcept {
    if (!items || count == 0u) {
        return;
    }
    bool wakeDrainWaiters = false;
    uint64_t completedBytes = 0ull;
    uint64_t removedCount = 0ull;

    AcquireSRWLockExclusive(&lock_);
    for (size_t i = 0u; i < count; ++i) {
        const WorkItem& item = items[i];
        const auto it = pendingByVa_.find(item.viewAddr);
        if (it != pendingByVa_.end()) {
            completedBytes += static_cast<uint64_t>(it->second.viewSize);
            ++removedCount;
            pendingByVa_.erase(it);
        }
        if (item.ownerRegionBase != 0u) {
            try {
                completedReap_.push_back(DeferredUnmapReapEntry{
                    item.ownerRegionBase,
                    item.viewAddr,
                    item.coalesceFreed,
                });
            } catch (...) {
                // Best-effort reap record; DrainAll/Shutdown will still reconcile.
            }
        }
    }
    if (pendingByVa_.empty()) {
        fifoOrder_.clear();
    }
    if (removedCount > 0ull) {
        const uint64_t curCnt = pendingCount_.load(std::memory_order_relaxed);
        pendingCount_.store((curCnt >= removedCount) ? (curCnt - removedCount) : 0ull, std::memory_order_release);
        const uint64_t curBytes = pendingBytes_.load(std::memory_order_relaxed);
        pendingBytes_.store((curBytes >= completedBytes) ? (curBytes - completedBytes) : 0ull, std::memory_order_release);
        UpdatePendingBoundsLocked();
    }
    completedReapCount_.store(static_cast<uint64_t>(completedReap_.size()), std::memory_order_release);
    if (drainWaiters_ > 0u) {
        wakeDrainWaiters = true;
    }
    ReleaseSRWLockExclusive(&lock_);

    for (size_t i = 0u; i < count; ++i) {
        if (items[i].ownerRegionBase != 0u) {
            NotePlaceholderPoolMappingMutated(items[i].ownerRegionBase, -1);
        }
    }

    if (!fromWorker) {
        stolenCount_.fetch_add(removedCount, std::memory_order_relaxed);
    }
    if (wakeDrainWaiters) {
        WakeAllConditionVariable(&drainCv_);
    }
}

void DeferredUnmapQueue::DrainRange(uintptr_t start, uintptr_t end) noexcept {
    if (start >= end || !HasPendingCount() || IsOutsidePendingBoundsLockFree(start, end)) {
        return;
    }
    const DWORD savedErr = GetLastError();
    WorkItem smallStolen[kSmallStolenCap]{};
    std::vector<WorkItem> heapStolen;

    for (;;) {
        size_t smallCount = 0u;
        heapStolen.clear();
        bool hasMoreToDrain = false;
        bool hasInFlightOverlap = false;

        AcquireSRWLockExclusive(&lock_);
        auto it = pendingByVa_.upper_bound(start);
        if (it != pendingByVa_.begin()) {
            --it;
        }
        while (it != pendingByVa_.end() && it->first < end) {
            auto& entry = it->second;
            if (it->first + entry.viewSize > start) {
                if (entry.inFlight) {
                    hasInFlightOverlap = true;
                } else if (heapStolen.empty() && smallCount < kSmallStolenCap) {
                    entry.inFlight = true;
                    smallStolen[smallCount++] = WorkItem{
                        entry.viewAddr,
                        entry.viewSize,
                        entry.ownerRegionBase,
                        std::move(entry.section),
                        entry.placeholderBacked,
                        entry.coalesceFreed,
                    };
                } else {
                    try {
                        if (heapStolen.empty()) {
                            heapStolen.reserve(kSmallStolenCap * 2u);
                            for (size_t s = 0u; s < smallCount; ++s) {
                                heapStolen.push_back(std::move(smallStolen[s]));
                            }
                            smallCount = 0u;
                        }
                        heapStolen.reserve(heapStolen.size() + 1u);
                        heapStolen.push_back(WorkItem{
                            entry.viewAddr,
                            entry.viewSize,
                            entry.ownerRegionBase,
                            std::move(entry.section),
                            entry.placeholderBacked,
                            entry.coalesceFreed,
                        });
                        entry.inFlight = true;
                    } catch (...) {
                        // OOM while growing overflow vector: drain what we have and loop.
                        hasMoreToDrain = true;
                        break;
                    }
                }
            }
            ++it;
        }

        const size_t stolenCount = heapStolen.empty() ? smallCount : heapStolen.size();
        if (stolenCount == 0u && !hasInFlightOverlap) {
            ReleaseSRWLockExclusive(&lock_);
            break;
        }
        if (stolenCount == 0u && hasInFlightOverlap) {
            ++drainWaiters_;
            SleepConditionVariableSRW(&drainCv_, &lock_, INFINITE, 0u);
            --drainWaiters_;
            ReleaseSRWLockExclusive(&lock_);
            continue;
        }
        ReleaseSRWLockExclusive(&lock_);

        WorkItem* stolenPtr = heapStolen.empty() ? smallStolen : heapStolen.data();
        for (size_t i = 0u; i < stolenCount; ++i) {
            ExecuteOsUnmap(stolenPtr[i]);
        }
        CompleteInFlightBatch(stolenPtr, stolenCount, /*fromWorker=*/false);
        if (!hasInFlightOverlap && !hasMoreToDrain) {
            break;
        }
    }
    SetLastError(savedErr);
}

void DeferredUnmapQueue::DrainMatchingSections(
    const SectionBlock* const* sections,
    size_t sectionCount,
    ULONG_PTR minPfn,
    ULONG_PTR maxPfn,
    bool drainWholeSection) noexcept {
    if (!sections || sectionCount == 0u || !HasPendingCount()) {
        return;
    }
    const DWORD savedErr = GetLastError();
    WorkItem smallStolen[kSmallStolenCap]{};
    std::vector<WorkItem> heapStolen;

    for (;;) {
        size_t smallCount = 0u;
        heapStolen.clear();
        bool hasMoreToDrain = false;
        bool hasInFlightMatch = false;

        AcquireSRWLockExclusive(&lock_);
        for (auto& [addr, entry] : pendingByVa_) {
            (void)addr;
            if (!ContainsSectionPtr(sections, sectionCount, entry.sectionRaw)) {
                continue;
            }
            if (!drainWholeSection &&
                (entry.pfnEnd <= minPfn || entry.pfnStart > maxPfn)) {
                continue;
            }
            if (entry.inFlight) {
                hasInFlightMatch = true;
            } else if (heapStolen.empty() && smallCount < kSmallStolenCap) {
                entry.inFlight = true;
                smallStolen[smallCount++] = WorkItem{
                    entry.viewAddr,
                    entry.viewSize,
                    entry.ownerRegionBase,
                    std::move(entry.section),
                    entry.placeholderBacked,
                    entry.coalesceFreed,
                };
            } else {
                try {
                    if (heapStolen.empty()) {
                        heapStolen.reserve(kSmallStolenCap * 2u);
                        for (size_t s = 0u; s < smallCount; ++s) {
                            heapStolen.push_back(std::move(smallStolen[s]));
                        }
                        smallCount = 0u;
                    }
                    heapStolen.reserve(heapStolen.size() + 1u);
                    heapStolen.push_back(WorkItem{
                        entry.viewAddr,
                        entry.viewSize,
                        entry.ownerRegionBase,
                        std::move(entry.section),
                        entry.placeholderBacked,
                        entry.coalesceFreed,
                    });
                    entry.inFlight = true;
                } catch (...) {
                    hasMoreToDrain = true;
                    break;
                }
            }
        }

        const size_t stolenCount = heapStolen.empty() ? smallCount : heapStolen.size();
        if (stolenCount == 0u && !hasInFlightMatch) {
            ReleaseSRWLockExclusive(&lock_);
            break;
        }
        if (stolenCount == 0u && hasInFlightMatch) {
            ++drainWaiters_;
            SleepConditionVariableSRW(&drainCv_, &lock_, INFINITE, 0u);
            --drainWaiters_;
            ReleaseSRWLockExclusive(&lock_);
            continue;
        }
        ReleaseSRWLockExclusive(&lock_);

        WorkItem* stolenPtr = heapStolen.empty() ? smallStolen : heapStolen.data();
        for (size_t i = 0u; i < stolenCount; ++i) {
            ExecuteOsUnmap(stolenPtr[i]);
        }
        CompleteInFlightBatch(stolenPtr, stolenCount, /*fromWorker=*/false);
        if (!hasInFlightMatch && !hasMoreToDrain) {
            break;
        }
    }
    SetLastError(savedErr);
}

void DeferredUnmapQueue::DrainAll() noexcept {
    if (!HasPendingCount()) {
        return;
    }
    DrainRange(0u, (std::numeric_limits<uintptr_t>::max)());
}

void DeferredUnmapQueue::TakeCompletedReap(std::vector<DeferredUnmapReapEntry>& out) noexcept {
    out.clear();
    if (completedReapCount_.load(std::memory_order_acquire) == 0ull) {
        return;
    }
    AcquireSRWLockExclusive(&lock_);
    out.swap(completedReap_);
    completedReapCount_.store(0ull, std::memory_order_release);
    ReleaseSRWLockExclusive(&lock_);
}

void DeferredUnmapQueue::Shutdown() noexcept {
    PTP_WORK workToClose = nullptr;
    AcquireSRWLockExclusive(&lock_);
    shuttingDown_ = true;
    workToClose = tpWork_;
    tpWork_ = nullptr;
    ReleaseSRWLockExclusive(&lock_);

    WakeAllConditionVariable(&workCv_);
    if (workToClose) {
        // Cancel any not-yet-started TP callback or wait for the currently executing
        // callback to finish its single in-flight UnmapViewOfFile2 and return cleanly
        // to ntdll without exiting the OS thread (immune to DllMain loader-lock deadlock).
        WaitForThreadpoolWorkCallbacks(workToClose, TRUE);
        CloseThreadpoolWork(workToClose);
    }

    // Synchronously drain any remaining queued items now that no worker can run.
    std::vector<WorkItem> remaining;
    AcquireSRWLockExclusive(&lock_);
    remaining.reserve(pendingByVa_.size());
    for (auto& [addr, entry] : pendingByVa_) {
        (void)addr;
        remaining.push_back(WorkItem{
            entry.viewAddr,
            entry.viewSize,
            entry.ownerRegionBase,
            std::move(entry.section),
            entry.placeholderBacked,
            entry.coalesceFreed,
        });
    }
    pendingByVa_.clear();
    fifoOrder_.clear();
    completedReap_.clear();
    pendingCount_.store(0ull, std::memory_order_release);
    pendingBytes_.store(0ull, std::memory_order_release);
    completedReapCount_.store(0ull, std::memory_order_release);
    workerScheduledOrRunning_ = false;
    workerSleeping_ = false;
    UpdatePendingBoundsLocked();
    ReleaseSRWLockExclusive(&lock_);

    for (auto& item : remaining) {
        ExecuteOsUnmap(item);
    }
    WakeAllConditionVariable(&drainCv_);
}

void ReapCompletedDeferredUnmapsLocked(XMemState& state) noexcept {
    if (!state.deferredUnmap.HasPendingOrReap()) {
        return;
    }
    std::vector<DeferredUnmapReapEntry> reaped;
    state.deferredUnmap.TakeCompletedReap(reaped);
    if (reaped.empty()) {
        return;
    }
    for (const auto& entry : reaped) {
        auto regIt = state.placeholderRegions.find(entry.ownerRegionBase);
        if (regIt == state.placeholderRegions.end()) {
            continue;
        }
        auto& region = regIt->second;
        auto segIt = region.segments.find(entry.viewAddr);
        if (segIt != region.segments.end() && segIt->second.isPendingUnmap) {
            segIt->second.isPendingUnmap = false;
            if (region.pendingUnmapSegmentCount > 0u) {
                --region.pendingUnmapSegmentCount;
            }
        }
    }
}

void DrainDeferredUnmapsRangeLocked(XMemState& state, uintptr_t start, uintptr_t end) noexcept {
    if (state.deferredUnmap.HasPendingCount()) {
        state.deferredUnmap.DrainRange(start, end);
    }
    ReapCompletedDeferredUnmapsLocked(state);
}

void DrainAllDeferredUnmapsLocked(XMemState& state) noexcept {
    if (state.deferredUnmap.HasPendingCount()) {
        state.deferredUnmap.DrainAll();
    }
    ReapCompletedDeferredUnmapsLocked(state);
}

void FinalizeEmptyDeferredRegionsLocked(XMemState& state) noexcept {
    if (!state.deferredUnmap.HasPendingOrReap()) {
        return;
    }
    ReapCompletedDeferredUnmapsLocked(state);
    for (auto& [base, region] : state.placeholderRegions) {
        (void)base;
        if (region.usesPlaceholders && region.mappedSegmentCount == 0u) {
            if (region.pendingUnmapSegmentCount > 0u) {
                DrainDeferredUnmapsRangeLocked(
                    state, region.baseAddr, region.baseAddr + region.totalSize);
            }
            if (region.pendingUnmapSegmentCount == 0u && region.segments.size() > 1u) {
                CoalesceAdjacentFreeSegmentsLocked(region, region.segments.begin());
            }
        }
    }
}

void FinalizeEmptyDeferredRegionsUnlocking(XMemState& state, SrwUniqueLock& mapGuard) noexcept {
    if (!state.deferredUnmap.HasPendingOrReap()) {
        return;
    }
    ReapCompletedDeferredUnmapsLocked(state);
    struct EmptyRegionSpan {
        uintptr_t start = 0u;
        uintptr_t end = 0u;
    };
    constexpr size_t kMaxSpans = 16u;
    EmptyRegionSpan spans[kMaxSpans]{};
    size_t spanCount = 0u;
    for (const auto& [base, region] : state.placeholderRegions) {
        (void)base;
        if (region.usesPlaceholders && region.mappedSegmentCount == 0u &&
            region.pendingUnmapSegmentCount > 0u && spanCount < kMaxSpans) {
            spans[spanCount++] = EmptyRegionSpan{region.baseAddr, region.baseAddr + region.totalSize};
        }
    }
    if (spanCount > 0u) {
        mapGuard.unlock();
        for (size_t i = 0u; i < spanCount; ++i) {
            state.deferredUnmap.DrainRange(spans[i].start, spans[i].end);
        }
        mapGuard.lock();
        ReapCompletedDeferredUnmapsLocked(state);
    }
    for (auto& [base, region] : state.placeholderRegions) {
        (void)base;
        if (region.usesPlaceholders && region.mappedSegmentCount == 0u) {
            if (region.pendingUnmapSegmentCount > 0u) {
                DrainDeferredUnmapsRangeLocked(
                    state, region.baseAddr, region.baseAddr + region.totalSize);
            }
            if (region.pendingUnmapSegmentCount == 0u && region.segments.size() > 1u) {
                CoalesceAdjacentFreeSegmentsLocked(region, region.segments.begin());
            }
        }
    }
}

} // namespace pc_compat::xmem
