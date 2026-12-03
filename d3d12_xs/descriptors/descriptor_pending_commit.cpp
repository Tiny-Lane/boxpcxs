#include "../scarlett_descriptor_bridge.h"

namespace pc_compat {

void ScarlettDescriptorBridge::UpdateSlotShadowLocked(
    Heap& heap, UINT slot, UavShadowEntry shadow) noexcept
{
    if (shadow.shadowResource) {
        std::unique_lock heapLock(heap.heapMutex_);
        try {
            heap.SetUavShadowLocked(slot, std::move(shadow));
            heap.SetMetaBit(slot);
        } catch (const std::bad_alloc&) {
        }
    } else if (heap.HasMetaBit(slot) &&
               heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
        std::unique_lock heapLock(heap.heapMutex_);
        heap.EraseUavShadowAndRefreshMetaLocked(slot);
    }
}

void ScarlettDescriptorBridge::PublishPendingMirrorSigLocked(
    Heap& heap, UINT slot, uint64_t sig, bool committed) noexcept
{
    if (!sig || slot >= heap.DirectVisibleCount()) {
        return;
    }
    auto* const sigs = heap.EnsureLastSyncedTokenSigs();
    const bool restored = committed && sigs && slot < heap.lastSyncedTokenSigCount_ &&
        sigs[slot].load(std::memory_order_acquire) == ComputeEvictedTokenSig(sig);
    heap.StoreLastSyncedTokenSig(slot, committed ? sig : ComputeFailedTokenSig(sig));
    if (restored) {
        d3d12_internal::cmdlist3d::uma_internal::NoteColdBindlessSlotRestored();
    }
}

void ScarlettDescriptorBridge::WriteDeferredSrvToSlotLocked(
    Heap& heap, UINT slot, ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC& desc) const noexcept
{
    const auto staging = heap.CpuAt(slot);
    const bool visible = slot < heap.DirectVisibleCount();
    const D3D12_CPU_DESCRIPTOR_HANDLE dest = visible
        ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
        : D3D12_CPU_DESCRIPTOR_HANDLE{};
    if (staging.ptr) {
        device_->CreateShaderResourceView(resource, &desc, staging);
        if (visible) {
            device_->CopyDescriptorsSimple(1u, dest, staging, heap.type_);
        }
    } else if (visible) {
        device_->CreateShaderResourceView(resource, &desc, dest);
    }
    CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
    if (visible) {
        CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
    }
    heap.InvalidateWriteMemo(slot);
}

std::shared_ptr<const ScarlettDescriptorBridge::NativeView>
ScarlettDescriptorBridge::InstallResolvedSlotViewLocked(
    Heap& heap, UINT slot, ID3D12Resource* resource, ID3D12Resource* counter,
    bool unordered, const D3D12_SHADER_RESOURCE_VIEW_DESC* srv,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* uav, CbvSnapshotPtr cbvSnapshot) const noexcept
{
    heap.InvalidateWriteMemo(slot);
    if (resource || counter || cbvSnapshot) {
        try {
            auto view = std::make_shared<NativeView>();
            view->resource = resource;
            view->counter = counter;
            view->cbvSnapshot = std::move(cbvSnapshot);
            if (view->cbvSnapshot) view->key = view->cbvSnapshot->desc.BufferLocation;
            view->unordered = unordered;
            if (srv) {
                view->srv = *srv;
            }
            if (uav) {
                view->uav = *uav;
            }
            auto displaced = StoreNativeViewLocked(heap, slot, std::move(view));
            heap.SetDirty(slot, false);
            heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
            return displaced;
        } catch (const std::bad_alloc&) {
        }
    }
    return ResetNativeViewLocked(heap, slot);
}

bool ScarlettDescriptorBridge::CommitCachedMirrorTokenToNativeSlot(Heap& heap, UINT slot, uint64_t expectedSeq,
                                         const CpuMirrorToken& realTok,
                                         uint64_t expectedGuardEpoch,
                                         bool allowDeferredTexCreate,
                                         bool* outAttemptedDeferredCreate,
                                         bool usesInvalidation,
                                         CachedCommitStatus* outStatus) const noexcept
{
    const auto setStatus = [&](CachedCommitStatus status) noexcept {
        if (outStatus) {
            *outStatus = status;
        }
    };
    setStatus(CachedCommitStatus::Committed);
    if (outAttemptedDeferredCreate) {
        *outAttemptedDeferredCreate = false;
    }
    if (!device_ || slot >= heap.LogicalCount() || realTok.magic != kCpuMirrorTokenMagic) {
        setStatus(CachedCommitStatus::TokenStaleOrEvicted);
        return false;
    }
    const uint8_t effKind = UnpackKind(realTok.kindAndGen);
    const uint32_t effGen = UnpackGen(realTok.kindAndGen);
    if (effGen == 0u) {
        setStatus(CachedCommitStatus::TokenStaleOrEvicted);
        return false;
    }
    const bool isDeferredUmaTex = (effKind == kCpuMirrorKindDeferredUmaTex);
    ComPtr<ID3D12Resource> preMatDeferredRes;
    D3D12_SHADER_RESOURCE_VIEW_DESC preMatDeferredSrv{};
    D3D12_SHADER_RESOURCE_VIEW_DESC nullDeferredSrv{};
    bool hasNullDeferredSrv = false;
    UINT64 deferredTitleAddr = 0ull;
    bool preMatDeferredOk = false;
    uint64_t deferredEvictEpoch = 0ull;
    if (isDeferredUmaTex) {
        deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
            realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/false);
        if (!preMatDeferredOk && allowDeferredTexCreate) {
            if (outAttemptedDeferredCreate) {
                *outAttemptedDeferredCreate = true;
            }
            preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
                realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/true);
        }
        if (preMatDeferredOk &&
            deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch) {
            deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
            preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
                realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/false);
        }
        if (!preMatDeferredOk) {
            const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
            const auto rec = store ? store->Lookup(realTok.view.recordId, effGen) : nullptr;
            if (!rec || rec->kind != kCpuMirrorKindDeferredUmaTex || !rec->deferredUmaTex) {
                setStatus(CachedCommitStatus::TokenStaleOrEvicted);
                return false;
            }
            nullDeferredSrv = MakeNullDeferredTexSrvDesc(*rec->deferredUmaTex);
            hasNullDeferredSrv = true;
        }
        if (deferredTitleAddr != 0ull) {
            TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, expectedSeq);
        }
    }
    ComPtr<ScarlettResource> preMatLazyKeep;
    ComPtr<ScarlettResource> preMatLazyCounterKeep;
    if (effKind == kCpuMirrorKindLazySrv || effKind == kCpuMirrorKindLazyUav) {
        if (const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
            if (const auto rec = store->Lookup(realTok.view.recordId, effGen);
                rec && rec->kind == effKind) {
                if (rec->lazyHandle) {
                    preMatLazyKeep = rec->lazyHandle->AcquireStrong();
                    if (preMatLazyKeep && !preMatLazyKeep->NativeResourceIfMaterialized()) {
                        (void)preMatLazyKeep->EnsureNative();
                    }
                }
                if (effKind == kCpuMirrorKindLazyUav && rec->counterLazyHandle) {
                    preMatLazyCounterKeep = rec->counterLazyHandle->AcquireStrong();
                    if (preMatLazyCounterKeep && !preMatLazyCounterKeep->NativeResourceIfMaterialized()) {
                        (void)preMatLazyCounterKeep->EnsureNative();
                    }
                }
            }
        }
    }
    std::shared_ptr<const NativeView> displacedView;
    bool committed = true;
    {
        const auto& guardEpoch = usesInvalidation ? vaInvalidationEpoch_ : vaTopologyEpoch_;
        std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
        if (Heap::PendingRawSlot* cur = heap.GetPendingRawSlot(slot)) {
            if (std::atomic_ref<uint64_t>(cur->seq).load(std::memory_order_acquire) != expectedSeq) {
                setStatus(CachedCommitStatus::AlreadyRetiredOrReplaced);
                return true;
            }
        }
        if (guardEpoch.load(std::memory_order_acquire) != expectedGuardEpoch) {
            setStatus(CachedCommitStatus::EpochChanged);
            return false;
        }
        if (isDeferredUmaTex && preMatDeferredOk &&
            deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch) {
            setStatus(CachedCommitStatus::EpochChanged);
            return false;
        }
        uint64_t mirrorSig = 0ull;
        if (!heap.IsPendingRawDirty(slot)) {
            setStatus(CachedCommitStatus::AlreadyRetiredOrReplaced);
            return true; // A competing materializer already completed this sequence.
        }
        bool replaced = false;
        if (!ReadPendingRawSlotSignature(heap, slot, expectedSeq, mirrorSig, &replaced)) {
            if (replaced) {
                FinishPendingRawNativeSlotLocked(heap, slot, expectedSeq, expectedGuardEpoch, usesInvalidation);
                setStatus(CachedCommitStatus::AlreadyRetiredOrReplaced);
            } else {
                setStatus(CachedCommitStatus::Failed);
            }
            return replaced;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
        const bool copyVisible = (slot < heap.DirectVisibleCount());
        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis = copyVisible
            ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
            : D3D12_CPU_DESCRIPTOR_HANDLE{};
        heap.InvalidateWriteMemo(slot);
        if (isDeferredUmaTex) {
            UpdateSlotShadowLocked(heap, slot, UavShadowEntry{});
            if (preMatDeferredOk && preMatDeferredRes) {
                WriteDeferredSrvToSlotLocked(heap, slot, preMatDeferredRes.Get(), preMatDeferredSrv);
                displacedView = InstallResolvedSlotViewLocked(
                    heap, slot, preMatDeferredRes.Get(), nullptr, false, &preMatDeferredSrv);
                PublishPendingMirrorSigLocked(heap, slot, mirrorSig, true);
                heap.ClearDeferredTexPending(slot);
            } else if (hasNullDeferredSrv) {
                WriteDeferredSrvToSlotLocked(heap, slot, nullptr, nullDeferredSrv);
                displacedView = ResetNativeViewLocked(heap, slot);
                if (!allowDeferredTexCreate) {
                    if (copyVisible) {
                        (void)heap.EnsureLastSyncedTokenSigs();
                        heap.StoreLastSyncedTokenSig(slot, 0ull);
                        heap.SetDeferredTexPending(slot);
                    }
                } else {
                    PublishPendingMirrorSigLocked(heap, slot, mirrorSig, false);
                    heap.ClearDeferredTexPending(slot);
                }
            } else {
                committed = false;
            }
            if (committed) {
                heap.SetEncodedStride(slot, 0u);
                heap.initialized_[slot].store(
                    (!preMatDeferredOk && !allowDeferredTexCreate)
                        ? Heap::kSlotStateUninitialized : Heap::kSlotStateNative,
                    std::memory_order_release);
            }
        } else {
            ComPtr<ID3D12Resource> retainedRes;
            ComPtr<ID3D12Resource> retainedCounter;
            uint32_t encodedStride = 0u;
            UavShadowEntry shadowEntry{};
            D3D12_SHADER_RESOURCE_VIEW_DESC matSrvDesc{};
            CbvSnapshotPtr cbvSnapshot;
            const D3D12_CPU_DESCRIPTOR_HANDLE matPrimary = copyVisible ? dstVis : dstStaging;
            const D3D12_CPU_DESCRIPTOR_HANDLE matStaging =
                copyVisible ? dstStaging : D3D12_CPU_DESCRIPTOR_HANDLE{};
            const D3D12_CPU_DESCRIPTOR_HANDLE rawPrimary = copyVisible
                ? heap.RawTwinVisibleCpuAt(slot) : heap.RawTwinStagingCpuAt(slot);
            const D3D12_CPU_DESCRIPTOR_HANDLE rawStaging = copyVisible
                ? heap.RawTwinStagingCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
            const Heap* rawHeap = (rawPrimary.ptr != 0u || rawStaging.ptr != 0u) ? &heap : nullptr;
            if (matPrimary.ptr != 0u &&
                MaterializeCpuMirrorTokenIntoSlot(
                    realTok, matPrimary, matStaging,
                    retainedRes, retainedCounter, encodedStride,
                    &shadowEntry, &matSrvDesc, false, rawHeap, rawPrimary, rawStaging, nullptr, &cbvSnapshot)) {
                const bool unordered = effKind == kCpuMirrorKindUav || effKind == kCpuMirrorKindLazyUav;
                displacedView = InstallResolvedSlotViewLocked(
                    heap, slot, retainedRes.Get(), retainedCounter.Get(), unordered,
                    unordered ? nullptr : &matSrvDesc, nullptr, cbvSnapshot);
                if (cbvSnapshot) {
                    const auto& views = heap.ViewStripe(slot).views;
                    const auto it = views.find(slot);
                    if (it == views.end() || !it->second || it->second->cbvSnapshot != cbvSnapshot) {
                        if (heap.nullDescriptor_.ptr) {
                            device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                            if (copyVisible) device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                        }
                        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                        if (copyVisible) CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                        heap.SetEncodedStride(slot, 0u);
                        PublishPendingMirrorSigLocked(heap, slot, mirrorSig, false);
                        heap.initialized_[slot].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                        setStatus(CachedCommitStatus::Failed);
                        return false;
                    }
                }
                heap.SetEncodedStride(slot, encodedStride);
                UpdateSlotShadowLocked(heap, slot, shadowEntry);
                heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                PublishPendingMirrorSigLocked(heap, slot, mirrorSig, true);
                heap.ClearDeferredTexPending(slot);
            } else {
                committed = false;
            }
        }
        if (committed) {
            FinishPendingRawNativeSlotLocked(heap, slot, expectedSeq, expectedGuardEpoch, usesInvalidation);
        } else {
            setStatus(IsCpuMirrorTokenLive(realTok)
                ? CachedCommitStatus::Failed
                : CachedCommitStatus::TokenStaleOrEvicted);
        }
    }
    displacedView.reset();
    return committed;
}

UINT ScarlettDescriptorBridge::DrainDeferredTexPendingLocked(Heap& heap,
                                   UINT maxCreates,
                                   LONGLONG qpcBudgetTicks,
                                   UINT* outSynced) const noexcept
try
{
    if (outSynced) {
        *outSynced = 0u;
    }
    const UINT directSlots = heap.DirectVisibleCount();
    if (!device_ || directSlots == 0u || !heap.deferredTexPendingBits_ ||
        heap.deferredTexPendingCount_.load(std::memory_order_acquire) == 0ull) {
        return 0u;
    }
    const UINT totalWords = (directSlots + 63u) >> 6u;
    if (totalWords == 0u) {
        return 0u;
    }
    const UINT startWord = heap.deferredTexDrainCursor_.load(std::memory_order_relaxed) % totalWords;
    LARGE_INTEGER startQpc{};
    if (qpcBudgetTicks > 0LL) {
        QueryPerformanceCounter(&startQpc);
    }
    UINT createdCount = 0u;
    UINT staleHandled = 0u;
    UINT workCount = 0u;
    UINT syncedCount = 0u;
    const UINT maxStale = maxCreates;
    bool budgetHit = false;
    UINT nextCursorWord = startWord;
    const auto checkQpcBudget = [&]() noexcept -> bool {
        if (qpcBudgetTicks <= 0LL) {
            return false;
        }
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        return (nowQpc.QuadPart - startQpc.QuadPart) >= qpcBudgetTicks;
    };

    const auto drainWord = [&](UINT w) noexcept {
        const UINT wordBase = w << 6u;
        if (wordBase >= directSlots) {
            return;
        }
        const UINT rem = directSlots - wordBase;
        const uint64_t mask = (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
        uint64_t claimed = heap.ClaimDeferredTexPendingWord(w, mask);
        while (claimed != 0ull) {
            if (budgetHit) {
                heap.RestoreDeferredTexPendingBits(w, claimed);
                nextCursorWord = w;
                return;
            }
            const UINT bitIdx = static_cast<UINT>(std::countr_zero(claimed));
            const uint64_t slotBit = uint64_t{1} << bitIdx;
            claimed &= claimed - 1ull;
            const UINT slot = wordBase + bitIdx;
            Heap::PendingRawSlot* entry = heap.GetPendingRawSlot(slot);
            if (!entry) {
                continue;
            }
            const uint64_t topologyEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
            const uint64_t invalidationEpoch = vaInvalidationEpoch_.load(std::memory_order_acquire);
            CpuMirrorToken cachedTok{};
            uint64_t snapSeq = 0ull;
            bool staleTopology = false;
            {
                std::shared_lock stripeLock(heap.PendingRawStripe(slot).lock);
                if (entry->state != Heap::kPendingStateMaterializedOk ||
                    entry->cachedMirrorToken.magic != kCpuMirrorTokenMagic ||
                    UnpackKind(entry->cachedMirrorToken.kindAndGen) != kCpuMirrorKindDeferredUmaTex) {
                    continue;
                }
                cachedTok = entry->cachedMirrorToken;
                snapSeq = entry->seq;
                staleTopology = !entry->HasCurrentMaterializedState(topologyEpoch, invalidationEpoch);
            }
            if (staleTopology) {
                // First check if PendingRawHistoryStore already refreshed this
                // contentId at the current invalidation epoch before doing any
                // re-dirty or decode work.
                CpuMirrorToken histTok{};
                uint8_t histState = Heap::kPendingStatePending;
                if (pendingRawHistory_.TryLookupMaterializedState(
                        snapSeq, topologyEpoch, invalidationEpoch, histState, histTok) &&
                    histState == Heap::kPendingStateMaterializedOk &&
                    histTok.magic == kCpuMirrorTokenMagic &&
                    UnpackKind(histTok.kindAndGen) == kCpuMirrorKindDeferredUmaTex &&
                    IsCpuMirrorTokenLive(histTok)) {
                    std::unique_lock pendingLock(heap.PendingRawStripe(slot).lock);
                    if (entry->seq != snapSeq) {
                        continue;
                    }
                    if (vaInvalidationEpoch_.load(std::memory_order_acquire) == invalidationEpoch) {
                        entry->cachedMirrorToken = histTok;
                        entry->SetMaterializedEpoch(invalidationEpoch);
                        entry->state = Heap::kPendingStateMaterializedOk;
                        cachedTok = histTok;
                        staleTopology = false;
                    }
                }
            }
            if (staleTopology) {
                // Cap and budget truly invalidated slots, and materialize them
                // in place with allowDeferredTexCreate=true so they never bounce
                // back and forth with MaterializeDirtyForVisibleHeap.
                if (staleHandled >= maxStale || createdCount >= maxCreates ||
                    (workCount > 0u && (workCount & 15u) == 0u && checkQpcBudget())) {
                    heap.RestoreDeferredTexPendingBits(w, claimed | slotBit);
                    nextCursorWord = w;
                    budgetHit = true;
                    return;
                }
                bool stillLocalStale = false;
                {
                    std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
                    std::unique_lock pendingLock(heap.PendingRawStripe(slot).lock);
                    if (entry->seq != snapSeq) {
                        continue;
                    }
                    if (entry->HasCurrentMaterializedState(topologyEpoch, invalidationEpoch)) {
                        if (entry->state == Heap::kPendingStateMaterializedOk &&
                            entry->cachedMirrorToken.magic == kCpuMirrorTokenMagic &&
                            UnpackKind(entry->cachedMirrorToken.kindAndGen) == kCpuMirrorKindDeferredUmaTex) {
                            cachedTok = entry->cachedMirrorToken;
                            staleTopology = false;
                        } else {
                            continue;
                        }
                    } else {
                        uint64_t sig = 0ull;
                        bool replaced = false;
                        if (ReadPendingRawSlotSignature(heap, slot, snapSeq, sig, &replaced) || !replaced) {
                            if (!heap.IsPendingRawDirty(slot)) {
                                heap.SetPendingRawDirty(slot);
                            }
                            stillLocalStale = true;
                        }
                    }
                }
                if (staleTopology) {
                    if (stillLocalStale) {
                        bool attemptedCreate = false;
                        const bool rematOk = MaterializePendingRawSlotLocked(
                            heap, slot, /*commitNativeSlot=*/true, nullptr, nullptr,
                            /*allowDeferredTexCreate=*/true, &attemptedCreate, snapSeq);
                        ++staleHandled;
                        ++workCount;
                        if (attemptedCreate) {
                            ++createdCount;
                        }
                        if (rematOk) {
                            ++syncedCount;
                            cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        if (qpcBudgetTicks > 0LL &&
                            ((attemptedCreate && (createdCount & 3u) == 0u) || (workCount & 15u) == 0u) &&
                            checkQpcBudget()) {
                            if (claimed != 0ull) {
                                heap.RestoreDeferredTexPendingBits(w, claimed);
                                nextCursorWord = w;
                            } else {
                                nextCursorWord = (w + 1u) % totalWords;
                            }
                            budgetHit = true;
                            return;
                        }
                    }
                    continue;
                }
            }
            ComPtr<ID3D12Resource> matRes;
            D3D12_SHADER_RESOURCE_VIEW_DESC matSrv{};
            UINT64 deferredTitleAddr = 0ull;
            uint64_t deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
            bool matOk = PreMaterializeDeferredUmaTexToken(
                cachedTok, matRes, matSrv, &deferredTitleAddr, /*allowCreate=*/false);
            if (!matOk) {
                if (createdCount >= maxCreates) {
                    heap.RestoreDeferredTexPendingBits(w, claimed | slotBit);
                    nextCursorWord = w;
                    budgetHit = true;
                    return;
                }
                matOk = PreMaterializeDeferredUmaTexToken(
                    cachedTok, matRes, matSrv, &deferredTitleAddr, /*allowCreate=*/true);
                ++createdCount;
            }
            if (matOk &&
                deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch) {
                deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
                matOk = PreMaterializeDeferredUmaTexToken(
                    cachedTok, matRes, matSrv, &deferredTitleAddr, /*allowCreate=*/false);
            }
            if (deferredTitleAddr != 0ull) {
                TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, snapSeq);
            }
            std::shared_ptr<const NativeView> displacedView;
            {
                std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
                if (std::atomic_ref<uint64_t>(entry->seq).load(std::memory_order_acquire) != snapSeq) {
                    continue;
                }
                if (vaInvalidationEpoch_.load(std::memory_order_acquire) != invalidationEpoch ||
                    (matOk && deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch)) {
                    heap.SetDeferredTexPending(slot);
                    continue;
                }
                uint64_t tokSig = 0ull;
                if (!ReadPendingRawSlotSignature(heap, slot, snapSeq, tokSig)) {
                    continue;
                }
                if (matOk && matRes) {
                    WriteDeferredSrvToSlotLocked(heap, slot, matRes.Get(), matSrv);
                    displacedView = InstallResolvedSlotViewLocked(
                        heap, slot, matRes.Get(), nullptr, false, &matSrv);
                    heap.SetEncodedStride(slot, 0u);
                    heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                    PublishPendingMirrorSigLocked(heap, slot, tokSig, true);
                    ++syncedCount;
                    cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                } else if (tokSig != 0ull) {
                    (void)heap.EnsureLastSyncedTokenSigs();
                    heap.StoreLastSyncedTokenSig(slot, ComputeFailedTokenSig(tokSig));
                }
            }
            displacedView.reset();
            ++workCount;
            if (qpcBudgetTicks > 0LL &&
                (((createdCount & 3u) == 0u && createdCount > 0u) || (workCount & 15u) == 0u)) {
                if (checkQpcBudget()) {
                    nextCursorWord = (claimed != 0ull) ? w : ((w + 1u) % totalWords);
                    budgetHit = true;
                }
            }
        }
    };

    const UINT totalL0 = (totalWords + 63u) >> 6u;
    const UINT startL0 = startWord >> 6u;
    if (heap.deferredTexPendingL0Bits_ != nullptr && heap.deferredTexPendingL0WordCount_ > 0u) {
        const UINT clampedL0 = (std::min)(totalL0, heap.deferredTexPendingL0WordCount_);
        for (UINT pass = 0u; pass < clampedL0 && !budgetHit; ++pass) {
            const UINT l0 = (startL0 + pass) % clampedL0;
            uint64_t l0Bits = heap.deferredTexPendingL0Bits_[l0].load(std::memory_order_acquire);
            while (l0Bits != 0ull && !budgetHit) {
                const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                l0Bits &= l0Bits - 1ull;
                if (w < totalWords) {
                    drainWord(w);
                }
            }
        }
    } else {
        for (UINT pass = 0u; pass < totalWords && !budgetHit; ++pass) {
            const UINT w = (startWord + pass) % totalWords;
            drainWord(w);
        }
    }
    if (budgetHit) {
        heap.deferredTexDrainCursor_.store(nextCursorWord, std::memory_order_relaxed);
    } else {
        heap.deferredTexDrainCursor_.store(0u, std::memory_order_relaxed);
    }
    if (outSynced) {
        *outSynced = syncedCount;
    }
    return syncedCount;
}
catch (...) {
    if (outSynced) {
        *outSynced = 0u;
    }
    return 0u;
}

} // namespace pc_compat
