#include "../scarlett_descriptor_bridge.h"
#include <optional>

namespace pc_compat::scarlett_compute {
using BridgeLeaseEvictFn = void (*)(const ScarlettDescriptorBridge* bridge) noexcept;
void RegisterBridgeLeaseEvictHook(BridgeLeaseEvictFn fn) noexcept;
} // namespace pc_compat::scarlett_compute

namespace pc_compat {

Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>
ScarlettDescriptorBridge::LeaseDynamicViews(const Heap& heap, UINT count,
                                            bool allowPressureDrain,
                                            bool fromHighEnd) const noexcept
{
    ComPtr<DynamicTableLease> lease;
    if (!heap.dynamicPool_) {
        return lease;
    }
    lease.Attach(new (std::nothrow) DynamicTableLease());
    UINT base = 0u;
    if (!lease) {
        return {};
    }
    // Pack 1-slot views and explicitly tagged tail reservations from the high end
    // so short-lived wide tables coalesce cleanly at the low end without nails.
    const bool useHighEnd = fromHighEnd || (count == 1u);
    if (!heap.dynamicPool_->AllocateDynamicSlice(count, base, allowPressureDrain, useHighEnd)) {
        return {};
    }
    lease->pool_ = heap.dynamicPool_;
    lease->visible_ = heap.visible_;
    lease->base_ = base;
    lease->count_ = count;
    return lease;
}

ScarlettDescriptorBridge::DynamicTableLease::~DynamicTableLease()
{
    if (!count_ || !pool_) {
        return;
    }
    // Every fresh dynamic lease overwrites its full descriptor slice before GPU use,
    // so per-lease CopyDescriptorsSimple NULL-scrubbing is unnecessary. Zero the live
    // stride slice only when this lease actually wrote a non-zero buffer stride.
    if (hasNonZeroStride_ && pool_->liveStrideMapped.load(std::memory_order_acquire) != nullptr) {
        std::lock_guard<std::mutex> strideLock(pool_->strideMapMutex);
        uint32_t* const mapped = pool_->liveStrideMapped.load(std::memory_order_acquire);
        if (mapped != nullptr && base_ < Heap::kLiveStrideTableDwords) {
            const UINT zeroCount = (std::min)(count_, Heap::kLiveStrideTableDwords - base_);
            std::memset(mapped + base_, 0, SIZE_T{zeroCount} * sizeof(uint32_t));
        }
    }
    pool_->ReleaseDynamicSlice(base_, count_);
}

ULONG STDMETHODCALLTYPE ScarlettDescriptorBridge::DynamicTableLease::Release()
{
    const ULONG remaining = --references_;
    if (remaining == 0u) {
        delete this;
    }
    return remaining;
}

void ScarlettDescriptorBridge::OnBridgeLeaseOomHook(
    const ScarlettDescriptorBridge* bridge) noexcept
{
    if (bridge) {
        bridge->EvictAllReusableSrvLeases();
    }
}

void ScarlettDescriptorBridge::EvictAllReusableSrvLeases() const noexcept
{
    std::array<std::shared_ptr<DynamicTablePool>, 16u> pools{};
    size_t poolCount = 0u;
    std::vector<std::shared_ptr<DynamicTablePool>> extraPools;
    {
        BridgeSharedLockGuard lock(*this);
        const auto& viewHeaps =
            heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
        for (const Heap* heap : viewHeaps) {
            if (!heap || !heap->dynamicPool_ ||
                heap->dynamicPool_->srvReuseEntryCount_.load(std::memory_order_acquire) == 0u) {
                continue;
            }
            if (poolCount < pools.size()) {
                pools[poolCount++] = heap->dynamicPool_;
            } else {
                try {
                    extraPools.push_back(heap->dynamicPool_);
                } catch (const std::bad_alloc&) {
                }
            }
        }
    }
    // Drain strictly outside Bridge::mutex_ so releasing lease ComPtrs never
    // inverts lock order with heap unregistration or resource destroy callbacks.
    for (size_t i = 0u; i < poolCount; ++i) {
        pools[i]->ClearReusableSrvCache();
    }
    for (const auto& pool : extraPools) {
        pool->ClearReusableSrvCache();
    }
}

bool ScarlettDescriptorBridge::EvictReusableSrvLeasesForResource(
    const ID3D12Resource* resource,
    const ID3D12Resource* unwrapped) const noexcept
{
    if (!resource) {
        return false;
    }
    const uint64_t mask1 = DynamicTablePool::ResourceBloomMask(resource);
    const uint64_t mask2 = (unwrapped && unwrapped != resource)
        ? DynamicTablePool::ResourceBloomMask(unwrapped) : 0ull;
    std::array<std::shared_ptr<DynamicTablePool>, 16u> pools{};
    size_t poolCount = 0u;
    std::vector<std::shared_ptr<DynamicTablePool>> extraPools;
    {
        BridgeSharedLockGuard lock(*this);
        const auto& viewHeaps =
            heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
        for (const Heap* heap : viewHeaps) {
            if (!heap || !heap->dynamicPool_ ||
                heap->dynamicPool_->srvReuseEntryCount_.load(std::memory_order_acquire) == 0u) {
                continue;
            }
            if (poolCount < pools.size()) {
                pools[poolCount++] = heap->dynamicPool_;
            } else {
                try {
                    extraPools.push_back(heap->dynamicPool_);
                } catch (const std::bad_alloc&) {
                }
            }
        }
    }
    bool removedAny = false;
    const auto evictPool = [&](DynamicTablePool& pool) noexcept {
        size_t cursor = 0u;
        while (cursor < DynamicTablePool::kSrvReuseSetCount) {
            std::array<ComPtr<IUnknown>, 64u> batch{};
            size_t batchCount = 0u;
            {
                std::lock_guard poolLock(pool.mutex);
                if (!pool.reusableSrvSets_ ||
                    pool.srvReuseEntryCount_.load(std::memory_order_relaxed) == 0u) {
                    break;
                }
                UINT freedSlots = 0u;
                UINT freedEntries = 0u;
                while (cursor < DynamicTablePool::kSrvReuseSetCount && batchCount < batch.size()) {
                    auto& set = (*pool.reusableSrvSets_)[cursor];
                    bool setFinished = true;
                    for (auto& way : set.ways) {
                        if (!way.keepAlive || !way.lease) {
                            continue;
                        }
                        const bool bloomHit =
                            ((way.resourceBloom & mask1) == mask1) ||
                            (mask2 != 0ull && (way.resourceBloom & mask2) == mask2);
                        if (!bloomHit) {
                            continue;
                        }
                        bool matched = false;
                        for (const ID3D12Resource* slotRes : way.lease->reuseSlotResources_) {
                            if (slotRes == resource ||
                                (unwrapped && unwrapped != resource && slotRes == unwrapped)) {
                                matched = true;
                                break;
                            }
                        }
                        if (!matched) {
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
                        removedAny = true;
                    }
                    if (setFinished) {
                        ++cursor;
                    }
                }
                if (freedSlots != 0u) {
                    const UINT curSlots = pool.srvReusePinnedSlots_.load(std::memory_order_relaxed);
                    pool.srvReusePinnedSlots_.store(
                        (curSlots > freedSlots) ? (curSlots - freedSlots) : 0u,
                        std::memory_order_release);
                }
                if (freedEntries != 0u) {
                    const UINT curEntries = pool.srvReuseEntryCount_.load(std::memory_order_relaxed);
                    pool.srvReuseEntryCount_.store(
                        (curEntries > freedEntries) ? (curEntries - freedEntries) : 0u,
                        std::memory_order_release);
                }
            }
            for (size_t i = 0u; i < batchCount; ++i) {
                batch[i].Reset();
            }
        }
    };
    for (size_t i = 0u; i < poolCount; ++i) {
        evictPool(*pools[i]);
    }
    for (const auto& pool : extraPools) {
        evictPool(*pool);
    }
    return removedAny;
}

HRESULT ScarlettDescriptorBridge::ResolveGpuTableForTranslated(UINT64 titleHandle, UINT tableCount,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpu,
    ID3D12DescriptorHeap** outVisibleHeap,
    UINT* outHeapIndex,
    D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
    ComPtr<DynamicTableLease>* outLease,
    bool requireFullSpan,
    bool requireCbvSnapshot,
    std::span<const uint32_t> halfViewRelSlots,
    UINT* outResolvedCount) const noexcept
{
    return ResolveGpuTableForTranslated(titleHandle, tableCount, outGpu, outVisibleHeap,
        outHeapIndex, outHeapType, outLease, requireFullSpan, requireCbvSnapshot,
        halfViewRelSlots, outResolvedCount, 1u);
}

HRESULT ScarlettDescriptorBridge::ResolveGpuTableForTranslated(UINT64 titleHandle, UINT tableCount,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ID3D12DescriptorHeap** outVisibleHeap,
    UINT* outHeapIndex, D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
    ComPtr<DynamicTableLease>* outLease, bool requireFullSpan, bool requireCbvSnapshot,
    std::span<const uint32_t> halfViewRelSlots, UINT* outResolvedCount,
    UINT minimumSpan) const noexcept
{
    static std::once_flag s_evictHookOnce;
    std::call_once(s_evictHookOnce, []() noexcept {
        scarlett_compute::RegisterBridgeLeaseEvictHook(
            &ScarlettDescriptorBridge::OnBridgeLeaseOomHook);
    });
    UINT failedLeaseReq = 0u;
    std::shared_ptr<DynamicTablePool> failedPool;
    HRESULT hr = ResolveGpuTableForTranslatedOnce(
        titleHandle, tableCount, outGpu, outVisibleHeap, outHeapIndex, outHeapType, outLease,
        requireFullSpan, requireCbvSnapshot, halfViewRelSlots,
        /*allowFallbackShrink=*/false, /*allowFailLog=*/false,
        &failedLeaseReq, &failedPool, outResolvedCount, minimumSpan);
    if (hr == E_OUTOFMEMORY && failedPool) {
        // Drain queue retirements and read-only lease caches strictly outside Bridge::mutex_
        // to prevent AB-BA deadlocks when ReleaseWorkerLoop destroys a ScarlettDescriptorHeap.
        const bool drained = DynamicTablePool::TriggerPressureDrain(failedLeaseReq, failedPool.get());
        hr = ResolveGpuTableForTranslatedOnce(
            titleHandle, tableCount, outGpu, outVisibleHeap, outHeapIndex, outHeapType, outLease,
            requireFullSpan, requireCbvSnapshot, halfViewRelSlots,
            /*allowFallbackShrink=*/true, /*allowFailLog=*/true,
            nullptr, nullptr, outResolvedCount, minimumSpan);
        if (drained) failedPool->RecordPressureDrainResult(SUCCEEDED(hr));
    }
    return hr;
}

HRESULT ScarlettDescriptorBridge::ResolveGpuTableForTranslatedOnce(UINT64 titleHandle, UINT tableCount,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpu,
    ID3D12DescriptorHeap** outVisibleHeap,
    UINT* outHeapIndex,
    D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
    ComPtr<DynamicTableLease>* outLease,
    bool requireFullSpan,
    bool requireCbvSnapshot,
    std::span<const uint32_t> halfViewRelSlots,
    bool allowFallbackShrink,
    bool allowFailLog,
    UINT* outFailedLeaseReq,
    std::shared_ptr<DynamicTablePool>* outFailedPool,
    UINT* outResolvedCount, UINT minimumSpan) const noexcept
{
    if (outFailedLeaseReq) {
        *outFailedLeaseReq = 0u;
    }
    if (outResolvedCount) {
        *outResolvedCount = 0u;
    }
    outGpu = {};
    if (outVisibleHeap) {
        *outVisibleHeap = nullptr;
    }
    if (outHeapIndex) {
        *outHeapIndex = 0u;
    }
    if (outHeapType) {
        *outHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    }
    if (outLease) {
        outLease->Reset();
    }
    static const bool s_udProfEnabled = []() noexcept -> bool {
        char buf[16]{};
        const DWORD len = ::GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_PHASE_PROFILE", buf, static_cast<DWORD>(sizeof(buf)));
        return (len > 0u && buf[0] != '0');
    }();
    const auto udQpcNow = []() noexcept -> UINT64 {
        LARGE_INTEGER li{};
        ::QueryPerformanceCounter(&li);
        return static_cast<UINT64>(li.QuadPart);
    };
    const UINT64 udTotalStart = s_udProfEnabled ? udQpcNow() : 0ull;
    UINT64 udPopTotalTicks = 0ull;
    struct UdSetupProfGuard {
        bool enabled;
        UINT64 start;
        UINT64& popTicks;
        CpuMirrorStatCounters& stats;
        ~UdSetupProfGuard() noexcept
        {
            if (enabled) {
                LARGE_INTEGER li{};
                ::QueryPerformanceCounter(&li);
                const UINT64 elapsed = static_cast<UINT64>(li.QuadPart) - start;
                const UINT64 setupOnly = (elapsed > popTicks) ? (elapsed - popTicks) : 0ull;
                if (setupOnly != 0ull) {
                    stats.profUdSetupTicks.fetch_add(setupOnly, std::memory_order_relaxed);
                }
            }
        }
    } udSetupProfGuard{s_udProfEnabled, udTotalStart, udPopTotalTicks, cpuMirrorStats_};
    Heap* matchedHeap = nullptr;
    UINT index = 0u;
    UINT clampedCount = 0u;
    UINT directLimit = 0u;
    UINT failedPoolLeaseReq = 0u;
    const auto recordResolveFailure = [&](const char* reason, HRESULT hr,
                                          UINT leaseRequest = 0u) noexcept -> HRESULT {
        if (hr == E_OUTOFMEMORY && !allowFailLog && failedPoolLeaseReq > 0u &&
            outFailedLeaseReq && outFailedPool) {
            *outFailedLeaseReq = failedPoolLeaseReq;
            *outFailedPool = matchedHeap->dynamicPool_;
            return hr;
        }
        if (hr == E_OUTOFMEMORY) {
            cpuMirrorStats_.resolveOom.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            cpuMirrorStats_.resolveInv.fetch_add(1ull, std::memory_order_relaxed);
        }
        static std::atomic<UINT> s_failLogCount{0u};
        const UINT seq = s_failLogCount.fetch_add(1u, std::memory_order_relaxed);
        const bool logDetail = (seq < 24u);
        const bool logMilestone =
            !logDetail && (seq == 127u || seq == 1023u || seq == 8191u || seq == 32767u);
        if (logDetail || logMilestone) {
            const UINT logCount = matchedHeap ? matchedHeap->LogicalCount() : 0u;
            const bool hasDynPool = (matchedHeap != nullptr && matchedHeap->dynamicPool_ != nullptr);
            const auto poolStats = hasDynPool ? matchedHeap->dynamicPool_->SnapshotTelemetry()
                                              : DynamicTablePool::Telemetry{};
            const UINT dynFree = poolStats.freeSlots;
            const UINT dynCap = poolStats.capacity;
            const UINT dynLargestFree = poolStats.largestFreeRun;
            // This is a consistent snapshot of the pool when sampled. Concurrent
            // retirements may have opened a usable run since the failed allocation.
            if (leaseRequest == 0u && hr == E_OUTOFMEMORY) leaseRequest = failedPoolLeaseReq;
            const char* poolState = leaseRequest == 0u ? "n/a"
                : !outLease ? "no_lease_output"
                : !hasDynPool ? "no_pool"
                : leaseRequest > dynCap ? "request_exceeds_pool"
                : leaseRequest > dynFree ? "insufficient_slots"
                : leaseRequest > dynLargestFree ? "fragmented" : "fit_at_log";
            const UINT mirrorOn = (matchedHeap && matchedHeap->mirrorXboxCpu_) ? 1u : 0u;
            const UINT heapTypeVal = matchedHeap ? static_cast<UINT>(matchedHeap->type_) : 99u;
            char buf[640]{};
            std::snprintf(
                buf, sizeof(buf),
                "[pc_compat][desc_bridge][resolve_fail #%u] reason=%s hr=0x%08lX handle=0x%llX "
                "idx=%u req=%u clamp=%u log=%u direct=%u dyn=%u(%u/%u,maxRun=%u) "
                "rawBase=%u poolBase=%u srvReuse=%llu half=%zu mirror=%u type=%u full=%u cbv=%u outLease=%u "
                "oom=%llu inv=%llu leaseReq=%u poolState=%s freeRuns=%u liveLeases=%u peakUsed=%u\n",
                seq + 1u,
                reason ? reason : "unknown",
                static_cast<unsigned long>(hr),
                static_cast<unsigned long long>(titleHandle),
                index, tableCount, clampedCount, logCount, directLimit,
                hasDynPool ? 1u : 0u, dynFree, dynCap, dynLargestFree,
                matchedHeap ? matchedHeap->RawViewsBase() : 0u,
                hasDynPool ? matchedHeap->dynamicPool_->base : 0u,
                static_cast<unsigned long long>(hasDynPool
                    ? matchedHeap->dynamicPool_->srvReuseHits.load(std::memory_order_relaxed) : 0ull),
                halfViewRelSlots.size(),
                mirrorOn, heapTypeVal,
                requireFullSpan ? 1u : 0u,
                requireCbvSnapshot ? 1u : 0u,
                outLease != nullptr ? 1u : 0u,
                static_cast<unsigned long long>(
                    cpuMirrorStats_.resolveOom.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(
                    cpuMirrorStats_.resolveInv.load(std::memory_order_relaxed)),
                leaseRequest, poolState, poolStats.freeRunCount,
                poolStats.liveLeaseCount, poolStats.peakUsedSlots);
            OutputDebugStringA(buf);
            wchar_t path[1024]{};
            constexpr wchar_t suffix[] = L".descriptors.txt";
            constexpr DWORD pathCap = static_cast<DWORD>(std::size(path) - std::size(suffix));
            const DWORD pathLen = GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, pathCap);
            if (pathLen != 0u && pathLen < pathCap) {
                std::memcpy(path + pathLen, suffix, sizeof(suffix));
                HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file != INVALID_HANDLE_VALUE) {
                    DWORD written = 0u;
                    WriteFile(file, buf, static_cast<DWORD>(std::strlen(buf)), &written, nullptr);
                    CloseHandle(file);
                }
            }
        }
        return hr;
    };
    if (titleHandle == 0ull || tableCount == 0u) {
        return recordResolveFailure("null_arg", E_INVALIDARG);
    }
    BridgeSharedLockGuard lock(*this);
    const auto findVisibleHeapInList = [&](const std::vector<Heap*>& list) noexcept {
        for (Heap* heap : list) {
            if (!heap || !heap->visible_) {
                continue;
            }
            for (const auto& range : heap->gpuRanges_) {
                if (range.Index(titleHandle, 1u, index)) {
                    matchedHeap = heap;
                    break;
                }
            }
            if (matchedHeap) {
                break;
            }
        }
    };
    findVisibleHeapInList(
        heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]);
    if (!matchedHeap) {
        findVisibleHeapInList(
            heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)]);
    }
    if (!matchedHeap || index >= matchedHeap->LogicalCount()) {
        return recordResolveFailure(matchedHeap ? "index_oob" : "no_matching_heap", E_INVALIDARG);
    }
    const UINT logicalRemaining = matchedHeap->LogicalCount() - index;
    // Explicit half-view requirements are not speculative table suffixes.
    // Never silently drop a requested override outside the logical heap.
    if (!halfViewRelSlots.empty() &&
        (matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
         std::any_of(halfViewRelSlots.begin(), halfViewRelSlots.end(),
                     [logicalRemaining](uint32_t rel) noexcept { return rel >= logicalRemaining; }))) {
        return recordResolveFailure("half_view_index_oob", E_INVALIDARG);
    }
    // Title root signatures often declare wide bounded tables while the ring buffer
    // allocates only the active suffix right up to LogicalCount() (and sampler heaps
    // allocate 128 logical slots inside a 2048-slot visible heap). Clamp to the
    // remaining logical slots instead of rejecting valid tail tables with E_INVALIDARG.
    UINT requiredSpan = (std::max)(1u, minimumSpan);
    for (const uint32_t rel : halfViewRelSlots) {
        requiredSpan = (std::max)(requiredSpan, rel + 1u);
    }
    if (requiredSpan > logicalRemaining) {
        return recordResolveFailure("required_logical_span_oob", E_INVALIDARG);
    }
    clampedCount = descriptor_bridge_detail::AvailableTableSpan(
        index, (std::max)(tableCount, requiredSpan), matchedHeap->LogicalCount());
    if (requireFullSpan) {
        requiredSpan = clampedCount;
    }
    directLimit = matchedHeap->DirectVisibleCount();

    const auto publishTable = [&](UINT base, UINT count) noexcept {
        outGpu.ptr = matchedHeap->gpuRanges_[1].At(base);
        if (outVisibleHeap) {
            *outVisibleHeap = matchedHeap->visible_.Get();
        }
        if (outHeapIndex) {
            *outHeapIndex = base;
        }
        if (outHeapType) {
            *outHeapType = matchedHeap->type_;
        }
        if (outResolvedCount) {
            *outResolvedCount = count;
        }
    };

    // A direct table needs no dynamic slots, but its host-restaged CBVs must
    // be pinned from recording through every submitted execution.
    ComPtr<DynamicTableLease> directPins;
    const auto returnDirectVisible = [&](UINT directSyncCount) noexcept -> HRESULT {
        if (!descriptor_bridge_detail::TableResultCovers(
                clampedCount, directSyncCount, outResolvedCount ? requiredSpan : clampedCount)) {
            return recordResolveFailure("direct_partial_oom", E_OUTOFMEMORY);
        }
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && directSyncCount > 0u) {
            MaterializeRange(*matchedHeap, index, directSyncCount);
        }
        if (directPins) {
            directPins->visible_ = matchedHeap->visible_;
            directPins->base_ = index;
            directPins->count_ = directSyncCount;
            // Callers use lease metadata rather than scanning a direct table.
            CollectUavShadowsForGpuRange(
                D3D12_GPU_DESCRIPTOR_HANDLE{titleHandle}, directSyncCount, directPins->uavShadows_);
            *outLease = std::move(directPins);
        }
        publishTable(index, directSyncCount);
        cpuMirrorStats_.resolveDirectInPlace.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    };

    const auto leaseExactCbvTable = [&](UINT count, bool fromHighEnd = false) noexcept
        -> ComPtr<DynamicTableLease> {
        auto lease = LeaseDynamicViews(*matchedHeap, count, /*allowPressureDrain=*/false, fromHighEnd);
        if (!lease && matchedHeap->dynamicPool_ && count > 0u && count <= matchedHeap->dynamicPool_->capacity) {
            failedPoolLeaseReq = count;
        }
        return lease;
    };

    const auto leaseWithProgressiveCap =
        [&](UINT desiredCount, UINT& outLeasedCount) noexcept
            -> ComPtr<DynamicTableLease> {
        outLeasedCount = 0u;
        if (desiredCount == 0u || !matchedHeap->dynamicPool_) {
            return {};
        }
        const UINT poolCap = matchedHeap->dynamicPool_->capacity;
        const UINT freeSlots = matchedHeap->dynamicPool_->freeCount.load(std::memory_order_relaxed);
        if (desiredCount < requiredSpan || (requireFullSpan && desiredCount > poolCap)) {
            return {};
        }
        UINT initialCount = desiredCount;
        if (!requireFullSpan) {
            UINT adaptiveMax = 1024u;
            if (freeSlots < poolCap / 2u) {
                adaptiveMax = 256u;
            }
            if (freeSlots < poolCap / 8u) {
                adaptiveMax = 64u;
            }
            initialCount = (std::min)({desiredCount, poolCap, (std::max)(adaptiveMax, requiredSpan)});
            if (initialCount < requiredSpan) {
                return {};
            }
        }
        if (initialCount <= poolCap) {
            if (auto lease = LeaseDynamicViews(*matchedHeap, initialCount, /*allowPressureDrain=*/false)) {
                outLeasedCount = initialCount;
                return lease;
            }
            failedPoolLeaseReq = initialCount;
        }
        if (!requireFullSpan && allowFallbackShrink) {
            constexpr std::array<UINT, 6u> kFallbackCaps{1024u, 512u, 256u, 128u, 64u, 32u};
            for (const UINT cap : kFallbackCaps) {
                if (cap >= initialCount || cap > poolCap || cap < requiredSpan) {
                    continue;
                }
                if (auto lease = LeaseDynamicViews(*matchedHeap, cap, /*allowPressureDrain=*/false)) {
                    outLeasedCount = cap;
                    return lease;
                }
            }
        }
        return {};
    };

    struct PreRestagedCbvSlot {
        UINT relIdx = 0u;
        D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
        bool valid = false;
        uint64_t sig = 0ull;
        uint64_t baseSig = 0ull;
    };

    const auto findPreRestagedCbv = [](const PreRestagedCbvSlot* arr, UINT count,
                                       UINT relIdx) noexcept -> const PreRestagedCbvSlot* {
        if (!arr || count == 0u) {
            return nullptr;
        }
        for (UINT k = 0u; k < count; ++k) {
            if (arr[k].relIdx == relIdx) {
                return &arr[k];
            }
        }
        return nullptr;
    };

    const auto isDirectCbvUpdateSafe = [](uint64_t prevSig,
                                          bool slotNative,
                                          bool slotBound,
                                          uint64_t /*baseSig*/,
                                          uint64_t fullCbvSig) noexcept -> bool {
        if (prevSig == fullCbvSig && slotNative) {
            return true;
        }
        // A different token or an invalidated staging signature does not
        // prove that a previous host recording has finished using the slot.
        return !slotBound;
    };

    const auto tryPrepareDirectCbvs = [&](const CpuMirrorToken* toks, UINT count, UINT baseRelIdx,
                                          PreRestagedCbvSlot* outBuf, UINT maxBuf,
                                          UINT& ioCount) noexcept -> bool {
        CbvRestageFn fn = nullptr;
        void* ctx = nullptr;
        if (cbvRestageFn_.load(std::memory_order_acquire) != nullptr) {
            std::shared_lock cbvLock(cbvRestageLock_);
            fn = cbvRestageFn_.load(std::memory_order_relaxed);
            ctx = cbvRestageCtx_;
        }
        std::atomic<uint64_t>* const directSigs = matchedHeap->EnsureLastSyncedTokenSigs();
        const UINT directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        for (UINT i = 0u; i < count; ++i) {
            const CpuMirrorToken& tok = toks[i];
            if (tok.magic != kCpuMirrorTokenMagic ||
                UnpackKind(tok.kindAndGen) != kCpuMirrorKindCbv ||
                tok.cbv.titleAddr == 0ull) {
                continue;
            }
            const uint32_t gen = UnpackGen(tok.kindAndGen);
            if (gen == 0u || gen != CbvTokenCheck(tok)) {
                return false;
            }
            if (!fn || tok.cbv.titleSize == 0u) {
                const D3D12_CONSTANT_BUFFER_VIEW_DESC fixedDesc{tok.cbv.gpuVa, tok.cbv.alignedSize};
                if (!IsValidCbvDesc(fixedDesc)) {
                    return false;
                }
                continue;
            }
            if (ioCount >= maxBuf) {
                return false;
            }
            const uint64_t baseSig = ComputeCpuMirrorTokenSig(tok);
            const UINT slot = index + baseRelIdx + i;
            const bool inDirectRange = (directSigs != nullptr && slot < directLimit && slot < directSigCount);
            const uint64_t prevSig = inDirectRange
                ? directSigs[slot].load(std::memory_order_acquire)
                : 0ull;
            const bool slotNative = inDirectRange &&
                (matchedHeap->initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative);
            bool slotBound = inDirectRange ? matchedHeap->IsDirectCbvSlotBound(slot) : true;
            // Obtain the current upload address from the staging allocator.
            // Descriptor-side byte counts cannot prove that a ring slice is live.
            D3D12_CONSTANT_BUFFER_VIEW_DESC refreshed{};
            const bool ok =
                SUCCEEDED(fn(ctx, tok.cbv.titleAddr, tok.cbv.titleSize, refreshed)) &&
                IsValidCbvDesc(refreshed);
            if (!ok) {
                outBuf[ioCount++] = PreRestagedCbvSlot{baseRelIdx + i, refreshed, false, 0ull, baseSig};
                return false;
            }
            const uint64_t fullCbvSig = ComputeCbvStateSig(tok, refreshed);
            if (!inDirectRange) {
                outBuf[ioCount++] = PreRestagedCbvSlot{
                    baseRelIdx + i, refreshed, true, fullCbvSig, baseSig};
                return false;
            }
            bool directSafe = isDirectCbvUpdateSafe(prevSig, slotNative, slotBound, baseSig, fullCbvSig);
            if (!directSafe && slotBound && directCbvHasDrainingGen_.load(std::memory_order_acquire)) {
                RetireCompletedDirectCbvBoundsLocked(/*allowFlip=*/false);
                slotBound = matchedHeap->IsDirectCbvSlotBound(slot);
                directSafe = isDirectCbvUpdateSafe(prevSig, slotNative, slotBound, baseSig, fullCbvSig);
            }
            outBuf[ioCount++] = PreRestagedCbvSlot{
                baseRelIdx + i, refreshed, true, fullCbvSig, baseSig};
            if (directSafe) {
                continue;
            }
            return false;
        }
        return true;
    };

    enum class DirectCbvSyncStatus : uint8_t {
        Unchanged = 0u,
        Synced = 1u,
        Conflict = 2u,
    };

    const auto syncDirectPreRestagedCbv = [&](UINT slot,
                                              const PreRestagedCbvSlot& preCbv,
                                              uint64_t sig,
                                              uint64_t baseSig) noexcept -> DirectCbvSyncStatus {
        const D3D12_CONSTANT_BUFFER_VIEW_DESC& cbvDesc = preCbv.desc;
        if (slot >= directLimit || matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            return DirectCbvSyncStatus::Conflict;
        }
        std::atomic<uint64_t>* const sigs = matchedHeap->EnsureLastSyncedTokenSigs();
        std::shared_ptr<const NativeView> displacedView;
        {
            auto& stripe = matchedHeap->ViewStripe(slot);
            std::lock_guard viewLock(stripe.mutex);
            CpuMirrorToken currentToken{};
            if (!ReadCpuMirrorSlotToken(*matchedHeap, slot, currentToken) ||
                currentToken.magic != kCpuMirrorTokenMagic ||
                ComputeCpuMirrorTokenSig(currentToken) != baseSig) {
                return DirectCbvSyncStatus::Conflict;
            }
            const uint64_t curSig =
                (sigs && slot < matchedHeap->lastSyncedTokenSigCount_)
                    ? sigs[slot].load(std::memory_order_acquire)
                    : 0ull;
            const bool curNative =
                matchedHeap->initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
            const bool curBound = matchedHeap->IsDirectCbvSlotBound(slot);
            if (!outLease || !sigs || slot >= matchedHeap->lastSyncedTokenSigCount_ ||
                !isDirectCbvUpdateSafe(curSig, curNative, curBound, baseSig, sig)) {
                return DirectCbvSyncStatus::Conflict;
            }
            try {
                if (!directPins) {
                    directPins.Attach(new (std::nothrow) DynamicTableLease());
                    if (!directPins) return DirectCbvSyncStatus::Conflict;
                }
                auto& weakPin = stripe.directCbvPins[slot];
                auto pin = weakPin.lock();
                if (!pin) {
                    pin = std::make_shared<const uint8_t>(uint8_t{0});
                    weakPin = pin;
                }
                directPins->directCbvPins_.push_back(std::move(pin));
                if (stripe.directCbvPins.size() > 1024u) {
                    for (auto it = stripe.directCbvPins.begin(); it != stripe.directCbvPins.end();) {
                        if (it->second.expired()) {
                            it = stripe.directCbvPins.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
            } catch (...) {
                return DirectCbvSyncStatus::Conflict;
            }
            if (curSig == sig && curNative) {
                return DirectCbvSyncStatus::Unchanged;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = matchedHeap->CpuAt(slot);
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(slot))};
            if (dstStaging.ptr != 0u) {
                device_->CreateConstantBufferView(&cbvDesc, dstStaging);
                device_->CopyDescriptorsSimple(
                    1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateConstantBufferView(&cbvDesc, dstVis);
            }
            if (matchedHeap->HasRawTwinStaging() || matchedHeap->HasRawTwinSlot(slot)) {
                WriteRawTwinCbvToHandles(
                    *matchedHeap, &cbvDesc,
                    matchedHeap->RawTwinStagingCpuAt(slot),
                    matchedHeap->RawTwinVisibleCpuAt(slot));
            }
            if (matchedHeap->HasMetaBit(slot) &&
                matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                std::unique_lock heapLock(matchedHeap->heapMutex_);
                matchedHeap->EraseUavShadowAndRefreshMetaLocked(slot);
            }
            displacedView = ResetNativeViewLocked(*matchedHeap, slot);
            matchedHeap->SetEncodedStride(slot, 0u);
            matchedHeap->initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
            matchedHeap->StoreLastSyncedTokenSig(slot, sig);
            matchedHeap->InvalidateWriteMemo(slot);
            cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
        }
        displacedView.reset();
        return DirectCbvSyncStatus::Synced;
    };

    const auto publishLease = [&](ComPtr<DynamicTableLease>& lease) noexcept -> HRESULT {
        if (!descriptor_bridge_detail::TableResultCovers(
                clampedCount, lease->Count(), outResolvedCount ? requiredSpan : clampedCount)) {
            return recordResolveFailure("lease_partial", E_OUTOFMEMORY);
        }
        publishTable(lease->BaseIndex(), lease->Count());
        *outLease = std::move(lease);
        cpuMirrorStats_.resolveDynLease.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    };

    const auto populateMirroredLease = [&](ComPtr<DynamicTableLease>& lease,
                                           UINT leaseCount,
                                           const CpuMirrorToken* preReadTokens,
                                           UINT preReadCount,
                                           const PreRestagedCbvSlot* preRestagedCbvs = nullptr,
                                           UINT preRestagedCbvCount = 0u,
                                           bool* completeSrvSnapshot = nullptr,
                                           uint64_t snapshotEpoch = 0ull,
                                           const CpuMirrorToken* rawSourceTokens = nullptr,
                                           ID3D12Resource* const* expectedSlotResources = nullptr,
                                           ID3D12Resource** outResolvedSlotResources = nullptr,
                                           uint64_t snapshotInvalidationEpoch = 0ull) noexcept -> HRESULT {
        const UINT dynBase = lease->BaseIndex();
        const UINT64 popStart = s_udProfEnabled ? udQpcNow() : 0ull;
        UINT64 popSyncTicks = 0ull;
        UINT64 popSyncDirTicks = 0ull;
        UINT64 popSyncCbvTicks = 0ull;
        UINT64 popSyncMatTicks = 0ull;
        UINT64 popCopyTicks = 0ull;
        UINT64 popCopyRuns = 0ull;
        UINT64 popStripeLocks = 0ull;
        UINT64 popSyncCalls = 0ull;
        UINT64 popSyncDirCalls = 0ull;
        UINT64 popSyncCbvCalls = 0ull;
        UINT64 popSyncMatCalls = 0ull;
        struct UdPopProfGuard {
            bool enabled;
            UINT64 start;
            UINT64& parentPopTicks;
            UINT64& syncTicks;
            UINT64& syncDirTicks;
            UINT64& syncCbvTicks;
            UINT64& syncMatTicks;
            UINT64& copyTicks;
            UINT64& copyRuns;
            UINT64& stripeLocks;
            UINT64& syncCalls;
            UINT64& syncDirCalls;
            UINT64& syncCbvCalls;
            UINT64& syncMatCalls;
            CpuMirrorStatCounters& stats;
            ~UdPopProfGuard() noexcept
            {
                if (!enabled) {
                    return;
                }
                LARGE_INTEGER li{};
                ::QueryPerformanceCounter(&li);
                const UINT64 elapsed = static_cast<UINT64>(li.QuadPart) - start;
                parentPopTicks += elapsed;
                const UINT64 sub = syncTicks + copyTicks;
                const UINT64 other = (elapsed > sub) ? (elapsed - sub) : 0ull;
                if (syncTicks) stats.profUdSyncTicks.fetch_add(syncTicks, std::memory_order_relaxed);
                if (syncDirTicks) stats.profUdSyncDirTicks.fetch_add(syncDirTicks, std::memory_order_relaxed);
                if (syncCbvTicks) stats.profUdSyncCbvTicks.fetch_add(syncCbvTicks, std::memory_order_relaxed);
                if (syncMatTicks) stats.profUdSyncMatTicks.fetch_add(syncMatTicks, std::memory_order_relaxed);
                if (copyTicks) stats.profUdCopyTicks.fetch_add(copyTicks, std::memory_order_relaxed);
                if (other) stats.profUdPopOtherTicks.fetch_add(other, std::memory_order_relaxed);
                if (copyRuns) stats.profUdCopyRuns.fetch_add(copyRuns, std::memory_order_relaxed);
                if (stripeLocks) stats.profUdStripeLocks.fetch_add(stripeLocks, std::memory_order_relaxed);
                if (syncCalls) stats.profUdSyncCalls.fetch_add(syncCalls, std::memory_order_relaxed);
                if (syncDirCalls) stats.profUdSyncDirCalls.fetch_add(syncDirCalls, std::memory_order_relaxed);
                if (syncCbvCalls) stats.profUdSyncCbvCalls.fetch_add(syncCbvCalls, std::memory_order_relaxed);
                if (syncMatCalls) stats.profUdSyncMatCalls.fetch_add(syncMatCalls, std::memory_order_relaxed);
            }
        } udPopProfGuard{s_udProfEnabled, popStart, udPopTotalTicks, popSyncTicks,
                         popSyncDirTicks, popSyncCbvTicks, popSyncMatTicks,
                         popCopyTicks, popCopyRuns, popStripeLocks, popSyncCalls,
                         popSyncDirCalls, popSyncCbvCalls, popSyncMatCalls, cpuMirrorStats_};
        std::array<CpuMirrorToken, 256u> chunkTokens{};
        std::array<uint32_t, 256u> chunkStrides{};
        uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
        ID3D12Resource* strideRes = nullptr;
        std::atomic<uint64_t>* const directSigs =
            matchedHeap->EnsureLastSyncedTokenSigs();
        const UINT directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
        try {
            for (UINT chunkBase = 0u; chunkBase < leaseCount; chunkBase += 256u) {
                const UINT chunkLen = (std::min)(256u, leaseCount - chunkBase);
                const CpuMirrorToken* curTokens = nullptr;
                const UINT preReadLen = descriptor_bridge_detail::AvailableTableSpan(
                    chunkBase, chunkLen, preReadCount);
                if (preReadLen == chunkLen) {
                    curTokens = preReadTokens + chunkBase;
                } else {
                    if (preReadLen != 0u) {
                        std::copy_n(preReadTokens + chunkBase, preReadLen, chunkTokens.data());
                    }
                    const bool chunkReadOk = ReadCpuMirrorTokenRange(
                        *matchedHeap, index + chunkBase + preReadLen,
                        chunkLen - preReadLen, chunkTokens.data() + preReadLen);
                    if (!chunkReadOk) {
                        return recordResolveFailure("lease_mirror_unreadable", E_FAIL);
                    }
                    curTokens = chunkTokens.data();
                }
                bool chunkHasNonZeroStride = false;
                // Keep staging descriptors stable through the batch copy. A
                // contended stripe ends the run before we block on that stripe.
                std::array<std::unique_lock<std::recursive_mutex>, 16u> stagingLocks;
                size_t stagingLockCount = 0u;
                UINT copyRunStartRel = 0u;
                UINT copyRunLen = 0u;
                UINT64 chunkSrvHits = 0ull;
                UINT64 chunkUavHits = 0ull;
                UINT64 chunkLazyHits = 0ull;
                const auto flushCopyRun = [&]() noexcept {
                    if (copyRunLen > 0u) {
                        const UINT64 tCopy0 = s_udProfEnabled ? udQpcNow() : 0ull;
                        ++popCopyRuns;
                        const D3D12_CPU_DESCRIPTOR_HANDLE runDst{
                            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + copyRunStartRel))};
                        device_->CopyDescriptorsSimple(
                            copyRunLen, runDst, matchedHeap->CpuAt(index + copyRunStartRel),
                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        const UINT dstSlot = dynBase + copyRunStartRel;
                        if (matchedHeap->HasRawTwinStaging() && matchedHeap->HasRawTwinSlot(dstSlot)) {
                            const UINT twinEnd = (std::min)(matchedHeap->RawViewsBase(),
                                matchedHeap->VisibleCount() - matchedHeap->RawViewsBase());
                            device_->CopyDescriptorsSimple(
                                descriptor_bridge_detail::AvailableTableSpan(dstSlot, copyRunLen, twinEnd),
                                matchedHeap->RawTwinVisibleCpuAt(dstSlot),
                                matchedHeap->RawTwinStagingCpuAt(index + copyRunStartRel),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        }
                        copyRunLen = 0u;
                        if (s_udProfEnabled) {
                            popCopyTicks += (udQpcNow() - tCopy0);
                        }
                    }
                    while (stagingLockCount != 0u) {
                        stagingLocks[--stagingLockCount].unlock();
                    }
                };
                const auto queueStagingCopy = [&](UINT rIdx) noexcept {
                    if (copyRunLen > 0u && (copyRunStartRel + copyRunLen) == rIdx) {
                        ++copyRunLen;
                    } else {
                        flushCopyRun();
                        copyRunStartRel = rIdx;
                        copyRunLen = 1u;
                    }
                };
                const auto writeNullDynamicSlot = [&](UINT relSlot,
                                                      D3D12_CPU_DESCRIPTOR_HANDLE dstVisHandle) noexcept {
                    // DynamicTableLease::~DynamicTableLease skips NULL-scrubbing freed slices,
                    // so failed/uninitialized slots must explicitly overwrite recycled pool slots.
                    if (matchedHeap->nullDescriptor_.ptr != 0u) {
                        device_->CopyDescriptorsSimple(
                            1u, dstVisHandle, matchedHeap->nullDescriptor_,
                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                    if (matchedHeap->HasRawTwinSlot(dynBase + relSlot)) {
                        CopyNullRawTwinToHandle(*matchedHeap, matchedHeap->RawTwinVisibleCpuAt(dynBase + relSlot));
                    }
                };
                for (UINT i = 0u; i < chunkLen; ++i) {
                    chunkStrides[i] = 0u;
                    const UINT relIdx = chunkBase + i;
                    const UINT srcSlot = index + relIdx;
                    if (outResolvedSlotResources != nullptr) {
                        outResolvedSlotResources[relIdx] = nullptr;
                    }
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + relIdx))};
                    const bool isHalfSlot =
                        !halfViewRelSlots.empty() &&
                        IsRelativeSlotHalfView(halfViewRelSlots, relIdx);
                    if (stagingLockCount != 0u && curTokens[i].magic != kCpuMirrorTokenMagic) {
                        flushCopyRun();
                    }
                    if (curTokens[i].magic == kCpuMirrorTokenMagic) {
                        const uint8_t tokenKind = UnpackKind(curTokens[i].kindAndGen);
                        const bool useStagingCache =
                            !isHalfSlot &&
                            (matchedHeap->viewStripes_ && directSigs != nullptr && srcSlot < directSigCount &&
                             tokenKind != kCpuMirrorKindCbv);
                        const uint64_t sig = ComputeCpuMirrorTokenSig(curTokens[i]);
                        const CpuMirrorToken& stagingTok =
                            (rawSourceTokens != nullptr && relIdx < preReadCount)
                                ? rawSourceTokens[relIdx] : curTokens[i];
                        const uint64_t stagingSig =
                            (stagingTok.magic == kCpuMirrorTokenMagic)
                                ? ComputeCpuMirrorTokenSig(stagingTok) : 0ull;
                        if (useStagingCache && stagingSig != 0ull) {
                            const auto stagingMatches = [&]() noexcept {
                                return directSigs[srcSlot].load(std::memory_order_acquire) == stagingSig &&
                                    matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) ==
                                        Heap::kSlotStateNative &&
                                    (!IsPendingRawToken(stagingTok) || !matchedHeap->IsPendingRawDirty(srcSlot));
                            };
                            const bool wasAlreadySynced = stagingMatches();
                            if (!wasAlreadySynced) {
                                flushCopyRun();
                                const UINT64 tSync0 = s_udProfEnabled ? udQpcNow() : 0ull;
                                ++popSyncCalls;
                                ++popSyncDirCalls;
                                (void)SyncDirectMirroredSlot(
                                    *matchedHeap, srcSlot, stagingTok,
                                    /*allowForceCbvRestage=*/false, stagingSig, 0ull,
                                    /*rematerializeIfUninit=*/true);
                                if (s_udProfEnabled) {
                                    const UINT64 dt = udQpcNow() - tSync0;
                                    popSyncTicks += dt;
                                    popSyncDirTicks += dt;
                                }
                            }
                            // Copy the descriptor, its stride, and retain its backing
                            // under the same lock. A later staged write may have another
                            // descriptor type even when this snapshot still needs an SRV.
                            auto& stripe = matchedHeap->ViewStripe(srcSlot);
                            ++popStripeLocks;
                            if (stagingLockCount == stagingLocks.size() ||
                                (copyRunLen != 0u && copyRunStartRel + copyRunLen != relIdx)) {
                                flushCopyRun();
                            }
                            std::unique_lock stripeLock(stripe.mutex, std::defer_lock);
                            if (!stripeLock.try_lock()) {
                                flushCopyRun();
                                stripeLock.lock();
                            }
                            if (stagingMatches()) {
                                const auto found = stripe.views.find(srcSlot);
                                const bool hasStagedView = (found != stripe.views.end() && found->second != nullptr);
                                ID3D12Resource* const stagedRes =
                                    hasStagedView ? found->second->resource.Get() : nullptr;
                                bool hasUavShadow = false;
                                UavShadowEntry stagedShadow{};
                                if (matchedHeap->HasMetaBit(srcSlot) &&
                                    matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                                    std::shared_lock heapLock(matchedHeap->heapMutex_);
                                    const auto uavFound = matchedHeap->uavShadowSlots_.find(srcSlot);
                                    if (uavFound != matchedHeap->uavShadowSlots_.end() &&
                                        uavFound->second.shadowResource) {
                                        hasUavShadow = true;
                                        stagedShadow = uavFound->second;
                                    }
                                }
                                bool stagingAccepted = true;
                                if (completeSrvSnapshot != nullptr) {
                                    const bool expectedResOk =
                                        (expectedSlotResources == nullptr ||
                                         expectedSlotResources[relIdx] == nullptr ||
                                         stagedRes == expectedSlotResources[relIdx]);
                                    const bool dimOk =
                                        !hasStagedView ||
                                        (tokenKind != kCpuMirrorKindDeferredUmaTex) ||
                                        (found->second->srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER);
                                    stagingAccepted = hasStagedView &&
                                        !found->second->unordered &&
                                        stagedRes != nullptr &&
                                        !hasUavShadow &&
                                        expectedResOk &&
                                        dimOk;
                                }
                                if (stagingAccepted) {
                                    if (hasStagedView) {
                                        lease->views_.push_back(found->second);
                                    }
                                    if (hasUavShadow) {
                                        lease->resources_.push_back(stagedShadow.shadowResource);
                                        if (stagedShadow.sourceNativeResource) {
                                            lease->resources_.push_back(stagedShadow.sourceNativeResource);
                                        }
                                        lease->uavShadows_.push_back(std::move(stagedShadow));
                                    }
                                    if (outResolvedSlotResources != nullptr) {
                                        outResolvedSlotResources[relIdx] = stagedRes;
                                    }
                                    const UINT s = matchedHeap->GetSlotEncodedStride(srcSlot);
                                    chunkStrides[i] = s;
                                    if (s != 0u) {
                                        chunkHasNonZeroStride = true;
                                    }
                                    queueStagingCopy(relIdx);
                                    stagingLocks[stagingLockCount++] = std::move(stripeLock);
                                    if (wasAlreadySynced) {
                                        if (tokenKind == kCpuMirrorKindSrv) {
                                            ++chunkSrvHits;
                                        } else if (tokenKind == kCpuMirrorKindUav) {
                                            ++chunkUavHits;
                                        } else if (tokenKind == kCpuMirrorKindLazySrv ||
                                                   tokenKind == kCpuMirrorKindLazyUav ||
                                                   tokenKind == kCpuMirrorKindDeferredUmaTex) {
                                            ++chunkLazyHits;
                                        }
                                    }
                                    continue;
                                }
                            }
                        }
                        {
                            flushCopyRun();
                            const PreRestagedCbvSlot* preCbv = tokenKind == kCpuMirrorKindCbv
                                ? findPreRestagedCbv(preRestagedCbvs, preRestagedCbvCount, relIdx)
                                : nullptr;
                            if (preCbv != nullptr && preCbv->baseSig == sig) {
                                if (!preCbv->valid) {
                                    return recordResolveFailure("lease_cbv_snapshot_failed", E_FAIL);
                                }
                                const UINT64 tSync0 = s_udProfEnabled ? udQpcNow() : 0ull;
                                ++popSyncCalls;
                                ++popSyncCbvCalls;
                                device_->CreateConstantBufferView(&preCbv->desc, dstVis);
                                if (matchedHeap->HasRawTwinSlot(dynBase + relIdx)) {
                                    WriteRawTwinCbvToHandles(
                                        *matchedHeap, &preCbv->desc, {},
                                        matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx));
                                }
                                if (s_udProfEnabled) {
                                    const UINT64 dt = udQpcNow() - tSync0;
                                    popSyncTicks += dt;
                                    popSyncCbvTicks += dt;
                                }
                                cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
                            } else {
                                const UINT64 tSync0 = s_udProfEnabled ? udQpcNow() : 0ull;
                                ++popSyncCalls;
                                if (tokenKind == kCpuMirrorKindCbv) {
                                    ++popSyncCbvCalls;
                                } else {
                                    ++popSyncMatCalls;
                                }
                                ComPtr<ID3D12Resource> retainedRes;
                                ComPtr<ID3D12Resource> retainedCounter;
                                ComPtr<ID3D12Resource> extraRawShadowRes;
                                uint32_t encodedStride = 0u;
                                UavShadowEntry shadowEntry{};
                                const Heap* rawTwinHeap =
                                    matchedHeap->HasRawTwinSlot(dynBase + relIdx) ? matchedHeap : nullptr;
                                const D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis =
                                    rawTwinHeap ? matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx)
                                                : D3D12_CPU_DESCRIPTOR_HANDLE{};
                                const bool matOk = MaterializeCpuMirrorTokenIntoSlot(
                                        curTokens[i], dstVis, D3D12_CPU_DESCRIPTOR_HANDLE{},
                                        retainedRes, retainedCounter, encodedStride, &shadowEntry,
                                        nullptr, isHalfSlot,
                                        rawTwinHeap, dstRawVis, D3D12_CPU_DESCRIPTOR_HANDLE{},
                                        &extraRawShadowRes);
                                if (s_udProfEnabled) {
                                    const UINT64 dt = udQpcNow() - tSync0;
                                    popSyncTicks += dt;
                                    if (tokenKind == kCpuMirrorKindCbv) {
                                        popSyncCbvTicks += dt;
                                    } else {
                                        popSyncMatTicks += dt;
                                    }
                                }
                                if (matOk) {
                                    if (completeSrvSnapshot != nullptr) {
                                        ID3D12Resource* const resolvedSlotRes = retainedRes.Get();
                                        const bool expectedResOk =
                                            (expectedSlotResources == nullptr ||
                                             expectedSlotResources[relIdx] == nullptr ||
                                             resolvedSlotRes == expectedSlotResources[relIdx]);
                                        if (!resolvedSlotRes || retainedCounter != nullptr ||
                                            extraRawShadowRes != nullptr ||
                                            shadowEntry.shadowResource != nullptr ||
                                            !expectedResOk) {
                                            *completeSrvSnapshot = false;
                                        } else if (outResolvedSlotResources != nullptr) {
                                            outResolvedSlotResources[relIdx] = resolvedSlotRes;
                                        }
                                    }
                                    if (retainedRes) {
                                        lease->resources_.push_back(std::move(retainedRes));
                                    }
                                    if (retainedCounter) {
                                        lease->resources_.push_back(std::move(retainedCounter));
                                    }
                                    if (extraRawShadowRes) {
                                        lease->resources_.push_back(std::move(extraRawShadowRes));
                                    }
                                    if (shadowEntry.shadowResource) {
                                        if (shadowEntry.sourceNativeResource) {
                                            lease->resources_.push_back(shadowEntry.sourceNativeResource);
                                        }
                                        lease->uavShadows_.push_back(std::move(shadowEntry));
                                    }
                                    chunkStrides[i] = encodedStride;
                                    if (encodedStride != 0u) {
                                        chunkHasNonZeroStride = true;
                                    }
                                } else if (tokenKind == kCpuMirrorKindCbv) {
                                    return recordResolveFailure("lease_cbv_materialize_failed", E_FAIL);
                                } else if (!IsPendingRawToken(curTokens[i]) &&
                                           tokenKind == kCpuMirrorKindSrv &&
                                           curTokens[i].view.encodedStride != 0u) {
                                    return recordResolveFailure("lease_buffer_srv_materialize_failed", E_FAIL);
                                } else {
                                    if (completeSrvSnapshot) {
                                        *completeSrvSnapshot = false;
                                    }
                                    writeNullDynamicSlot(relIdx, dstVis);
                                    cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                        }
                    } else if (matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) != 0u) {
                        if (completeSrvSnapshot != nullptr) {
                            *completeSrvSnapshot = false;
                        }
                        if (matchedHeap->IsDirty(srcSlot) ||
                            ((matchedHeap->lazySrvCount_.load(std::memory_order_acquire) != 0u ||
                              matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
                             matchedHeap->HasMetaBit(srcSlot))) {
                            flushCopyRun();
                            MaterializeRange(*matchedHeap, srcSlot, 1u);
                        }
                        std::shared_ptr<const NativeView> slotNativeView;
                        if (matchedHeap->viewStripes_) {
                            const uint64_t key =
                                matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                            if (key != 0ull) {
                                auto& stripe = matchedHeap->ViewStripe(srcSlot);
                                std::lock_guard stripeLock(stripe.mutex);
                                const auto found = stripe.views.find(srcSlot);
                                if (found != stripe.views.end() && found->second) {
                                    slotNativeView = found->second;
                                    lease->views_.push_back(found->second);
                                }
                            }
                        }
                        if (matchedHeap->HasMetaBit(srcSlot)) {
                            if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                                std::shared_lock heapLock(matchedHeap->heapMutex_);
                                const auto found = matchedHeap->uavShadowSlots_.find(srcSlot);
                                if (found != matchedHeap->uavShadowSlots_.end() && found->second.shadowResource) {
                                    lease->resources_.push_back(found->second.shadowResource);
                                    if (found->second.sourceNativeResource) {
                                        lease->resources_.push_back(found->second.sourceNativeResource);
                                    }
                                    lease->uavShadows_.push_back(found->second);
                                }
                            }
                            if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
                                if (ID3D12Resource* tagBuf =
                                        lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                                    lease->resources_.emplace_back(tagBuf);
                                }
                            }
                        }
                        bool reinterpretedNativeHalf = false;
                        UINT s = matchedHeap->GetSlotEncodedStride(srcSlot);
                        if (isHalfSlot && slotNativeView && slotNativeView->resource) {
                            HalfViewReinterpretInfo halfInfo{};
                            if (!slotNativeView->unordered) {
                                D3D12_SHADER_RESOURCE_VIEW_DESC twinSrv = slotNativeView->srv;
                                if (TryReinterpretBufferSrvForHalfView(twinSrv, &halfInfo)) {
                                    flushCopyRun();
                                    device_->CreateShaderResourceView(
                                        slotNativeView->resource.Get(), &twinSrv, dstVis);
                                    if (matchedHeap->HasRawTwinSlot(dynBase + relIdx)) {
                                        ComPtr<ID3D12Resource> rawShadowRes;
                                        UavShadowEntry rawShadowEntry{};
                                        WriteRawTwinSrvToHandles(
                                            *matchedHeap, slotNativeView->resource.Get(), &twinSrv, {},
                                            matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx),
                                            &rawShadowRes, &rawShadowEntry);
                                        if (rawShadowRes) {
                                            lease->resources_.push_back(std::move(rawShadowRes));
                                        }
                                        if (rawShadowEntry.shadowResource) {
                                            lease->uavShadows_.push_back(std::move(rawShadowEntry));
                                        }
                                    }
                                    s = halfInfo.encodedStride;
                                    reinterpretedNativeHalf = true;
                                }
                            } else {
                                D3D12_UNORDERED_ACCESS_VIEW_DESC twinUav = slotNativeView->uav;
                                if (TryReinterpretBufferUavForHalfView(twinUav, &halfInfo)) {
                                    flushCopyRun();
                                    device_->CreateUnorderedAccessView(
                                        slotNativeView->resource.Get(),
                                        slotNativeView->counter.Get(), &twinUav, dstVis);
                                    if (matchedHeap->HasRawTwinSlot(dynBase + relIdx)) {
                                        ComPtr<ID3D12Resource> rawShadowRes;
                                        UavShadowEntry rawShadowEntry{};
                                        WriteRawTwinUavToHandles(
                                            *matchedHeap, slotNativeView->resource.Get(), &twinUav, {},
                                            matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx),
                                            &rawShadowRes, &rawShadowEntry);
                                        if (rawShadowRes) {
                                            lease->resources_.push_back(std::move(rawShadowRes));
                                        }
                                        if (rawShadowEntry.shadowResource) {
                                            lease->uavShadows_.push_back(std::move(rawShadowEntry));
                                        }
                                    }
                                    s = halfInfo.encodedStride;
                                    reinterpretedNativeHalf = true;
                                }
                            }
                        }
                        if (!reinterpretedNativeHalf) {
                            queueStagingCopy(relIdx);
                        }
                        chunkStrides[i] = s;
                        if (s != 0u) {
                            chunkHasNonZeroStride = true;
                        }
                    } else {
                        flushCopyRun();
                        writeNullDynamicSlot(relIdx, dstVis);
                        cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                flushCopyRun();
                if (chunkSrvHits != 0ull) {
                    cpuMirrorStats_.srvMirrored.fetch_add(chunkSrvHits, std::memory_order_relaxed);
                }
                if (chunkUavHits != 0ull) {
                    cpuMirrorStats_.uavMirrored.fetch_add(chunkUavHits, std::memory_order_relaxed);
                }
                if (chunkLazyHits != 0ull) {
                    cpuMirrorStats_.lazyMirrored.fetch_add(chunkLazyHits, std::memory_order_relaxed);
                }
                if (!mapped && chunkHasNonZeroStride) {
                    strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                    mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                    if (!mapped) {
                        return recordResolveFailure("lease_stride_buffer_oom", E_OUTOFMEMORY);
                    }
                }
                if (mapped && chunkHasNonZeroStride) {
                    lease->hasNonZeroStride_ = true;
                    for (UINT i = 0u; i < chunkLen; ++i) {
                        const UINT dstSlot = dynBase + chunkBase + i;
                        if (dstSlot < Heap::kLiveStrideTableDwords) {
                            mapped[dstSlot] = chunkStrides[i];
                        }
                    }
                }
            }
        } catch (const std::bad_alloc&) {
            return recordResolveFailure("populate_bad_alloc", E_OUTOFMEMORY);
        }
        if (mapped) {
            if (!strideRes) {
                strideRes = matchedHeap->liveStrideBuffer_.Get();
            }
            if (strideRes) {
                lease->strides_ = strideRes;
            }
        }
        // Canonical pending tokens are an optimization of an existing title
        // snapshot, not authority to reuse a record across resource invalidation.
        if ((snapshotEpoch != 0ull && DirectMirrorCacheEpoch() != snapshotEpoch) ||
            (snapshotInvalidationEpoch != 0ull &&
             vaInvalidationEpoch_.load(std::memory_order_acquire) != snapshotInvalidationEpoch) ||
            ((snapshotEpoch != 0ull || snapshotInvalidationEpoch != 0ull) &&
             completeSrvSnapshot && !*completeSrvSnapshot)) {
            return E_PENDING;
        }
        return publishLease(lease);
    };

    const auto resolveSmallMirroredLease = [&](const CpuMirrorToken* tokens,
                                                const PreRestagedCbvSlot* preCbvs,
                                                UINT preCbvCount,
                                                const char* failureReason) noexcept -> HRESULT {
        if (!outLease || !matchedHeap->dynamicPool_) {
            return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
        }
        auto& pool = *matchedHeap->dynamicPool_;
        const auto tokenCount = static_cast<size_t>(clampedCount);
        const uint64_t epoch = DirectMirrorCacheEpoch();
        const uint64_t invEpoch = vaInvalidationEpoch_.load(std::memory_order_acquire);
        const uint64_t recEvictEpoch = cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire);
        const uint64_t texEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        auto* const store = cpuMirrorStorePtr_.load(std::memory_order_acquire);

        // Read-only SRV tables (including empty/null padding holes, concrete SRVs,
        // already-materialized LazySrvs, DeferredUmaTex views, and already-materialized
        // PendingRaw SRVs resolved without triggering decode) participate in the
        // 256x4 bounded owning reuse cache. CBVs, UAVs, shadows, and half overrides
        // remain excluded.
        std::array<CpuMirrorToken, 256u> canonical;
        std::array<DynamicTableLease::ReuseSlotKey, 256u> slotKeys{};
        std::array<ID3D12Resource*, 256u> expectedRes{};
        std::array<ID3D12Resource*, 256u> resolvedRes{};
        std::vector<ComPtr<ScarlettResource>> keepLazyAlive;
        bool hasCanonicalPending = false;
        bool hasDeferredUmaTex = false;
        bool reusable = clampedCount != 0u && clampedCount <= canonical.size() &&
            preCbvCount == 0u && halfViewRelSlots.empty() &&
            store != nullptr && !pool.srvReuseClosed_.load(std::memory_order_acquire);
        const auto srvDescNeedsRawShadow = [&](const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc) noexcept -> bool {
            if (srvDesc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
                return false;
            }
            UINT64 start = 0ull;
            UINT64 size = 0ull;
            bool needsShadow = false;
            if (matchedHeap->HasRawTwins()) {
                return !TryComputeRawTwinBufferSrvRange(srvDesc, start, size, needsShadow) || needsShadow;
            }
            return TryComputeRawBufferSrvRange(srvDesc, start, size, needsShadow) && needsShadow;
        };
        const auto epochsCurrent = [&]() noexcept -> bool {
            return DirectMirrorCacheEpoch() == epoch &&
                vaInvalidationEpoch_.load(std::memory_order_acquire) == invEpoch &&
                cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire) == recEvictEpoch &&
                (!hasDeferredUmaTex ||
                 deferredTexEvictEpoch_.load(std::memory_order_acquire) == texEvictEpoch);
        };
        if (reusable) {
            for (UINT i = 0u; i < clampedCount; ++i) {
                const auto& token = tokens[i];
                if (token.magic != kCpuMirrorTokenMagic) {
                    if (matchedHeap->initialized_[index + i].load(std::memory_order_acquire) != 0u) {
                        reusable = false;
                        break;
                    }
                    canonical[i] = CpuMirrorToken{};
                    slotKeys[i] = DynamicTableLease::ReuseSlotKey{};
                    expectedRes[i] = nullptr;
                    continue;
                }
                CpuMirrorToken effTok = token;
                std::shared_ptr<const MirrorViewRecord> rec;
                if (IsPendingRawToken(token)) {
                    if (UnpackKind(token.kindAndGen) != kCpuMirrorKindLazySrv ||
                        !ResolvePendingRawToken(token, /*allowMaterialize=*/false, effTok, nullptr, &rec) ||
                        IsPendingRawToken(effTok) || !rec) {
                        reusable = false;
                        break;
                    }
                    hasCanonicalPending = true;
                } else {
                    const uint8_t kind = UnpackKind(token.kindAndGen);
                    if (kind != kCpuMirrorKindSrv &&
                        kind != kCpuMirrorKindLazySrv &&
                        kind != kCpuMirrorKindDeferredUmaTex) {
                        reusable = false;
                        break;
                    }
                    rec = store->Lookup(token.view.recordId, UnpackGen(token.kindAndGen));
                    if (!rec || rec->kind != kind) {
                        reusable = false;
                        break;
                    }
                }
                if (rec->kind == kCpuMirrorKindSrv) {
                    if (!rec->resource || rec->uavShadow.shadowResource ||
                        (!rec->useDefaultDesc && srvDescNeedsRawShadow(rec->srv))) {
                        reusable = false;
                        break;
                    }
                    expectedRes[i] = rec->resource.Get();
                } else if (rec->kind == kCpuMirrorKindLazySrv) {
                    if (!rec->lazyHandle || rec->uavShadow.shadowResource) {
                        reusable = false;
                        break;
                    }
                    ComPtr<ScarlettResource> sr = rec->lazyHandle->AcquireStrong();
                    ID3D12Resource* const nativeRes = sr ? sr->NativeResourceIfMaterialized() : nullptr;
                    if (!nativeRes ||
                        rec->resolvedLazySrvState.load(std::memory_order_acquire) != 2u ||
                        rec->resolvedLazySrvExpectedNative != nativeRes ||
                        rec->resolvedLazySrvNeedsUnalignedShadow ||
                        (!rec->resolvedLazySrvUseDefault && srvDescNeedsRawShadow(rec->resolvedLazySrvDesc))) {
                        reusable = false;
                        break;
                    }
                    try {
                        keepLazyAlive.push_back(std::move(sr));
                    } catch (const std::bad_alloc&) {
                        reusable = false;
                        break;
                    }
                    expectedRes[i] = nativeRes;
                } else if (rec->kind == kCpuMirrorKindDeferredUmaTex) {
                    if (!rec->deferredUmaTex) {
                        reusable = false;
                        break;
                    }
                    expectedRes[i] = nullptr;
                    hasDeferredUmaTex = true;
                } else {
                    reusable = false;
                    break;
                }
                canonical[i] = effTok;
                slotKeys[i].recordId = effTok.view.recordId;
                slotKeys[i].kindAndGen = effTok.kindAndGen;
                slotKeys[i].encodedStride = effTok.view.encodedStride;
                slotKeys[i].reserved = 0u;
                slotKeys[i].contentHash = effTok.view.contentHash;
            }
            reusable = reusable && epochsCurrent();
        }
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        size_t setIdx = 0u;
        if (reusable) {
            cpuMirrorStats_.srvTableReuseCandidates.fetch_add(1ull, std::memory_order_relaxed);
            if (hasCanonicalPending) {
                cpuMirrorStats_.pendingSrvTableCandidates.fetch_add(1ull, std::memory_order_relaxed);
            }
            // Full 128-bit digest across all slot keys (including null hole positions).
            digestLo = SplitMix64(uint64_t{clampedCount} ^ 0x243F6A8885A308D3ull);
            digestHi = SplitMix64(uint64_t{clampedCount} ^ 0x13198A2E03707344ull);
            for (UINT i = 0u; i < clampedCount; ++i) {
                const auto& k = slotKeys[i];
                const uint64_t w0 = (uint64_t{k.recordId} << 32u) | uint64_t{k.kindAndGen};
                const uint64_t w1 = (uint64_t{k.encodedStride} << 32u) | uint64_t{i};
                const uint64_t w2 = k.contentHash;
                digestLo = SplitMix64(digestLo ^ w0);
                digestHi = SplitMix64(digestHi ^ w1);
                digestLo = SplitMix64(digestLo ^ w2);
                digestHi = SplitMix64(digestHi ^ std::rotl(w0 ^ w2, 23));
            }
            setIdx = static_cast<size_t>((digestLo ^ (digestHi >> 17u)) & (DynamicTablePool::kSrvReuseSetCount - 1u));
            const size_t keyBytes = tokenCount * sizeof(DynamicTableLease::ReuseSlotKey);
            ComPtr<DynamicTableLease> existing;
            if (pool.srvReuseEntryCount_.load(std::memory_order_acquire) != 0u) {
                std::lock_guard poolLock(pool.mutex);
                if (pool.reusableSrvSets_) {
                    auto& set = (*pool.reusableSrvSets_)[setIdx];
                    for (auto& way : set.ways) {
                        if (!way.keepAlive || !way.lease) {
                            continue;
                        }
                        if (way.digestLo != digestLo || way.digestHi != digestHi ||
                            way.directMirrorEpoch != epoch ||
                            way.invalidationEpoch != invEpoch ||
                            way.count != clampedCount) {
                            continue;
                        }
                        auto* const cached = way.lease;
                        if (cached->reuseSlotKeys_.size() == tokenCount &&
                            std::memcmp(cached->reuseSlotKeys_.data(), slotKeys.data(), keyBytes) == 0 &&
                            epochsCurrent()) {
                            way.lastUse = ++pool.srvReuseClock_;
                            cached->AddRef();
                            existing.Attach(cached);
                            break;
                        }
                    }
                }
            }
            if (existing && existing->reuseSlotResources_.size() == tokenCount) {
                bool recordsMatch = true;
                for (UINT i = 0u; i < clampedCount; ++i) {
                    if (slotKeys[i].kindAndGen == 0u) {
                        if (existing->reuseSlotResources_[i] != nullptr) {
                            recordsMatch = false;
                            break;
                        }
                    } else if (expectedRes[i] != nullptr) {
                        if (existing->reuseSlotResources_[i] != expectedRes[i]) {
                            recordsMatch = false;
                            break;
                        }
                    } else {
                        const auto record = store->Lookup(
                            slotKeys[i].recordId, UnpackGen(slotKeys[i].kindAndGen));
                        if (!record || existing->reuseSlotResources_[i] == nullptr) {
                            recordsMatch = false;
                            break;
                        }
                    }
                }
                if (recordsMatch && epochsCurrent()) {
                    pool.srvReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                    cpuMirrorStats_.srvTableReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                    if (hasCanonicalPending) {
                        cpuMirrorStats_.pendingSrvTableReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    return publishLease(existing);
                }
            }
        }

        const UINT maxPinnedSlots = pool.MaxReusePinnedSlots();
        const bool canCacheInsert = reusable &&
            pool.AllowsSrvReuseCache() &&
            clampedCount <= maxPinnedSlots;
        auto lease = leaseExactCbvTable(clampedCount, /*fromHighEnd=*/canCacheInsert);
        if (!lease) {
            return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
        }
        bool completeSnapshot = true;
        const bool useCanonical = reusable && hasCanonicalPending;
        const HRESULT hr = populateMirroredLease(
            lease, clampedCount, useCanonical ? canonical.data() : tokens,
            clampedCount, preCbvs, preCbvCount,
            reusable ? &completeSnapshot : nullptr,
            useCanonical ? epoch : 0ull,
            useCanonical ? tokens : nullptr,
            reusable ? expectedRes.data() : nullptr,
            reusable ? resolvedRes.data() : nullptr,
            useCanonical ? invEpoch : 0ull);
        if (FAILED(hr) && useCanonical) {
            // The candidate was never published. Discard it and resolve the
            // original title tokens through the existing conservative path.
            lease.Reset();
            lease = leaseExactCbvTable(clampedCount);
            if (!lease) {
                return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
            }
            return populateMirroredLease(
                lease, clampedCount, tokens, clampedCount, preCbvs, preCbvCount);
        }
        if (SUCCEEDED(hr) && canCacheInsert && completeSnapshot &&
            (*outLease)->UavShadows().empty() && epochsCurrent()) {
            uint64_t bloom = 0ull;
            bool slotResourcesValid = true;
            for (UINT i = 0u; i < clampedCount; ++i) {
                if (slotKeys[i].kindAndGen == 0u) {
                    if (resolvedRes[i] != nullptr) {
                        slotResourcesValid = false;
                        break;
                    }
                } else {
                    if (resolvedRes[i] == nullptr) {
                        slotResourcesValid = false;
                        break;
                    }
                    bloom |= DynamicTablePool::ResourceBloomMask(resolvedRes[i]);
                }
            }
            if (slotResourcesValid) {
                auto& snapshot = *outLease->Get();
                try {
                    snapshot.reuseSlotKeys_.assign(slotKeys.data(), slotKeys.data() + tokenCount);
                    snapshot.reuseSlotResources_.assign(resolvedRes.data(), resolvedRes.data() + tokenCount);
                    ComPtr<IUnknown> cacheKeepAlive(static_cast<IUnknown*>(&snapshot));
                    std::array<ComPtr<IUnknown>, 64u> retired{};
                    size_t retiredCount = 0u;
                    bool triggerLowHeadroomClear = false;
                    {
                        std::lock_guard poolLock(pool.mutex);
                        const bool poolHealthy = !pool.srvReuseClosed_.load(std::memory_order_acquire) &&
                            pool.freeCount.load(std::memory_order_relaxed) >= pool.MinFreeSlotsForReuse() &&
                            clampedCount <= maxPinnedSlots &&
                            epochsCurrent();
                        if (poolHealthy) {
                            if (!pool.reusableSrvSets_) {
                                auto* sets = new (std::nothrow)
                                    std::array<DynamicTablePool::SrvReuseSet, DynamicTablePool::kSrvReuseSetCount>{};
                                if (sets) {
                                    pool.reusableSrvSets_.reset(sets);
                                }
                            }
                            if (pool.reusableSrvSets_) {
                                auto& set = (*pool.reusableSrvSets_)[setIdx];
                                size_t victimWay = DynamicTablePool::kSrvReuseWays;
                                size_t emptyWay = DynamicTablePool::kSrvReuseWays;
                                size_t staleWay = DynamicTablePool::kSrvReuseWays;
                                size_t lruWay = 0u;
                                uint64_t lruUse = UINT64_MAX;
                                const size_t keyBytes = tokenCount * sizeof(DynamicTableLease::ReuseSlotKey);
                                for (size_t w = 0u; w < DynamicTablePool::kSrvReuseWays; ++w) {
                                    const auto& way = set.ways[w];
                                    if (!way.keepAlive || !way.lease) {
                                        if (emptyWay == DynamicTablePool::kSrvReuseWays) {
                                            emptyWay = w;
                                        }
                                        continue;
                                    }
                                    if (way.digestLo == digestLo && way.digestHi == digestHi &&
                                        way.directMirrorEpoch == epoch &&
                                        way.invalidationEpoch == invEpoch &&
                                        way.count == clampedCount &&
                                        way.lease->reuseSlotKeys_.size() == tokenCount &&
                                        std::memcmp(way.lease->reuseSlotKeys_.data(), slotKeys.data(), keyBytes) == 0) {
                                        victimWay = w;
                                        break;
                                    }
                                    if ((way.directMirrorEpoch != epoch || way.invalidationEpoch != invEpoch) &&
                                        staleWay == DynamicTablePool::kSrvReuseWays) {
                                        staleWay = w;
                                    }
                                    if (way.lastUse < lruUse) {
                                        lruUse = way.lastUse;
                                        lruWay = w;
                                    }
                                }
                                if (victimWay == DynamicTablePool::kSrvReuseWays) {
                                    if (emptyWay < DynamicTablePool::kSrvReuseWays) {
                                        victimWay = emptyWay;
                                    } else if (staleWay < DynamicTablePool::kSrvReuseWays) {
                                        victimWay = staleWay;
                                    } else {
                                        victimWay = lruWay;
                                    }
                                }
                                UINT curPinned = pool.srvReusePinnedSlots_.load(std::memory_order_relaxed);
                                UINT curEntries = pool.srvReuseEntryCount_.load(std::memory_order_relaxed);
                                auto& targetWay = set.ways[victimWay];
                                if (targetWay.keepAlive) {
                                    curPinned = (curPinned > targetWay.count) ? (curPinned - targetWay.count) : 0u;
                                    curEntries = (curEntries > 0u) ? (curEntries - 1u) : 0u;
                                    retired[retiredCount++] = std::move(targetWay.keepAlive);
                                    targetWay = {};
                                }
                                // Enforce the 15% pinned-slot ceiling across all sets by
                                // evicting stale or globally oldest entries into retired[].
                                while (curPinned + clampedCount > maxPinnedSlots &&
                                       retiredCount < retired.size()) {
                                    size_t evictSet = DynamicTablePool::kSrvReuseSetCount;
                                    size_t evictWay = DynamicTablePool::kSrvReuseWays;
                                    uint64_t oldestUse = UINT64_MAX;
                                    bool foundStale = false;
                                    for (size_t s = 0u; s < DynamicTablePool::kSrvReuseSetCount; ++s) {
                                        const auto& candSet = (*pool.reusableSrvSets_)[s];
                                        for (size_t w = 0u; w < DynamicTablePool::kSrvReuseWays; ++w) {
                                            const auto& cand = candSet.ways[w];
                                            if (!cand.keepAlive) {
                                                continue;
                                            }
                                            const bool isStale =
                                                (cand.directMirrorEpoch != epoch || cand.invalidationEpoch != invEpoch);
                                            if (isStale) {
                                                evictSet = s;
                                                evictWay = w;
                                                foundStale = true;
                                                break;
                                            }
                                            if (cand.lastUse < oldestUse) {
                                                oldestUse = cand.lastUse;
                                                evictSet = s;
                                                evictWay = w;
                                            }
                                        }
                                        if (foundStale) {
                                            break;
                                        }
                                    }
                                    if (evictSet >= DynamicTablePool::kSrvReuseSetCount) {
                                        break;
                                    }
                                    auto& ev = (*pool.reusableSrvSets_)[evictSet].ways[evictWay];
                                    curPinned = (curPinned > ev.count) ? (curPinned - ev.count) : 0u;
                                    curEntries = (curEntries > 0u) ? (curEntries - 1u) : 0u;
                                    retired[retiredCount++] = std::move(ev.keepAlive);
                                    ev = {};
                                }
                                if (curPinned + clampedCount <= maxPinnedSlots) {
                                    targetWay.keepAlive = std::move(cacheKeepAlive);
                                    targetWay.lease = &snapshot;
                                    targetWay.digestLo = digestLo;
                                    targetWay.digestHi = digestHi;
                                    targetWay.directMirrorEpoch = epoch;
                                    targetWay.invalidationEpoch = invEpoch;
                                    targetWay.resourceBloom = bloom;
                                    targetWay.lastUse = ++pool.srvReuseClock_;
                                    targetWay.count = clampedCount;
                                    curPinned += clampedCount;
                                    ++curEntries;
                                }
                                pool.srvReusePinnedSlots_.store(curPinned, std::memory_order_release);
                                pool.srvReuseEntryCount_.store(curEntries, std::memory_order_release);
                            }
                        } else if (pool.freeCount.load(std::memory_order_relaxed) < pool.MinFreeSlotsForReuse() &&
                                   pool.srvReuseEntryCount_.load(std::memory_order_relaxed) != 0u) {
                            triggerLowHeadroomClear = true;
                        }
                    }
                    // Release any uncached/evicted ComPtrs strictly outside pool.mutex.
                    cacheKeepAlive.Reset();
                    for (size_t r = 0u; r < retiredCount; ++r) {
                        retired[r].Reset();
                    }
                    if (triggerLowHeadroomClear) {
                        pool.ClearReusableSrvCache();
                    }
                } catch (const std::bad_alloc&) {
                    // The caller already owns the populated table.
                }
            }
        }
        return hr;
    };

    const auto syncDirectMirroredRange = [&](UINT syncCount,
                                             const PreRestagedCbvSlot* preRestagedCbvs,
                                             UINT preRestagedCbvCount,
                                             const CpuMirrorToken* snapshot = nullptr,
                                             UINT snapshotCount = 0u,
                                             bool rematerializeSnapshot = false) noexcept -> bool {
        auto* const sigs = matchedHeap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
        const UINT sigCount = sigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        bool anySynced = false;
        const auto sync = [&](const CpuMirrorToken& tok, UINT relative) noexcept {
            const UINT slot = index + relative;
            const uint64_t current = slot < sigCount
                ? sigs[slot].load(std::memory_order_acquire) : 0ull;
            if (tok.magic != kCpuMirrorTokenMagic) {
                if (current != 0ull && SyncDirectMirroredSlot(*matchedHeap, slot, tok, false)) {
                    anySynced = true;
                }
                return true;
            }
            const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
            if (const auto* pre = findPreRestagedCbv(preRestagedCbvs, preRestagedCbvCount, relative)) {
                if (!pre->valid) {
                    return true;
                }
                const auto status = syncDirectPreRestagedCbv(
                    slot, *pre, pre->sig ? pre->sig : sig, pre->baseSig ? pre->baseSig : sig);
                anySynced |= status == DirectCbvSyncStatus::Synced;
                return status != DirectCbvSyncStatus::Conflict;
            }
            const uint8_t slotState =
                matchedHeap->initialized_[slot].load(std::memory_order_acquire);
            const bool rematerialize = rematerializeSnapshot || requireFullSpan ||
                slotState == Heap::kSlotStateLazyPlaceholder ||
                current == ComputeEvictedTokenSig(sig);
            if (IsTokenSigMatched(tok, sig, current) &&
                (!rematerialize || slotState == Heap::kSlotStateNative)) {
                return true;
            }
            anySynced |= SyncDirectMirroredSlot(*matchedHeap, slot, tok, false, sig, 0ull, rematerialize);
            return true;
        };

        std::array<CpuMirrorToken, 128u> chunk;
        bool ok = true;
        for (UINT off = 0u; off < syncCount && ok;) {
            const bool useSnapshot = off < snapshotCount;
            const UINT available = useSnapshot ? snapshotCount - off : static_cast<UINT>(chunk.size());
            const UINT length = (std::min)(available, syncCount - off);
            if (!useSnapshot && !ReadCpuMirrorTokenRange(*matchedHeap, index + off, length, chunk.data())) {
                ok = false;
                break;
            }
            const auto* tokens = useSnapshot ? snapshot + off : chunk.data();
            for (UINT i = 0u; i < length; ++i) {
                if (!sync(tokens[i], off + i)) {
                    ok = false;
                    break;
                }
            }
            off += length;
        }
        if (anySynced) {
            cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
        }
        return ok;
    };

    const auto syncWideMirroredTable = [&](UINT syncCount) noexcept -> std::optional<HRESULT> {
        std::array<CpuMirrorToken, 64u> peekTokens{};
        std::array<PreRestagedCbvSlot, 64u> peekCbvs{};
        UINT tokenCount = 0u;
        UINT cbvCount = 0u;
        UINT populatedEnd = 0u;
        bool directSafe = true;
        if (index > 0u && !requireFullSpan && matchedHeap->dynamicPool_ && outLease) {
            const UINT count = descriptor_bridge_detail::AvailableTableSpan(
                index, (std::min)(clampedCount, static_cast<UINT>(peekTokens.size())),
                matchedHeap->cpuRanges_[0].count);
            if (count && ReadCpuMirrorTokenRange(*matchedHeap, index, count, peekTokens.data())) {
                tokenCount = count;
                bool hasCbv = false;
                for (UINT i = 0u; i < count; ++i) {
                    const auto& token = peekTokens[i];
                    if (token.magic == kCpuMirrorTokenMagic) {
                        populatedEnd = i + 1u;
                        hasCbv |= IsRestageableCbvToken(token);
                    }
                }
                directSafe = !hasCbv || (count <= syncCount && tryPrepareDirectCbvs(
                    peekTokens.data(), count, 0u, peekCbvs.data(),
                    static_cast<UINT>(peekCbvs.size()), cbvCount));
            }
        }
        if (directSafe && syncDirectMirroredRange(
                syncCount, peekCbvs.data(), cbvCount, peekTokens.data(), tokenCount)) {
            return std::nullopt;
        }
        if (!outLease) {
            return recordResolveFailure("wide_direct_sync_failed", E_FAIL);
        }
        const UINT conflictSpan = requireFullSpan ? clampedCount :
            (std::min)(clampedCount, (std::max)(requiredSpan, populatedEnd ? populatedEnd : 64u));
        UINT leasedCount = 0u;
        auto lease = leaseWithProgressiveCap(conflictSpan, leasedCount);
        if (!lease) {
            return recordResolveFailure("wide_cbv_conflict_oom", E_OUTOFMEMORY);
        }
        return populateMirroredLease(lease, leasedCount, peekTokens.data(), tokenCount,
            peekCbvs.data(), cbvCount);
    };

    if (!halfViewRelSlots.empty() &&
        matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        const bool useMirror =
            cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            matchedHeap->mirrorXboxCpu_ &&
            matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken);
        CpuMirrorRecordStore* const mirrorStore =
            useMirror ? cpuMirrorStorePtr_.load(std::memory_order_acquire) : nullptr;
        bool needsHalfViewLease = false;
        UINT requiredHalfLeaseSpan = clampedCount;
        for (const uint32_t relIdx : halfViewRelSlots) {
            const UINT srcSlot = index + relIdx;
            bool slotNeedsTwin = false;
            if (useMirror && srcSlot < matchedHeap->cpuRanges_[0].count) {
                CpuMirrorToken tok{};
                const bool tokReadOk = ReadCpuMirrorSlotToken(*matchedHeap, srcSlot, tok);
                if (tokReadOk && tok.magic == kCpuMirrorTokenMagic) {
                    CpuMirrorToken effTok = tok;
                    bool tokValid = true;
                    if (IsPendingRawToken(tok)) {
                        tokValid = ResolvePendingRawToken(tok, true, effTok, nullptr) &&
                                   effTok.magic == kCpuMirrorTokenMagic;
                    }
                    if (tokValid && mirrorStore) {
                        const uint8_t kind = UnpackKind(effTok.kindAndGen);
                        const uint32_t gen = UnpackGen(effTok.kindAndGen);
                        if (gen != 0u &&
                            (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindUav ||
                             kind == kCpuMirrorKindLazySrv || kind == kCpuMirrorKindLazyUav)) {
                            const auto rec = mirrorStore->Lookup(effTok.view.recordId, gen);
                            if (rec && rec->kind == kind && !rec->useDefaultDesc) {
                                if (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindLazySrv) {
                                    D3D12_SHADER_RESOURCE_VIEW_DESC probeSrv = rec->srv;
                                    slotNeedsTwin = TryReinterpretBufferSrvForHalfView(probeSrv);
                                } else {
                                    D3D12_UNORDERED_ACCESS_VIEW_DESC probeUav = rec->uav;
                                    slotNeedsTwin = TryReinterpretBufferUavForHalfView(probeUav);
                                }
                            }
                        }
                    }
                }
            }
            if (!slotNeedsTwin && matchedHeap->viewStripes_) {
                const uint64_t key =
                    matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                if (key != 0ull) {
                    auto& stripe = matchedHeap->ViewStripe(srcSlot);
                    std::lock_guard stripeLock(stripe.mutex);
                    const auto found = stripe.views.find(srcSlot);
                    if (found != stripe.views.end() && found->second && found->second->resource) {
                        if (!found->second->unordered) {
                            D3D12_SHADER_RESOURCE_VIEW_DESC probeSrv = found->second->srv;
                            slotNeedsTwin = TryReinterpretBufferSrvForHalfView(probeSrv);
                        } else {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC probeUav = found->second->uav;
                            slotNeedsTwin = TryReinterpretBufferUavForHalfView(probeUav);
                        }
                    }
                }
            }
            if (slotNeedsTwin) {
                needsHalfViewLease = true;
                if (relIdx + 1u > requiredHalfLeaseSpan) {
                    requiredHalfLeaseSpan = (std::min)(logicalRemaining, relIdx + 1u);
                }
            }
        }
        if (needsHalfViewLease) {
            if (!matchedHeap->dynamicPool_ || !outLease) {
                return recordResolveFailure("half_view_no_lease", E_OUTOFMEMORY);
            }
            if (requiredHalfLeaseSpan > matchedHeap->dynamicPool_->capacity) {
                return recordResolveFailure("half_view_span_too_large", E_OUTOFMEMORY);
            }
            ComPtr<DynamicTableLease> halfLease =
                LeaseDynamicViews(*matchedHeap, requiredHalfLeaseSpan, /*allowPressureDrain=*/false);
            if (!halfLease) {
                failedPoolLeaseReq = requiredHalfLeaseSpan;
                return recordResolveFailure("half_view_lease_oom", E_OUTOFMEMORY, requiredHalfLeaseSpan);
            }
            if (useMirror) {
                return populateMirroredLease(halfLease, requiredHalfLeaseSpan, nullptr, 0u);
            }
            MaterializeRange(*matchedHeap, index, requiredHalfLeaseSpan);
            const UINT dynBase = halfLease->BaseIndex();
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVisBase{
                static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase))};
            device_->CopyDescriptorsSimple(
                requiredHalfLeaseSpan, dstVisBase, matchedHeap->CpuAt(index),
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (matchedHeap->HasRawTwins() && matchedHeap->HasRawTwinStaging() &&
                matchedHeap->HasRawTwinSlot(dynBase + requiredHalfLeaseSpan - 1u)) {
                device_->CopyDescriptorsSimple(
                    requiredHalfLeaseSpan,
                    matchedHeap->RawTwinVisibleCpuAt(dynBase),
                    matchedHeap->RawTwinStagingCpuAt(index),
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            bool anyNonZeroStride = false;
            std::vector<uint32_t> leaseStrides;
            try {
                leaseStrides.resize(requiredHalfLeaseSpan, 0u);
                for (UINT i = 0u; i < requiredHalfLeaseSpan; ++i) {
                    const UINT srcSlot = index + i;
                    std::shared_ptr<const NativeView> slotView;
                    if (matchedHeap->viewStripes_) {
                        const uint64_t key =
                            matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                        if (key != 0ull) {
                            auto& stripe = matchedHeap->ViewStripe(srcSlot);
                            std::lock_guard stripeLock(stripe.mutex);
                            const auto found = stripe.views.find(srcSlot);
                            if (found != stripe.views.end() && found->second) {
                                slotView = found->second;
                                halfLease->views_.push_back(found->second);
                            }
                        }
                    }
                    UINT strideVal = matchedHeap->GetSlotEncodedStride(srcSlot);
                    if (IsRelativeSlotHalfView(halfViewRelSlots, i) &&
                        slotView && slotView->resource) {
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstSlot{
                            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + i))};
                        HalfViewReinterpretInfo halfInfo{};
                        if (!slotView->unordered) {
                            D3D12_SHADER_RESOURCE_VIEW_DESC twinSrv = slotView->srv;
                            if (TryReinterpretBufferSrvForHalfView(twinSrv, &halfInfo)) {
                                device_->CreateShaderResourceView(
                                    slotView->resource.Get(), &twinSrv, dstSlot);
                                if (matchedHeap->HasRawTwinSlot(dynBase + i)) {
                                    ComPtr<ID3D12Resource> rawShadowRes;
                                    UavShadowEntry rawShadowEntry{};
                                    WriteRawTwinSrvToHandles(
                                        *matchedHeap, slotView->resource.Get(), &twinSrv, {},
                                        matchedHeap->RawTwinVisibleCpuAt(dynBase + i),
                                        &rawShadowRes, &rawShadowEntry);
                                    if (rawShadowRes) {
                                        halfLease->resources_.push_back(std::move(rawShadowRes));
                                    }
                                    if (rawShadowEntry.shadowResource) {
                                        halfLease->uavShadows_.push_back(std::move(rawShadowEntry));
                                    }
                                }
                                strideVal = halfInfo.encodedStride;
                            }
                        } else {
                            D3D12_UNORDERED_ACCESS_VIEW_DESC twinUav = slotView->uav;
                            if (TryReinterpretBufferUavForHalfView(twinUav, &halfInfo)) {
                                device_->CreateUnorderedAccessView(
                                    slotView->resource.Get(), slotView->counter.Get(),
                                    &twinUav, dstSlot);
                                if (matchedHeap->HasRawTwinSlot(dynBase + i)) {
                                    ComPtr<ID3D12Resource> rawShadowRes;
                                    UavShadowEntry rawShadowEntry{};
                                    WriteRawTwinUavToHandles(
                                        *matchedHeap, slotView->resource.Get(), &twinUav, {},
                                        matchedHeap->RawTwinVisibleCpuAt(dynBase + i),
                                        &rawShadowRes, &rawShadowEntry);
                                    if (rawShadowRes) {
                                        halfLease->resources_.push_back(std::move(rawShadowRes));
                                    }
                                    if (rawShadowEntry.shadowResource) {
                                        halfLease->uavShadows_.push_back(std::move(rawShadowEntry));
                                    }
                                }
                                strideVal = halfInfo.encodedStride;
                            }
                        }
                    }
                    leaseStrides[i] = strideVal;
                    if (strideVal != 0u) {
                        anyNonZeroStride = true;
                    }
                }
                if (matchedHeap->HasAnyMetaBitInRange(index, requiredHalfLeaseSpan)) {
                    if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                        std::shared_lock heapLock(matchedHeap->heapMutex_);
                        for (UINT i = 0u; i < requiredHalfLeaseSpan; ++i) {
                            const UINT srcSlot = index + i;
                            if (!matchedHeap->HasMetaBit(srcSlot)) {
                                continue;
                            }
                            const auto found = matchedHeap->uavShadowSlots_.find(srcSlot);
                            if (found != matchedHeap->uavShadowSlots_.end() &&
                                found->second.shadowResource) {
                                halfLease->resources_.push_back(found->second.shadowResource);
                                if (found->second.sourceNativeResource) {
                                    halfLease->resources_.push_back(found->second.sourceNativeResource);
                                }
                                halfLease->uavShadows_.push_back(found->second);
                            }
                        }
                    }
                    if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
                        if (ID3D12Resource* tagBuf =
                                lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                            halfLease->resources_.emplace_back(tagBuf);
                        }
                    }
                }
            } catch (const std::bad_alloc&) {
                return recordResolveFailure("half_view_bad_alloc", E_OUTOFMEMORY);
            }
            uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
            ID3D12Resource* strideRes = nullptr;
            if (!mapped && anyNonZeroStride) {
                strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                if (!mapped) {
                    return recordResolveFailure("half_view_stride_buffer_oom", E_OUTOFMEMORY);
                }
            }
            if (mapped) {
                if (anyNonZeroStride) {
                    halfLease->hasNonZeroStride_ = true;
                    for (UINT i = 0u; i < requiredHalfLeaseSpan; ++i) {
                        const UINT dstSlot = dynBase + i;
                        if (dstSlot < Heap::kLiveStrideTableDwords) {
                            mapped[dstSlot] = leaseStrides[i];
                        }
                    }
                }
                if (!strideRes) {
                    strideRes = matchedHeap->liveStrideBuffer_.Get();
                }
                if (strideRes) {
                    halfLease->strides_ = strideRes;
                }
            }
            return publishLease(halfLease);
        }
    }

    if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
        matchedHeap->mirrorXboxCpu_ &&
        matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
        if (requireCbvSnapshot && clampedCount > 256u) {
            const bool canWideDirectCheck =
                (requireFullSpan && clampedCount <= 4096u &&
                 index < directLimit && clampedCount <= directLimit - index);
            if (requireFullSpan || (clampedCount <= 1024u && index >= directLimit)) {
                bool wideNeedsLease = !canWideDirectCheck;
                std::array<PreRestagedCbvSlot, 64u> widePreCbvs{};
                UINT widePreCbvCount = 0u;
                if (!wideNeedsLease) {
                    std::array<CpuMirrorToken, 256u> scanChunk{};
                    bool scanOk = true;
                    for (UINT off = 0u; off < clampedCount && !wideNeedsLease; off += 256u) {
                        const UINT n = (std::min)(256u, clampedCount - off);
                        if (!ReadCpuMirrorTokenRange(*matchedHeap, index + off, n, scanChunk.data())) {
                            scanOk = false;
                            break;
                        }
                        if (!tryPrepareDirectCbvs(
                                scanChunk.data(), n, off,
                                widePreCbvs.data(), static_cast<UINT>(widePreCbvs.size()),
                                widePreCbvCount)) {
                            wideNeedsLease = true;
                        }
                    }
                    if (scanOk && !wideNeedsLease) {
                        if (syncDirectMirroredRange(
                                clampedCount, widePreCbvs.data(), widePreCbvCount)) {
                            return returnDirectVisible(clampedCount);
                        }
                        wideNeedsLease = true;
                    }
                    if (!scanOk) {
                        wideNeedsLease = true;
                    }
                }
                if (outLease) {
                    if (auto lease = leaseExactCbvTable(clampedCount)) {
                        return populateMirroredLease(
                            lease, clampedCount, nullptr, 0u, widePreCbvs.data(), widePreCbvCount);
                    }
                }
                if (requireFullSpan) {
                    return recordResolveFailure("cbv_wide_exact_oom", E_OUTOFMEMORY, clampedCount);
                }
            }
            if (!matchedHeap->dynamicPool_ || !outLease) {
                return recordResolveFailure("cbv_no_dynpool_overflow", E_OUTOFMEMORY);
            }
            if (index < directLimit) {
                const UINT syncCount = (std::min)(clampedCount, directLimit - index);
                if (const auto result = syncWideMirroredTable(syncCount)) {
                    return *result;
                }
                if (syncCount >= requiredSpan) {
                    return returnDirectVisible(syncCount);
                }
            }
            UINT leasedCount = 0u;
            ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(clampedCount, leasedCount);
            if (lease && leasedCount > 0u) {
                return populateMirroredLease(lease, leasedCount, nullptr, 0u);
            }
            return recordResolveFailure("cbv_wide_overflow_oom", E_OUTOFMEMORY);
        }
        if (clampedCount <= 256u) {
            std::array<CpuMirrorToken, 256u> tokens{};
            const bool readOk = ReadCpuMirrorTokenRange(
                *matchedHeap, index, clampedCount, tokens.data());
            if (readOk) {
                bool hasCbvToken = false;
                for (UINT i = 0u; i < clampedCount; ++i) {
                    if (tokens[i].magic == kCpuMirrorTokenMagic) {
                        if (UnpackKind(tokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                            tokens[i].cbv.titleAddr != 0ull) {
                            hasCbvToken = true;
                            break;
                        }
                    }
                }
                const bool overflowsDirect = (index >= directLimit || clampedCount > directLimit - index);
                const bool needCbvCheck = hasCbvToken && !(requireFullSpan && !requireCbvSnapshot);
                std::array<PreRestagedCbvSlot, 64u> smallPreCbvs{};
                UINT smallPreCbvCount = 0u;
                bool needsDynamicLease = overflowsDirect;
                if (!needsDynamicLease && needCbvCheck) {
                    needsDynamicLease = !tryPrepareDirectCbvs(
                        tokens.data(), clampedCount, 0u,
                        smallPreCbvs.data(), static_cast<UINT>(smallPreCbvs.size()),
                        smallPreCbvCount);
                }
                // Only lease a dynamic snapshot slice when the table overflows directLimit
                // or contains a CBV whose staged contents diverged from CreateConstantBufferView.
                // Tables inside [0 .. directLimit) with unchanged CBVs stay 1:1 direct-visible.
                if (needsDynamicLease) {
                    // A changed CBV payload requires a separate descriptor snapshot.
                    // A straddling table likewise requires one contiguous leased range.
                    return resolveSmallMirroredLease(
                        tokens.data(), smallPreCbvs.data(), smallPreCbvCount,
                        !overflowsDirect ? "small_cbv_conflict_oom"
                            : hasCbvToken ? "small_cbv_overflow_oom" : "small_overflow_oom");
                }
                if (!syncDirectMirroredRange(
                        clampedCount, smallPreCbvs.data(), smallPreCbvCount, tokens.data(), clampedCount, true)) {
                    return resolveSmallMirroredLease(tokens.data(), smallPreCbvs.data(),
                        smallPreCbvCount, "small_cbv_conflict_oom");
                }
                return returnDirectVisible(clampedCount);
            }
            return recordResolveFailure("small_mirror_unreadable", E_FAIL);
        } else if (index < directLimit) {
            const UINT syncCount = (std::min)(clampedCount, directLimit - index);
            if (const auto result = syncWideMirroredTable(syncCount)) {
                return *result;
            }
            // Unbounded or large bindless tables starting inside the direct-visible heap
            // should stay direct-visible rather than leasing thousands of dynamicPool_ slots.
            const UINT poolCap = matchedHeap->dynamicPool_ ? matchedHeap->dynamicPool_->capacity : 0u;
            if (clampedCount <= syncCount ||
                (!requireFullSpan && syncCount >= (std::max)(requiredSpan, 64u)) ||
                matchedHeap->dynamicPool_ == nullptr || outLease == nullptr ||
                requiredSpan > poolCap) {
                return returnDirectVisible(syncCount);
            }
            UINT leasedCount = 0u;
            ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
                clampedCount, leasedCount);
            if (lease && leasedCount > 0u) {
                return populateMirroredLease(lease, leasedCount, nullptr, 0u);
            }
            return returnDirectVisible(syncCount);
        } else if (matchedHeap->dynamicPool_ != nullptr && outLease != nullptr) {
            // Overflow mirrored table (index >= directLimit, clampedCount > 256u):
            // lease with progressive cap and materialize CpuMirrorTokens directly into the slice.
            UINT leasedCount = 0u;
            ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
                clampedCount, leasedCount);
            if (!lease || leasedCount == 0u) {
                return recordResolveFailure("wide_overflow_oom", E_OUTOFMEMORY);
            }
            return populateMirroredLease(lease, leasedCount, nullptr, 0u);
        }
    }
    if (matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !matchedHeap->dynamicPool_) {
        if (index >= directLimit) {
            return recordResolveFailure("nonmirror_no_dynpool_oob", E_INVALIDARG);
        }
        const UINT directCount = (std::min)(clampedCount, directLimit - index);
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
            cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            matchedHeap->mirrorXboxCpu_ &&
            matchedHeap->cpuRanges_[0].increment >= sizeof(SamplerMirrorToken)) {
            SyncDirectMirroredSamplerRange(*matchedHeap, index, directCount);
        }
        return returnDirectVisible(directCount);
    }
    if (index < directLimit && clampedCount <= directLimit - index) {
        return returnDirectVisible(clampedCount);
    }
    if (index < directLimit &&
        (clampedCount > matchedHeap->dynamicPool_->capacity ||
         (!requireFullSpan && clampedCount > 256u && (directLimit - index) >= 64u)) &&
        directLimit - index >= requiredSpan) {
        return returnDirectVisible(directLimit - index);
    }
    if (!outLease) {
        if (index < directLimit) {
            return returnDirectVisible(directLimit - index);
        }
        return recordResolveFailure("nonmirror_no_outlease_oob", E_INVALIDARG);
    }
    UINT leaseCount = 0u;
    ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(
        clampedCount, leaseCount);
    if (!lease || leaseCount == 0u) {
        if (index < directLimit) {
            return returnDirectVisible(directLimit - index);
        }
        return recordResolveFailure("nonmirror_overflow_oom", E_OUTOFMEMORY);
    }
    MaterializeRange(*matchedHeap, index, leaseCount);
    const UINT dynBase = lease->BaseIndex();

    std::array<uint64_t, 256> beforeKeys{};
    const bool trackKeys = (matchedHeap->viewStripes_ != nullptr && leaseCount <= beforeKeys.size());
    try {
        if (matchedHeap->viewStripes_) {
            for (UINT i = 0u; i < leaseCount; ++i) {
                const UINT slot = index + i;
                const uint64_t key = matchedHeap->slotQuickKeys_[slot].load(std::memory_order_acquire);
                if (trackKeys) {
                    beforeKeys[i] = key;
                }
                if (key != 0ull) {
                    auto& stripe = matchedHeap->ViewStripe(slot);
                    std::lock_guard stripeLock(stripe.mutex);
                    const auto found = stripe.views.find(slot);
                    if (found != stripe.views.end() && found->second) {
                        lease->views_.push_back(found->second);
                    }
                }
            }
        }
        if (matchedHeap->HasAnyMetaBitInRange(index, leaseCount)) {
            if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                std::shared_lock heapLock(matchedHeap->heapMutex_);
                for (UINT i = 0u; i < leaseCount; ++i) {
                    const UINT slot = index + i;
                    if (!matchedHeap->HasMetaBit(slot)) {
                        continue;
                    }
                    const auto found = matchedHeap->uavShadowSlots_.find(slot);
                    if (found != matchedHeap->uavShadowSlots_.end() && found->second.shadowResource) {
                        lease->resources_.push_back(found->second.shadowResource);
                        if (found->second.sourceNativeResource) {
                            lease->resources_.push_back(found->second.sourceNativeResource);
                        }
                        lease->uavShadows_.push_back(found->second);
                    }
                }
            }
            if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
                if (ID3D12Resource* tagBuf = lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                    lease->resources_.emplace_back(tagBuf);
                }
            }
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase))};
        device_->CopyDescriptorsSimple(
            leaseCount, dstVis, matchedHeap->CpuAt(index),
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (matchedHeap->HasRawTwins() && matchedHeap->HasRawTwinStaging() &&
            matchedHeap->HasRawTwinSlot(dynBase + leaseCount - 1u)) {
            device_->CopyDescriptorsSimple(
                leaseCount,
                matchedHeap->RawTwinVisibleCpuAt(dynBase),
                matchedHeap->RawTwinStagingCpuAt(index),
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        if (trackKeys) {
            for (UINT i = 0u; i < leaseCount; ++i) {
                const UINT slot = index + i;
                const uint64_t afterKey = matchedHeap->slotQuickKeys_[slot].load(std::memory_order_acquire);
                if (afterKey != beforeKeys[i]) {
                    auto& stripe = matchedHeap->ViewStripe(slot);
                    std::lock_guard stripeLock(stripe.mutex);
                    if (matchedHeap->IsDirty(slot)) {
                        const auto found = stripe.views.find(slot);
                        if (found != stripe.views.end() && found->second) {
                            const auto& view = *found->second;
                            if (view.unordered) {
                                device_->CreateUnorderedAccessView(
                                    view.resource.Get(), view.counter.Get(),
                                    &view.uav, matchedHeap->CpuAt(slot));
                            } else {
                                device_->CreateShaderResourceView(
                                    view.resource.Get(), &view.srv, matchedHeap->CpuAt(slot));
                            }
                            if (slot < directLimit) {
                                device_->CopyDescriptorsSimple(
                                    1u, {static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(slot))},
                                    matchedHeap->CpuAt(slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            }
                            if (matchedHeap->HasRawTwinStaging() ||
                                (slot < directLimit && matchedHeap->HasRawTwinSlot(slot))) {
                                const D3D12_CPU_DESCRIPTOR_HANDLE rawStg = matchedHeap->RawTwinStagingCpuAt(slot);
                                const D3D12_CPU_DESCRIPTOR_HANDLE rawVis =
                                    (slot < directLimit) ? matchedHeap->RawTwinVisibleCpuAt(slot)
                                                         : D3D12_CPU_DESCRIPTOR_HANDLE{};
                                if (view.unordered) {
                                    WriteRawTwinUavToHandles(
                                        *matchedHeap, view.resource.Get(), &view.uav, rawStg, rawVis);
                                } else {
                                    WriteRawTwinSrvToHandles(
                                        *matchedHeap, view.resource.Get(), &view.srv, rawStg, rawVis);
                                }
                            }
                            matchedHeap->SetDirty(slot, false);
                        }
                    }
                    const auto found = stripe.views.find(slot);
                    if (found != stripe.views.end() && found->second) {
                        lease->views_.push_back(found->second);
                    }
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstSlot{
                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + i))};
                    device_->CopyDescriptorsSimple(
                        1u, dstSlot, matchedHeap->CpuAt(slot),
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    if (matchedHeap->HasRawTwinStaging() && matchedHeap->HasRawTwinSlot(dynBase + i)) {
                        device_->CopyDescriptorsSimple(
                            1u, matchedHeap->RawTwinVisibleCpuAt(dynBase + i),
                            matchedHeap->RawTwinStagingCpuAt(slot),
                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return recordResolveFailure("copy_bad_alloc", E_OUTOFMEMORY);
    }

    uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
    ID3D12Resource* strideRes = nullptr;
    if (!mapped && !matchedHeap->slotEncodedStrides_.empty()) {
        bool anyNonZeroStride = false;
        for (UINT i = 0u; i < leaseCount; ++i) {
            if (matchedHeap->GetSlotEncodedStride(index + i) != 0u) {
                anyNonZeroStride = true;
                break;
            }
        }
        if (anyNonZeroStride) {
            strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
            mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
        }
    }
    if (mapped) {
        for (UINT i = 0u; i < leaseCount; ++i) {
            const UINT dstSlot = dynBase + i;
            const UINT strideVal = matchedHeap->GetSlotEncodedStride(index + i);
            if (strideVal != 0u && dstSlot < Heap::kLiveStrideTableDwords) {
                mapped[dstSlot] = strideVal;
                lease->hasNonZeroStride_ = true;
            }
        }
        if (!strideRes) {
            strideRes = matchedHeap->liveStrideBuffer_.Get();
        }
        if (strideRes) {
            lease->strides_ = strideRes;
        }
    }

    return publishLease(lease);
}

UINT ScarlettDescriptorBridge::SyncPlacedMirroredHeaps(QueryWriteWatchFn queryFn, HasWriteWatchFn hasFn,
    UINT maxFallbackPrefixSlots,
    bool allowDeferredUmaTex) const noexcept
{
    if (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
        return 0u;
    }
    UINT totalSynced = 0u;
    UINT64 activeWatchHeaps = 0ull;
    BridgeSharedLockGuard lock(*this);
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    for (Heap* heap : viewHeaps) {
        if (!heap || !heap->visible_ || !heap->mirrorXboxCpu_) {
            continue;
        }
        const UINT directSlots = heap->DirectVisibleCount();
        const UINT slotStride = heap->cpuRanges_[0].increment;
        const UINT64 baseAddr = heap->cpuRanges_[0].base;
        if (directSlots == 0u || slotStride < sizeof(CpuMirrorToken) || baseAddr == 0ull) {
            continue;
        }
        const UINT64 directBytes64 = UINT64{directSlots} * slotStride;
        if (directBytes64 > (std::numeric_limits<SIZE_T>::max)()) {
            continue;
        }
        const SIZE_T directBytes = static_cast<SIZE_T>(directBytes64);
        const auto requeueDeferredIfSkipped = [&](UINT slot, const CpuMirrorToken& tok, uint64_t sig) noexcept {
            if (allowDeferredUmaTex || sig == 0ull) {
                return;
            }
            auto* const curSigs = heap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
            const uint64_t afterSig =
                (curSigs && slot < heap->lastSyncedTokenSigCount_)
                    ? curSigs[slot].load(std::memory_order_acquire)
                    : 0ull;
            if (!IsTokenSigMatched(tok, sig, afterSig) && afterSig != ComputeFailedTokenSig(sig) &&
                afterSig != ComputeEvictedTokenSig(sig)) {
                heap->EnqueueVaRebindDirtySlot(slot);
            }
        };
        if (heap->vaRebindDirtyCount_.load(std::memory_order_acquire) != 0u) {
            std::vector<UINT> rebindSlots;
            heap->DrainVaRebindDirtySlots(rebindSlots);
            for (UINT slot : rebindSlots) {
                if (slot >= directSlots) {
                    continue;
                }
                CpuMirrorToken tok{};
                const void* srcPtr = reinterpret_cast<const void*>(
                    static_cast<SIZE_T>(heap->cpuRanges_[0].At(slot)));
                const bool readOk = heap->mirrorRangeValidated_
                    ? (std::memcpy(&tok, srcPtr, sizeof(CpuMirrorToken)), true)
                    : descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(CpuMirrorToken));
                if (!readOk) {
                    continue;
                }
                const uint64_t sig =
                    (tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                if (SyncDirectMirroredSlot(*heap, slot, tok, /*allowForceCbvRestage=*/false, sig,
                                           0ull, false, allowDeferredUmaTex)) {
                    ++totalSynced;
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    requeueDeferredIfSkipped(slot, tok, sig);
                }
            }
        }
        // Always drain direct WriteShaderResourceViewX/WriteUnorderedAccessViewX
        // pending-raw dirty slots and deferred texture queues across [0 .. directSlots)
        // consistently regardless of whether write-watch is active.
        static const LONGLONG kBindlessPendingDrainTicks = []() noexcept {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            // 0.5 ms cap for immediate pending-raw dirty drain per ExecuteCommandListsX.
            return (freq.QuadPart > 0) ? ((freq.QuadPart * 5LL) / 10000LL) : 5000LL;
        }();
        if (heap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull &&
            heap->pendingRawDirtyBits_ != nullptr && directSlots > 0u) {
            LARGE_INTEGER drainStartQpc{};
            QueryPerformanceCounter(&drainStartQpc);
            const UINT lastWord = (directSlots - 1u) >> 6u;
            UINT drained = 0u;
            bool drainBudgetHit = false;
            const auto drainWord = [&](UINT w) noexcept {
                const UINT wordBase = w << 6u;
                if (wordBase >= directSlots) {
                    return;
                }
                const UINT rem = directSlots - wordBase;
                const uint64_t mask = (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
                uint64_t pending = heap->ReadPendingRawDirtyWord(w, mask);
                while (pending != 0ull) {
                    const UINT slot = wordBase + static_cast<UINT>(std::countr_zero(pending));
                    pending &= pending - 1ull;
                    if (!heap->IsPendingRawDirty(slot)) {
                        continue;
                    }
                    const bool allowTexCreate = allowDeferredUmaTex && !drainBudgetHit;
                    bool visited = false;
                    if (MaterializePendingRawSlotLocked(
                            *heap, slot, true, nullptr, nullptr, allowTexCreate, nullptr, 0ull, &visited)) {
                        ++totalSynced;
                        cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    if (!visited) {
                        continue; // A recording thread can retire the slot while we wait.
                    }
                    ++drained;
                    if (!drainBudgetHit && (drained & 15u) == 0u) {
                        LARGE_INTEGER nowQpc{};
                        QueryPerformanceCounter(&nowQpc);
                        if (nowQpc.QuadPart - drainStartQpc.QuadPart >= kBindlessPendingDrainTicks) {
                            drainBudgetHit = true;
                        }
                    }
                }
            };
            if (heap->pendingRawDirtyL0Bits_ != nullptr && heap->pendingRawDirtyL0WordCount_ > 0u) {
                const UINT lastL0 = (std::min)(lastWord >> 6u, heap->pendingRawDirtyL0WordCount_ - 1u);
                for (UINT l0 = 0u; l0 <= lastL0 && !drainBudgetHit; ++l0) {
                    uint64_t l0Bits = heap->pendingRawDirtyL0Bits_[l0].load(std::memory_order_acquire);
                    while (l0Bits != 0ull && !drainBudgetHit) {
                        const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                        l0Bits &= l0Bits - 1ull;
                        if (w <= lastWord) {
                            drainWord(w);
                        }
                    }
                }
            } else {
                for (UINT w = 0u; w <= lastWord && !drainBudgetHit; ++w) {
                    drainWord(w);
                }
            }
            if (drained != 0u) {
                descriptor_bridge_detail::CountRawDescriptorWork(
                    descriptor_bridge_detail::RawDescriptorWork::MatVisit, drained);
            }
        }
        if (allowDeferredUmaTex &&
            heap->deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull &&
            directSlots > 0u) {
            static const LONGLONG kBindlessDeferredDrainTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // 2.2 ms budget per SyncPlacedMirroredHeaps stays below the 3.0 ms backoff threshold.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 22LL) / 10000LL) : 22000LL;
            }();
            UINT defSynced = 0u;
            (void)DrainDeferredTexPendingLocked(
                *heap, 256u, kBindlessDeferredDrainTicks, &defSynced);
            totalSynced += defSynced;
        }
        const uint64_t curTopoEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
        const bool retryFailedSlots =
            (heap->lastFailedRetryEpoch_.load(std::memory_order_acquire) != curTopoEpoch);
        const bool useWatch =
            (hasFn != nullptr && queryFn != nullptr &&
             hasFn(reinterpret_cast<LPCVOID>(static_cast<SIZE_T>(baseAddr)), directBytes) != FALSE);
        if (useWatch) {
            ++activeWatchHeaps;
            std::atomic<uint64_t>* const sigs = heap->EnsureLastSyncedTokenSigs();
            const UINT sigCount = sigs ? heap->lastSyncedTokenSigCount_ : 0u;
            std::array<PVOID, 1024u> pages{};
            const UINT maxBatches = static_cast<UINT>(((directBytes + 4095u) / 4096u) / 1024u) + 4u;
            for (UINT batch = 0u; batch < maxBatches; ++batch) {
                ULONG_PTR pageCount = pages.size();
                DWORD granularity = 4096u;
                const BOOL ok = queryFn(
                    reinterpret_cast<PVOID>(static_cast<SIZE_T>(baseAddr)),
                    directBytes, pages.data(), &pageCount, &granularity, TRUE);
                if (!ok || pageCount == 0u) {
                    break;
                }
                if (granularity == 0u) {
                    granularity = 4096u;
                }
                cpuMirrorStats_.bindlessPages.fetch_add(static_cast<UINT64>(pageCount), std::memory_order_relaxed);
                const uintptr_t heapBase = static_cast<uintptr_t>(baseAddr);
                const uintptr_t heapEnd = heapBase + directBytes;
                for (ULONG_PTR p = 0u; p < pageCount; ++p) {
                    const uintptr_t pageStart = reinterpret_cast<uintptr_t>(pages[p]);
                    const uintptr_t pageEnd = pageStart + granularity;
                    if (pageEnd <= heapBase || pageStart >= heapEnd) {
                        continue;
                    }
                    const uintptr_t clampedStart = (std::max)(pageStart, heapBase);
                    const uintptr_t clampedEnd = (std::min)(pageEnd, heapEnd);
                    const UINT firstSlot = static_cast<UINT>((clampedStart - heapBase) / slotStride);
                    const UINT lastSlotExcl = (std::min)(
                        directSlots,
                        static_cast<UINT>(((clampedEnd - heapBase) + slotStride - 1u) / slotStride));
                    for (UINT slot = firstSlot; slot < lastSlotExcl; ++slot) {
                        CpuMirrorToken tok{};
                        if (!ReadCpuMirrorSlotToken(*heap, slot, tok)) {
                            break;
                        }
                        const uint64_t sig =
                            (tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                        const uint64_t prevSig = (sigs && slot < sigCount)
                            ? sigs[slot].load(std::memory_order_acquire)
                            : 0ull;
                        if (prevSig == sig ||
                            (sig != 0ull && prevSig == ComputeEvictedTokenSig(sig)) ||
                            (sig != 0ull && !retryFailedSlots && prevSig == ComputeFailedTokenSig(sig))) {
                            continue;
                        }
                        if (SyncDirectMirroredSlot(*heap, slot, tok, /*allowForceCbvRestage=*/false, sig,
                                                   0ull, false, allowDeferredUmaTex)) {
                            ++totalSynced;
                            cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                        } else {
                            requeueDeferredIfSkipped(slot, tok, sig);
                        }
                    }
                }
                if (pageCount < pages.size()) {
                    break;
                }
            }
            if (retryFailedSlots) {
                bool skippedDeferredRetry = false;
                const UINT retryLimit = (std::min)(directSlots, sigCount);
                if (sigs != nullptr && retryLimit > 0u) {
                    auto* const nzBits =
                        heap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
                    const UINT nzWords = nzBits ? heap->lastSyncedTokenNonZeroWords_ : 0u;
                    const auto retrySlot = [&](UINT slot) noexcept {
                        const uint64_t prevSig = sigs[slot].load(std::memory_order_relaxed);
                        if (prevSig == 0ull) {
                            return;
                        }
                        CpuMirrorToken tok{};
                        if (!ReadCpuMirrorSlotToken(*heap, slot, tok) ||
                            tok.magic != kCpuMirrorTokenMagic) {
                            return;
                        }
                        const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
                        if (sig == 0ull || prevSig != ComputeFailedTokenSig(sig)) {
                            return;
                        }
                        if (SyncDirectMirroredSlot(*heap, slot, tok, /*allowForceCbvRestage=*/false, sig,
                                                   0ull, false, allowDeferredUmaTex)) {
                            ++totalSynced;
                            cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                        } else if (!allowDeferredUmaTex &&
                                   sigs[slot].load(std::memory_order_acquire) == prevSig) {
                            skippedDeferredRetry = true;
                        }
                    };
                    if (nzBits != nullptr && nzWords > 0u) {
                        const UINT maxWord = (std::min)(((retryLimit - 1u) >> 6u) + 1u, nzWords);
                        for (UINT w = 0u; w < maxWord; ++w) {
                            uint64_t bits = nzBits[w].load(std::memory_order_acquire);
                            const UINT wordBase = w << 6u;
                            while (bits != 0ull) {
                                const UINT slot = wordBase + static_cast<UINT>(std::countr_zero(bits));
                                bits &= bits - 1ull;
                                if (slot < retryLimit) {
                                    retrySlot(slot);
                                }
                            }
                        }
                    } else {
                        for (UINT slot = 0u; slot < retryLimit; ++slot) {
                            retrySlot(slot);
                        }
                    }
                }
                if (!skippedDeferredRetry) {
                    heap->lastFailedRetryEpoch_.store(curTopoEpoch, std::memory_order_release);
                }
            }
        } else {
            if (maxFallbackPrefixSlots == 0u) {
                continue;
            }
            // Scan the entire direct-visible bindless range [0 .. directSlots) via a
            // rolling cursor rather than truncating at maxFallbackPrefixSlots (16k-65k),
            // because title bindless slots span up to ~720,000.
            const UINT scanSlots = directSlots;
            if (scanSlots == 0u) {
                continue;
            }
            static const LONGLONG kBindlessRollingMinIntervalTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // Rate-limit large !useWatch rolling scans to at most once every 8.0 ms per heap.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 80LL) / 10000LL) : 80000LL;
            }();
            LARGE_INTEGER totalStartQpc{};
            QueryPerformanceCounter(&totalStartQpc);
            if (scanSlots > 4096u) {
                const LONGLONG prevScanQpc =
                    heap->lastBindlessRollingScanQpc_.load(std::memory_order_relaxed);
                if (prevScanQpc != 0LL &&
                    (totalStartQpc.QuadPart - prevScanQpc) < kBindlessRollingMinIntervalTicks) {
                    continue;
                }
                heap->lastBindlessRollingScanQpc_.store(
                    totalStartQpc.QuadPart, std::memory_order_relaxed);
            }
            std::atomic<uint64_t>* const sigs = heap->EnsureLastSyncedTokenSigs();
            const UINT sigCount = sigs ? heap->lastSyncedTokenSigCount_ : 0u;
            std::atomic<uint64_t>* const nzBits =
                heap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
            const UINT nzWords = nzBits ? heap->lastSyncedTokenNonZeroWords_ : 0u;
            const uint8_t* const basePtr = reinterpret_cast<const uint8_t*>(static_cast<SIZE_T>(baseAddr));
            const bool validated = heap->mirrorRangeValidated_;
            constexpr UINT kMaxBindlessDeferredPerFrame = 64u;
            constexpr UINT kMinTotalSyncedBeforeBudgetCheck = 16u;
            static const LONGLONG kBindlessQpcBudgetTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // 0.5 ms budget per scan for speculative bindless deferred UMA texture materialization.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 5LL) / 10000LL) : 5000LL;
            }();
            static const LONGLONG kBindlessTotalQpcBudgetTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // 1.0 ms overall cap for rolling bindless scan + syncing per ExecuteCommandListsX.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 10LL) / 10000LL) : 10000LL;
            }();
            LARGE_INTEGER syncStartQpc{};
            bool hasStartQpc = false;
            UINT deferredSyncedThisFrame = 0u;
            UINT heapSyncedThisScan = 0u;
            bool deferredBudgetHit = !allowDeferredUmaTex;
            bool totalBudgetHit = false;
            bool hasDeferredNextCursor = false;
            UINT nextCursor = 0u;
            const UINT startCursor = heap->bindlessSyncCursor_.load(std::memory_order_relaxed) % scanSlots;
            const auto checkTotalRollingBudget = [&](UINT curSlot) noexcept -> bool {
                LARGE_INTEGER nowQpc{};
                QueryPerformanceCounter(&nowQpc);
                if (nowQpc.QuadPart - totalStartQpc.QuadPart >= kBindlessTotalQpcBudgetTicks) {
                    if (!hasDeferredNextCursor) {
                        nextCursor = curSlot;
                        hasDeferredNextCursor = true;
                    }
                    totalBudgetHit = true;
                    return true;
                }
                return false;
            };

            const auto processCandidateSlot = [&](UINT slot, const CpuMirrorToken* preReadTok) noexcept -> bool {
                const uint64_t prevSig =
                    (slot < sigCount)
                        ? sigs[slot].load(std::memory_order_relaxed)
                        : 0ull;
                CpuMirrorToken tok{};
                if (preReadTok) {
                    tok = *preReadTok;
                } else if (!ReadCpuMirrorSlotToken(*heap, slot, tok)) {
                    return false;
                }
                const uint64_t sig = tok.magic == kCpuMirrorTokenMagic ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                if (IsTokenSigMatched(tok, sig, prevSig)) {
                    return true;
                }
                if (sig != 0ull && !retryFailedSlots && prevSig == ComputeFailedTokenSig(sig)) {
                    return true;
                }
                const bool coldEvicted = sig != 0ull && prevSig == ComputeEvictedTokenSig(sig);
                if (coldEvicted && (deferredBudgetHit || checkTotalRollingBudget(slot))) {
                    return !totalBudgetHit;
                }
                const uint64_t resolvedTopologyEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
                const uint64_t resolvedInvalidationEpoch = vaInvalidationEpoch_.load(std::memory_order_acquire);
                CpuMirrorToken effectiveTok = tok;
                const uint64_t pendingSeq = (sig != 0ull && IsPendingRawToken(tok)) ? tok.view.reserved : 0ull;
                if (pendingSeq != 0ull) {
                    CpuMirrorToken resolved{};
                    if (ResolvePendingRawToken(tok, !coldEvicted, resolved, nullptr)) {
                        effectiveTok = resolved;
                    } else {
                        effectiveTok = CpuMirrorToken{};
                    }
                }
                const bool isNewDeferredTex =
                    (sig != 0ull) &&
                    (effectiveTok.magic == kCpuMirrorTokenMagic) &&
                    (UnpackKind(effectiveTok.kindAndGen) == kCpuMirrorKindDeferredUmaTex);
                if (isNewDeferredTex) {
                    if (!deferredBudgetHit) {
                        if (!hasStartQpc) {
                            QueryPerformanceCounter(&syncStartQpc);
                            hasStartQpc = true;
                        }
                        if (deferredSyncedThisFrame >= kMaxBindlessDeferredPerFrame) {
                            deferredBudgetHit = true;
                        } else if (deferredSyncedThisFrame > 0u) {
                            LARGE_INTEGER nowQpc{};
                            QueryPerformanceCounter(&nowQpc);
                            if (nowQpc.QuadPart - syncStartQpc.QuadPart >= kBindlessQpcBudgetTicks) {
                                deferredBudgetHit = true;
                            }
                        }
                    }
                    if (deferredBudgetHit) {
                        if (!hasDeferredNextCursor) {
                            nextCursor = slot;
                            hasDeferredNextCursor = true;
                        }
                        return true;
                    }
                }
                if (heapSyncedThisScan >= kMinTotalSyncedBeforeBudgetCheck &&
                    (heapSyncedThisScan & 15u) == 0u &&
                    checkTotalRollingBudget(slot)) {
                    return false;
                }
                // A texture revived by an explicit table access can also be
                // referenced through a cold global alias. Reuse its backing
                // if present without turning this scan into an upload request.
                if (SyncDirectMirroredSlot(
                        *heap, slot, effectiveTok, /*allowForceCbvRestage=*/false, sig, pendingSeq,
                        /*rematerializeIfUninit=*/coldEvicted, /*allowDeferredTexCreate=*/!coldEvicted,
                        resolvedTopologyEpoch, resolvedInvalidationEpoch)) {
                    ++totalSynced;
                    ++heapSyncedThisScan;
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                    if (isNewDeferredTex) {
                        ++deferredSyncedThisFrame;
                    }
                }
                return true;
            };

            const auto scanRange = [&](UINT rangeBegin, UINT rangeEnd) noexcept -> bool {
                if (rangeBegin >= rangeEnd) {
                    return true;
                }
                UINT slotsSinceBudgetCheck = 0u;
                if (!validated && slotStride == sizeof(CpuMirrorToken)) {
                    std::array<CpuMirrorToken, 128u> chunk{};
                    for (UINT pos = rangeBegin; pos < rangeEnd; pos += 128u) {
                        if (slotsSinceBudgetCheck >= 4096u) {
                            slotsSinceBudgetCheck = 0u;
                            if (checkTotalRollingBudget(pos)) {
                                return false;
                            }
                        }
                        const UINT chunkLen = (std::min)(128u, rangeEnd - pos);
                        slotsSinceBudgetCheck += chunkLen;
                        if (!descriptor_bridge_detail::SehCopyMemory(
                                chunk.data(),
                                basePtr + SIZE_T{pos} * slotStride,
                                SIZE_T{chunkLen} * sizeof(CpuMirrorToken))) {
                            return false;
                        }
                        for (UINT i = 0u; i < chunkLen; ++i) {
                            const UINT slot = pos + i;
                            const bool isTok = (chunk[i].magic == kCpuMirrorTokenMagic);
                            if (!isTok) {
                                const UINT w = slot >> 6u;
                                if (nzBits && w < nzWords &&
                                    (nzBits[w].load(std::memory_order_acquire) &
                                     (uint64_t{1} << (slot & 63u))) == 0ull) {
                                    continue;
                                }
                                if (!sigs || slot >= sigCount ||
                                    sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                    continue;
                                }
                            }
                            if (!processCandidateSlot(slot, &chunk[i])) {
                                return false;
                            }
                        }
                    }
                    return true;
                }
                UINT slot = rangeBegin;
                while (slot < rangeEnd) {
                    if (slotsSinceBudgetCheck >= 4096u) {
                        slotsSinceBudgetCheck = 0u;
                        if (checkTotalRollingBudget(slot)) {
                            return false;
                        }
                    }
                    const UINT wordIdx = slot >> 6u;
                    const UINT blockEnd = (std::min)(rangeEnd, (wordIdx + 1u) << 6u);
                    slotsSinceBudgetCheck += (blockEnd - slot);
                    const uint64_t nzWord =
                        (nzBits && wordIdx < nzWords)
                            ? nzBits[wordIdx].load(std::memory_order_acquire)
                            : ~uint64_t{0};
                    if (validated && nzWord == 0ull && slotStride == sizeof(CpuMirrorToken)) {
                        const uint8_t* p = basePtr + SIZE_T{slot} * sizeof(CpuMirrorToken);
                        while (slot + 4u <= blockEnd) {
                            uint32_t m0 = 0u, m1 = 0u, m2 = 0u, m3 = 0u;
                            std::memcpy(&m0, p + 0u, 4u);
                            std::memcpy(&m1, p + 32u, 4u);
                            std::memcpy(&m2, p + 64u, 4u);
                            std::memcpy(&m3, p + 96u, 4u);
                            if (((m0 == kCpuMirrorTokenMagic) | (m1 == kCpuMirrorTokenMagic) |
                                 (m2 == kCpuMirrorTokenMagic) | (m3 == kCpuMirrorTokenMagic)) != 0) {
                                if (m0 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 0u, nullptr)) {
                                    return false;
                                }
                                if (m1 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 1u, nullptr)) {
                                    return false;
                                }
                                if (m2 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 2u, nullptr)) {
                                    return false;
                                }
                                if (m3 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 3u, nullptr)) {
                                    return false;
                                }
                            }
                            p += 128u;
                            slot += 4u;
                        }
                        while (slot < blockEnd) {
                            uint32_t m = 0u;
                            std::memcpy(&m, p, 4u);
                            if (m == kCpuMirrorTokenMagic && !processCandidateSlot(slot, nullptr)) {
                                return false;
                            }
                            p += 32u;
                            ++slot;
                        }
                        continue;
                    }
                    for (; slot < blockEnd; ++slot) {
                        const uint8_t* const slotPtr = basePtr + SIZE_T{slot} * slotStride;
                        uint32_t magic = 0u;
                        if (validated) {
                            std::memcpy(&magic, slotPtr, sizeof(magic));
                        } else if (!descriptor_bridge_detail::SehCopyMemory(&magic, slotPtr, sizeof(magic))) {
                            return false;
                        }
                        if (magic != kCpuMirrorTokenMagic) {
                            if ((nzWord & (uint64_t{1} << (slot & 63u))) == 0ull) {
                                continue;
                            }
                            if (!sigs || slot >= sigCount ||
                                sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                continue;
                            }
                            CpuMirrorToken emptyTok{};
                            if (!processCandidateSlot(slot, &emptyTok)) {
                                return false;
                            }
                            continue;
                        }
                        if (!processCandidateSlot(slot, nullptr)) {
                            return false;
                        }
                    }
                }
                return true;
            };

            if (scanRange(startCursor, scanSlots) && !totalBudgetHit && startCursor > 0u) {
                static_cast<void>(scanRange(0u, startCursor));
            }
            if (!totalBudgetHit && !hasDeferredNextCursor) {
                heap->lastFailedRetryEpoch_.store(curTopoEpoch, std::memory_order_release);
                heap->bindlessSyncCursor_.store(0u, std::memory_order_relaxed);
            } else {
                heap->bindlessSyncCursor_.store(nextCursor % scanSlots, std::memory_order_relaxed);
            }
        }
    }
    // Sync mirrored shader-visible SAMPLER heaps (max 2048 slots; fast full sweep).
    const auto& samplerHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)];
    for (Heap* heap : samplerHeaps) {
        if (!heap || !heap->visible_ || !heap->mirrorXboxCpu_) {
            continue;
        }
        const UINT directSlots = heap->DirectVisibleCount();
        const UINT slotStride = heap->cpuRanges_[0].increment;
        if (directSlots == 0u || slotStride < sizeof(SamplerMirrorToken) || heap->cpuRanges_[0].base == 0ull) {
            continue;
        }
        const UINT syncedSamplers = SyncDirectMirroredSamplerRange(*heap, 0u, directSlots);
        if (syncedSamplers > 0u) {
            totalSynced += syncedSamplers;
            cpuMirrorStats_.bindlessSlots.fetch_add(syncedSamplers, std::memory_order_relaxed);
        }
    }
    cpuMirrorStats_.writeWatchActive.store(activeWatchHeaps, std::memory_order_relaxed);
    return totalSynced;
}

} // namespace pc_compat
