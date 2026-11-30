#include "../scarlett_descriptor_bridge.h"

namespace pc_compat {

bool ScarlettDescriptorBridge::CommitCachedMirrorTokenToNativeSlot(Heap& heap, UINT slot, uint64_t expectedSeq,
                                         const CpuMirrorToken& realTok,
                                         uint64_t expectedTopologyEpoch,
                                         bool allowDeferredTexCreate,
                                         bool* outAttemptedDeferredCreate) const noexcept
{
    if (outAttemptedDeferredCreate) {
        *outAttemptedDeferredCreate = false;
    }
    if (!device_ || slot >= heap.LogicalCount() || realTok.magic != kCpuMirrorTokenMagic) {
        return false;
    }
    const uint8_t effKind = UnpackKind(realTok.kindAndGen);
    const uint32_t effGen = UnpackGen(realTok.kindAndGen);
    if (effGen == 0u) {
        return false;
    }
    const bool isDeferredUmaTex = (effKind == kCpuMirrorKindDeferredUmaTex);
    ComPtr<ID3D12Resource> preMatDeferredRes;
    D3D12_SHADER_RESOURCE_VIEW_DESC preMatDeferredSrv{};
    D3D12_SHADER_RESOURCE_VIEW_DESC nullDeferredSrv{};
    bool hasNullDeferredSrv = false;
    UINT64 deferredTitleAddr = 0ull;
    bool preMatDeferredOk = false;
    if (isDeferredUmaTex) {
        preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
            realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/false);
        if (!preMatDeferredOk && allowDeferredTexCreate) {
            if (outAttemptedDeferredCreate) {
                *outAttemptedDeferredCreate = true;
            }
            preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
                realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/true);
        }
        if (!preMatDeferredOk) {
            const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
            const auto rec = store ? store->Lookup(realTok.view.recordId, effGen) : nullptr;
            if (!rec || rec->kind != kCpuMirrorKindDeferredUmaTex || !rec->deferredUmaTex) {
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
        std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
        if (Heap::PendingRawSlot* cur = heap.GetPendingRawSlot(slot)) {
            if (std::atomic_ref<uint64_t>(cur->seq).load(std::memory_order_acquire) != expectedSeq) {
                return true;
            }
        }
        if (vaTopologyEpoch_.load(std::memory_order_acquire) != expectedTopologyEpoch) {
            heap.SetPendingRawDirty(slot);
            return false;
        }
        uint64_t mirrorSig = 0ull;
        if (!heap.IsPendingRawDirty(slot)) {
            return true; // A competing materializer already completed this sequence.
        }
        if (!ReadPendingRawSlotSignature(heap, slot, expectedSeq, mirrorSig)) {
            return false; // The full commit path handles replaced or unreadable tokens.
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
        const bool copyVisible = (slot < heap.DirectVisibleCount());
        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis = copyVisible
            ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
            : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const auto* const sigs = copyVisible
            ? heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire)
            : nullptr;
        const uint64_t prevSig = (sigs && slot < heap.lastSyncedTokenSigCount_)
            ? sigs[slot].load(std::memory_order_acquire)
            : 0ull;
        const bool wasEvicted = (mirrorSig != 0ull && prevSig == ComputeEvictedTokenSig(mirrorSig));
        const auto updateSlotShadowLocked = [&](const UavShadowEntry& sh) noexcept {
            if (sh.shadowResource) {
                std::unique_lock heapLock(heap.heapMutex_);
                try {
                    UavShadowEntry shCopy = sh;
                    heap.SetUavShadowLocked(slot, std::move(shCopy));
                    heap.SetMetaBit(slot);
                } catch (const std::bad_alloc&) {
                }
            } else if (heap.HasMetaBit(slot) &&
                       heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                std::unique_lock heapLock(heap.heapMutex_);
                heap.EraseUavShadowAndRefreshMetaLocked(slot);
            }
        };
        const auto syncMirrorSigLocked = [&](bool committedOk) noexcept {
            if (copyVisible && mirrorSig != 0ull) {
                (void)heap.EnsureLastSyncedTokenSigs();
                heap.StoreLastSyncedTokenSig(
                    slot, committedOk ? mirrorSig : ComputeFailedTokenSig(mirrorSig));
                if (committedOk && wasEvicted) {
                    d3d12_internal::cmdlist3d::uma_internal::NoteColdBindlessSlotRestored();
                }
            }
        };
        if (isDeferredUmaTex) {
            updateSlotShadowLocked(UavShadowEntry{});
            CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
            if (copyVisible && heap.HasRawTwinSlot(slot)) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
            }
            if (preMatDeferredOk && preMatDeferredRes) {
                if (dstStaging.ptr != 0u) {
                    device_->CreateShaderResourceView(preMatDeferredRes.Get(), &preMatDeferredSrv, dstStaging);
                    if (copyVisible) {
                        device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                    }
                } else if (copyVisible) {
                    device_->CreateShaderResourceView(preMatDeferredRes.Get(), &preMatDeferredSrv, dstVis);
                }
                try {
                    auto view = std::make_shared<NativeView>();
                    view->resource = std::move(preMatDeferredRes);
                    view->srv = preMatDeferredSrv;
                    view->unordered = false;
                    displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                    heap.SetDirty(slot, false);
                    heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                } catch (const std::bad_alloc&) {
                    displacedView = ResetNativeViewLocked(heap, slot);
                }
                syncMirrorSigLocked(true);
                heap.ClearDeferredTexPending(slot);
            } else if (hasNullDeferredSrv) {
                if (dstStaging.ptr != 0u) {
                    device_->CreateShaderResourceView(nullptr, &nullDeferredSrv, dstStaging);
                    if (copyVisible) {
                        device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                    }
                } else if (copyVisible) {
                    device_->CreateShaderResourceView(nullptr, &nullDeferredSrv, dstVis);
                }
                displacedView = ResetNativeViewLocked(heap, slot);
                if (!allowDeferredTexCreate) {
                    if (copyVisible) {
                        (void)heap.EnsureLastSyncedTokenSigs();
                        heap.StoreLastSyncedTokenSig(slot, 0ull);
                        heap.SetDeferredTexPending(slot);
                    }
                } else {
                    syncMirrorSigLocked(false);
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
                    &shadowEntry, &matSrvDesc, false, rawHeap, rawPrimary, rawStaging)) {
                if (retainedRes || retainedCounter) {
                    try {
                        auto view = std::make_shared<NativeView>();
                        view->resource = std::move(retainedRes);
                        view->counter = std::move(retainedCounter);
                        view->unordered = (effKind == kCpuMirrorKindUav || effKind == kCpuMirrorKindLazyUav);
                        if (!view->unordered) {
                            view->srv = matSrvDesc;
                        }
                        displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                        heap.SetDirty(slot, false);
                        heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                    } catch (const std::bad_alloc&) {
                        displacedView = ResetNativeViewLocked(heap, slot);
                    }
                } else {
                    displacedView = ResetNativeViewLocked(heap, slot);
                }
                heap.SetEncodedStride(slot, encodedStride);
                updateSlotShadowLocked(shadowEntry);
                heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                syncMirrorSigLocked(true);
                heap.ClearDeferredTexPending(slot);
            } else {
                committed = false;
            }
        }
        if (committed) {
            FinishPendingRawNativeSlotLocked(heap, slot, expectedSeq, expectedTopologyEpoch);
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
    UINT syncedCount = 0u;
    bool budgetHit = false;
    UINT nextCursorWord = startWord;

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
            CpuMirrorToken cachedTok{};
            uint64_t snapSeq = 0ull;
            {
                std::shared_lock stripeLock(heap.PendingRawStripe(slot).lock);
                if (entry->state != Heap::kPendingStateMaterializedOk ||
                    entry->cachedMirrorToken.magic != kCpuMirrorTokenMagic ||
                    UnpackKind(entry->cachedMirrorToken.kindAndGen) != kCpuMirrorKindDeferredUmaTex) {
                    continue;
                }
                cachedTok = entry->cachedMirrorToken;
                snapSeq = entry->seq;
            }
            ComPtr<ID3D12Resource> matRes;
            D3D12_SHADER_RESOURCE_VIEW_DESC matSrv{};
            UINT64 deferredTitleAddr = 0ull;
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
            if (deferredTitleAddr != 0ull) {
                TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, snapSeq);
            }
            std::shared_ptr<const NativeView> displacedView;
            {
                std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
                if (std::atomic_ref<uint64_t>(entry->seq).load(std::memory_order_acquire) != snapSeq) {
                    continue;
                }
                if (vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
                    heap.SetDeferredTexPending(slot);
                    continue;
                }
                const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
                const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                    static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))};
                uint64_t tokSig = 0ull;
                if (!ReadPendingRawSlotSignature(heap, slot, snapSeq, tokSig)) {
                    continue;
                }
                if (matOk && matRes) {
                    device_->CreateShaderResourceView(matRes.Get(), &matSrv, dstStaging);
                    device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                    if (heap.HasRawTwinStaging()) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                    }
                    if (heap.HasRawTwinSlot(slot)) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                    }
                    try {
                        auto view = std::make_shared<NativeView>();
                        view->resource = std::move(matRes);
                        view->srv = matSrv;
                        view->unordered = false;
                        displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                        heap.SetDirty(slot, false);
                        heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                    } catch (const std::bad_alloc&) {
                        displacedView = ResetNativeViewLocked(heap, slot);
                    }
                    heap.SetEncodedStride(slot, 0u);
                    heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                    if (tokSig != 0ull) {
                        auto* const sigs = heap.EnsureLastSyncedTokenSigs();
                        const bool wasEvicted =
                            (sigs && slot < heap.lastSyncedTokenSigCount_ &&
                             sigs[slot].load(std::memory_order_acquire) == ComputeEvictedTokenSig(tokSig));
                        heap.StoreLastSyncedTokenSig(slot, tokSig);
                        if (wasEvicted) {
                            d3d12_internal::cmdlist3d::uma_internal::NoteColdBindlessSlotRestored();
                        }
                    }
                    ++syncedCount;
                    cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                } else if (tokSig != 0ull) {
                    (void)heap.EnsureLastSyncedTokenSigs();
                    heap.StoreLastSyncedTokenSig(slot, ComputeFailedTokenSig(tokSig));
                }
            }
            displacedView.reset();
            if (qpcBudgetTicks > 0LL && (createdCount & 3u) == 0u && createdCount > 0u) {
                LARGE_INTEGER nowQpc{};
                QueryPerformanceCounter(&nowQpc);
                if (nowQpc.QuadPart - startQpc.QuadPart >= qpcBudgetTicks) {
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
