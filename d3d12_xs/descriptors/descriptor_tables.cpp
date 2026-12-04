#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_vram_budget.h"
#include <optional>

namespace pc_compat {

Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>
ScarlettDescriptorBridge::LeaseDynamicViews(const Heap& heap, UINT count,
                                            bool allowPressureDrain,
                                            bool fromHighEnd,
                                            DynamicTablePool::AllocationFailure* failure) const noexcept
{
    if (failure) *failure = {};
    ComPtr<DynamicTableLease> lease;
    if (!heap.dynamicPool_) {
        return lease;
    }
    lease.Attach(new (std::nothrow) DynamicTableLease());
    UINT base = 0u;
    if (!lease) {
        return {};
    }
    // Pack small/medium leases (<=128 slots) and explicitly tagged tail reservations
    // at the high end so wide tables (>128 slots, e.g. 164..258) coalesce cleanly
    // at the low end without 65..128 allocations carving freed 185-slot runs.
    const bool useHighEnd = fromHighEnd || (count <= 128u);
    if (!heap.dynamicPool_->AllocateDynamicSlice(count, base, allowPressureDrain, useHighEnd, failure)) {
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
    if (directCbvPinTable_) {
        for (uint8_t i = 0u; i < inlineDirectCbvCount_; ++i) {
            directCbvPinTable_->Unpin(inlineDirectCbvs_[i].slot);
        }
        for (const auto& item : overflowDirectCbvs_) {
            directCbvPinTable_->Unpin(item.slot);
        }
    }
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
    pool_->ReleaseLeaseSlice(base_, count_, this);
}

ULONG STDMETHODCALLTYPE ScarlettDescriptorBridge::DynamicTableLease::Release()
{
    const ULONG remaining = --references_;
    if (remaining == 0u) {
        delete this;
    }
    return remaining;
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
    DynamicTablePool::AllocationFailure allocationFailure{};
    const auto recordResolveFailure = [&](const char* reason, HRESULT hr,
                                          UINT leaseRequest = 0u) noexcept -> HRESULT {
        const bool retryPending = hr == E_OUTOFMEMORY && !allowFailLog &&
            failedPoolLeaseReq > 0u && allocationFailure.requested != 0u &&
            outFailedLeaseReq && outFailedPool;
        if (retryPending) {
            *outFailedLeaseReq = failedPoolLeaseReq;
            *outFailedPool = matchedHeap->dynamicPool_;
        } else if (hr == E_OUTOFMEMORY) {
            cpuMirrorStats_.resolveOom.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            cpuMirrorStats_.resolveInv.fetch_add(1ull, std::memory_order_relaxed);
        }
        // Keep pre-drain failures distinct from terminal failures and counters.
        static std::atomic<UINT> s_failLogCount{0u};
        static std::atomic<UINT> s_retryLogCount{0u};
        const UINT seq = (retryPending ? s_retryLogCount : s_failLogCount)
            .fetch_add(1u, std::memory_order_relaxed);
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
            // Distinguish allocation-time evidence from the later telemetry snapshot.
            // A concurrent retirement may already have made the failed request fit.
            if (leaseRequest == 0u && hr == E_OUTOFMEMORY) leaseRequest = failedPoolLeaseReq;
            const bool captured = hr == E_OUTOFMEMORY && allocationFailure.requested != 0u;
            const char* poolState = captured
                ? (allocationFailure.requested > allocationFailure.capacity ? "request_exceeds_pool"
                   : allocationFailure.requested > allocationFailure.freeSlots ? "insufficient_slots"
                   : allocationFailure.requested > allocationFailure.largestFreeRun ? "fragmented"
                   : "allocator_invariant")
                : !leaseRequest ? "n/a" : !outLease ? "no_lease_output"
                : !hasDynPool ? "no_pool" : leaseRequest > dynCap ? "request_exceeds_pool"
                : "no_allocation_failure_sample";
            const UINT mirrorOn = (matchedHeap && matchedHeap->mirrorXboxCpu_) ? 1u : 0u;
            const UINT heapTypeVal = matchedHeap ? static_cast<UINT>(matchedHeap->type_) : 99u;
            char buf[1024]{};
            std::snprintf(
                buf, sizeof(buf),
                "[pc_compat][desc_bridge][%s #%u] reason=%s hr=0x%08lX handle=0x%llX "
                "idx=%u req=%u clamp=%u log=%u direct=%u dyn=%u(%u/%u,maxRun=%u) "
                "rawBase=%u poolBase=%u srvReuse=%llu half=%zu mirror=%u type=%u full=%u cbv=%u outLease=%u "
                "oom=%llu inv=%llu leaseReq=%u poolState=%s freeRuns=%u liveLeases=%u peakUsed=%u "
                "pool=%p failReq=%u failFree=%u failMaxRun=%u failLive=%u failRuns=%u tid=%lu\n",
                retryPending ? "resolve_pressure" : "resolve_fail", seq + 1u,
                reason ? reason : "unknown",
                static_cast<unsigned long>(hr),
                static_cast<unsigned long long>(titleHandle),
                index, tableCount, clampedCount, logCount, directLimit,
                hasDynPool ? 1u : 0u, dynFree, dynCap, dynLargestFree,
                matchedHeap ? matchedHeap->RawViewsBase() : 0u,
                hasDynPool ? matchedHeap->dynamicPool_->base : 0u,
                static_cast<unsigned long long>(hasDynPool
                    ? matchedHeap->dynamicPool_->activeShareHits.load(std::memory_order_relaxed) : 0ull),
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
                poolStats.liveLeaseCount, poolStats.peakUsedSlots,
                hasDynPool ? static_cast<const void*>(matchedHeap->dynamicPool_.get()) : nullptr,
                captured ? allocationFailure.requested : 0u,
                captured ? allocationFailure.freeSlots : 0u,
                captured ? allocationFailure.largestFreeRun : 0u,
                captured ? allocationFailure.liveLeases : 0u,
                captured ? allocationFailure.freeRuns : 0u,
                static_cast<unsigned long>(GetCurrentThreadId()));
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
    struct PendingDirectCbvPin {
        UINT slot = 0u;
        bool pinned = false;
        CbvSnapshotPtr snapshot;
    };
    std::shared_ptr<DirectCbvPinTable> pendingPinTable;
    std::array<PendingDirectCbvPin, 8u> inlineDirectCbvs{};
    UINT inlineDirectCbvCount = 0u;
    std::vector<PendingDirectCbvPin> overflowDirectCbvs;
    const auto clearPendingDirectCbvs = [&]() noexcept {
        for (UINT i = 0u; i < inlineDirectCbvCount; ++i) {
            if (inlineDirectCbvs[i].pinned && pendingPinTable) {
                pendingPinTable->Unpin(inlineDirectCbvs[i].slot);
            }
            inlineDirectCbvs[i].pinned = false;
            inlineDirectCbvs[i].snapshot.reset();
        }
        for (auto& existing : overflowDirectCbvs) {
            if (existing.pinned && pendingPinTable) {
                pendingPinTable->Unpin(existing.slot);
            }
            existing.pinned = false;
        }
        inlineDirectCbvCount = 0u;
        overflowDirectCbvs.clear();
    };
    struct PendingDirectCbvCleanupGuard {
        decltype(clearPendingDirectCbvs)& cleanup;
        ~PendingDirectCbvCleanupGuard() noexcept { cleanup(); }
    } pendingDirectCbvCleanupGuard{clearPendingDirectCbvs};
    const auto addPendingDirectCbv = [&](UINT slot,
                                         const CbvSnapshotPtr& snap) noexcept -> bool {
        for (UINT i = 0u; i < inlineDirectCbvCount; ++i) {
            if (inlineDirectCbvs[i].slot == slot) {
                inlineDirectCbvs[i].snapshot = snap;
                return true;
            }
        }
        for (auto& existing : overflowDirectCbvs) {
            if (existing.slot == slot) {
                existing.snapshot = snap;
                return true;
            }
        }
        if (!pendingPinTable) {
            pendingPinTable = matchedHeap->directCbvPinTable_;
        }
        if (!pendingPinTable || !pendingPinTable->Pin(slot)) {
            return false;
        }
        if (inlineDirectCbvCount < inlineDirectCbvs.size()) {
            inlineDirectCbvs[inlineDirectCbvCount++] =
                PendingDirectCbvPin{slot, true, snap};
            return true;
        }
        try {
            overflowDirectCbvs.push_back(PendingDirectCbvPin{slot, true, snap});
            return true;
        } catch (const std::bad_alloc&) {
            pendingPinTable->Unpin(slot);
            return false;
        }
    };
    const auto hasAnyDirtyOrPendingInRange = [&](UINT startSlot, UINT spanLen) noexcept -> bool {
        if (spanLen == 0u || startSlot >= matchedHeap->LogicalCount()) {
            return false;
        }
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            matchedHeap->pendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
            return true;
        }
        if (matchedHeap->dirtySlots_.empty()) {
            return false;
        }
        const UINT clamped = (std::min)(spanLen, matchedHeap->LogicalCount() - startSlot);
        const UINT lastSlot = startSlot + clamped - 1u;
        const UINT firstWord = startSlot >> 6u;
        const UINT lastWord = lastSlot >> 6u;
        for (UINT w = firstWord; w <= lastWord; ++w) {
            uint64_t bits = matchedHeap->dirtySlots_[w].load(std::memory_order_acquire);
            if (bits == 0ull) {
                continue;
            }
            if (w == firstWord) {
                bits &= (~0ull << (startSlot & 63u));
            }
            if (w == lastWord) {
                const UINT endBit = lastSlot & 63u;
                if (endBit < 63u) {
                    bits &= ((uint64_t{1} << (endBit + 1u)) - 1ull);
                }
            }
            if (bits != 0ull) {
                return true;
            }
        }
        return false;
    };
    const auto returnDirectVisible = [&](UINT directSyncCount,
                                         bool skipStripeCbvScan = false) noexcept -> HRESULT {
        if (!descriptor_bridge_detail::TableResultCovers(
                clampedCount, directSyncCount, outResolvedCount ? requiredSpan : clampedCount)) {
            return recordResolveFailure("direct_partial_oom", E_OUTOFMEMORY);
        }
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            directSyncCount > 0u &&
            hasAnyDirtyOrPendingInRange(index, directSyncCount)) {
            MaterializeRange(*matchedHeap, index, directSyncCount);
        }
        // Wide and non-mirrored direct tables can also reference staged CBVs.
        // Retain their snapshots even if no pre-restage step was required.
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !skipStripeCbvScan) {
            const auto pinStripeSlotLocked = [&](UINT slot,
                                                 const std::shared_ptr<const NativeView>& view) noexcept -> HRESULT {
                if (!view || !view->cbvSnapshot) {
                    return S_OK;
                }
                if (!outLease) {
                    return recordResolveFailure("direct_cbv_no_owner", E_INVALIDARG);
                }
                if (!addPendingDirectCbv(slot, view->cbvSnapshot)) {
                    return recordResolveFailure("direct_cbv_pin_oom", E_OUTOFMEMORY);
                }
                return S_OK;
            };
            if (directSyncCount <= 64u) {
                for (UINT rel = 0u; rel < directSyncCount; ++rel) {
                    const UINT slot = index + rel;
                    if (matchedHeap->slotQuickKeys_[slot].load(std::memory_order_acquire) == 0ull) {
                        continue;
                    }
                    auto& stripe = matchedHeap->ViewStripe(slot);
                    if (!stripe.cbvSnapshotCount.load(std::memory_order_acquire)) {
                        continue;
                    }
                    std::lock_guard guard(stripe.mutex);
                    const auto found = stripe.views.find(slot);
                    if (found != stripe.views.end()) {
                        const HRESULT pinHr = pinStripeSlotLocked(slot, found->second);
                        if (FAILED(pinHr)) return pinHr;
                    }
                }
            } else {
                for (UINT k = 0; k < (std::min)(directSyncCount, kNativeViewStripeCount); ++k) {
                    auto& stripe = matchedHeap->ViewStripe(index + k);
                    if (!stripe.cbvSnapshotCount.load(std::memory_order_acquire)) continue;
                    std::lock_guard guard(stripe.mutex);
                    if (directSyncCount < stripe.views.size()) {
                        for (UINT s = index + k; s < index + directSyncCount; s += kNativeViewStripeCount) {
                            if (matchedHeap->slotQuickKeys_[s].load(std::memory_order_acquire) == 0ull) {
                                continue;
                            }
                            const auto found = stripe.views.find(s);
                            if (found != stripe.views.end()) {
                                const HRESULT pinHr = pinStripeSlotLocked(s, found->second);
                                if (FAILED(pinHr)) return pinHr;
                            }
                        }
                    } else {
                        for (const auto& [slot, view] : stripe.views) {
                            if (slot < index || slot - index >= directSyncCount || !view || !view->cbvSnapshot) continue;
                            const HRESULT pinHr = pinStripeSlotLocked(slot, view);
                            if (FAILED(pinHr)) return pinHr;
                        }
                    }
                }
            }
        }
        const UINT totalCbvPins = inlineDirectCbvCount + static_cast<UINT>(overflowDirectCbvs.size());
        if (totalCbvPins > 0u) {
            if (!outLease) {
                return recordResolveFailure("direct_cbv_no_owner", E_INVALIDARG);
            }
            const bool noUavShadows =
                (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) == 0u);
            ComPtr<DynamicTableLease> directPins;
            directPins.Attach(new (std::nothrow) DynamicTableLease());
            if (!directPins) {
                return recordResolveFailure("direct_cbv_lease_oom", E_OUTOFMEMORY);
            }
            try {
                if (totalCbvPins > DynamicTableLease::kInlineDirectCbvCap) {
                    directPins->overflowDirectCbvs_.reserve(
                        totalCbvPins - DynamicTableLease::kInlineDirectCbvCap);
                }
                directPins->directCbvPinTable_ = pendingPinTable;
                for (UINT i = 0u; i < totalCbvPins; ++i) {
                    auto& item = (i < inlineDirectCbvCount)
                        ? inlineDirectCbvs[i]
                        : overflowDirectCbvs[i - inlineDirectCbvCount];
                    if (directPins->inlineDirectCbvCount_ < DynamicTableLease::kInlineDirectCbvCap) {
                        directPins->inlineDirectCbvs_[directPins->inlineDirectCbvCount_++] =
                            DynamicTableLease::DirectCbvItem{item.slot, std::move(item.snapshot)};
                    } else {
                        directPins->overflowDirectCbvs_.push_back(
                            DynamicTableLease::DirectCbvItem{item.slot, std::move(item.snapshot)});
                    }
                    item.pinned = false;
                }
            } catch (const std::bad_alloc&) {
                return recordResolveFailure("direct_cbv_pin_oom", E_OUTOFMEMORY);
            }
            directPins->visible_ = matchedHeap->visible_;
            directPins->base_ = index;
            directPins->count_ = directSyncCount;
            if (!noUavShadows) {
                // Callers use lease metadata rather than scanning a direct table.
                CollectUavShadowsForGpuRange(
                    D3D12_GPU_DESCRIPTOR_HANDLE{titleHandle}, directSyncCount, directPins->uavShadows_);
            }
            *outLease = std::move(directPins);
        }
        publishTable(index, directSyncCount);
        cpuMirrorStats_.resolveDirectInPlace.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    };

    const auto leaseExactCbvTable = [&](UINT count, bool fromHighEnd = false) noexcept
        -> ComPtr<DynamicTableLease> {
        auto lease = LeaseDynamicViews(*matchedHeap, count, /*allowPressureDrain=*/false, fromHighEnd, &allocationFailure);
        if (!lease && allocationFailure.requested > 0u && count <= allocationFailure.capacity) {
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
            if (auto lease = LeaseDynamicViews(*matchedHeap, initialCount, /*allowPressureDrain=*/false, false, &allocationFailure)) {
                outLeasedCount = initialCount;
                return lease;
            }
            failedPoolLeaseReq = allocationFailure.requested;
        }
        if (!requireFullSpan && allowFallbackShrink) {
            constexpr std::array<UINT, 6u> kFallbackCaps{1024u, 512u, 256u, 128u, 64u, 32u};
            for (const UINT cap : kFallbackCaps) {
                if (cap >= initialCount || cap > poolCap || cap < requiredSpan) {
                    continue;
                }
                if (auto lease = LeaseDynamicViews(*matchedHeap, cap, /*allowPressureDrain=*/false, false, &allocationFailure)) {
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
        CbvSnapshotPtr snapshot;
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
            if (tok.cbv.titleSize == 0u) {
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
            // Obtain the current upload address from the staging allocator.
            // Descriptor-side byte counts cannot prove that a ring slice is live.
            D3D12_CONSTANT_BUFFER_VIEW_DESC refreshed{};
            CbvSnapshotPtr snapshot;
            const bool ok =
                SUCCEEDED(RestageCbv(tok.cbv.titleAddr, tok.cbv.titleSize, refreshed, snapshot)) &&
                snapshot && IsValidCbvDesc(refreshed);
            if (!ok) {
                outBuf[ioCount++] = PreRestagedCbvSlot{baseRelIdx + i, refreshed, false, 0ull, baseSig, {}};
                return false;
            }
            const uint64_t fullCbvSig = ComputeCbvStateSig(tok, refreshed);
            if (!inDirectRange) {
                outBuf[ioCount++] = PreRestagedCbvSlot{
                    baseRelIdx + i, refreshed, true, fullCbvSig, baseSig, snapshot};
                return false;
            }
            const bool unchangedSlot = (prevSig == fullCbvSig && slotNative);
            bool directSafe = unchangedSlot;
            if (!directSafe) {
                bool slotBound = matchedHeap->IsDirectCbvSlotBound(slot);
                directSafe = isDirectCbvUpdateSafe(prevSig, slotNative, slotBound, baseSig, fullCbvSig);
                if (!directSafe && slotBound && directCbvHasDrainingGen_.load(std::memory_order_acquire)) {
                    RetireCompletedDirectCbvBoundsLocked(/*allowFlip=*/false);
                    slotBound = matchedHeap->IsDirectCbvSlotBound(slot);
                    directSafe = isDirectCbvUpdateSafe(prevSig, slotNative, slotBound, baseSig, fullCbvSig);
                }
            }
            outBuf[ioCount++] = PreRestagedCbvSlot{
                baseRelIdx + i, refreshed, true, fullCbvSig, baseSig, snapshot};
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
            const bool unchangedNative = (curSig == sig && curNative);
            if (!outLease || !sigs || slot >= matchedHeap->lastSyncedTokenSigCount_ ||
                (!unchangedNative && !isDirectCbvUpdateSafe(
                    curSig, curNative, matchedHeap->IsDirectCbvSlotBound(slot), baseSig, sig))) {
                return DirectCbvSyncStatus::Conflict;
            }
            if (!addPendingDirectCbv(slot, preCbv.snapshot)) {
                return DirectCbvSyncStatus::Conflict;
            }
            if (unchangedNative) {
                const auto it = stripe.views.find(slot);
                if (it != stripe.views.end() && it->second &&
                    it->second->cbvSnapshot == preCbv.snapshot) {
                    return DirectCbvSyncStatus::Unchanged;
                }
            }
            try {
                auto view = std::make_shared<NativeView>();
                view->cbvSnapshot = preCbv.snapshot;
                view->key = cbvDesc.BufferLocation;
                displacedView = StoreNativeViewLocked(*matchedHeap, slot, std::move(view));
                matchedHeap->slotQuickKeys_[slot].store(cbvDesc.BufferLocation, std::memory_order_release);
            } catch (const std::bad_alloc&) {
                return DirectCbvSyncStatus::Conflict;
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
            matchedHeap->SetEncodedStride(slot, 0u);
            matchedHeap->initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
            matchedHeap->StoreLastSyncedTokenSig(slot, sig);
            matchedHeap->InvalidateWriteMemo(slot);
            cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
        }
        displacedView.reset();
        return DirectCbvSyncStatus::Synced;
    };

    const auto publishLease = [&](ComPtr<DynamicTableLease>& lease,
                                  UINT coveredCount = 0u) noexcept -> HRESULT {
        const UINT effectiveCount = (coveredCount != 0u) ? coveredCount : lease->Count();
        if (effectiveCount > lease->Count() ||
            !descriptor_bridge_detail::TableResultCovers(
                clampedCount, effectiveCount, outResolvedCount ? requiredSpan : clampedCount)) {
            return recordResolveFailure("lease_partial", E_OUTOFMEMORY);
        }
        publishTable(lease->BaseIndex(), effectiveCount);
        *outLease = std::move(lease);
        cpuMirrorStats_.resolveDynLease.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    };

    std::span<const uint32_t> effectiveHalfViewRelSlots = halfViewRelSlots;

    const auto populateMirroredLease = [&](ComPtr<DynamicTableLease>& lease,
                                           UINT leaseCount,
                                           const CpuMirrorToken* preReadTokens,
                                           UINT preReadCount,
                                           const PreRestagedCbvSlot* preRestagedCbvs = nullptr,
                                           UINT preRestagedCbvCount = 0u) noexcept -> HRESULT {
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
        std::array<uint64_t, 256u> chunkViewAddrs{};
        uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
        uint64_t* const mappedVa = matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire);
        const ScarlettResourceAddressRegistry* const vaReg =
            mappedVa ? resourceRegistry_.load(std::memory_order_acquire) : nullptr;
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
                    chunkViewAddrs[i] = 0ull;
                    const UINT relIdx = chunkBase + i;
                    const UINT srcSlot = index + relIdx;
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + relIdx))};
                    const bool isHalfSlot =
                        !effectiveHalfViewRelSlots.empty() &&
                        IsRelativeSlotHalfView(effectiveHalfViewRelSlots, relIdx);
                    if (stagingLockCount != 0u && curTokens[i].magic != kCpuMirrorTokenMagic) {
                        flushCopyRun();
                    }
                    if (curTokens[i].magic == kCpuMirrorTokenMagic) {
                        const uint8_t tokenKind = UnpackKind(curTokens[i].kindAndGen);
                        const bool tokenCanRematerialize =
                            IsPendingRawToken(curTokens[i]) ||
                            tokenKind == kCpuMirrorKindLazySrv ||
                            tokenKind == kCpuMirrorKindLazyUav ||
                            tokenKind == kCpuMirrorKindDeferredUmaTex;
                        const bool useStagingCache =
                            !isHalfSlot &&
                            (matchedHeap->viewStripes_ && directSigs != nullptr && srcSlot < directSigCount &&
                             tokenKind != kCpuMirrorKindCbv);
                        const uint64_t sig = ComputeCpuMirrorTokenSig(curTokens[i]);
                        const CpuMirrorToken& stagingTok = curTokens[i];
                        const uint64_t stagingSig = sig;
                        if (useStagingCache && stagingSig != 0ull) {
                            const auto stagingMatches = [&]() noexcept {
                                return directSigs[srcSlot].load(std::memory_order_acquire) == stagingSig &&
                                    matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) ==
                                        Heap::kSlotStateNative &&
                                    (!IsPendingRawToken(stagingTok) || !matchedHeap->IsPendingRawDirty(srcSlot));
                            };
                            const bool wasAlreadySynced = stagingMatches();
                            // Overflow ring slots (srcSlot >= directLimit) are never directly
                            // GPU-visible; when not already cached in staging, materialize
                            // straight into dstVis to avoid SyncDirectMirroredSlot + ViewStripe
                            // lock churn + staging->visible CopyDescriptorsSimple.
                            const bool skipStagingSyncForOverflow =
                                !wasAlreadySynced && srcSlot >= directLimit &&
                                !IsPendingRawToken(stagingTok) &&
                                tokenKind != kCpuMirrorKindDeferredUmaTex;
                            if (!skipStagingSyncForOverflow) {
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
                                    if (hasStagedView) {
                                        if (mappedVa) {
                                            chunkViewAddrs[i] = ComputeNativeViewTitleVa(*found->second, vaReg);
                                        }
                                        lease->views_.push_back(found->second);
                                    } else if (tokenCanRematerialize) {
                                        lease->hasUnresolvedSlot_ = true;
                                    }
                                    if (hasUavShadow) {
                                        lease->resources_.push_back(stagedShadow.shadowResource);
                                        if (stagedShadow.sourceNativeResource) {
                                            lease->resources_.push_back(stagedShadow.sourceNativeResource);
                                        }
                                        lease->uavShadows_.push_back(std::move(stagedShadow));
                                        lease->maxUavShadowRelSlot_ = (std::max)(lease->maxUavShadowRelSlot_, relIdx + 1u);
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
                                lease->cbvSnapshots_.push_back(preCbv->snapshot);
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
                                CbvSnapshotPtr cbvSnapshot;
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
                                        &extraRawShadowRes, &cbvSnapshot,
                                        mappedVa ? &chunkViewAddrs[i] : nullptr);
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
                                    if (cbvSnapshot) lease->cbvSnapshots_.push_back(std::move(cbvSnapshot));
                                    if (retainedRes) {
                                        lease->resources_.push_back(std::move(retainedRes));
                                    } else if (tokenCanRematerialize) {
                                        lease->hasUnresolvedSlot_ = true;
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
                                        lease->maxUavShadowRelSlot_ = (std::max)(lease->maxUavShadowRelSlot_, relIdx + 1u);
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
                                    if (tokenCanRematerialize) {
                                        lease->hasUnresolvedSlot_ = true;
                                    }
                                    chunkViewAddrs[i] = 0ull;
                                    writeNullDynamicSlot(relIdx, dstVis);
                                    cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                        }
                    } else if (matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) != 0u) {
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
                                    if (mappedVa) {
                                        chunkViewAddrs[i] = ComputeNativeViewTitleVa(*found->second, vaReg);
                                    }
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
                                    lease->maxUavShadowRelSlot_ = (std::max)(lease->maxUavShadowRelSlot_, relIdx + 1u);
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
                                            lease->maxUavShadowRelSlot_ = (std::max)(lease->maxUavShadowRelSlot_, relIdx + 1u);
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
                                            lease->maxUavShadowRelSlot_ = (std::max)(lease->maxUavShadowRelSlot_, relIdx + 1u);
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
                if (mappedVa) {
                    for (UINT i = 0u; i < chunkLen; ++i) {
                        const UINT dstSlot = dynBase + chunkBase + i;
                        if (dstSlot < Heap::kLiveViewAddressEntries) {
                            mappedVa[dstSlot] = chunkViewAddrs[i];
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
        if (mappedVa) {
            if (ID3D12Resource* const viewAddrRes = matchedHeap->liveViewAddressBuffer_.Get()) {
                lease->viewAddresses_ = viewAddrRes;
            }
        }
        return publishLease(lease);
    };

    constexpr UINT kSmallMirroredTableMax = 384u;

    const auto resolveSmallMirroredLease = [&](const CpuMirrorToken* tokens,
                                                const PreRestagedCbvSlot* preCbvs,
                                                UINT preCbvCount,
                                                const char* failureReason) noexcept -> HRESULT {
        if (!outLease || !matchedHeap->dynamicPool_) {
            return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
        }
        auto& pool = *matchedHeap->dynamicPool_;
        const uint64_t epoch = DirectMirrorCacheEpoch();
        const uint64_t invEpoch = vaInvalidationEpoch_.load(std::memory_order_acquire);
        const uint64_t recEvictEpoch = cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire);
        const uint64_t texEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        const uint64_t topEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);

        // Zero-pin weak active-lease sharing: deduplicates live tables (including
        // CBV, SRV, UAV, Lazy, PendingRaw, DeferredUmaTex, empty holes, and
        // same-source prefix spans such as 181 vs 182) without pinning pool slots.
        std::array<DynamicTablePool::ActiveSlotKey, kSmallMirroredTableMax> slotKeys{};
        std::array<PreRestagedCbvSlot, 64u> localPreCbvs{};
        UINT localPreCbvCount = 0u;
        if (preCbvs && preCbvCount > 0u) {
            localPreCbvCount = (std::min)(preCbvCount, static_cast<UINT>(localPreCbvs.size()));
            std::copy_n(preCbvs, localPreCbvCount, localPreCbvs.data());
        }
        std::atomic<uint64_t>* const directSigs = matchedHeap->EnsureLastSyncedTokenSigs();
        const UINT directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        bool hasNonTokenSlot = false;
        bool hasViewRecord = false;
        bool hasPendingRaw = false;
        bool hasLazySlot = false;
        bool hasDeferredUmaTex = false;
        bool shareable = (clampedCount != 0u && clampedCount <= slotKeys.size());
        // Per-table exact epoch check: only gate on epochs relevant to slot kinds
        // actually present in this table so unrelated resource/texture churn never
        // invalidates clean CBV/SRV/UAV tables.
        const auto epochsCurrent = [&]() noexcept -> bool {
            if (hasNonTokenSlot && DirectMirrorCacheEpoch() != epoch) return false;
            if ((hasPendingRaw || hasDeferredUmaTex) &&
                vaInvalidationEpoch_.load(std::memory_order_acquire) != invEpoch) return false;
            if (hasViewRecord &&
                cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire) != recEvictEpoch) return false;
            if (hasDeferredUmaTex &&
                deferredTexEvictEpoch_.load(std::memory_order_acquire) != texEvictEpoch) return false;
            return true;
        };
        if (shareable) {
            for (UINT i = 0u; i < clampedCount; ++i) {
                const uint64_t halfKeyBit =
                    (!effectiveHalfViewRelSlots.empty() &&
                     IsRelativeSlotHalfView(effectiveHalfViewRelSlots, i))
                        ? (1ull << 55u) : 0ull;
                const auto& token = tokens[i];
                const UINT srcSlot = index + i;
                if (token.magic != kCpuMirrorTokenMagic) {
                    if (matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) == 0u) {
                        slotKeys[i] = DynamicTablePool::ActiveSlotKey{0ull, 0ull, halfKeyBit};
                        continue;
                    }
                    if (matchedHeap->IsDirty(srcSlot) ||
                        ((matchedHeap->lazySrvCount_.load(std::memory_order_acquire) != 0u ||
                          matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
                         matchedHeap->HasMetaBit(srcSlot))) {
                        pool.shareDiag_.notShareNonTok.fetch_add(1ull, std::memory_order_relaxed);
                        shareable = false;
                        break;
                    }
                    hasNonTokenSlot = true;
                    const uint64_t qk = matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                    const uint64_t ds = (directSigs && srcSlot < directSigCount)
                        ? directSigs[srcSlot].load(std::memory_order_acquire) : 0ull;
                    slotKeys[i].w0 = (uint64_t{srcSlot} << 32u) | uint64_t{matchedHeap->GetSlotEncodedStride(srcSlot)};
                    slotKeys[i].w1 = qk ^ SplitMix64(ds);
                    slotKeys[i].w2 = (1ull << 56u) | halfKeyBit;
                    continue;
                }
                const uint8_t kind = UnpackKind(token.kindAndGen);
                if (kind == kCpuMirrorKindCbv) {
                    if (token.cbv.titleAddr == 0ull) {
                        slotKeys[i] = DynamicTablePool::ActiveSlotKey{0ull, 0ull, halfKeyBit};
                        continue;
                    }
                    const uint32_t gen = UnpackGen(token.kindAndGen);
                    if (gen == 0u || gen != CbvTokenCheck(token)) {
                        pool.shareDiag_.notShareCbvFail.fetch_add(1ull, std::memory_order_relaxed);
                        shareable = false;
                        break;
                    }
                    D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{};
                    if (token.cbv.titleSize != 0u) {
                        const uint64_t baseSig = ComputeCpuMirrorTokenSig(token);
                        const PreRestagedCbvSlot* pre = findPreRestagedCbv(
                            localPreCbvs.data(), localPreCbvCount, i);
                        if (pre && pre->baseSig == baseSig) {
                            if (!pre->valid) {
                                pool.shareDiag_.notShareCbvFail.fetch_add(1ull, std::memory_order_relaxed);
                                shareable = false;
                                break;
                            }
                            cbvDesc = pre->desc;
                        } else if (localPreCbvCount < localPreCbvs.size()) {
                            CbvSnapshotPtr snapshot;
                            const bool ok =
                                SUCCEEDED(RestageCbv(token.cbv.titleAddr, token.cbv.titleSize, cbvDesc, snapshot)) &&
                                snapshot && IsValidCbvDesc(cbvDesc);
                            const uint64_t fullSig = ok ? ComputeCbvStateSig(token, cbvDesc) : 0ull;
                            localPreCbvs[localPreCbvCount++] = PreRestagedCbvSlot{
                                i, cbvDesc, ok, fullSig, baseSig, std::move(snapshot)};
                            if (!ok) {
                                pool.shareDiag_.notShareCbvFail.fetch_add(1ull, std::memory_order_relaxed);
                                shareable = false;
                                break;
                            }
                        } else {
                            pool.shareDiag_.notShareCbvLim.fetch_add(1ull, std::memory_order_relaxed);
                            shareable = false;
                            break;
                        }
                    } else {
                        cbvDesc = {token.cbv.gpuVa, token.cbv.alignedSize};
                        if (!IsValidCbvDesc(cbvDesc)) {
                            pool.shareDiag_.notShareCbvFail.fetch_add(1ull, std::memory_order_relaxed);
                            shareable = false;
                            break;
                        }
                    }
                    slotKeys[i].w0 = uint64_t{cbvDesc.SizeInBytes};
                    slotKeys[i].w1 = cbvDesc.BufferLocation;
                    slotKeys[i].w2 = (2ull << 56u) | halfKeyBit;
                    continue;
                }
                hasViewRecord = true;
                if (IsPendingRawToken(token)) {
                    hasPendingRaw = true;
                }
                if (kind == kCpuMirrorKindDeferredUmaTex) {
                    hasDeferredUmaTex = true;
                }
                if (kind == kCpuMirrorKindLazySrv || kind == kCpuMirrorKindLazyUav) {
                    hasLazySlot = true;
                }
                slotKeys[i].w0 = (uint64_t{token.view.recordId} << 32u) | uint64_t{token.kindAndGen};
                slotKeys[i].w1 = token.view.contentHash;
                slotKeys[i].w2 = (3ull << 56u) | halfKeyBit | uint64_t{token.view.encodedStride};
            }
            if (shareable && !epochsCurrent()) {
                pool.shareDiag_.notShareEpoch.fetch_add(1ull, std::memory_order_relaxed);
                shareable = false;
            }
        }
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        size_t srcSetIdx = 0u;
        size_t contentSetIdx = 0u;
        const uint64_t firstKeyMix =
            shareable ? (slotKeys[0].w0 ^ slotKeys[0].w1 ^ slotKeys[0].w2) : 0ull;
        if (shareable) {
            cpuMirrorStats_.srvTableReuseCandidates.fetch_add(1ull, std::memory_order_relaxed);
            digestLo = SplitMix64(uint64_t{clampedCount} ^ 0x243F6A8885A308D3ull);
            digestHi = SplitMix64(uint64_t{clampedCount} ^ 0x13198A2E03707344ull);
            for (UINT i = 0u; i < clampedCount; ++i) {
                const auto& k = slotKeys[i];
                digestLo = SplitMix64(digestLo ^ k.w0);
                digestHi = SplitMix64(digestHi ^ (k.w1 ^ (uint64_t{i} << 48u)));
                digestLo = SplitMix64(digestLo ^ k.w2);
                digestHi = SplitMix64(digestHi ^ std::rotl(k.w0 ^ k.w2, 23));
            }
            srcSetIdx = static_cast<size_t>(SplitMix64(uint64_t{index})) &
                (DynamicTablePool::kActiveSrcSets - 1u);
            contentSetIdx = static_cast<size_t>(digestLo ^ (digestHi >> 17u)) &
                (DynamicTablePool::kActiveContentSets - 1u);
            const size_t keyBytes = static_cast<size_t>(clampedCount) * sizeof(DynamicTablePool::ActiveSlotKey);
            ComPtr<DynamicTableLease> existing;
            bool needRecordLiveCheck = false;
            bool sawEpochReject = false;
            bool sawPrefixShort = false;
            bool sawKeyDiffCbvOnly = false;
            {
                std::lock_guard poolLock(pool.mutex);
                if (pool.activeShare_) {
                    // Returns 0=mismatch, 1=exact epoch match, 2=needs IsRecordLive rescue.
                    const auto checkWayEpochs = [&](const DynamicTablePool::ActiveTableWay& way) noexcept -> int {
                        if (way.hasNonTokenSlot && way.directMirrorEpoch != epoch) return 0;
                        if ((way.hasPendingRaw || way.hasDeferredUmaTex) &&
                            way.invalidationEpoch != invEpoch) return 0;
                        if (way.hasDeferredUmaTex && way.texEvictEpoch != texEvictEpoch) return 0;
                        if (way.hasUnresolvedSlot &&
                            (way.topologyEpoch != topEpoch ||
                             (way.hasLazySlot && way.directMirrorEpoch != epoch))) return 0;
                        if (way.hasViewRecord && way.recordEvictEpoch != recEvictEpoch) return 2;
                        return 1;
                    };
                    for (auto& way : pool.activeShare_->srcSets[srcSetIdx]) {
                        if (!way.lease || way.keyLo != uint64_t{index}) {
                            continue;
                        }
                        if (way.count < clampedCount) {
                            sawPrefixShort = true;
                            continue;
                        }
                        if (way.maxUavShadowRelSlot > clampedCount) {
                            continue;
                        }
                        const int epState = checkWayEpochs(way);
                        if (epState == 0) {
                            sawEpochReject = true;
                            continue;
                        }
                        auto* const cand = way.lease;
                        if (way.keyHi == firstKeyMix &&
                            cand->activeSlotKeys_.size() >= clampedCount &&
                            std::memcmp(cand->activeSlotKeys_.data(), slotKeys.data(), keyBytes) == 0 &&
                            cand->TryAddRef()) {
                            existing.Attach(cand);
                            needRecordLiveCheck = (epState == 2);
                            break;
                        } else if (!sawKeyDiffCbvOnly && cand->activeSlotKeys_.size() >= clampedCount) {
                            bool onlyCbvVaDiff = true;
                            bool anyCbvDiff = false;
                            for (UINT k = 0u; k < clampedCount; ++k) {
                                const auto& a = cand->activeSlotKeys_[k];
                                const auto& b = slotKeys[k];
                                if (a == b) continue;
                                if ((a.w2 >> 56u) == 2u && a.w2 == b.w2 && a.w0 == b.w0) {
                                    anyCbvDiff = true;
                                } else {
                                    onlyCbvVaDiff = false;
                                    break;
                                }
                            }
                            if (onlyCbvVaDiff && anyCbvDiff) {
                                sawKeyDiffCbvOnly = true;
                            }
                        }
                    }
                    if (!existing) {
                        for (auto& way : pool.activeShare_->contentSets[contentSetIdx]) {
                            if (!way.lease || way.keyLo != digestLo || way.keyHi != digestHi ||
                                way.count != clampedCount) {
                                continue;
                            }
                            const int epState = checkWayEpochs(way);
                            if (epState == 0) {
                                sawEpochReject = true;
                                continue;
                            }
                            auto* const cand = way.lease;
                            if (cand->activeSlotKeys_.size() == clampedCount &&
                                std::memcmp(cand->activeSlotKeys_.data(), slotKeys.data(), keyBytes) == 0 &&
                                cand->TryAddRef()) {
                                existing.Attach(cand);
                                needRecordLiveCheck = (epState == 2);
                                break;
                            }
                        }
                    }
                }
            }
            if (existing) {
                bool liveOk = true;
                if (needRecordLiveCheck) {
                    CpuMirrorRecordStore* const store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
                    if (!store) {
                        liveOk = false;
                    } else {
                        for (UINT i = 0u; i < clampedCount; ++i) {
                            if ((slotKeys[i].w2 >> 56u) != 3u) continue;
                            const uint32_t recId = static_cast<uint32_t>(slotKeys[i].w0 >> 32u);
                            const uint32_t expectedGen = UnpackGen(static_cast<uint32_t>(slotKeys[i].w0));
                            if (!store->IsRecordLive(recId, expectedGen)) {
                                liveOk = false;
                                break;
                            }
                        }
                    }
                }
                const bool topOk = !existing->HasUnresolvedSlot() ||
                    (vaTopologyEpoch_.load(std::memory_order_acquire) == topEpoch &&
                     (!hasLazySlot || DirectMirrorCacheEpoch() == epoch));
                if (liveOk && epochsCurrent() && topOk) {
                    if (needRecordLiveCheck) {
                        pool.shareDiag_.liveRecHits.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    pool.activeShareHits.fetch_add(1ull, std::memory_order_relaxed);
                    cpuMirrorStats_.srvTableReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                    return publishLease(existing, clampedCount);
                }
                existing.Reset();
            }
            if (sawEpochReject) {
                pool.shareDiag_.epochReject.fetch_add(1ull, std::memory_order_relaxed);
            } else if (sawPrefixShort) {
                pool.shareDiag_.prefixShort.fetch_add(1ull, std::memory_order_relaxed);
            } else if (sawKeyDiffCbvOnly) {
                pool.shareDiag_.keyDiffCbvOnly.fetch_add(1ull, std::memory_order_relaxed);
            }
        }

        auto lease = leaseExactCbvTable(clampedCount);
        if (!lease) {
            return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
        }
        const HRESULT hr = populateMirroredLease(
            lease, clampedCount, tokens, clampedCount,
            localPreCbvs.data(), localPreCbvCount);
        if (SUCCEEDED(hr) && shareable && *outLease && epochsCurrent()) {
            auto& snapshot = *outLease->Get();
            const bool hasUnres = snapshot.HasUnresolvedSlot();
            const bool topOk = !hasUnres ||
                vaTopologyEpoch_.load(std::memory_order_acquire) == topEpoch;
            if (topOk) {
                try {
                    snapshot.activeSlotKeys_.assign(slotKeys.data(), slotKeys.data() + clampedCount);
                    std::lock_guard poolLock(pool.mutex);
                    if (epochsCurrent()) {
                        if (!pool.activeShare_) {
                            auto* tables = new (std::nothrow) DynamicTablePool::ActiveShareTables{};
                            if (tables) {
                                pool.activeShare_.reset(tables);
                            }
                        }
                        if (pool.activeShare_) {
                            const auto wayIsStale = [&](const DynamicTablePool::ActiveTableWay& way) noexcept -> bool {
                                return (way.hasNonTokenSlot && way.directMirrorEpoch != epoch) ||
                                    ((way.hasPendingRaw || way.hasDeferredUmaTex) && way.invalidationEpoch != invEpoch) ||
                                    (way.hasDeferredUmaTex && way.texEvictEpoch != texEvictEpoch) ||
                                    (way.hasUnresolvedSlot &&
                                     (way.topologyEpoch != topEpoch ||
                                      (way.hasLazySlot && way.directMirrorEpoch != epoch)));
                            };
                            auto& srcWays = pool.activeShare_->srcSets[srcSetIdx];
                            size_t srcWay = DynamicTablePool::kActiveWays;
                            size_t emptyWay = DynamicTablePool::kActiveWays;
                            size_t staleWay = DynamicTablePool::kActiveWays;
                            size_t sameIdxSameHalfWay = DynamicTablePool::kActiveWays;
                            UINT sameIdxSameHalfCount = UINT_MAX;
                            size_t sameIdxOtherWay = DynamicTablePool::kActiveWays;
                            UINT sameIdxOtherCount = UINT_MAX;
                            const bool curHasHalfView = !effectiveHalfViewRelSlots.empty();
                            for (size_t w = 0u; w < DynamicTablePool::kActiveWays; ++w) {
                                const auto& way = srcWays[w];
                                if (!way.lease) {
                                    if (emptyWay == DynamicTablePool::kActiveWays) emptyWay = w;
                                    continue;
                                }
                                if (way.keyLo == uint64_t{index} && way.count <= clampedCount &&
                                    way.keyHi == firstKeyMix &&
                                    way.lease->activeSlotKeys_.size() >= way.count &&
                                    std::memcmp(way.lease->activeSlotKeys_.data(), slotKeys.data(),
                                                static_cast<size_t>(way.count) * sizeof(DynamicTablePool::ActiveSlotKey)) == 0) {
                                    srcWay = w;
                                    break;
                                }
                                if (wayIsStale(way) && staleWay == DynamicTablePool::kActiveWays) {
                                    staleWay = w;
                                }
                                if (way.keyLo == uint64_t{index}) {
                                    if (way.hasHalfView == curHasHalfView) {
                                        if (way.count < sameIdxSameHalfCount) {
                                            sameIdxSameHalfCount = way.count;
                                            sameIdxSameHalfWay = w;
                                        }
                                    } else if (way.count < sameIdxOtherCount) {
                                        sameIdxOtherCount = way.count;
                                        sameIdxOtherWay = w;
                                    }
                                }
                            }
                            if (srcWay == DynamicTablePool::kActiveWays) {
                                if (emptyWay < DynamicTablePool::kActiveWays) {
                                    srcWay = emptyWay;
                                } else if (staleWay < DynamicTablePool::kActiveWays) {
                                    srcWay = staleWay;
                                } else if (sameIdxSameHalfWay < DynamicTablePool::kActiveWays) {
                                    srcWay = sameIdxSameHalfWay;
                                } else if (sameIdxOtherWay < DynamicTablePool::kActiveWays) {
                                    srcWay = sameIdxOtherWay;
                                } else {
                                    srcWay = static_cast<size_t>(pool.activeShare_->srcNextWay[srcSetIdx]++ &
                                                                 (DynamicTablePool::kActiveWays - 1u));
                                    pool.shareDiag_.srcEvicts.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                            const int32_t srcSlotId = static_cast<int32_t>(
                                srcSetIdx * DynamicTablePool::kActiveWays + srcWay);
                            if (srcWays[srcWay].lease && srcWays[srcWay].lease->activeSrcSlot_ == srcSlotId) {
                                srcWays[srcWay].lease->activeSrcSlot_ = -1;
                            }
                            srcWays[srcWay] = DynamicTablePool::ActiveTableWay{
                                &snapshot, uint64_t{index}, firstKeyMix,
                                epoch, invEpoch, recEvictEpoch, texEvictEpoch, topEpoch,
                                clampedCount, snapshot.maxUavShadowRelSlot_,
                                hasNonTokenSlot, hasViewRecord, hasPendingRaw, hasLazySlot,
                                hasDeferredUmaTex, hasUnres, curHasHalfView};
                            snapshot.activeSrcSlot_ = srcSlotId;

                            auto& contentWays = pool.activeShare_->contentSets[contentSetIdx];
                            size_t contentWay = DynamicTablePool::kActiveWays;
                            emptyWay = DynamicTablePool::kActiveWays;
                            staleWay = DynamicTablePool::kActiveWays;
                            for (size_t w = 0u; w < DynamicTablePool::kActiveWays; ++w) {
                                const auto& way = contentWays[w];
                                if (!way.lease) {
                                    if (emptyWay == DynamicTablePool::kActiveWays) emptyWay = w;
                                    continue;
                                }
                                if (way.keyLo == digestLo && way.keyHi == digestHi && way.count == clampedCount) {
                                    contentWay = w;
                                    break;
                                }
                                if (wayIsStale(way) && staleWay == DynamicTablePool::kActiveWays) {
                                    staleWay = w;
                                }
                            }
                            if (contentWay == DynamicTablePool::kActiveWays) {
                                contentWay = (emptyWay < DynamicTablePool::kActiveWays) ? emptyWay
                                    : (staleWay < DynamicTablePool::kActiveWays) ? staleWay
                                    : static_cast<size_t>(pool.activeShare_->contentNextWay[contentSetIdx]++ &
                                                          (DynamicTablePool::kActiveWays - 1u));
                                if (emptyWay == DynamicTablePool::kActiveWays &&
                                    staleWay == DynamicTablePool::kActiveWays) {
                                    pool.shareDiag_.contentEvicts.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                            const int32_t contentSlotId = static_cast<int32_t>(
                                contentSetIdx * DynamicTablePool::kActiveWays + contentWay);
                            if (contentWays[contentWay].lease &&
                                contentWays[contentWay].lease->activeContentSlot_ == contentSlotId) {
                                contentWays[contentWay].lease->activeContentSlot_ = -1;
                            }
                            contentWays[contentWay] = DynamicTablePool::ActiveTableWay{
                                &snapshot, digestLo, digestHi,
                                epoch, invEpoch, recEvictEpoch, texEvictEpoch, topEpoch,
                                clampedCount, snapshot.maxUavShadowRelSlot_,
                                hasNonTokenSlot, hasViewRecord, hasPendingRaw, hasLazySlot,
                                hasDeferredUmaTex, hasUnres, curHasHalfView};
                            snapshot.activeContentSlot_ = contentSlotId;
                        }
                    }
                } catch (const std::bad_alloc&) {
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
        if (inlineDirectCbvCount != 0u || !overflowDirectCbvs.empty()) {
            clearPendingDirectCbvs();
        }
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

        bool ok = true;
        UINT off = 0u;
        if (snapshot != nullptr && snapshotCount > 0u) {
            const UINT snapLen = (std::min)(snapshotCount, syncCount);
            for (UINT i = 0u; i < snapLen; ++i) {
                if (!sync(snapshot[i], i)) {
                    ok = false;
                    break;
                }
            }
            off = snapLen;
        }
        if (ok && off < syncCount) {
            std::vector<CpuMirrorToken> chunk;
            try {
                chunk.resize((std::min)(UINT{128u}, syncCount - off));
            } catch (const std::bad_alloc&) {
                ok = false;
            }
            while (ok && off < syncCount) {
                const UINT length = (std::min)(static_cast<UINT>(chunk.size()), syncCount - off);
                if (!ReadCpuMirrorTokenRange(*matchedHeap, index + off, length, chunk.data())) {
                    ok = false;
                    break;
                }
                for (UINT i = 0u; i < length; ++i) {
                    if (!sync(chunk[i], off + i)) {
                        ok = false;
                        break;
                    }
                }
                off += length;
            }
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
        bool allHalfSlotsVerifiedNoTwin = true;
        UINT requiredHalfLeaseSpan = clampedCount;
        for (const uint32_t relIdx : halfViewRelSlots) {
            const UINT srcSlot = index + relIdx;
            bool slotNeedsTwin = false;
            bool slotVerified = false;
            if (useMirror && srcSlot < matchedHeap->cpuRanges_[0].count) {
                CpuMirrorToken tok{};
                const bool tokReadOk = ReadCpuMirrorSlotToken(*matchedHeap, srcSlot, tok);
                if (tokReadOk && tok.magic == kCpuMirrorTokenMagic) {
                    const uint8_t rawKind = UnpackKind(tok.kindAndGen);
                    CpuMirrorToken effTok = tok;
                    bool tokValid = true;
                    if (IsPendingRawToken(tok)) {
                        tokValid = ResolvePendingRawToken(tok, true, effTok, nullptr) &&
                                   effTok.magic == kCpuMirrorTokenMagic;
                    }
                    if (rawKind == kCpuMirrorKindCbv) {
                        slotVerified = true;
                    } else if (tokValid && mirrorStore) {
                        const uint8_t kind = UnpackKind(effTok.kindAndGen);
                        const uint32_t gen = UnpackGen(effTok.kindAndGen);
                        if (gen != 0u &&
                            (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindUav ||
                             kind == kCpuMirrorKindLazySrv || kind == kCpuMirrorKindLazyUav)) {
                            const auto rec = mirrorStore->Lookup(effTok.view.recordId, gen);
                            if (rec && rec->kind == kind && !rec->useDefaultDesc) {
                                slotVerified = true;
                                if (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindLazySrv) {
                                    D3D12_SHADER_RESOURCE_VIEW_DESC probeSrv = rec->srv;
                                    slotNeedsTwin = TryReinterpretBufferSrvForHalfView(probeSrv);
                                } else {
                                    D3D12_UNORDERED_ACCESS_VIEW_DESC probeUav = rec->uav;
                                    slotNeedsTwin = TryReinterpretBufferUavForHalfView(probeUav);
                                }
                            }
                        } else if (kind == kCpuMirrorKindDeferredUmaTex) {
                            slotVerified = true;
                        }
                    }
                } else if (tokReadOk && tok.magic != kCpuMirrorTokenMagic &&
                           matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) == 0u) {
                    slotVerified = true;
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
                        slotVerified = true;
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
            } else if (!slotVerified) {
                allHalfSlotsVerifiedNoTwin = false;
            }
        }
        if (!needsHalfViewLease && allHalfSlotsVerifiedNoTwin) {
            effectiveHalfViewRelSlots = {};
        }
        if (needsHalfViewLease) {
            if (!matchedHeap->dynamicPool_ || !outLease) {
                return recordResolveFailure("half_view_no_lease", E_OUTOFMEMORY);
            }
            if (requiredHalfLeaseSpan > matchedHeap->dynamicPool_->capacity) {
                return recordResolveFailure("half_view_span_too_large", E_OUTOFMEMORY);
            }
            if (useMirror && requiredHalfLeaseSpan <= kSmallMirroredTableMax) {
                std::array<CpuMirrorToken, kSmallMirroredTableMax> halfTokens{};
                if (ReadCpuMirrorTokenRange(
                        *matchedHeap, index, requiredHalfLeaseSpan, halfTokens.data())) {
                    clampedCount = requiredHalfLeaseSpan;
                    return resolveSmallMirroredLease(
                        halfTokens.data(), nullptr, 0u, "half_view_lease_oom");
                }
            }
            ComPtr<DynamicTableLease> halfLease =
                LeaseDynamicViews(*matchedHeap, requiredHalfLeaseSpan, /*allowPressureDrain=*/false, false, &allocationFailure);
            if (!halfLease) {
                failedPoolLeaseReq = allocationFailure.requested;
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
            uint64_t* const halfMappedVa = matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire);
            const ScarlettResourceAddressRegistry* const halfVaReg =
                halfMappedVa ? resourceRegistry_.load(std::memory_order_acquire) : nullptr;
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
                    if (halfMappedVa && (dynBase + i) < Heap::kLiveViewAddressEntries) {
                        halfMappedVa[dynBase + i] =
                            slotView ? ComputeNativeViewTitleVa(*slotView, halfVaReg) : 0ull;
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
            if (halfMappedVa) {
                if (ID3D12Resource* const viewAddrRes = matchedHeap->liveViewAddressBuffer_.Get()) {
                    halfLease->viewAddresses_ = viewAddrRes;
                }
            }
            return publishLease(halfLease);
        }
    }

    if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
        matchedHeap->mirrorXboxCpu_ &&
        matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
        if (requireCbvSnapshot && clampedCount > kSmallMirroredTableMax) {
            const bool canWideDirectCheck =
                (requireFullSpan && clampedCount <= 4096u &&
                 index < directLimit && clampedCount <= directLimit - index);
            if (requireFullSpan || (clampedCount <= 1024u && index >= directLimit)) {
                bool wideNeedsLease = !canWideDirectCheck;
                std::vector<PreRestagedCbvSlot> widePreCbvs;
                UINT widePreCbvCount = 0u;
                if (!wideNeedsLease) {
                    std::vector<CpuMirrorToken> scanChunk;
                    bool scanOk = true;
                    try {
                        widePreCbvs.resize(64u);
                        scanChunk.resize(256u);
                    } catch (const std::bad_alloc&) {
                        return recordResolveFailure("wide_cbv_scratch_oom", E_OUTOFMEMORY);
                    }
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
                            lease, clampedCount, nullptr, 0u,
                            widePreCbvs.empty() ? nullptr : widePreCbvs.data(), widePreCbvCount);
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
        if (clampedCount <= kSmallMirroredTableMax) {
            // Keep the common <= 64-slot token buffer compact on the stack to avoid
            // _chkstk probes on every resolve; allocate heap storage only for 65..256.
            std::array<CpuMirrorToken, 64u> inlineTokens;
            std::vector<CpuMirrorToken> overflowTokens;
            CpuMirrorToken* tokenBuf = inlineTokens.data();
            if (clampedCount > inlineTokens.size()) {
                try {
                    overflowTokens.resize(clampedCount);
                    tokenBuf = overflowTokens.data();
                } catch (const std::bad_alloc&) {
                    return recordResolveFailure("small_tok_scratch_oom", E_OUTOFMEMORY);
                }
            }
            const bool readOk = ReadCpuMirrorTokenRange(
                *matchedHeap, index, clampedCount, tokenBuf);
            if (readOk) {
                UINT cbvTokenCount = 0u;
                bool allNonCbvSlotsClean = true;
                for (UINT i = 0u; i < clampedCount; ++i) {
                    if (tokenBuf[i].magic == kCpuMirrorTokenMagic) {
                        if (UnpackKind(tokenBuf[i].kindAndGen) == kCpuMirrorKindCbv &&
                            tokenBuf[i].cbv.titleAddr != 0ull) {
                            ++cbvTokenCount;
                        }
                    } else if (matchedHeap->slotQuickKeys_[index + i].load(std::memory_order_acquire) != 0ull) {
                        allNonCbvSlotsClean = false;
                    }
                }
                const bool hasCbvToken = (cbvTokenCount != 0u);
                const bool overflowsDirect = (index >= directLimit || clampedCount > directLimit - index);
                const bool needCbvCheck = hasCbvToken && !(requireFullSpan && !requireCbvSnapshot);
                const bool skipStripeCbvScan = allNonCbvSlotsClean && (!hasCbvToken || needCbvCheck);
                if (!needCbvCheck) {
                    if (overflowsDirect) {
                        return resolveSmallMirroredLease(
                            tokenBuf, nullptr, 0u,
                            hasCbvToken ? "small_cbv_overflow_oom" : "small_overflow_oom");
                    }
                    if (!syncDirectMirroredRange(
                            clampedCount, nullptr, 0u, tokenBuf, clampedCount, true)) {
                        return resolveSmallMirroredLease(tokenBuf, nullptr,
                            0u, "small_cbv_conflict_oom");
                    }
                    return returnDirectVisible(clampedCount, skipStripeCbvScan);
                }
                std::array<PreRestagedCbvSlot, 8u> inlinePreCbvs{};
                std::vector<PreRestagedCbvSlot> overflowPreCbvs;
                PreRestagedCbvSlot* preCbvBuf = inlinePreCbvs.data();
                UINT preCbvCap = static_cast<UINT>(inlinePreCbvs.size());
                if (cbvTokenCount > preCbvCap) {
                    try {
                        overflowPreCbvs.resize(64u);
                        preCbvBuf = overflowPreCbvs.data();
                        preCbvCap = static_cast<UINT>(overflowPreCbvs.size());
                    } catch (const std::bad_alloc&) {
                        return recordResolveFailure("small_cbv_scratch_oom", E_OUTOFMEMORY);
                    }
                }
                UINT smallPreCbvCount = 0u;
                bool needsDynamicLease = overflowsDirect;
                if (!needsDynamicLease) {
                    needsDynamicLease = !tryPrepareDirectCbvs(
                        tokenBuf, clampedCount, 0u,
                        preCbvBuf, preCbvCap,
                        smallPreCbvCount);
                }
                // Only lease a dynamic snapshot slice when the table overflows directLimit
                // or contains a CBV whose staged contents diverged from CreateConstantBufferView.
                // Tables inside [0 .. directLimit) with unchanged CBVs stay 1:1 direct-visible.
                if (needsDynamicLease) {
                    // A changed CBV payload requires a separate descriptor snapshot.
                    // A straddling table likewise requires one contiguous leased range.
                    return resolveSmallMirroredLease(
                        tokenBuf, preCbvBuf, smallPreCbvCount,
                        !overflowsDirect ? "small_cbv_conflict_oom"
                            : hasCbvToken ? "small_cbv_overflow_oom" : "small_overflow_oom");
                }
                if (!syncDirectMirroredRange(
                        clampedCount, preCbvBuf, smallPreCbvCount, tokenBuf, clampedCount, true)) {
                    return resolveSmallMirroredLease(tokenBuf, preCbvBuf,
                        smallPreCbvCount, "small_cbv_conflict_oom");
                }
                return returnDirectVisible(clampedCount, skipStripeCbvScan);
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

    std::vector<uint64_t> beforeKeys;
    const bool trackKeys = (matchedHeap->viewStripes_ != nullptr && leaseCount <= 256u);
    try {
        if (trackKeys) {
            beforeKeys.resize(leaseCount);
        }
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
                            if (view.cbvSnapshot) {
                                device_->CreateConstantBufferView(&view.cbvSnapshot->desc, matchedHeap->CpuAt(slot));
                            } else if (view.unordered) {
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
                                if (view.cbvSnapshot) {
                                    WriteRawTwinCbvToHandles(*matchedHeap, &view.cbvSnapshot->desc, rawStg, rawVis);
                                } else if (view.unordered) {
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
        const auto isDeferredTexPending = [&](UINT slot) noexcept -> bool {
            const UINT w = slot >> 6u;
            return heap->deferredTexPendingBits_ != nullptr &&
                   w < heap->deferredTexPendingWordCount_ &&
                   (heap->deferredTexPendingBits_[w].load(std::memory_order_acquire) &
                    (uint64_t{1} << (slot & 63u))) != 0ull;
        };
        const auto requeueDeferredIfSkipped =
            [&](UINT slot, const CpuMirrorToken& tok, uint64_t sig, bool usedAllowDeferredTex) noexcept {
            if (usedAllowDeferredTex || sig == 0ull || isDeferredTexPending(slot)) {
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
            static const LONGLONG kRebindTexBudgetTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // 2.0 ms cap for deferred UMA texture creation during VA rebind drain.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 20LL) / 10000LL) : 20000LL;
            }();
            LARGE_INTEGER rebindStartQpc{};
            QueryPerformanceCounter(&rebindStartQpc);
            bool rebindTexBudgetHit = !allowDeferredUmaTex;
            UINT rebindSynced = 0u;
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
                const bool allowTexCreate = allowDeferredUmaTex && !rebindTexBudgetHit;
                if (SyncDirectMirroredSlot(*heap, slot, tok, /*allowForceCbvRestage=*/false, sig,
                                           0ull, false, allowTexCreate)) {
                    ++totalSynced;
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    requeueDeferredIfSkipped(slot, tok, sig, allowTexCreate);
                }
                ++rebindSynced;
                if (!rebindTexBudgetHit && (rebindSynced & 15u) == 0u) {
                    LARGE_INTEGER nowQpc{};
                    QueryPerformanceCounter(&nowQpc);
                    if (nowQpc.QuadPart - rebindStartQpc.QuadPart >= kRebindTexBudgetTicks) {
                        rebindTexBudgetHit = true;
                    }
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
            static const LONGLONG kBindlessWatchTexBudgetTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // 2.0 ms cap for deferred UMA texture creation inside dirty-page syncs;
                // fast buffers/SRVs/UAVs/cached textures still sync immediately.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 20LL) / 10000LL) : 20000LL;
            }();
            static const LONGLONG kBindlessFailedRetryBudgetTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // 0.5 ms per-submit budget for rolling failed-slot topology retries.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 5LL) / 10000LL) : 5000LL;
            }();
            static const LONGLONG kBindlessFailedRetryThrottleTicks = []() noexcept {
                LARGE_INTEGER freq{};
                QueryPerformanceFrequency(&freq);
                // Rate-limit large heaps that already hit the 0.5 ms retry budget to 8.0 ms.
                return (freq.QuadPart > 0) ? ((freq.QuadPart * 80LL) / 10000LL) : 80000LL;
            }();
            std::atomic<uint64_t>* const sigs = heap->EnsureLastSyncedTokenSigs();
            const UINT sigCount = sigs ? heap->lastSyncedTokenSigCount_ : 0u;
            std::array<PVOID, 1024u> pages{};
            std::array<CpuMirrorToken, 256u> watchChunk{};
            LARGE_INTEGER watchStartQpc{};
            QueryPerformanceCounter(&watchStartQpc);
            bool watchTexBudgetHit = !allowDeferredUmaTex;
            UINT watchSyncCalls = 0u;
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
                    bool pageReadFailed = false;
                    for (UINT chunkStart = firstSlot; chunkStart < lastSlotExcl && !pageReadFailed;
                         chunkStart += static_cast<UINT>(watchChunk.size())) {
                        const UINT chunkLen = (std::min)(
                            static_cast<UINT>(watchChunk.size()), lastSlotExcl - chunkStart);
                        const bool chunkReadOk = ReadCpuMirrorTokenRange(
                            *heap, chunkStart, chunkLen, watchChunk.data());
                        for (UINT ci = 0u; ci < chunkLen; ++ci) {
                            const UINT slot = chunkStart + ci;
                            CpuMirrorToken tok{};
                            if (chunkReadOk) {
                                tok = watchChunk[ci];
                            } else if (!ReadCpuMirrorSlotToken(*heap, slot, tok)) {
                                pageReadFailed = true;
                                break;
                            }
                            const uint64_t sig =
                                (tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                            const uint64_t prevSig = (sigs && slot < sigCount)
                                ? sigs[slot].load(std::memory_order_acquire)
                                : 0ull;
                            if (IsTokenSigMatched(tok, sig, prevSig) ||
                                (sig != 0ull && prevSig == ComputeEvictedTokenSig(sig)) ||
                                (sig != 0ull && prevSig == ComputeFailedTokenSig(sig))) {
                                continue;
                            }
                            // Slots already queued in deferredTexPendingBits_ with an unchanged
                            // PendingRaw token are drained under DrainDeferredTexPendingLocked's
                            // 2.2 ms budget right above; avoid re-entering ResolvePendingRawToken.
                            if (sig != 0ull && prevSig == 0ull && IsPendingRawToken(tok) &&
                                isDeferredTexPending(slot)) {
                                continue;
                            }
                            const bool allowTexCreate = allowDeferredUmaTex && !watchTexBudgetHit;
                            if (SyncDirectMirroredSlot(*heap, slot, tok, /*allowForceCbvRestage=*/false, sig,
                                                       0ull, false, allowTexCreate)) {
                                ++totalSynced;
                                cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                            } else {
                                requeueDeferredIfSkipped(slot, tok, sig, allowTexCreate);
                            }
                            ++watchSyncCalls;
                            if (!watchTexBudgetHit && (watchSyncCalls & 15u) == 0u) {
                                LARGE_INTEGER nowQpc{};
                                QueryPerformanceCounter(&nowQpc);
                                if (nowQpc.QuadPart - watchStartQpc.QuadPart >= kBindlessWatchTexBudgetTicks) {
                                    watchTexBudgetHit = true;
                                }
                            }
                        }
                    }
                }
                if (pageCount < pages.size()) {
                    break;
                }
            }
            if (retryFailedSlots) {
                LARGE_INTEGER retryStartQpc{};
                QueryPerformanceCounter(&retryStartQpc);
                bool throttledRetry = false;
                if (directSlots > 16384u) {
                    const LONGLONG prevRetryQpc =
                        heap->lastBindlessRollingScanQpc_.load(std::memory_order_relaxed);
                    if (prevRetryQpc != 0LL &&
                        (retryStartQpc.QuadPart - prevRetryQpc) < kBindlessFailedRetryThrottleTicks) {
                        throttledRetry = true;
                    }
                }
                if (!throttledRetry) {
                    bool skippedDeferredRetry = false;
                    bool retryBudgetHit = false;
                    UINT nextRetrySlot = 0u;
                    UINT retryChecked = 0u;
                    UINT retryAttempted = 0u;
                    const UINT retryLimit = (std::min)(directSlots, sigCount);
                    if (sigs != nullptr && retryLimit > 0u) {
                        auto* const nzBits =
                            heap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
                        const UINT nzWords = nzBits ? heap->lastSyncedTokenNonZeroWords_ : 0u;
                        const UINT startSlot =
                            heap->bindlessSyncCursor_.load(std::memory_order_relaxed) % retryLimit;
                        const auto checkRetryBudget = [&](UINT resumeSlot) noexcept -> bool {
                            LARGE_INTEGER nowQpc{};
                            QueryPerformanceCounter(&nowQpc);
                            if (nowQpc.QuadPart - retryStartQpc.QuadPart >= kBindlessFailedRetryBudgetTicks) {
                                retryBudgetHit = true;
                                nextRetrySlot = resumeSlot % retryLimit;
                                return true;
                            }
                            return false;
                        };
                        const auto retryOneSlot = [&](UINT slot, const CpuMirrorToken* preReadTok) noexcept -> bool {
                            const uint64_t prevSig = sigs[slot].load(std::memory_order_relaxed);
                            if (prevSig == 0ull) {
                                return true;
                            }
                            CpuMirrorToken tok{};
                            if (preReadTok != nullptr) {
                                tok = *preReadTok;
                            } else if (!ReadCpuMirrorSlotToken(*heap, slot, tok)) {
                                return true;
                            }
                            if (tok.magic != kCpuMirrorTokenMagic) {
                                return true;
                            }
                            const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
                            if (sig == 0ull || prevSig != ComputeFailedTokenSig(sig)) {
                                return true;
                            }
                            const bool allowTexCreate = allowDeferredUmaTex && !watchTexBudgetHit;
                            if (SyncDirectMirroredSlot(*heap, slot, tok, /*allowForceCbvRestage=*/false, sig,
                                                       0ull, false, allowTexCreate)) {
                                ++totalSynced;
                                cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                            } else if (!allowTexCreate &&
                                       sigs[slot].load(std::memory_order_acquire) == prevSig) {
                                skippedDeferredRetry = true;
                            }
                            ++retryAttempted;
                            if ((retryAttempted & 3u) == 0u && checkRetryBudget(slot + 1u)) {
                                return false;
                            }
                            return true;
                        };
                        const auto retryWordRange = [&](UINT firstWord, UINT endWord) noexcept -> bool {
                            std::array<CpuMirrorToken, 64u> wordTokens{};
                            for (UINT w = firstWord; w < endWord; ++w) {
                                uint64_t bits = nzBits[w].load(std::memory_order_acquire);
                                if (bits == 0ull) {
                                    continue;
                                }
                                const UINT wordBase = w << 6u;
                                const UINT wordSlots = (std::min)(64u, retryLimit - wordBase);
                                const bool readWholeWord =
                                    (std::popcount(bits) > 1) &&
                                    ReadCpuMirrorTokenRange(*heap, wordBase, wordSlots, wordTokens.data());
                                while (bits != 0ull) {
                                    const UINT bitIdx = static_cast<UINT>(std::countr_zero(bits));
                                    bits &= bits - 1ull;
                                    const UINT slot = wordBase + bitIdx;
                                    if (slot >= retryLimit) {
                                        break;
                                    }
                                    ++retryChecked;
                                    if ((retryChecked & 31u) == 0u && checkRetryBudget(slot)) {
                                        return false;
                                    }
                                    if (!retryOneSlot(slot, readWholeWord ? &wordTokens[bitIdx] : nullptr)) {
                                        return false;
                                    }
                                }
                            }
                            return true;
                        };
                        if (nzBits != nullptr && nzWords > 0u) {
                            const UINT maxWord = (std::min)(((retryLimit - 1u) >> 6u) + 1u, nzWords);
                            const UINT startWord = (startSlot >> 6u) % maxWord;
                            if (retryWordRange(startWord, maxWord) && startWord > 0u) {
                                static_cast<void>(retryWordRange(0u, startWord));
                            }
                        } else {
                            auto retryLinear = [&](UINT rangeBegin, UINT rangeEnd) noexcept -> bool {
                                for (UINT slot = rangeBegin; slot < rangeEnd; ++slot) {
                                    ++retryChecked;
                                    if ((retryChecked & 63u) == 0u && checkRetryBudget(slot)) {
                                        return false;
                                    }
                                    if (!retryOneSlot(slot, nullptr)) {
                                        return false;
                                    }
                                }
                                return true;
                            };
                            if (retryLinear(startSlot, retryLimit) && startSlot > 0u) {
                                static_cast<void>(retryLinear(0u, startSlot));
                            }
                        }
                    }
                    if (retryBudgetHit) {
                        heap->bindlessSyncCursor_.store(nextRetrySlot, std::memory_order_relaxed);
                        if (directSlots > 16384u) {
                            LARGE_INTEGER endQpc{};
                            QueryPerformanceCounter(&endQpc);
                            heap->lastBindlessRollingScanQpc_.store(
                                endQpc.QuadPart, std::memory_order_relaxed);
                        }
                    } else {
                        heap->bindlessSyncCursor_.store(0u, std::memory_order_relaxed);
                        heap->lastBindlessRollingScanQpc_.store(0LL, std::memory_order_relaxed);
                        if (!skippedDeferredRetry) {
                            heap->lastFailedRetryEpoch_.store(curTopoEpoch, std::memory_order_release);
                        }
                    }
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
            constexpr UINT kMaxColdEvictedRevivalsPerScan = 4u;
            UINT deferredSyncedThisFrame = 0u;
            UINT coldRevivedThisScan = 0u;
            UINT heapSyncedThisScan = 0u;
            bool allowColdEvictRevival = allowDeferredUmaTex;
            if (allowColdEvictRevival) {
                try {
                    if (const auto vramBudget = ScarlettVramBudget::GetPrimaryInstance()) {
                        if (vramBudget->IsL1UnderPressure() || vramBudget->IsSrvCacheUnderPressure()) {
                            allowColdEvictRevival = false;
                        }
                    }
                } catch (...) {
                    allowColdEvictRevival = false;
                }
            }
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
                const bool allowColdCreate =
                    !coldEvicted ||
                    (allowColdEvictRevival && coldRevivedThisScan < kMaxColdEvictedRevivalsPerScan);
                const uint64_t resolvedTopologyEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
                const uint64_t resolvedInvalidationEpoch = vaInvalidationEpoch_.load(std::memory_order_acquire);
                CpuMirrorToken effectiveTok = tok;
                const uint64_t pendingSeq = (sig != 0ull && IsPendingRawToken(tok)) ? tok.view.reserved : 0ull;
                if (pendingSeq != 0ull) {
                    CpuMirrorToken resolved{};
                    if (ResolvePendingRawToken(tok, allowColdCreate, resolved, nullptr)) {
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
                // Gate speculative revival of cold-evicted bindless texture slots on VRAM
                // headroom and a tight per-scan cap so SmoothColdTrim never thrashes; under
                // VRAM pressure, fall back to zero-allocation reuse of already-live textures.
                if (SyncDirectMirroredSlot(
                        *heap, slot, effectiveTok, /*allowForceCbvRestage=*/false, sig, pendingSeq,
                        /*rematerializeIfUninit=*/coldEvicted, /*allowDeferredTexCreate=*/allowColdCreate,
                        resolvedTopologyEpoch, resolvedInvalidationEpoch)) {
                    ++totalSynced;
                    ++heapSyncedThisScan;
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                    if (isNewDeferredTex && allowColdCreate) {
                        ++deferredSyncedThisFrame;
                    }
                    if (coldEvicted && allowColdCreate) {
                        ++coldRevivedThisScan;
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
