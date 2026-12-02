#pragma once

// Included after ScarlettDescriptorBridge is complete. The pool owns one
// exact free-run index; no secondary bitmap, next-fit cursor or failed-size
// cache. All metadata is allocated at Init, never on the retirement path.
namespace pc_compat {

inline ScarlettDescriptorBridge::DynamicTablePool::~DynamicTablePool() noexcept
{
    CloseReusableSrvCache();
}

inline void ScarlettDescriptorBridge::DynamicTablePool::ClearReusableSrvCache() const noexcept
{
    if (srvReuseEntryCount_.load(std::memory_order_acquire) == 0u) {
        return;
    }
    size_t cursor = 0u;
    while (cursor < kSrvReuseSetCount) {
        std::array<ComPtr<IUnknown>, 64u> batch{};
        size_t batchCount = 0u;
        {
            std::lock_guard lock(mutex);
            if (!reusableSrvSets_) {
                srvReusePinnedSlots_.store(0u, std::memory_order_release);
                srvReuseEntryCount_.store(0u, std::memory_order_release);
                break;
            }
            UINT freedSlots = 0u;
            UINT freedEntries = 0u;
            while (cursor < kSrvReuseSetCount && batchCount < batch.size()) {
                auto& set = (*reusableSrvSets_)[cursor];
                bool setFinished = true;
                for (auto& way : set.ways) {
                    if (!way.keepAlive) {
                        continue;
                    }
                    if (batchCount == batch.size()) {
                        setFinished = false;
                        break;
                    }
                    batch[batchCount++] = std::move(way.keepAlive);
                    freedSlots += way.count;
                    ++freedEntries;
                    way = {};
                }
                if (setFinished) {
                    ++cursor;
                }
            }
            if (freedSlots != 0u) {
                const UINT curSlots = srvReusePinnedSlots_.load(std::memory_order_relaxed);
                srvReusePinnedSlots_.store(
                    (curSlots > freedSlots) ? (curSlots - freedSlots) : 0u,
                    std::memory_order_release);
            }
            if (freedEntries != 0u) {
                const UINT curEntries = srvReuseEntryCount_.load(std::memory_order_relaxed);
                srvReuseEntryCount_.store(
                    (curEntries > freedEntries) ? (curEntries - freedEntries) : 0u,
                    std::memory_order_release);
            }
        }
        // Release ComPtrs strictly outside pool->mutex to prevent self-deadlock
        // when ~DynamicTableLease calls ReleaseDynamicSlice.
        for (size_t i = 0u; i < batchCount; ++i) {
            batch[i].Reset();
        }
    }
}

inline void ScarlettDescriptorBridge::DynamicTablePool::CloseReusableSrvCache() const noexcept
{
    {
        std::lock_guard lock(mutex);
        srvReuseClosed_.store(true, std::memory_order_release);
    }
    ClearReusableSrvCache();
}

inline void ScarlettDescriptorBridge::DynamicTablePool::Init(UINT baseSlot, UINT size)
{
    ClearReusableSrvCache();
    srvReuseClosed_.store(false, std::memory_order_release);
    base = baseSlot;
    capacity = size;
    runs_.assign(size, {});
    endTags_.assign(size, 0u);
    lengthHeads_.assign(size_t{size} + 1u, kNone);
    lengthBits_.assign((size_t{size} + 64u) / 64u, 0ull);
    nonemptyWords_.assign((lengthBits_.size() + 63u) / 64u, 0ull);
    telemetry_ = {};
    telemetry_.minFreeSlots = size;
    pressureDrainCalls_.store(0ull, std::memory_order_relaxed);
    if (size) InsertFreeRun(0u, size);
    freeCount.store(size, std::memory_order_relaxed);
}

inline void ScarlettDescriptorBridge::DynamicTablePool::MarkLength(UINT length, bool present) noexcept
{
    const UINT word = length >> 6u;
    const uint64_t bit = uint64_t{1} << (length & 63u);
    if (present) lengthBits_[word] |= bit;
    else lengthBits_[word] &= ~bit;
    const uint64_t summaryBit = uint64_t{1} << (word & 63u);
    if (lengthBits_[word]) nonemptyWords_[word >> 6u] |= summaryBit;
    else nonemptyWords_[word >> 6u] &= ~summaryBit;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::InsertFreeRun(UINT start, UINT length) noexcept
{
    const UINT head = lengthHeads_[length];
    runs_[start] = Run{length, kNone, head};
    endTags_[start + length - 1u] = length;
    if (head != kNone) runs_[head].prev = start;
    else MarkLength(length, true);
    lengthHeads_[length] = start;
    ++telemetry_.freeRunCount;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::RemoveFreeRun(UINT start) noexcept
{
    const Run run = runs_[start];
    if (run.prev != kNone) runs_[run.prev].next = run.next;
    else lengthHeads_[run.length] = run.next;
    if (run.next != kNone) runs_[run.next].prev = run.prev;
    if (lengthHeads_[run.length] == kNone) MarkLength(run.length, false);
    endTags_[start + run.length - 1u] = 0u;
    runs_[start] = {};
    --telemetry_.freeRunCount;
}

inline UINT ScarlettDescriptorBridge::DynamicTablePool::FindFreeLength(UINT minimum) const noexcept
{
    if (!minimum || minimum > capacity) return 0u;
    UINT word = minimum >> 6u;
    uint64_t bits = lengthBits_[word] & (~uint64_t{0} << (minimum & 63u));
    if (bits) return (word << 6u) + static_cast<UINT>(std::countr_zero(bits));
    // The summary skips 4096 absent lengths at a time. Select the smallest
    // remaining interval that fits, including across bitmap word boundaries.
    ++word;
    if (word >= lengthBits_.size()) return 0u;
    for (UINT summary = word >> 6u; summary < nonemptyWords_.size(); ++summary) {
        uint64_t candidates = nonemptyWords_[summary];
        if (summary == (word >> 6u)) candidates &= ~uint64_t{0} << (word & 63u);
        if (!candidates) continue;
        const UINT found = (summary << 6u) + static_cast<UINT>(std::countr_zero(candidates));
        return (found << 6u) + static_cast<UINT>(std::countr_zero(lengthBits_[found]));
    }
    return 0u;
}

inline UINT ScarlettDescriptorBridge::DynamicTablePool::LargestFreeRunLocked() const noexcept
{
    for (size_t i = nonemptyWords_.size(); i > 0u; --i) {
        const uint64_t words = nonemptyWords_[i - 1u];
        if (!words) continue;
        const size_t word = ((i - 1u) << 6u) + std::bit_width(words) - 1u;
        return static_cast<UINT>((word << 6u) + std::bit_width(lengthBits_[word]) - 1u);
    }
    return 0u;
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::TriggerPressureDrain(
    UINT requestedSlots, const DynamicTablePool* targetPool) noexcept
{
    if (targetPool && targetPool->srvReuseEntryCount_.load(std::memory_order_acquire) != 0u) {
        targetPool->ClearReusableSrvCache();
    }
    const PressureDrainFn drain = s_pressureDrainFn.load(std::memory_order_acquire);
    if (!drain) return false;

    struct Request {
        const DynamicTablePool* pool;
        UINT count;
    } request{targetPool, requestedSlots};
    const auto canSatisfy = +[](void* context) noexcept {
        const auto& req = *static_cast<const Request*>(context);
        std::lock_guard lock(req.pool->mutex);
        return req.pool->LargestFreeRunLocked() >= req.count;
    };
    s_pressureDrainCount.fetch_add(1ull, std::memory_order_relaxed);
    if (targetPool) {
        targetPool->pressureDrainCalls_.fetch_add(1ull, std::memory_order_relaxed);
    }
    drain(s_pressureDrainCtx.load(std::memory_order_acquire), requestedSlots,
          targetPool ? canSatisfy : nullptr, targetPool ? &request : nullptr);
    return true;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::RecordPressureDrainResult(
    bool succeeded) noexcept
{
    std::lock_guard lock(mutex);
    ++(succeeded ? telemetry_.pressureDrainSucceeded : telemetry_.pressureDrainFailed);
}

inline ScarlettDescriptorBridge::DynamicTablePool::Telemetry
ScarlettDescriptorBridge::DynamicTablePool::SnapshotTelemetry() const noexcept
{
    std::lock_guard lock(mutex);
    Telemetry snapshot = telemetry_;
    snapshot.capacity = capacity;
    snapshot.freeSlots = freeCount.load(std::memory_order_relaxed);
    snapshot.usedSlots = capacity - snapshot.freeSlots;
    snapshot.peakUsedSlots = capacity - snapshot.minFreeSlots;
    snapshot.largestFreeRun = LargestFreeRunLocked();
    snapshot.pressureDrainCalls = pressureDrainCalls_.load(std::memory_order_relaxed);
    return snapshot;
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::AllocateDynamicSlice(
    UINT count, UINT& outBase, bool allowPressureDrain, bool fromHighEnd) noexcept
{
    if (!count || count > capacity) return false;
    bool allocated = false;
    bool lowHeadroom = false;
    {
        std::lock_guard lock(mutex);
        allocated = TryAllocateLocked(count, outBase, fromHighEnd);
        if (allocated) {
            lowHeadroom = (srvReusePinnedSlots_.load(std::memory_order_relaxed) != 0u) &&
                (freeCount.load(std::memory_order_relaxed) < MinFreeSlotsForReuse());
        }
    }
    if (allocated) {
        if (lowHeadroom) {
            ClearReusableSrvCache();
        }
        return true;
    }
    // Reclaim any slots pinned by the read-only SRV reuse cache before failing
    // or stalling on a GPU queue pressure drain.
    if (srvReuseEntryCount_.load(std::memory_order_acquire) != 0u) {
        ClearReusableSrvCache();
        std::lock_guard lock(mutex);
        if (TryAllocateLocked(count, outBase, fromHighEnd)) {
            return true;
        }
    }
    if (!allowPressureDrain) return false;
    // Completion can destroy leases, so never drain while holding mutex.
    const bool drained = TriggerPressureDrain(count, this);
    std::lock_guard lock(mutex);
    allocated = TryAllocateLocked(count, outBase, fromHighEnd);
    if (drained) {
        ++(allocated ? telemetry_.pressureDrainSucceeded : telemetry_.pressureDrainFailed);
    }
    return allocated;
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::TryAllocateLocked(
    UINT count, UINT& outBase, bool fromHighEnd) noexcept
{
    if (count > freeCount.load(std::memory_order_relaxed)) return false;
    UINT length = 0u;
    UINT start = 0u;
    if (fromHighEnd) {
        // End tags also describe allocated runs. Verify the run is free before
        // using the tail, otherwise carve the right side of the largest run.
        const UINT tailLength = endTags_[capacity - 1u];
        const UINT tailStart = capacity - tailLength;
        if (tailLength >= count && runs_[tailStart].length == tailLength) {
            length = tailLength;
            start = tailStart;
        } else {
            length = LargestFreeRunLocked();
            if (length < count) return false;
            start = lengthHeads_[length];
        }
    } else {
        length = FindFreeLength(count);
        if (!length) return false;
        start = lengthHeads_[length];
    }

    RemoveFreeRun(start);
    const UINT remainder = length - count;
    const UINT allocStart = fromHighEnd ? start + remainder : start;
    if (remainder) {
        InsertFreeRun(fromHighEnd ? start : start + count, remainder);
    }
    runs_[allocStart].length = count | kAllocated;
    endTags_[allocStart + count - 1u] = count;
    const UINT freeAfter = freeCount.fetch_sub(count, std::memory_order_relaxed) - count;
    telemetry_.minFreeSlots = (std::min)(telemetry_.minFreeSlots, freeAfter);
    ++telemetry_.liveLeaseCount;
    telemetry_.peakLiveLeaseCount = (std::max)(telemetry_.peakLiveLeaseCount, telemetry_.liveLeaseCount);
    ++telemetry_.totalAllocCount;
    ++(fromHighEnd ? telemetry_.highEndAllocCount : telemetry_.lowEndAllocCount);
    outBase = base + allocStart;
    return true;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::ReleaseDynamicSlice(
    UINT first, UINT count) noexcept
{
    if (!count || first < base) return;
    const UINT offset = first - base;
    std::lock_guard lock(mutex);
    // A partially overlapping or interior release is invalid, even when
    // every descriptor in the requested interval happens to be allocated.
    if (offset >= capacity || count > capacity - offset ||
        runs_[offset].length != (count | kAllocated)) {
        OutputDebugStringA("Scarlett descriptor pool: invalid slice release\n");
        return;
    }
    runs_[offset] = {};
    endTags_[offset + count - 1u] = 0u;
    UINT start = offset;
    UINT length = count;
    if (offset) {
        const UINT leftLength = endTags_[offset - 1u];
        const UINT left = offset - leftLength;
        if (leftLength && runs_[left].length == leftLength) {
            RemoveFreeRun(left);
            start = left;
            length += leftLength;
        }
    }
    const UINT right = offset + count;
    if (right < capacity) {
        const UINT rightLength = runs_[right].length;
        if (rightLength && !(rightLength & kAllocated)) {
            RemoveFreeRun(right);
            length += rightLength;
        }
    }
    InsertFreeRun(start, length);
    freeCount.fetch_add(count, std::memory_order_relaxed);
    --telemetry_.liveLeaseCount;
    ++telemetry_.totalReleaseCount;
}

} // namespace pc_compat
