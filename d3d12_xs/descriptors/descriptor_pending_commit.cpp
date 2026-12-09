#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_vram_budget.h"
#include "../core/translated_gfx/direct_bindless_shadow_sync.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../uma_upload/uma_upload_memory.h"

#include <optional>

namespace pc_compat {
namespace {

template <typename VisitWord>
void VisitDeferredTextureWords(
    const std::atomic<uint64_t>* groupBits, UINT groupCount, UINT totalWords,
    UINT startWord, const bool& budgetHit, VisitWord visitWord) noexcept
{
    const UINT startGroup = startWord >> 6u;
    const auto scan = [&](UINT group, uint64_t mask) noexcept {
        uint64_t words = groupBits[group].load(std::memory_order_acquire) & mask;
        while (words != 0ull && !budgetHit) {
            const UINT word = (group << 6u) + static_cast<UINT>(std::countr_zero(words));
            words &= words - 1ull;
            if (word < totalWords) visitWord(word);
        }
    };
    if (startGroup >= groupCount) {
        for (UINT group = 0u; group < groupCount && !budgetHit; ++group) scan(group, ~0ull);
        return;
    }
    // Resume at the exact saved word. Visit the lower part of this group only
    // after wrapping, so writes to low words cannot consume every new budget.
    // Each part takes its own snapshot; bits dirtied after it was read remain
    // available on the next traversal.
    const uint64_t beforeStart = (uint64_t{1} << (startWord & 63u)) - 1ull;
    scan(startGroup, ~beforeStart);
    for (UINT offset = 1u; offset < groupCount && !budgetHit; ++offset) {
        scan((startGroup + offset) % groupCount, ~0ull);
    }
    if (beforeStart != 0ull && !budgetHit) scan(startGroup, beforeStart);
}

} // namespace

void ScarlettDescriptorBridge::UpdateSlotShadowLocked(
    Heap& heap, UINT slot, UavShadowEntry shadow, UavShadowEntry rawTwinShadow) noexcept
{
    if (!shadow.shadowResource && rawTwinShadow.shadowResource) {
        shadow = std::move(rawTwinShadow);
        rawTwinShadow = {};
    }
    if (shadow.shadowResource) {
        const bool enqueueBufRefresh = slot < heap.DirectVisibleCount() &&
            ((shadow.readOnly && shadow.sourceNativeResource && shadow.copyByteSize > 0ull) ||
             (rawTwinShadow.shadowResource && rawTwinShadow.readOnly &&
              rawTwinShadow.sourceNativeResource && rawTwinShadow.copyByteSize > 0ull));
        {
            std::unique_lock heapLock(heap.heapMutex_);
            try {
                heap.SetUavShadowLocked(slot, std::move(shadow));
                if (rawTwinShadow.shadowResource) {
                    heap.SetRawTwinShadowLocked(slot, std::move(rawTwinShadow));
                } else if (heap.EraseRawTwinShadowLocked(slot)) {
                    heap.SyncUavShadowCountLocked();
                }
                heap.SetMetaBit(slot);
            } catch (const std::bad_alloc&) {
            }
        }
        if (enqueueBufRefresh) {
            heap.EnqueueDirectBufferRefreshSlot(slot);
            d3d12_internal::translated_gfx_detail::NoteDirectBindlessShadowHeapMaterialized();
        }
    } else if (heap.HasMetaBit(slot) &&
               heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
        std::unique_lock heapLock(heap.heapMutex_);
        heap.EraseUavShadowAndRefreshMetaLocked(slot);
    }
}

void ScarlettDescriptorBridge::AttachRawTwinShadowLocked(
    Heap& heap, UINT slot, UavShadowEntry rawTwinShadow) noexcept
{
    if (rawTwinShadow.shadowResource) {
        const bool enqueueBufRefresh = slot < heap.DirectVisibleCount() &&
            rawTwinShadow.readOnly && rawTwinShadow.sourceNativeResource &&
            rawTwinShadow.copyByteSize > 0ull;
        {
            std::unique_lock heapLock(heap.heapMutex_);
            try {
                if (heap.uavShadowSlots_.find(slot) == heap.uavShadowSlots_.end()) {
                    heap.SetUavShadowLocked(slot, std::move(rawTwinShadow));
                } else {
                    heap.SetRawTwinShadowLocked(slot, std::move(rawTwinShadow));
                }
                heap.SetMetaBit(slot);
            } catch (const std::bad_alloc&) {
            }
        }
        if (enqueueBufRefresh) {
            heap.EnqueueDirectBufferRefreshSlot(slot);
            d3d12_internal::translated_gfx_detail::NoteDirectBindlessShadowHeapMaterialized();
        }
    } else if (heap.HasMetaBit(slot) &&
               heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
        std::unique_lock heapLock(heap.heapMutex_);
        if (heap.EraseRawTwinShadowLocked(slot)) {
            heap.SyncUavShadowCountLocked();
            if (!heap.HasAnyUavShadowAtLocked(slot) &&
                heap.lazyUavSlots_.find(slot) == heap.lazyUavSlots_.end() &&
                heap.lazySrvSlots_.find(slot) == heap.lazySrvSlots_.end()) {
                heap.ClearMetaBit(slot);
            }
        }
    }
}

void ScarlettDescriptorBridge::PublishPendingMirrorSigLocked(
    Heap& heap, UINT slot, uint64_t sig, bool committed) noexcept
{
    if (!sig || slot >= heap.DirectVisibleCount()) {
        return;
    }
    (void)heap.EnsureLastSyncedTokenSigs();
    heap.StoreLastSyncedTokenSig(slot, committed ? sig : ComputeFailedTokenSig(sig));
}

void ScarlettDescriptorBridge::QueuePublishedDeferredPlaceholderLocked(Heap& heap, UINT slot, uint64_t sig) noexcept
{
    (void)heap.EnsureLastSyncedTokenSigs();
    // The queued bit belongs to these exact title bytes. A raw descriptor
    // copy can replace them without changing pending state for this slot.
    heap.StoreLastSyncedTokenSig(slot, ComputeDeferredPlaceholderTokenSig(sig), false, /*invalidateMirrorRo=*/false);
    heap.SetDeferredTexPending(slot);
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
    heap.BumpTableMutationGen(slot, 1u);
}

std::shared_ptr<const ScarlettDescriptorBridge::NativeView>
ScarlettDescriptorBridge::InstallResolvedSlotViewLocked(
    Heap& heap, UINT slot, ID3D12Resource* resource, ID3D12Resource* counter,
    bool unordered, const D3D12_SHADER_RESOURCE_VIEW_DESC* srv,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* uav, CbvSnapshotPtr cbvSnapshot,
    UINT64 cbvTitleAddr, UINT cbvTitleSize, uint64_t cbvContentHash,
    const UavShadowEntry* shadow, BufferViewProjection projection,
    const UmaBackingSpan& umaBacking) const noexcept
{
    heap.InvalidateWriteMemo(slot);
    const bool addressOnlySrv = !unordered && srv &&
        srv->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE &&
        srv->RaytracingAccelerationStructure.Location != 0ull;
    if (resource || counter || cbvSnapshot || addressOnlySrv) {
        try {
            auto view = std::make_shared<NativeView>();
            view->resource = resource;
            view->counter = counter;
            view->projection = projection;
            view->umaBacking = umaBacking;
            if (shadow) {
                SetNativeViewShadowSource(*view, *shadow);
            }
            view->cbvSnapshot = std::move(cbvSnapshot);
            if (view->cbvSnapshot) {
                view->key = view->cbvSnapshot->desc.BufferLocation;
                view->cbvTitleAddr = cbvTitleAddr;
                view->cbvTitleSize = cbvTitleSize;
                view->cbvContentHash = cbvContentHash;
            }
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
                                         uint16_t guardVaShard,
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
    UINT64 deferredBackingBytes = 0ull;
    HRESULT preMatDeferredHr = S_OK;
    bool preMatDeferredOk = false;
    uint64_t deferredEvictEpoch = 0ull;
    if (isDeferredUmaTex) {
        deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
            realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/false, &preMatDeferredHr, &deferredBackingBytes);
        if (!preMatDeferredOk && allowDeferredTexCreate) {
            if (outAttemptedDeferredCreate) {
                *outAttemptedDeferredCreate = true;
            }
            preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
                realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/true, &preMatDeferredHr, &deferredBackingBytes);
        }
        if (preMatDeferredOk &&
            deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch) {
            deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
            preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
                realTok, preMatDeferredRes, preMatDeferredSrv, &deferredTitleAddr, /*allowCreate=*/false, nullptr, &deferredBackingBytes);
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
        std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
        if (Heap::PendingRawSlot* cur = heap.GetPendingRawSlot(slot)) {
            if (std::atomic_ref<uint64_t>(cur->seq).load(std::memory_order_acquire) != expectedSeq) {
                setStatus(CachedCommitStatus::AlreadyRetiredOrReplaced);
                return true;
            }
        }
        if (!IsPendingRawGuardCurrent(guardVaShard, expectedGuardEpoch)) {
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
                FinishPendingRawNativeSlotLocked(heap, slot, expectedSeq, expectedGuardEpoch, guardVaShard);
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
            bool noAccessDeferredRetry = false;
            if (preMatDeferredOk && preMatDeferredRes) {
                WriteDeferredSrvToSlotLocked(heap, slot, preMatDeferredRes.Get(), preMatDeferredSrv);
                displacedView = InstallResolvedSlotViewLocked(
                    heap, slot, preMatDeferredRes.Get(), nullptr, false, &preMatDeferredSrv,
                    nullptr, {}, 0ull, 0u, 0ull, nullptr, {}, UmaBackingSpan::FromBytes(deferredTitleAddr, deferredBackingBytes));
                PublishPendingMirrorSigLocked(heap, slot, mirrorSig, true);
                heap.ClearDeferredTexPending(slot);
            } else if (hasNullDeferredSrv) {
                ID3D12Resource* const neutralRes =
                    ResolveNeutralDeferredTexResource(nullDeferredSrv.ViewDimension, nullDeferredSrv.Format);
                WriteDeferredSrvToSlotLocked(heap, slot, neutralRes, nullDeferredSrv);
                displacedView = ResetNativeViewLocked(heap, slot);
                if (!allowDeferredTexCreate) {
                    if (copyVisible) {
                        QueuePublishedDeferredPlaceholderLocked(heap, slot, mirrorSig);
                    }
                } else {
                    PublishPendingMirrorSigLocked(heap, slot, mirrorSig, false);
                    heap.ClearDeferredTexPending(slot);
                    if (copyVisible &&
                        preMatDeferredHr == HRESULT_FROM_WIN32(ERROR_NOACCESS) &&
                        deferredTitleAddr != 0ull) {
                        heap.SetDeferredTexNoAccess(slot);
                        noAccessDeferredRetry = true;
                    }
                }
            } else {
                committed = false;
            }
            if (committed) {
                heap.SetEncodedStride(slot, 0u);
                heap.initialized_[slot].store(
                    (!preMatDeferredOk && (!allowDeferredTexCreate || noAccessDeferredRetry))
                        ? Heap::kSlotStateDeferredPlaceholder : Heap::kSlotStateNative,
                    std::memory_order_release);
            }
        } else {
            ComPtr<ID3D12Resource> retainedRes;
            ComPtr<ID3D12Resource> retainedCounter;
            uint32_t encodedStride = 0u;
            UavShadowEntry shadowEntry{};
            UavShadowEntry rawTwinShadowEntry{};
            D3D12_SHADER_RESOURCE_VIEW_DESC matSrvDesc{};
            D3D12_UNORDERED_ACCESS_VIEW_DESC matUavDesc{};
            CbvSnapshotPtr cbvSnapshot;
            BufferViewProjection projection{};
            OverflowMatMeta commitMatMeta{};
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
                    &shadowEntry, &matSrvDesc, false, rawHeap, rawPrimary, rawStaging, nullptr, &cbvSnapshot,
                    nullptr, &rawTwinShadowEntry, &commitMatMeta, &matUavDesc, &projection)) {
                const bool unordered = effKind == kCpuMirrorKindUav || effKind == kCpuMirrorKindLazyUav;
                UINT64 cbvTrackAddr = 0ull;
                UINT cbvTrackSize = 0u;
                uint64_t cbvTrackHash = 0ull;
                if (cbvSnapshot && effKind == kCpuMirrorKindCbv) {
                    const bool tb = realTok.cbv.titleAddr != 0ull && realTok.cbv.titleSize != 0u;
                    cbvTrackAddr = tb ? realTok.cbv.titleAddr : realTok.cbv.gpuVa;
                    cbvTrackSize = tb ? realTok.cbv.titleSize : realTok.cbv.alignedSize;
                    cbvTrackHash = HashCbvTitleBytes(cbvTrackAddr, cbvTrackSize);
                }
                displacedView = InstallResolvedSlotViewLocked(
                    heap, slot, retainedRes.Get(), retainedCounter.Get(), unordered,
                    unordered ? nullptr : &matSrvDesc, unordered ? &matUavDesc : nullptr,
                    cbvSnapshot, cbvTrackAddr, cbvTrackSize, cbvTrackHash, &shadowEntry, projection,
                    unordered ? UmaBackingSpan{} : commitMatMeta.umaBacking);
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
                UpdateSlotShadowLocked(heap, slot, std::move(shadowEntry), std::move(rawTwinShadowEntry));
                heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                PublishPendingMirrorSigLocked(heap, slot, mirrorSig, true);
                heap.ClearDeferredTexPending(slot);
            } else {
                committed = false;
            }
        }
        if (committed) {
            FinishPendingRawNativeSlotLocked(heap, slot, expectedSeq, expectedGuardEpoch, guardVaShard);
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
                                   UINT* outSynced,
                                   UINT64 maxBakeBackingBytes) const noexcept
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
    const bool bakeScoped = (maxBakeBackingBytes > 0ull);
    const auto isBakeEligibleToken = [&](const CpuMirrorToken& tok) noexcept -> bool {
        if (!bakeScoped) {
            return true;
        }
        const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            return false;
        }
        const auto rec = store->Lookup(tok.view.recordId, UnpackGen(tok.kindAndGen));
        if (!rec || rec->kind != kCpuMirrorKindDeferredUmaTex || !rec->deferredUmaTex) {
            return false;
        }
        const auto& d = *rec->deferredUmaTex;
        if (d.viewDim != D3D12_SRV_DIMENSION_TEXTURE2D) {
            return false;
        }
        return d.backingBytes == 0ull || d.backingBytes <= maxBakeBackingBytes;
    };
    const UINT startWord = bakeScoped
        ? 0u
        : (heap.deferredTexDrainCursor_.load(std::memory_order_relaxed) % totalWords);
    LARGE_INTEGER startQpc{};
    if (qpcBudgetTicks > 0LL) {
        QueryPerformanceCounter(&startQpc);
    }
    UINT createdCount = 0u;
    UINT priorityCreatedCount = 0u;
    UINT staleHandled = 0u;
    UINT workCount = 0u;
    UINT syncedCount = 0u;
    const UINT maxStale = maxCreates;
    const UINT maxPriorityCreates = (std::min)(maxCreates, 256u);
    bool budgetHit = false;
    std::optional<UINT> firstDeferredWord;
    UINT nextCursorWord = startWord;
    const auto isPrioritySmallOrChromaToken = [&](const CpuMirrorToken& tok) noexcept -> bool {
        const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            return false;
        }
        const auto rec = store->Lookup(tok.view.recordId, UnpackGen(tok.kindAndGen));
        if (!rec || rec->kind != kCpuMirrorKindDeferredUmaTex || !rec->deferredUmaTex) {
            return false;
        }
        const auto& d = *rec->deferredUmaTex;
        constexpr UINT64 kSmallTexPriorityBytes = 256ull * 1024ull;
        constexpr UINT64 kChromaTexPriorityMaxBytes = 1024ull * 1024ull;
        if (d.backingBytes > 0ull && d.backingBytes <= kSmallTexPriorityBytes) {
            return true;
        }
        const auto isTwoChannelChroma = [](DXGI_FORMAT fmt) noexcept -> bool {
            return fmt == DXGI_FORMAT_R8G8_TYPELESS ||
                   fmt == DXGI_FORMAT_R8G8_UNORM ||
                   fmt == DXGI_FORMAT_R16G16_TYPELESS ||
                   fmt == DXGI_FORMAT_R16G16_UNORM ||
                   fmt == DXGI_FORMAT_BC5_TYPELESS ||
                   fmt == DXGI_FORMAT_BC5_UNORM;
        };
        return (isTwoChannelChroma(d.createFmt) || isTwoChannelChroma(d.viewFmt)) &&
               (d.backingBytes == 0ull || d.backingBytes <= kChromaTexPriorityMaxBytes);
    };
    const auto checkQpcBudget = [&]() noexcept -> bool {
        if (qpcBudgetTicks <= 0LL) {
            return false;
        }
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        return (nowQpc.QuadPart - startQpc.QuadPart) >= qpcBudgetTicks;
    };
    // Common deferred-texture materialization budget for the mirror-token and cached-token paths.
    enum class DeferredMaterializeOutcome {
        Ready,
        SkipSlot,
        StopWord,
    };
    struct DeferredMaterializeResult {
        ComPtr<ID3D12Resource> matRes;
        D3D12_SHADER_RESOURCE_VIEW_DESC matSrv{};
        UINT64 deferredTitleAddr = 0ull;
        UINT64 deferredBackingBytes = 0ull;
        HRESULT matHr = S_OK;
        uint64_t deferredEvictEpoch = 0ull;
        bool matOk = false;
        DeferredMaterializeOutcome outcome = DeferredMaterializeOutcome::Ready;
    };
    const auto materializeDeferredTexWithBudget =
        [&](const CpuMirrorToken& tok, UINT w, uint64_t claimed, uint64_t slotBit) noexcept
        -> DeferredMaterializeResult {
        DeferredMaterializeResult result{};
        result.deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        result.matOk = PreMaterializeDeferredUmaTexToken(
            tok, result.matRes, result.matSrv, &result.deferredTitleAddr, /*allowCreate=*/false,
            &result.matHr, &result.deferredBackingBytes);
        if (!result.matOk) {
            if (bakeScoped && !isBakeEligibleToken(tok)) {
                heap.RestoreDeferredTexPendingBits(w, slotBit);
                result.outcome = DeferredMaterializeOutcome::SkipSlot;
                return result;
            }
            const bool isPriority = isPrioritySmallOrChromaToken(tok);
            if (createdCount >= maxCreates &&
                (!isPriority || priorityCreatedCount >= maxPriorityCreates)) {
                if (!isPriority && priorityCreatedCount < maxPriorityCreates &&
                    !checkQpcBudget()) {
                    heap.RestoreDeferredTexPendingBits(w, slotBit);
                    if (!capturedFirstDeferredCursor) {
                        nextCursorWord = w;
                        capturedFirstDeferredCursor = true;
                    }
                    result.outcome = DeferredMaterializeOutcome::SkipSlot;
                    return result;
                }
                heap.RestoreDeferredTexPendingBits(w, claimed | slotBit);
                if (!capturedFirstDeferredCursor) {
                    nextCursorWord = w;
                }
                budgetHit = true;
                result.outcome = DeferredMaterializeOutcome::StopWord;
                return result;
            }
            result.matOk = PreMaterializeDeferredUmaTexToken(
                tok, result.matRes, result.matSrv, &result.deferredTitleAddr, /*allowCreate=*/true,
                &result.matHr, &result.deferredBackingBytes);
            if (isPriority && createdCount >= maxCreates) {
                ++priorityCreatedCount;
            } else {
                ++createdCount;
            }
        }
        if (result.matOk &&
            deferredTexEvictEpoch_.load(std::memory_order_acquire) != result.deferredEvictEpoch) {
            result.deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
            result.matOk = PreMaterializeDeferredUmaTexToken(
                tok, result.matRes, result.matSrv, &result.deferredTitleAddr, /*allowCreate=*/false,
                nullptr, &result.deferredBackingBytes);
        }
        return result;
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
            CpuMirrorToken cachedTok{};
            uint64_t snapSeq = 0ull;
            PendingRawEpochStamp slotStamp{};
            bool staleTopology = false;
            bool hasLocalPendingEntry = false;
            if (entry) {
                std::shared_lock stripeLock(heap.PendingRawStripe(slot).lock);
                if (entry->state == Heap::kPendingStateMaterializedOk &&
                    entry->cachedMirrorToken.magic == kCpuMirrorTokenMagic &&
                    UnpackKind(entry->cachedMirrorToken.kindAndGen) == kCpuMirrorKindDeferredUmaTex) {
                    cachedTok = entry->cachedMirrorToken;
                    snapSeq = entry->seq;
                    slotStamp = entry->MakeEpochStamp();
                    staleTopology = !IsPendingRawSlotEpochCurrent(*entry);
                    hasLocalPendingEntry = true;
                }
            }
            if (!hasLocalPendingEntry) {
                // CPU-mirrored deferred texture slots (copied into a direct-visible
                // slot via CopyDescriptorsSimple while budget-throttled) have no
                // local PendingRawSlot on this slot. Materialize from the live
                // mirrored token instead of silently dropping the pending bit.
                CpuMirrorToken mirrorTok{};
                if (!ReadCpuMirrorSlotToken(heap, slot, mirrorTok) ||
                    mirrorTok.magic != kCpuMirrorTokenMagic) {
                    continue;
                }
                const uint64_t mirrorSig = ComputeCpuMirrorTokenSig(mirrorTok);
                CpuMirrorToken effTok = mirrorTok;
                uint64_t effPendingSeq = 0ull;
                PendingRawEpochStamp resolveStamp{};
                if (IsPendingRawToken(mirrorTok)) {
                    effPendingSeq = mirrorTok.view.reserved;
                    if (UnpackKind(mirrorTok.kindAndGen) != kCpuMirrorKindLazySrv) {
                        continue;
                    }
                    bool resolved = ResolvePendingRawToken(
                        mirrorTok, /*allowMaterialize=*/true, effTok, nullptr, nullptr, &resolveStamp);
                    if (!resolved && resolveStamp.epoch == 0ull) {
                        // Retry once if a concurrent VA shard mutation invalidated the decode mid-flight.
                        resolved = ResolvePendingRawToken(
                            mirrorTok, /*allowMaterialize=*/true, effTok, nullptr, nullptr, &resolveStamp);
                    }
                    if (!resolved) {
                        continue;
                    }
                }
                if (effTok.magic != kCpuMirrorTokenMagic ||
                    UnpackKind(effTok.kindAndGen) != kCpuMirrorKindDeferredUmaTex ||
                    UnpackGen(effTok.kindAndGen) == 0u) {
                    continue;
                }
<                if (resolveStamp.epoch == 0ull) {
                    resolveStamp.guardShard = kPendingRawVaShardGlobal;
                    resolveStamp.epoch = ReadPendingRawVaEpoch(resolveStamp.guardShard);
                }
                auto matResult = materializeDeferredTexWithBudget(effTok, w, claimed, slotBit);
                if (matResult.outcome == DeferredMaterializeOutcome::SkipSlot) {
                    continue;
                }
                if (matResult.outcome == DeferredMaterializeOutcome::StopWord) {
                    return;
                }
                ComPtr<ID3D12Resource> matRes = std::move(matResult.matRes);
                D3D12_SHADER_RESOURCE_VIEW_DESC matSrv = matResult.matSrv;
                UINT64 deferredTitleAddr = matResult.deferredTitleAddr;
                UINT64 deferredBackingBytes = matResult.deferredBackingBytes;
                HRESULT matHr = matResult.matHr;
                uint64_t deferredEvictEpoch = matResult.deferredEvictEpoch;
                bool matOk = matResult.matOk;
                if (deferredTitleAddr != 0ull) {
                    TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, effPendingSeq, mirrorSig);
                }
                std::shared_ptr<const NativeView> displacedMirrorView;
                {
                    std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
                    CpuMirrorToken curTok{};
                    if (!ReadCpuMirrorSlotToken(heap, slot, curTok) ||
                        curTok.magic != kCpuMirrorTokenMagic ||
                        ComputeCpuMirrorTokenSig(curTok) != mirrorSig) {
                        continue;
                    }
                    // The copied raw token keeps the same signature when its
                    // backing VA changes. Revalidate the decoded view after
                    // materialization, under the same slot lock used to publish it.
                    if (!IsPendingRawGuardCurrent(resolveStamp.guardShard, resolveStamp.epoch) ||
                        (matOk && deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch)) {
                        heap.SetDeferredTexPending(slot);
                        continue;
                    }
                    if (matOk && matRes) {
                        WriteDeferredSrvToSlotLocked(heap, slot, matRes.Get(), matSrv);
                        displacedMirrorView = InstallResolvedSlotViewLocked(
                            heap, slot, matRes.Get(), nullptr, false, &matSrv,
                            nullptr, {}, 0ull, 0u, 0ull, nullptr, {}, UmaBackingSpan::FromBytes(deferredTitleAddr, deferredBackingBytes));
                        heap.SetEncodedStride(slot, 0u);
                        heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                        (void)heap.EnsureLastSyncedTokenSigs();
                        heap.StoreLastSyncedTokenSig(slot, mirrorSig, false, /*invalidateMirrorRo=*/false);
                        ++syncedCount;
                        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                        cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                    } else if (mirrorSig != 0ull) {
                        (void)heap.EnsureLastSyncedTokenSigs();
                        heap.StoreLastSyncedTokenSig(
                            slot, ComputeFailedTokenSig(mirrorSig), false, /*invalidateMirrorRo=*/false);
                        if (matHr == HRESULT_FROM_WIN32(ERROR_NOACCESS) && deferredTitleAddr != 0ull) {
                            heap.SetDeferredTexNoAccess(slot);
                        }
                    }
                }
                displacedMirrorView.reset();
                ++workCount;
                if (qpcBudgetTicks > 0LL &&
                    (((createdCount & 3u) == 0u && createdCount > 0u) || (workCount & 15u) == 0u)) {
                    if (checkQpcBudget()) {
                        nextCursorWord = (claimed != 0ull) ? w : ((w + 1u) % totalWords);
                        budgetHit = true;
                    }
                }
                continue;
            }
            if (staleTopology) {
                // First check if PendingRawHistoryStore already refreshed this
                // contentId at the current per-VA-shard epoch before doing any
                // re-dirty or decode work.
                CpuMirrorToken histTok{};
                uint8_t histState = Heap::kPendingStatePending;
                PendingRawEpochStamp histStamp{};
                if (pendingRawHistory_.TryLookupMaterializedState(
                        snapSeq, *this, histState, histTok, &histStamp) &&
                    histState == Heap::kPendingStateMaterializedOk &&
                    histTok.magic == kCpuMirrorTokenMagic &&
                    UnpackKind(histTok.kindAndGen) == kCpuMirrorKindDeferredUmaTex &&
                    IsCpuMirrorTokenLive(histTok)) {
                    std::unique_lock pendingLock(heap.PendingRawStripe(slot).lock);
                    if (entry->seq != snapSeq) {
                        continue;
                    }
                    if (IsPendingRawGuardCurrent(histStamp.guardShard, histStamp.epoch)) {
                        entry->cachedMirrorToken = histTok;
                        entry->SetMaterializedEpoch(
                            histStamp.epoch, histStamp.epochMode, histStamp.vaShard, histStamp.nullRetryBucket);
                        entry->state = Heap::kPendingStateMaterializedOk;
                        cachedTok = histTok;
                        slotStamp = histStamp;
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
                    if (IsPendingRawSlotEpochCurrent(*entry)) {
                        if (entry->state == Heap::kPendingStateMaterializedOk &&
                            entry->cachedMirrorToken.magic == kCpuMirrorTokenMagic &&
                            UnpackKind(entry->cachedMirrorToken.kindAndGen) == kCpuMirrorKindDeferredUmaTex) {
                            cachedTok = entry->cachedMirrorToken;
                            slotStamp = entry->MakeEpochStamp();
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
<            auto matResult = materializeDeferredTexWithBudget(cachedTok, w, claimed, slotBit);
            if (matResult.outcome == DeferredMaterializeOutcome::SkipSlot) {
                continue;
            }
            if (matResult.outcome == DeferredMaterializeOutcome::StopWord) {
                return;
            }
            ComPtr<ID3D12Resource> matRes = std::move(matResult.matRes);
            D3D12_SHADER_RESOURCE_VIEW_DESC matSrv = matResult.matSrv;
            UINT64 deferredTitleAddr = matResult.deferredTitleAddr;
            UINT64 deferredBackingBytes = matResult.deferredBackingBytes;
            HRESULT matHr = matResult.matHr;
            uint64_t deferredEvictEpoch = matResult.deferredEvictEpoch;
            bool matOk = matResult.matOk;
            if (deferredTitleAddr != 0ull) {
                TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, snapSeq);
            }
            DeferredUmaTexMirrorDesc failedNeutralMeta{};
            bool hasFailedNeutralMeta = false;
            if (!matOk || !matRes) {
                if (const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
                    if (const auto rec = store->Lookup(cachedTok.view.recordId, UnpackGen(cachedTok.kindAndGen));
                        rec && rec->kind == kCpuMirrorKindDeferredUmaTex && rec->deferredUmaTex) {
                        failedNeutralMeta = *rec->deferredUmaTex;
                        hasFailedNeutralMeta = true;
                    }
                }
            }
            std::shared_ptr<const NativeView> displacedView;
            {
                std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
                if (std::atomic_ref<uint64_t>(entry->seq).load(std::memory_order_acquire) != snapSeq) {
                    continue;
                }
                if (!IsPendingRawGuardCurrent(slotStamp.guardShard, slotStamp.epoch) ||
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
                        heap, slot, matRes.Get(), nullptr, false, &matSrv,
                        nullptr, {}, 0ull, 0u, 0ull, nullptr, {}, UmaBackingSpan::FromBytes(deferredTitleAddr, deferredBackingBytes));
                    heap.SetEncodedStride(slot, 0u);
                    heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                    PublishPendingMirrorSigLocked(heap, slot, tokSig, true);
                    ++syncedCount;
                    cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                } else if (tokSig != 0ull) {
                    const auto* sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                    const bool placeholderAlreadyPublished = sigs && slot < heap.lastSyncedTokenSigCount_ &&
                        heap.initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateDeferredPlaceholder &&
                        sigs[slot].load(std::memory_order_acquire) == ComputeDeferredPlaceholderTokenSig(tokSig);
                    if (hasFailedNeutralMeta && !placeholderAlreadyPublished) {
                        const D3D12_SHADER_RESOURCE_VIEW_DESC neutralSrv =
                            MakeNullDeferredTexSrvDesc(failedNeutralMeta);
                        ID3D12Resource* const neutralRes =
                            ResolveNeutralDeferredTexResource(neutralSrv.ViewDimension, neutralSrv.Format);
                        WriteDeferredSrvToSlotLocked(heap, slot, neutralRes, neutralSrv);
                        UpdateSlotShadowLocked(heap, slot, {});
                        displacedView = ResetNativeViewLocked(heap, slot);
                        heap.SetEncodedStride(slot, 0u);
                        heap.initialized_[slot].store(
                            Heap::kSlotStateDeferredPlaceholder, std::memory_order_release);
                    }
                    (void)heap.EnsureLastSyncedTokenSigs();
                    heap.StoreLastSyncedTokenSig(slot, ComputeFailedTokenSig(tokSig));
                    if (matHr == HRESULT_FROM_WIN32(ERROR_NOACCESS) && deferredTitleAddr != 0ull) {
                        heap.SetDeferredTexNoAccess(slot);
                    }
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
    if (heap.deferredTexPendingL0Bits_ != nullptr && heap.deferredTexPendingL0WordCount_ > 0u) {
        const UINT clampedL0 = (std::min)(totalL0, heap.deferredTexPendingL0WordCount_);
        VisitDeferredTextureWords(
            heap.deferredTexPendingL0Bits_.get(), clampedL0, totalWords, startWord, budgetHit, drainWord);
    } else {
        for (UINT pass = 0u; pass < totalWords && !budgetHit; ++pass) {
            const UINT w = (startWord + pass) % totalWords;
            drainWord(w);
        }
    }
    // The priority pass can finish the scan even when ordinary requests were
    // left queued at the create limit. Resume with the first of those requests.
    heap.deferredTexDrainCursor_.store(
        firstDeferredWord.value_or(budgetHit ? nextCursorWord : 0u), std::memory_order_relaxed);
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

UINT ScarlettDescriptorBridge::PromoteReadableNoAccessDeferredTexLocked(
    Heap& heap, UINT maxPromotes, LONGLONG qpcBudgetTicks, bool* outCompleted) const noexcept
try
{
    if (outCompleted) *outCompleted = true;
    const UINT directSlots = heap.DirectVisibleCount();
    if (!device_ || directSlots == 0u ||
        heap.deferredTexNoAccessCount_.load(std::memory_order_acquire) == 0ull) {
        return 0u;
    }
    std::atomic<uint64_t>* const l0BitsPtr =
        heap.deferredTexNoAccessL0BitsPtr_.load(std::memory_order_acquire);
    const UINT totalWords = (std::min)((directSlots + 63u) >> 6u, heap.deferredTexNoAccessWordCount_);
    const UINT clampedL0 = (std::min)((totalWords + 63u) >> 6u, heap.deferredTexNoAccessL0WordCount_);
    if (!l0BitsPtr || totalWords == 0u || clampedL0 == 0u) {
        return 0u;
    }
    const CpuMirrorRecordStore* const store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store) return 0u;
    const UINT startWord = heap.deferredTexNoAccessCursor_.load(std::memory_order_relaxed) % totalWords;
    LARGE_INTEGER startQpc{};
    if (qpcBudgetTicks > 0LL) {
        QueryPerformanceCounter(&startQpc);
    }
    const auto checkQpcBudget = [&]() noexcept -> bool {
        if (qpcBudgetTicks <= 0LL) return false;
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        return (nowQpc.QuadPart - startQpc.QuadPart) >= qpcBudgetTicks;
    };
    const auto isTexAddrNowReadable = [](UINT64 titleAddr) noexcept -> bool {
        if (titleAddr < 0x10000ull) return false;
        if (uma_upload::FastIsUmaRangeReadableZeroExcept(titleAddr, 1u)) return true;
        const UINT64 alias = TranslateScarlettUmaAlias(titleAddr);
        return (alias >= 0x10000ull && alias != titleAddr &&
                uma_upload::FastIsUmaRangeReadableZeroExcept(alias, 1u));
    };
    UINT promoted = 0u;
    UINT inspected = 0u;
    bool budgetHit = false;
    UINT nextCursorWord = startWord;

    const auto scanWord = [&](UINT w) noexcept {
        const UINT wordBase = w << 6u;
        if (wordBase >= directSlots) return;
        const UINT rem = directSlots - wordBase;
        const uint64_t mask = (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
        uint64_t claimed = heap.ClaimDeferredTexNoAccessWord(w, mask);
        uint64_t keepBits = 0ull;
        while (claimed != 0ull) {
            if (budgetHit) {
                keepBits |= claimed;
                nextCursorWord = w;
                break;
            }
            const UINT bitIdx = static_cast<UINT>(std::countr_zero(claimed));
            const uint64_t slotBit = uint64_t{1} << bitIdx;
            claimed &= claimed - 1ull;
            const UINT slot = wordBase + bitIdx;
            if (heap.initialized_ && slot < heap.initializedCount_ &&
                heap.initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative) {
                continue;
            }
            CpuMirrorToken defTok{};
            bool hasDefTok = false;
            if (Heap::PendingRawSlot* entry = heap.GetPendingRawSlot(slot)) {
                std::shared_lock stripeLock(heap.PendingRawStripe(slot).lock);
                if (entry->state == Heap::kPendingStateMaterializedOk &&
                    entry->cachedMirrorToken.magic == kCpuMirrorTokenMagic &&
                    UnpackKind(entry->cachedMirrorToken.kindAndGen) == kCpuMirrorKindDeferredUmaTex) {
                    defTok = entry->cachedMirrorToken;
                    hasDefTok = true;
                }
            }
            if (!hasDefTok) {
                CpuMirrorToken mirrorTok{};
                if (ReadCpuMirrorSlotToken(heap, slot, mirrorTok) &&
                    mirrorTok.magic == kCpuMirrorTokenMagic) {
                    if (UnpackKind(mirrorTok.kindAndGen) == kCpuMirrorKindDeferredUmaTex) {
                        defTok = mirrorTok;
                        hasDefTok = true;
                    } else if (IsPendingRawToken(mirrorTok) &&
                               UnpackKind(mirrorTok.kindAndGen) == kCpuMirrorKindLazySrv) {
                        CpuMirrorToken resolved{};
                        if (ResolvePendingRawToken(mirrorTok, /*allowMaterialize=*/false, resolved, nullptr) &&
                            resolved.magic == kCpuMirrorTokenMagic &&
                            UnpackKind(resolved.kindAndGen) == kCpuMirrorKindDeferredUmaTex) {
                            defTok = resolved;
                            hasDefTok = true;
                        }
                    }
                }
            }
            if (!hasDefTok) {
                continue;
            }
            const auto rec = store->Lookup(defTok.view.recordId, UnpackGen(defTok.kindAndGen));
            if (!rec || rec->kind != kCpuMirrorKindDeferredUmaTex || !rec->deferredUmaTex) {
                continue;
            }
            const UINT64 titleAddr = rec->deferredUmaTex->titleAddr;
            if (titleAddr == 0ull) {
                continue;
            }
            if (isTexAddrNowReadable(titleAddr)) {
                heap.SetDeferredTexPending(slot);
                ++promoted;
                if (maxPromotes > 0u && promoted >= maxPromotes) {
                    keepBits |= claimed;
                    nextCursorWord = (claimed != 0ull) ? w : ((w + 1u) % totalWords);
                    budgetHit = true;
                    break;
                }
            } else {
                keepBits |= slotBit;
            }
            if ((++inspected & 63u) == 0u && checkQpcBudget()) {
                keepBits |= claimed;
                nextCursorWord = (claimed != 0ull) ? w : ((w + 1u) % totalWords);
                budgetHit = true;
                break;
            }
        }
        if (keepBits != 0ull) {
            heap.RestoreDeferredTexNoAccessBits(w, keepBits);
        }
    };

    VisitDeferredTextureWords(l0BitsPtr, clampedL0, totalWords, startWord, budgetHit, scanWord);
    if (budgetHit) {
        heap.deferredTexNoAccessCursor_.store(nextCursorWord, std::memory_order_relaxed);
        if (outCompleted) *outCompleted = false;
    } else {
        heap.deferredTexNoAccessCursor_.store(0u, std::memory_order_relaxed);
    }
    return promoted;
}
catch (...)
{
    if (outCompleted) *outCompleted = false;
    return 0u;
}

UINT ScarlettDescriptorBridge::FlushDeferredTexturesForBake(
    ID3D12DescriptorHeap* visibleHeap, UINT maxCreates) const noexcept
try
{
    if (!device_ ||
        (!HasAnyShaderVisibleDeferredTexPending() &&
         !HasAnyShaderVisibleDeferredTexNoAccess() &&
         !HasAnyShaderVisiblePendingRawDirty())) {
        return 0u;
    }
    // Scoped two-tier composite-bake drain:
    //   Tier 1: 2D textures <= 2 MiB (ped eyes, irises, lips, brows, phone UI, 1K skin/decals).
    //   Tier 2: 2D textures <= 6 MiB (2K BC7 ped skin/jumpsuit/hoodie, 5.33 MiB).
    // Excludes non-2D (3D/Cube/2DArray) and > 6 MiB 4K world textures so composite bakes
    // always render real skin/eyes/clothing/UI on frame 1 even when steady srvTex sits near
    // 1,760-1,790 MiB; EnforceHardSrvTextureCeiling inside srv_backing_uma_texture.cpp
    // smoothly evicts cold prior-scene textures to enforce srvTex <= 1,800 MiB.
    constexpr UINT kMaxBakeCreatesPerFlush = 2048u;
    constexpr UINT64 kBakeTier1MaxBytes = 2ull * 1024ull * 1024ull;
    constexpr UINT64 kBakeTier2MaxBytes = 6ull * 1024ull * 1024ull;
    const bool unlimited = (maxCreates == 0u);
    const UINT createBudget = unlimited
        ? kMaxBakeCreatesPerFlush
        : (std::min)(maxCreates, kMaxBakeCreatesPerFlush);
    static const LONGLONG kBakeFlushUnlimitedQpcTicks = []() noexcept {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        // 250 ms ceiling on rare composite-bake drains (10x R23's 25 ms cliff, bounded vs stalls).
        return (freq.QuadPart > 0) ? ((freq.QuadPart * 250LL) / 1000LL) : 2500000LL;
    }();
    static const LONGLONG kBakeFlushBoundedQpcTicks = []() noexcept {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return (freq.QuadPart > 0) ? ((freq.QuadPart * 150LL) / 1000LL) : 1500000LL;
    }();
    const LONGLONG bakeQpcBudgetTicks = unlimited
        ? kBakeFlushUnlimitedQpcTicks
        : kBakeFlushBoundedQpcTicks;
    LARGE_INTEGER startQpc{};
    QueryPerformanceCounter(&startQpc);
    bool qpcExpired = false;
    const auto remainingQpcTicks = [&]() noexcept -> LONGLONG {
        if (qpcExpired) {
            return 0LL;
        }
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        const LONGLONG elapsed = nowQpc.QuadPart - startQpc.QuadPart;
        if (elapsed >= bakeQpcBudgetTicks) {
            qpcExpired = true;
            return 0LL;
        }
        return bakeQpcBudgetTicks - elapsed;
    };

    UINT totalSynced = 0u;
    UINT totalCreated = 0u;
    UINT workCount = 0u;
    BridgeSharedLockGuard lock(*this);
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    for (Heap* heap : viewHeaps) {
        if (totalCreated >= createBudget || qpcExpired) {
            break;
        }
        if (!heap || !heap->visible_ || heap->DirectVisibleCount() == 0u) {
            continue;
        }
        if (visibleHeap != nullptr && heap->visible_.Get() != visibleHeap) {
            continue;
        }
        const UINT directSlots = heap->DirectVisibleCount();
        // Step 1: Decode dirty pending-raw slots WITHOUT bypassing the bake filter
        // (buffers and already-cached textures bind immediately; uncached deferred textures
        // enqueue cleanly into deferredTexPendingBits_ for tiered bake draining below).
        if (heap->directVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull &&
            heap->pendingRawDirtyBits_ != nullptr) {
            const UINT lastWord = (directSlots - 1u) >> 6u;
            const auto drainPendingWord = [&](UINT w) noexcept {
                const UINT wordBase = w << 6u;
                uint64_t dirty = heap->pendingRawDirtyBits_[w].load(std::memory_order_acquire);
                while (dirty != 0ull && !qpcExpired) {
                    const UINT bitIdx = static_cast<UINT>(std::countr_zero(dirty));
                    dirty &= dirty - 1ull;
                    const UINT slot = wordBase + bitIdx;
                    if (slot >= directSlots) {
                        break;
                    }
                    if (MaterializePendingRawSlotLocked(
                            *heap, slot, /*commitNativeSlot=*/true, nullptr, nullptr,
                            /*allowDeferredTexCreate=*/false, nullptr)) {
                        ++totalSynced;
                    }
                    if ((++workCount & 15u) == 0u && remainingQpcTicks() <= 0LL) {
                        break;
                    }
                }
            };
            if (heap->pendingRawDirtyL0Bits_ != nullptr && heap->pendingRawDirtyL0WordCount_ > 0u) {
                const UINT lastL0 = (std::min)(lastWord >> 6u, heap->pendingRawDirtyL0WordCount_ - 1u);
                for (UINT l0 = 0u; l0 <= lastL0 && !qpcExpired; ++l0) {
                    uint64_t l0Bits = heap->pendingRawDirtyL0Bits_[l0].load(std::memory_order_acquire);
                    while (l0Bits != 0ull && !qpcExpired) {
                        const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                        l0Bits &= l0Bits - 1ull;
                        if (w <= lastWord) {
                            drainPendingWord(w);
                        }
                    }
                }
            } else {
                for (UINT w = 0u; w <= lastWord && !qpcExpired; ++w) {
                    drainPendingWord(w);
                }
            }
        }
        // Step 2: Promote newly-readable ERROR_NOACCESS deferred texture slots (bounded).
        if (totalCreated < createBudget && !qpcExpired &&
            heap->deferredTexNoAccessCount_.load(std::memory_order_acquire) != 0ull) {
            const LONGLONG remTicks = remainingQpcTicks();
            if (remTicks > 0LL) {
                const UINT maxPromotes = (std::min)(createBudget - totalCreated, 1024u);
                (void)PromoteReadableNoAccessDeferredTexLocked(
                    *heap, maxPromotes, (std::max)(remTicks / 4LL, LONGLONG{1LL}));
            }
        }
        // Step 3 (Tier 1): Drain ALL 2D ped/eye/face/decal textures <= 2 MiB first.
        if (totalCreated < createBudget && !qpcExpired &&
            heap->deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) {
            const LONGLONG remTicks = remainingQpcTicks();
            if (remTicks > 0LL) {
                UINT tier1Synced = 0u;
                (void)DrainDeferredTexPendingLocked(
                    *heap, createBudget - totalCreated, remTicks, &tier1Synced,
                    kBakeTier1MaxBytes);
                totalSynced += tier1Synced;
                totalCreated = (tier1Synced > createBudget - totalCreated)
                    ? createBudget
                    : (totalCreated + tier1Synced);
            }
        }
        // Step 4 (Tier 2): Drain 2D 2..6 MiB ped/jumpsuit/hoodie textures (EnforceHardSrvTextureCeiling evicts cold prior-scene textures).
        if (totalCreated < createBudget && !qpcExpired &&
            heap->deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) {
            const LONGLONG remTicks = remainingQpcTicks();
            if (remTicks > 0LL) {
                UINT tier2Synced = 0u;
                (void)DrainDeferredTexPendingLocked(
                    *heap, createBudget - totalCreated, remTicks, &tier2Synced,
                    kBakeTier2MaxBytes);
                totalSynced += tier2Synced;
                totalCreated = (tier2Synced > createBudget - totalCreated)
                    ? createBudget
                    : (totalCreated + tier2Synced);
            }
        }
    }
    return totalSynced;
}
catch (...) {
    return 0u;
}

UINT ScarlettDescriptorBridge::FlushDeferredTextureRangeForBake(
    UINT64 gpuHandle, UINT count) const noexcept
try
{
    if (!device_ || gpuHandle == 0ull || count == 0u) {
        return 0u;
    }
    constexpr UINT kMaxBakeRangeSlots = 64u;
    constexpr UINT kMaxBakeRangeCreates = 16u;
    static const LONGLONG kBakeRangeQpcBudgetTicks = []() noexcept {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        // 2.0 ms hard wall-clock ceiling per targeted range bake flush.
        return (freq.QuadPart > 0) ? ((freq.QuadPart * 20LL) / 10000LL) : 20000LL;
    }();
    LARGE_INTEGER startQpc{};
    QueryPerformanceCounter(&startQpc);
    bool qpcExpired = false;
    const auto checkQpcExpired = [&]() noexcept -> bool {
        if (qpcExpired) {
            return true;
        }
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        if (nowQpc.QuadPart - startQpc.QuadPart >= kBakeRangeQpcBudgetTicks) {
            qpcExpired = true;
            return true;
        }
        return false;
    };

    BridgeSharedLockGuard lock(*this);
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    Heap* targetHeap = nullptr;
    UINT startIndex = 0u;
    for (Heap* heap : viewHeaps) {
        if (!heap || !heap->visible_) {
            continue;
        }
        for (const Range& range : heap->gpuRanges_) {
            UINT idx = 0u;
            if (range.Index(gpuHandle, 1u, idx)) {
                targetHeap = heap;
                startIndex = idx;
                break;
            }
        }
        if (targetHeap) {
            break;
        }
    }
    if (!targetHeap || startIndex >= targetHeap->LogicalCount()) {
        return 0u;
    }
    const UINT clampedCount = (std::min)(
        (std::min)(count, kMaxBakeRangeSlots),
        targetHeap->LogicalCount() - startIndex);
    const UINT directSlots = targetHeap->DirectVisibleCount();
    const UINT endSlot = startIndex + clampedCount;
    UINT synced = 0u;
    UINT created = 0u;
    UINT workCount = 0u;

    auto* const sigs = targetHeap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
    const UINT sigCount = sigs ? targetHeap->lastSyncedTokenSigCount_ : 0u;

    for (UINT slot = startIndex; slot < endSlot; ++slot) {
        if (created >= kMaxBakeRangeCreates || qpcExpired) {
            break;
        }
        if (targetHeap->IsPendingRawDirty(slot)) {
            bool attemptedCreate = false;
            if (MaterializePendingRawSlotLocked(
                    *targetHeap, slot, /*commitNativeSlot=*/true, nullptr, nullptr,
                    /*allowDeferredTexCreate=*/true, &attemptedCreate)) {
                ++synced;
            }
            ++workCount;
            if (attemptedCreate) {
                ++created;
            }
            if (attemptedCreate || (workCount & 7u) == 0u) {
                (void)checkQpcExpired();
            }
            continue;
        }
        if (slot < directSlots && targetHeap->deferredTexPendingBits_ != nullptr) {
            const UINT w = slot >> 6u;
            const uint64_t bit = uint64_t{1} << (slot & 63u);
            if ((targetHeap->deferredTexPendingBits_[w].load(std::memory_order_acquire) & bit) != 0ull &&
                targetHeap->ClaimDeferredTexPendingWord(w, bit) != 0ull) {
                Heap::PendingRawSlot* entry = targetHeap->GetPendingRawSlot(slot);
                if (entry) {
                    CpuMirrorToken cachedTok{};
                    uint64_t snapSeq = 0ull;
                    PendingRawEpochStamp slotStamp{};
                    bool staleTopology = false;
                    {
                        std::shared_lock stripeLock(targetHeap->PendingRawStripe(slot).lock);
                        if (entry->state == Heap::kPendingStateMaterializedOk &&
                            entry->cachedMirrorToken.magic == kCpuMirrorTokenMagic &&
                            UnpackKind(entry->cachedMirrorToken.kindAndGen) == kCpuMirrorKindDeferredUmaTex) {
                            cachedTok = entry->cachedMirrorToken;
                            snapSeq = entry->seq;
                            slotStamp = entry->MakeEpochStamp();
                            staleTopology = !IsPendingRawSlotEpochCurrent(*entry);
                        }
                    }
                    if (snapSeq != 0ull) {
                        if (staleTopology) {
                            targetHeap->SetPendingRawDirty(slot);
                            bool attemptedCreate = false;
                            if (MaterializePendingRawSlotLocked(
                                    *targetHeap, slot, /*commitNativeSlot=*/true, nullptr, nullptr,
                                    /*allowDeferredTexCreate=*/true, &attemptedCreate, snapSeq)) {
                                ++synced;
                            }
                            ++workCount;
                            if (attemptedCreate) {
                                ++created;
                            }
                            if (attemptedCreate || (workCount & 7u) == 0u) {
                                (void)checkQpcExpired();
                            }
                            continue;
                        }
                        ComPtr<ID3D12Resource> matRes;
                        D3D12_SHADER_RESOURCE_VIEW_DESC matSrv{};
                        UINT64 deferredTitleAddr = 0ull;
                        UINT64 deferredBackingBytes = 0ull;
                        uint64_t deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
                        bool matOk = PreMaterializeDeferredUmaTexToken(
                            cachedTok, matRes, matSrv, &deferredTitleAddr, /*allowCreate=*/false, nullptr, &deferredBackingBytes);
                        bool attemptedCreate = false;
                        if (!matOk) {
                            if (created >= kMaxBakeRangeCreates || checkQpcExpired()) {
                                targetHeap->SetDeferredTexPending(slot);
                                break;
                            }
                            matOk = PreMaterializeDeferredUmaTexToken(
                                cachedTok, matRes, matSrv, &deferredTitleAddr, /*allowCreate=*/true, nullptr, &deferredBackingBytes);
                            attemptedCreate = true;
                            ++created;
                        }
                        if (matOk &&
                            deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch) {
                            deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
                            matOk = PreMaterializeDeferredUmaTexToken(
                                cachedTok, matRes, matSrv, &deferredTitleAddr, /*allowCreate=*/false, nullptr, &deferredBackingBytes);
                        }
                        if (deferredTitleAddr != 0ull) {
                            TrackDeferredVaSlot(deferredTitleAddr, targetHeap->heapId_, slot, snapSeq);
                        }
                        DeferredUmaTexMirrorDesc failedNeutralMeta{};
                        bool hasFailedNeutralMeta = false;
                        if (!matOk || !matRes) {
                            if (const CpuMirrorRecordStore* store =
                                    cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
                                if (const auto rec = store->Lookup(
                                        cachedTok.view.recordId, UnpackGen(cachedTok.kindAndGen));
                                    rec && rec->kind == kCpuMirrorKindDeferredUmaTex && rec->deferredUmaTex) {
                                    failedNeutralMeta = *rec->deferredUmaTex;
                                    hasFailedNeutralMeta = true;
                                }
                            }
                        }
                        std::shared_ptr<const NativeView> displaced;
                        {
                            std::lock_guard viewLock(targetHeap->ViewStripe(slot).mutex);
                            if (std::atomic_ref<uint64_t>(entry->seq).load(std::memory_order_acquire) == snapSeq) {
                                if (!IsPendingRawGuardCurrent(slotStamp.guardShard, slotStamp.epoch) ||
                                    (matOk && deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch)) {
                                    targetHeap->SetDeferredTexPending(slot);
                                } else {
                                    uint64_t tokSig = 0ull;
                                    if (ReadPendingRawSlotSignature(*targetHeap, slot, snapSeq, tokSig)) {
                                        if (matOk && matRes) {
                                            WriteDeferredSrvToSlotLocked(*targetHeap, slot, matRes.Get(), matSrv);
                                            displaced = InstallResolvedSlotViewLocked(
                                                *targetHeap, slot, matRes.Get(), nullptr, false, &matSrv,
                                                nullptr, {}, 0ull, 0u, 0ull, nullptr, {}, UmaBackingSpan::FromBytes(deferredTitleAddr, deferredBackingBytes));
                                            targetHeap->SetEncodedStride(slot, 0u);
                                            targetHeap->initialized_[slot].store(
                                                Heap::kSlotStateNative, std::memory_order_release);
                                            PublishPendingMirrorSigLocked(*targetHeap, slot, tokSig, true);
                                            ++synced;
                                        } else if (tokSig != 0ull) {
                                            if (hasFailedNeutralMeta &&
                                                targetHeap->initialized_[slot].load(std::memory_order_acquire) !=
                                                    Heap::kSlotStateDeferredPlaceholder) {
                                                const D3D12_SHADER_RESOURCE_VIEW_DESC neutralSrv =
                                                    MakeNullDeferredTexSrvDesc(failedNeutralMeta);
                                                ID3D12Resource* const neutralRes =
                                                    ResolveNeutralDeferredTexResource(
                                                        neutralSrv.ViewDimension, neutralSrv.Format);
                                                WriteDeferredSrvToSlotLocked(
                                                    *targetHeap, slot, neutralRes, neutralSrv);
                                                UpdateSlotShadowLocked(*targetHeap, slot, {});
                                                displaced = ResetNativeViewLocked(*targetHeap, slot);
                                                targetHeap->SetEncodedStride(slot, 0u);
                                                targetHeap->initialized_[slot].store(
                                                    Heap::kSlotStateDeferredPlaceholder,
                                                    std::memory_order_release);
                                            }
                                            (void)targetHeap->EnsureLastSyncedTokenSigs();
                                            targetHeap->StoreLastSyncedTokenSig(
                                                slot, ComputeFailedTokenSig(tokSig));
                                        }
                                    }
                                }
                            }
                        }
                        displaced.reset();
                        ++workCount;
                        if (attemptedCreate || (workCount & 7u) == 0u) {
                            (void)checkQpcExpired();
                        }
                        continue;
                    }
                }
            }
        }
        if (slot < directSlots && targetHeap->mirrorXboxCpu_ &&
            !targetHeap->cpuRanges_.empty() &&
            targetHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
            const uint64_t prevSig = (sigs && slot < sigCount)
                ? sigs[slot].load(std::memory_order_acquire)
                : 0ull;
            const bool uninit = targetHeap->initialized_[slot].load(std::memory_order_acquire) !=
                                Heap::kSlotStateNative;
            CpuMirrorToken tok{};
            if (ReadCpuMirrorSlotToken(*targetHeap, slot, tok) &&
                tok.magic == kCpuMirrorTokenMagic) {
                const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
                if (!IsTokenSigMatched(tok, sig, prevSig)) {
                    if (sig != 0ull && prevSig == ComputeFailedTokenSig(sig)) {
                        continue;
                    }
                    const bool wasEvicted = (prevSig == ComputeEvictedTokenSig(sig));
                    const bool isDeferredOrPending =
                        IsPendingRawToken(tok) ||
                        (UnpackKind(tok.kindAndGen) == kCpuMirrorKindDeferredUmaTex);
                    if (wasEvicted || uninit || isDeferredOrPending) {
                        if (created >= kMaxBakeRangeCreates || checkQpcExpired()) {
                            break;
                        }
                        CpuMirrorToken effTok = tok;
                        PendingRawEpochStamp resolvedStamp{};
                        const uint64_t pendingSeq = IsPendingRawToken(tok) ? tok.view.reserved : 0ull;
                        if (pendingSeq != 0ull) {
                            CpuMirrorToken resolved{};
                            if (ResolvePendingRawToken(
                                    tok, /*allowDecode=*/true, resolved, nullptr, nullptr, &resolvedStamp)) {
                                effTok = resolved;
                            } else {
                                ++workCount;
                                if ((workCount & 7u) == 0u) {
                                    (void)checkQpcExpired();
                                }
                                continue;
                            }
                        }
                        const bool mayCreateTex =
                            wasEvicted ||
                            (effTok.magic == kCpuMirrorTokenMagic &&
                             UnpackKind(effTok.kindAndGen) == kCpuMirrorKindDeferredUmaTex);
                        if (SyncDirectMirroredSlot(
                                *targetHeap, slot, effTok, sig,
                                pendingSeq, /*rematerializeIfUninit=*/true,
                                /*allowDeferredTexCreate=*/true,
                                resolvedStamp.epoch, resolvedStamp.guardShard)) {
                            ++synced;
                        }
                        ++workCount;
                        if (mayCreateTex) {
                            ++created;
                        }
                        if (mayCreateTex || (workCount & 7u) == 0u) {
                            (void)checkQpcExpired();
                        }
                    }
                }
            }
        }
    }
    return synced;
}
catch (...) {
    return 0u;
}

} // namespace pc_compat
