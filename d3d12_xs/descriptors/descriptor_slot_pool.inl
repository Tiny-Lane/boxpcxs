#pragma once

// Included after ScarlettDescriptorBridge is complete. The pool owns one
// exact free-run index; no secondary bitmap, next-fit cursor or failed-size
// cache. All metadata is allocated at Init, never on the retirement path.
namespace pc_compat {

inline void ScarlettDescriptorBridge::DynamicTablePool::Init(UINT baseSlot, UINT size, UINT64 heapId)
{
    CloseAllocationTrace();
    activeSharePtr_.store(nullptr, std::memory_order_release);
    activeShare_.reset();
    activeShareHits.store(0ull, std::memory_order_relaxed);
    shareDiag_.liveRecHits.store(0ull, std::memory_order_relaxed);
    shareDiag_.notShareHalf.store(0ull, std::memory_order_relaxed);
    shareDiag_.notShareNonTok.store(0ull, std::memory_order_relaxed);
    shareDiag_.notShareCbvLim.store(0ull, std::memory_order_relaxed);
    shareDiag_.notShareCbvFail.store(0ull, std::memory_order_relaxed);
    shareDiag_.notShareEpoch.store(0ull, std::memory_order_relaxed);
    shareDiag_.epochReject.store(0ull, std::memory_order_relaxed);
    shareDiag_.prefixShort.store(0ull, std::memory_order_relaxed);
    shareDiag_.keyDiffCbvOnly.store(0ull, std::memory_order_relaxed);
    shareDiag_.srcEvicts.store(0ull, std::memory_order_relaxed);
    shareDiag_.contentEvicts.store(0ull, std::memory_order_relaxed);
    liveBucketLeases_.fill(0u);
    liveBucketSlots_.fill(0u);
    base = baseSlot;
    capacity = size;
    // Defer allocating the 8 MiB run/segment-tree metadata until the first
    // actual dynamic slice lease so direct-only workloads pay zero commit.
    std::vector<Run>().swap(runs_);
    std::vector<UINT>().swap(endTags_);
    std::vector<UINT>().swap(bucketHeads_);
    std::vector<UINT>().swap(segMax_);
    segBase_ = 0u;
    metadataInitialized_ = false;
    telemetry_ = {};
    telemetry_.minFreeSlots = size;
    telemetry_.freeRunCount = (size != 0u) ? 1u : 0u;
    pressureDrainCalls_.store(0ull, std::memory_order_relaxed);
    freeCount.store(size, std::memory_order_relaxed);
    if (heapId != 0ull) OpenAllocationTrace(heapId);
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::EnsureMetadataInitializedLocked() noexcept
{
    if (metadataInitialized_) {
        return true;
    }
    if (capacity == 0u) {
        metadataInitialized_ = true;
        return true;
    }
    try {
        runs_.assign(capacity, {});
        endTags_.assign(capacity, 0u);
        const UINT bucketCount =
            (capacity + ((1u << kBucketShift) - 1u)) >> kBucketShift;
        segBase_ = 0u;
        if (bucketCount != 0u) {
            UINT p = 1u;
            while (p < bucketCount) p <<= 1u;
            segBase_ = p;
        }
        bucketHeads_.assign(bucketCount, kNone);
        segMax_.assign(segBase_ ? (size_t{segBase_} * 2u) : 0u, 0u);
    } catch (...) {
        std::vector<Run>().swap(runs_);
        std::vector<UINT>().swap(endTags_);
        std::vector<UINT>().swap(bucketHeads_);
        std::vector<UINT>().swap(segMax_);
        segBase_ = 0u;
        return false;
    }
    telemetry_.freeRunCount = 0u;
    InsertFreeRun(0u, capacity);
    metadataInitialized_ = true;
    return true;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::UpdateBucketMax(
    UINT bucket, UINT newMax) noexcept
{
    UINT idx = segBase_ + bucket;
    if (segMax_[idx] == newMax) return;
    segMax_[idx] = newMax;
    for (idx >>= 1u; idx != 0u; idx >>= 1u) {
        const UINT merged = (std::max)(segMax_[idx << 1u], segMax_[(idx << 1u) | 1u]);
        if (segMax_[idx] == merged) break;
        segMax_[idx] = merged;
    }
}

inline void ScarlettDescriptorBridge::DynamicTablePool::InsertFreeRun(UINT start, UINT length) noexcept
{
    const UINT bucket = start >> kBucketShift;
    const UINT head = bucketHeads_[bucket];
    runs_[start] = Run{length, kNone, head};
    endTags_[start + length - 1u] = length;
    if (head != kNone) runs_[head].prev = start;
    bucketHeads_[bucket] = start;
    if (length > segMax_[segBase_ + bucket]) {
        UpdateBucketMax(bucket, length);
    }
    ++telemetry_.freeRunCount;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::RemoveFreeRun(UINT start) noexcept
{
    const Run run = runs_[start];
    const UINT bucket = start >> kBucketShift;
    if (run.prev != kNone) runs_[run.prev].next = run.next;
    else bucketHeads_[bucket] = run.next;
    if (run.next != kNone) runs_[run.next].prev = run.prev;
    endTags_[start + run.length - 1u] = 0u;
    runs_[start] = {};
    --telemetry_.freeRunCount;
    if (run.length == segMax_[segBase_ + bucket]) {
        UINT newMax = 0u;
        for (UINT cur = bucketHeads_[bucket]; cur != kNone; cur = runs_[cur].next) {
            if (runs_[cur].length > newMax) {
                newMax = runs_[cur].length;
            }
        }
        UpdateBucketMax(bucket, newMax);
    }
}

inline UINT ScarlettDescriptorBridge::DynamicTablePool::LargestFreeRunLocked() const noexcept
{
    if (!metadataInitialized_) {
        return capacity;
    }
    return segMax_.size() > 1u ? segMax_[1] : 0u;
}

inline UINT ScarlettDescriptorBridge::DynamicTablePool::WideZoneReserveEndLocked() const noexcept
{
    if (capacity < 16384u) {
        return 0u;
    }
    // Reserve 37.5% of the dynamic pool for wide (>128-slot) leases so late-scene
    // 129..256-slot table bursts (~104k slots) never spill into the high-end small zone.
    return ((capacity * 3u) >> 3u) & ~((1u << kBucketShift) - 1u);
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::CanSatisfyLocked(
    UINT count, bool fromHighEnd, bool allowWideZoneSpill) const noexcept
{
    if (!count || count > freeCount.load(std::memory_order_relaxed)) {
        return false;
    }
    if (!metadataInitialized_) {
        return count <= capacity;
    }
    if (segMax_.size() <= 1u || segMax_[1] < count) {
        return false;
    }
    const UINT wideReserveEnd = WideZoneReserveEndLocked();
    if (allowWideZoneSpill || !fromHighEnd || count > 128u || wideReserveEnd == 0u) {
        return true;
    }
    // Disjoint coalesced runs mean the globally highest-start run >= count also
    // maximizes (start + length - count). Verify it stays above wideReserveEnd.
    UINT node = 1u;
    while (node < segBase_) {
        const UINT right = (node << 1u) | 1u;
        node = (segMax_[right] >= count) ? right : (node << 1u);
    }
    const UINT bucket = node - segBase_;
    UINT bestStart = kNone;
    UINT bestLen = 0u;
    for (UINT cur = bucketHeads_[bucket]; cur != kNone; cur = runs_[cur].next) {
        const UINT curLen = runs_[cur].length;
        if (curLen >= count && (bestStart == kNone || cur > bestStart)) {
            bestStart = cur;
            bestLen = curLen;
        }
    }
    return bestStart != kNone && (bestStart + (bestLen - count)) >= wideReserveEnd;
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::TriggerPressureDrain(
    UINT requestedSlots, const DynamicTablePool* targetPool, bool fromHighEnd) noexcept
{
    const PressureDrainFn drain = s_pressureDrainFn.load(std::memory_order_acquire);
    if (!drain) return false;

    struct Request {
        const DynamicTablePool* pool;
        UINT count;
        bool fromHighEnd;
    } request{targetPool, requestedSlots, fromHighEnd};
    const auto canSatisfy = +[](void* context) noexcept {
        const auto& req = *static_cast<const Request*>(context);
        std::lock_guard lock(req.pool->mutex);
        return req.pool->CanSatisfyLocked(req.count, req.fromHighEnd, /*allowWideZoneSpill=*/false);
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
    snapshot.activeShareHits = activeShareHits.load(std::memory_order_relaxed);
    snapshot.shareLiveRecHits = shareDiag_.liveRecHits.load(std::memory_order_relaxed);
    snapshot.shareNotShareHalf = shareDiag_.notShareHalf.load(std::memory_order_relaxed);
    snapshot.shareNotShareNonTok = shareDiag_.notShareNonTok.load(std::memory_order_relaxed);
    snapshot.shareNotShareCbvLim = shareDiag_.notShareCbvLim.load(std::memory_order_relaxed);
    snapshot.shareNotShareCbvFail = shareDiag_.notShareCbvFail.load(std::memory_order_relaxed);
    snapshot.shareNotShareEpoch = shareDiag_.notShareEpoch.load(std::memory_order_relaxed);
    snapshot.shareEpochReject = shareDiag_.epochReject.load(std::memory_order_relaxed);
    snapshot.sharePrefixShort = shareDiag_.prefixShort.load(std::memory_order_relaxed);
    snapshot.shareKeyDiffCbvOnly = shareDiag_.keyDiffCbvOnly.load(std::memory_order_relaxed);
    snapshot.shareSrcEvicts = shareDiag_.srcEvicts.load(std::memory_order_relaxed);
    snapshot.shareContentEvicts = shareDiag_.contentEvicts.load(std::memory_order_relaxed);
    return snapshot;
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::AllocateDynamicSlice(
    UINT count, UINT& outBase, bool allowPressureDrain, bool fromHighEnd,
    AllocationFailure* failure, bool allowWideZoneSpill) noexcept
{
    if (failure) *failure = {};
    const auto captureFailureLocked = [&]() noexcept {
        if (failure) {
            *failure = {count, capacity, freeCount.load(std::memory_order_relaxed),
                        LargestFreeRunLocked(), telemetry_.liveLeaseCount, telemetry_.freeRunCount};
        }
    };
    if (!count || count > capacity) {
        if (failure || allocationTrace_) {
            std::lock_guard lock(mutex);
            captureFailureLocked();
            if (allocationTrace_) TraceAllocationLocked(count, fromHighEnd, false, 0u);
        }
        return false;
    }
    const auto tryAllocate = [&](bool permitWideSpill) noexcept {
        const bool allocated = TryAllocateLocked(count, outBase, fromHighEnd, permitWideSpill);
        if (allocationTrace_) TraceAllocationLocked(count, fromHighEnd, allocated, allocated ? outBase : 0u);
        return allocated;
    };
    {
        std::lock_guard lock(mutex);
        // When pressure drain is permitted, guard the low-end wide zone on pass 1 so
        // completed GPU batches drain before small leases can fragment wide runs.
        const bool pass1Spill = allowPressureDrain ? false : allowWideZoneSpill;
        if (tryAllocate(pass1Spill)) {
            return true;
        }
        captureFailureLocked();
    }
    if (!allowPressureDrain) return false;
    // Completion can destroy leases, so never drain while holding mutex.
    const bool drained = TriggerPressureDrain(count, this, fromHighEnd);
    std::lock_guard lock(mutex);
    const bool allocated = tryAllocate(allowWideZoneSpill);
    if (allocated) {
        if (failure) *failure = {};
    } else {
        captureFailureLocked();
    }
    if (drained) {
        ++(allocated ? telemetry_.pressureDrainSucceeded : telemetry_.pressureDrainFailed);
    }
    return allocated;
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::TryAllocateLocked(
    UINT count, UINT& outBase, bool fromHighEnd, bool allowWideZoneSpill) noexcept
{
    if (!count || count > freeCount.load(std::memory_order_relaxed)) {
        return false;
    }
    if (!EnsureMetadataInitializedLocked()) {
        return false;
    }
    if (segMax_.size() <= 1u || segMax_[1] < count) {
        return false;
    }
    // Because coalesced free runs are disjoint, ordering by start address is
    // identical to ordering by end address. Descending right-first finds the
    // globally highest-address run >= count (for small/pinned high-end leases);
    // descending left-first finds the globally lowest-address run >= count (for
    // wide low-end tables), keeping the two streams spatially segregated.
    const auto findFirstBucketAtOrAfter = [&](UINT minBucket) noexcept -> UINT {
        const UINT numBuckets = static_cast<UINT>(bucketHeads_.size());
        if (minBucket >= numBuckets || segBase_ == 0u) return kNone;
        UINT n = segBase_ + minBucket;
        if (segMax_[n] >= count) return minBucket;
        while (n > 1u) {
            if ((n & 1u) == 0u && segMax_[n | 1u] >= count) {
                n |= 1u;
                while (n < segBase_) {
                    const UINT left = n << 1u;
                    n = (segMax_[left] >= count) ? left : (left | 1u);
                }
                const UINT b = n - segBase_;
                return b < numBuckets ? b : kNone;
            }
            n >>= 1u;
        }
        return kNone;
    };
    const auto findLastBucketAtOrBefore = [&](UINT maxBucket) noexcept -> UINT {
        if (segBase_ == 0u || bucketHeads_.empty()) return kNone;
        const UINT clampedMax = (std::min)(maxBucket, static_cast<UINT>(bucketHeads_.size() - 1u));
        UINT n = segBase_ + clampedMax;
        if (segMax_[n] >= count) return clampedMax;
        while (n > 1u) {
            if ((n & 1u) != 0u && segMax_[n ^ 1u] >= count) {
                n ^= 1u;
                while (n < segBase_) {
                    const UINT right = (n << 1u) | 1u;
                    n = (segMax_[right] >= count) ? right : (n << 1u);
                }
                return n - segBase_;
            }
            n >>= 1u;
        }
        return kNone;
    };
    UINT node = 1u;
    if (fromHighEnd) {
        while (node < segBase_) {
            const UINT right = (node << 1u) | 1u;
            node = (segMax_[right] >= count) ? right : (node << 1u);
        }
    } else {
        while (node < segBase_) {
            const UINT left = node << 1u;
            node = (segMax_[left] >= count) ? left : (left | 1u);
        }
    }
    const UINT bucket = node - segBase_;
    UINT start = kNone;
    UINT length = 0u;
    const bool preferNoOrphanWide = (!fromHighEnd && count > 128u);
    UINT exactStart = kNone;
    UINT exactLength = 0u;
    UINT sameWidthStart = kNone;
    UINT sameWidthLength = 0u;
    UINT wideRemStart = kNone;
    UINT wideRemLength = 0u;
    const auto considerWideRun = [&](UINT cur, UINT curLen) noexcept {
        const UINT rem = curLen - count;
        if (rem == 0u) {
            if (exactStart == kNone || cur < exactStart) {
                exactStart = cur;
                exactLength = curLen;
            }
        } else if (rem >= count) {
            if (sameWidthStart == kNone || cur < sameWidthStart) {
                sameWidthStart = cur;
                sameWidthLength = curLen;
            }
        } else if (rem >= 129u) {
            if (wideRemStart == kNone || cur < wideRemStart) {
                wideRemStart = cur;
                wideRemLength = curLen;
            }
        }
    };
    for (UINT cur = bucketHeads_[bucket]; cur != kNone; cur = runs_[cur].next) {
        const UINT curLen = runs_[cur].length;
        if (curLen < count) continue;
        if (start == kNone || (fromHighEnd ? (cur > start) : (cur < start))) {
            start = cur;
            length = curLen;
        }
        if (preferNoOrphanWide) {
            considerWideRun(cur, curLen);
        }
    }
    // For low-end wide tables (>128 slots), probe subsequent eligible buckets to
    // prefer exact fits (rem==0) or same-width-preserving runs (rem>=count) before
    // splitting a run into a 129..180 remainder that cannot hold another 181-slot table.
    if (preferNoOrphanWide && exactStart == kNone) {
        UINT probeBucket = bucket;
        for (UINT probes = 0u; probes < 31u && exactStart == kNone; ++probes) {
            probeBucket = findFirstBucketAtOrAfter(probeBucket + 1u);
            if (probeBucket == kNone) break;
            for (UINT cur = bucketHeads_[probeBucket]; cur != kNone; cur = runs_[cur].next) {
                const UINT curLen = runs_[cur].length;
                if (curLen < count) continue;
                considerWideRun(cur, curLen);
            }
        }
    }
    if (preferNoOrphanWide) {
        if (exactStart != kNone) {
            start = exactStart;
            length = exactLength;
        } else if (sameWidthStart != kNone) {
            start = sameWidthStart;
            length = sameWidthLength;
        } else if (wideRemStart != kNone) {
            start = wideRemStart;
            length = wideRemLength;
        }
    }
    if (start == kNone) return false;

    const UINT wideReserveEnd = WideZoneReserveEndLocked();
    if (fromHighEnd && count <= 128u && wideReserveEnd != 0u) {
        const UINT candidateAllocStart = start + (length - count);
        if (candidateAllocStart < wideReserveEnd) {
            // High zone [wideReserveEnd, capacity) cannot fit count. Refuse before
            // pressure drain so retired batches free high-zone space instead of letting
            // small leases invade and landmine the low-end wide-table arena.
            if (!allowWideZoneSpill) {
                return false;
            }
            // On post-drain spillover into the wide zone, prefer small holes (<=128)
            // before carving >128-slot wide holes below 258-slot table widths.
            if (length > 128u) {
                UINT smallHoleStart = kNone;
                UINT smallHoleLen = 0u;
                UINT probeBucket = bucket;
                for (UINT probes = 0u; probes < 32u && smallHoleStart == kNone; ++probes) {
                    for (UINT cur = bucketHeads_[probeBucket]; cur != kNone; cur = runs_[cur].next) {
                        const UINT curLen = runs_[cur].length;
                        if (curLen >= count && curLen <= 128u &&
                            (smallHoleStart == kNone || cur > smallHoleStart)) {
                            smallHoleStart = cur;
                            smallHoleLen = curLen;
                        }
                    }
                    if (smallHoleStart != kNone || probeBucket == 0u) break;
                    probeBucket = findLastBucketAtOrBefore(probeBucket - 1u);
                    if (probeBucket == kNone) break;
                }
                if (smallHoleStart != kNone) {
                    start = smallHoleStart;
                    length = smallHoleLen;
                }
            }
        }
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
    const size_t sizeBucket = BucketForCount(count);
    ++liveBucketLeases_[sizeBucket];
    liveBucketSlots_[sizeBucket] += count;
    if (freeAfter < telemetry_.minFreeSlots) {
        telemetry_.minFreeSlots = freeAfter;
        telemetry_.peakBucketLeases = liveBucketLeases_;
        telemetry_.peakBucketSlots = liveBucketSlots_;
    }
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
    std::lock_guard lock(mutex);
    ReleaseDynamicSliceLocked(first, count);
}

inline void ScarlettDescriptorBridge::DynamicTablePool::UnlinkActiveLease(
    DynamicTableLease* lease) noexcept
{
    auto* const tables = activeSharePtr_.load(std::memory_order_acquire);
    if (!tables || !lease) {
        return;
    }
    const int32_t srcSlot = lease->activeSrcSlot_.load(std::memory_order_acquire);
    if (srcSlot >= 0) {
        const size_t s = static_cast<size_t>(srcSlot) / kActiveWays;
        const size_t w = static_cast<size_t>(srcSlot) % kActiveWays;
        if (s < kActiveSrcSets) {
            std::unique_lock shareLock(tables->srcLocks[s & (kActiveShareLockShards - 1u)].lock);
            if (tables->srcSets[s][w].lease == lease) {
                tables->srcSets[s][w] = {};
            }
            lease->activeSrcSlot_.store(-1, std::memory_order_release);
        }
    }
    const int32_t contentSlot = lease->activeContentSlot_.load(std::memory_order_acquire);
    if (contentSlot >= 0) {
        const size_t s = static_cast<size_t>(contentSlot) / kActiveWays;
        const size_t w = static_cast<size_t>(contentSlot) % kActiveWays;
        if (s < kActiveContentSets) {
            std::unique_lock shareLock(tables->contentLocks[s & (kActiveShareLockShards - 1u)].lock);
            if (tables->contentSets[s][w].lease == lease) {
                tables->contentSets[s][w] = {};
            }
            lease->activeContentSlot_.store(-1, std::memory_order_release);
        }
    }
    const int32_t rootSlot = lease->activeRootSlot_.load(std::memory_order_acquire);
    if (rootSlot >= 0) {
        const size_t s = static_cast<size_t>(rootSlot) / kActiveWays;
        const size_t w = static_cast<size_t>(rootSlot) % kActiveWays;
        if (s < kActiveRootViewSets) {
            std::unique_lock shareLock(tables->rootLocks[s & (kActiveShareLockShards - 1u)].lock);
            if (tables->rootSets[s][w].lease == lease) {
                tables->rootSets[s][w] = {};
            }
            lease->activeRootSlot_.store(-1, std::memory_order_release);
        }
    }
}

inline void ScarlettDescriptorBridge::DynamicTablePool::ReleaseLeaseSlice(
    UINT first, UINT count,
    DynamicTableLease* lease) noexcept
{
    if (lease) {
        UnlinkActiveLease(lease);
    }
    if (count && first >= base) {
        std::lock_guard lock(mutex);
        ReleaseDynamicSliceLocked(first, count);
    }
}

inline void ScarlettDescriptorBridge::DynamicTablePool::ReleaseDynamicSliceLocked(
    UINT first, UINT count) noexcept
{
    if (!metadataInitialized_) {
        if (allocationTrace_) TraceReleaseLocked(first, count, false);
        OutputDebugStringA("Scarlett descriptor pool: invalid slice release\n");
        return;
    }
    const UINT offset = first - base;
    // A partially overlapping or interior release is invalid, even when
    // every descriptor in the requested interval happens to be allocated.
    if (offset >= capacity || count > capacity - offset ||
        runs_[offset].length != (count | kAllocated)) {
        if (allocationTrace_) TraceReleaseLocked(first, count, false);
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
    const size_t sizeBucket = BucketForCount(count);
    if (liveBucketLeases_[sizeBucket] != 0u) --liveBucketLeases_[sizeBucket];
    liveBucketSlots_[sizeBucket] = (liveBucketSlots_[sizeBucket] >= count)
        ? (liveBucketSlots_[sizeBucket] - count) : 0u;
    --telemetry_.liveLeaseCount;
    ++telemetry_.totalReleaseCount;
    if (allocationTrace_) TraceReleaseLocked(first, count, true);
}

} // namespace pc_compat
