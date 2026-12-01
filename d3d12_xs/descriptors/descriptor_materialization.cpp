#include "../scarlett_descriptor_bridge.h"
#include "../core/uma/uma_budget_trim.h"
#include "../view_reconcile/packed_hdr_backing.h"

namespace pc_compat {

bool ScarlettDescriptorBridge::ReadCpuMirrorSlotToken(
    const Heap& heap, UINT slot, CpuMirrorToken& token) noexcept
{
    const auto& alias = heap.cpuRanges_[0];
    if (!heap.mirrorXboxCpu_ || alias.base == 0ull ||
        alias.increment < sizeof(token) || slot >= alias.count) {
        return false;
    }
    const auto address = static_cast<SIZE_T>(alias.At(slot));
    const auto* source = reinterpret_cast<const void*>(address);
    if (heap.mirrorRangeValidated_ && (address & 4095u) + sizeof(token) <= 4096u) {
        std::memcpy(&token, source, sizeof(token));
        return true;
    }
    return descriptor_bridge_detail::SehCopyMemory(&token, source, sizeof(token));
}

bool ScarlettDescriptorBridge::ReadCpuMirrorTokenRange(
    const Heap& heap, UINT first, UINT count, CpuMirrorToken* tokens) noexcept
{
    const auto& alias = heap.cpuRanges_[0];
    if (!tokens || !heap.mirrorXboxCpu_ || !alias.Valid() ||
        alias.increment < sizeof(CpuMirrorToken) || first >= alias.count ||
        count == 0u || count > alias.count - first) {
        return false;
    }
    if (alias.increment == sizeof(CpuMirrorToken)) {
        const auto* source = reinterpret_cast<const void*>(static_cast<SIZE_T>(alias.At(first)));
        const SIZE_T bytes = SIZE_T{count} * sizeof(CpuMirrorToken);
        if (heap.mirrorRangeValidated_) {
            std::memcpy(tokens, source, bytes);
            return true;
        }
        return descriptor_bridge_detail::SehCopyMemory(tokens, source, bytes);
    }
    for (UINT i = 0u; i < count; ++i) {
        if (!ReadCpuMirrorSlotToken(heap, first + i, tokens[i])) {
            return false;
        }
    }
    return true;
}

bool ScarlettDescriptorBridge::ReadPendingRawSlotSignature(
    const Heap& heap, UINT slot, uint64_t expectedSeq, uint64_t& signature) noexcept
{
    signature = 0ull;
    if (!heap.mirrorXboxCpu_ || heap.cpuRanges_[0].increment < sizeof(CpuMirrorToken)) {
        return true;
    }
    CpuMirrorToken token{};
    // A title CPU copy can replace the destination token without changing its
    // pending-write record. Only publish a descriptor for the write we decoded.
    if (!ReadCpuMirrorSlotToken(heap, slot, token) || !IsPendingRawToken(token) ||
        token.view.reserved != expectedSeq ||
        token.view.recordId != (kPendingRawRecordFlag | slot) ||
        token.view.encodedStride != static_cast<uint32_t>(heap.heapId_)) {
        return false;
    }
    signature = ComputeCpuMirrorTokenSig(token);
    return true;
}

HRESULT ScarlettDescriptorBridge::StagePendingRawWrite(SIZE_T destination,
    bool isUav,
    const void* resBytes,
    uint8_t resLen,
    const void* viewBytes,
    uint8_t viewLen,
    uint64_t* outSeq,
    bool* outDeduplicated) noexcept
{
    if (outSeq) {
        *outSeq = 0ull;
    }
    if (outDeduplicated) {
        *outDeduplicated = false;
    }
    if (!destination || !resBytes || !viewBytes || resLen == 0u || resLen > 56u ||
        viewLen == 0u || viewLen > 64u) {
        return E_INVALIDARG;
    }
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1u);
    if (!span.heap) {
        return E_INVALIDARG;
    }
    Heap& heap = *span.heap;
    if (!heap.pendingRawPages_ || !heap.pendingRawDirtyBits_ || !heap.pendingRawStripes_) {
        return E_NOTIMPL;
    }
    const bool mirrorToken =
        heap.mirrorXboxCpu_ &&
        heap.cpuRanges_[0].increment >= sizeof(CpuMirrorToken);
    if (!mirrorToken && !CanMirror(span)) {
        return E_ACCESSDENIED;
    }
    if (Heap::PendingRawSlot* existing = heap.GetPendingRawSlot(span.index)) {
        const uint32_t curTopoEpochLow =
            static_cast<uint32_t>(vaTopologyEpoch_.load(std::memory_order_acquire) & 0xFFFFFFFFull);
        std::shared_lock stripeLock(heap.PendingRawStripe(span.index).lock);
        const uint8_t uavFlag = isUav ? 1u : 0u;
        if (existing->state != Heap::kPendingStateEmpty &&
            existing->isUav == uavFlag &&
            existing->resLen == resLen &&
            existing->viewLen == viewLen &&
            std::memcmp(existing->resBytes, resBytes, resLen) == 0 &&
            std::memcmp(existing->viewBytes, viewBytes, viewLen) == 0) {
            bool stateReusable = false;
            if (existing->state == Heap::kPendingStatePending) {
                stateReusable = heap.IsPendingRawDirty(span.index);
            } else if (existing->state == Heap::kPendingStateMaterializedOk) {
                const bool slotStillNative =
                    heap.initialized_[span.index].load(std::memory_order_acquire) == Heap::kSlotStateNative;
                stateReusable = slotStillNative &&
                                (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire) ||
                                 IsCpuMirrorTokenLive(existing->cachedMirrorToken));
            } else if (existing->state == Heap::kPendingStateMaterializedNull) {
                stateReusable = (existing->reserved == curTopoEpochLow);
            }
            if (stateReusable && mirrorToken) {
                uint64_t mirrorSig = 0ull;
                stateReusable = ReadPendingRawSlotSignature(heap, span.index, existing->seq, mirrorSig);
            }
            if (!isUav) {
                descriptor_bridge_detail::CountRawDescriptorWork(stateReusable
                    ? descriptor_bridge_detail::RawDescriptorWork::SrvStageDedup
                    : descriptor_bridge_detail::RawDescriptorWork::SrvSameBytesMiss);
            }
            if (stateReusable) {
                const uint64_t existingSeq = existing->seq;
                stripeLock.unlock();
                if (outSeq) {
                    *outSeq = existingSeq;
                }
                if (outDeduplicated) {
                    *outDeduplicated = true;
                }
                return S_OK;
            }
        }
    }
    Heap::PendingRawSlot* slot = heap.EnsurePendingRawSlot(span.index);
    if (!slot) {
        return E_OUTOFMEMORY;
    }
    const uint32_t localSeq = AllocatePendingRawLocalSeq();
    const uint64_t contentHash = mirrorToken
        ? HashPendingRawBytes(isUav, resBytes, resLen, viewBytes, viewLen)
        : 0ull;
    const uint32_t contentId = mirrorToken
        ? pendingRawHistory_.InternContent(isUav, resBytes, resLen, viewBytes, viewLen, contentHash)
        : 0u;
    // A mirrored token must remain resolvable even after its source slot is overwritten.
    if (mirrorToken && contentId == 0u) {
        return E_OUTOFMEMORY;
    }
    const uint64_t seq = (uint64_t{contentId} << 32u) | uint64_t{localSeq};
    CpuMirrorToken pendingTok{};
    if (mirrorToken) {
        pendingTok = BuildPendingRawMirrorToken(
            heap.heapId_, span.index, seq, isUav, contentHash);
    }
    {
        // Prevent an old lazy upgrade or native commit from racing the replacement.
        std::lock_guard viewLock(heap.ViewStripe(span.index).mutex);
        std::unique_lock stripeLock(heap.PendingRawStripe(span.index).lock);
        std::memcpy(slot->resBytes, resBytes, resLen);
        if (resLen < sizeof(slot->resBytes)) {
            std::memset(slot->resBytes + resLen, 0, sizeof(slot->resBytes) - resLen);
        }
        std::memcpy(slot->viewBytes, viewBytes, viewLen);
        if (viewLen < sizeof(slot->viewBytes)) {
            std::memset(slot->viewBytes + viewLen, 0, sizeof(slot->viewBytes) - viewLen);
        }
        slot->resLen = resLen;
        slot->viewLen = viewLen;
        slot->isUav = isUav ? 1u : 0u;
        slot->state = Heap::kPendingStatePending;
        slot->reserved = 0u;
        std::atomic_ref<uint64_t>(slot->seq).store(seq, std::memory_order_release);
        slot->cachedMirrorToken = CpuMirrorToken{};
        if (mirrorToken) {
            const auto& alias = heap.cpuRanges_[0];
            void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(span.index)));
            bool writeOk = false;
            if (heap.mirrorRangeValidated_ &&
                ((static_cast<UINT64>(reinterpret_cast<uintptr_t>(aliasDst)) & 4095ull) +
                 alias.increment <= 4096ull)) {
                std::memcpy(aliasDst, &pendingTok, sizeof(CpuMirrorToken));
                if (alias.increment > sizeof(CpuMirrorToken)) {
                    std::memset(static_cast<uint8_t*>(aliasDst) + sizeof(CpuMirrorToken), 0,
                                alias.increment - sizeof(CpuMirrorToken));
                }
                writeOk = true;
            } else {
                writeOk = descriptor_bridge_detail::SehCopyMemory(
                    aliasDst, &pendingTok, sizeof(CpuMirrorToken));
                if (writeOk && alias.increment > sizeof(CpuMirrorToken)) {
                    writeOk = descriptor_bridge_detail::SehZeroMemory(
                        static_cast<uint8_t*>(aliasDst) + sizeof(CpuMirrorToken),
                        alias.increment - sizeof(CpuMirrorToken));
                }
            }
            if (!writeOk) {
                slot->state = Heap::kPendingStateEmpty;
                std::atomic_ref<uint64_t>(slot->seq).store(0ull, std::memory_order_release);
                return E_ACCESSDENIED;
            }
        }
        heap.SetPendingRawDirty(span.index);
        heap.ClearDeferredTexPending(span.index);
        heap.initialized_[span.index].store(Heap::kSlotStatePendingRaw, std::memory_order_release);
        heap.slotQuickKeys_[span.index].store(0ull, std::memory_order_release);
        heap.InvalidateWriteMemo(span.index);
        stripeLock.unlock();
        heap.ClearSlotViewMetadata(span.index);
    }
    if (!isUav) {
        descriptor_bridge_detail::CountRawDescriptorWork(
            descriptor_bridge_detail::RawDescriptorWork::SrvStaged);
    }
    if (outSeq) {
        *outSeq = seq;
    }
    return S_OK;
}

bool ScarlettDescriptorBridge::MaterializePendingRawSlotLocked(Heap& heap, UINT slotIndex, bool commitNativeSlot,
    CpuMirrorToken* outRealToken,
    PendingRawMaterializeResult* outResult,
    bool allowDeferredTexCreate,
    bool* outAttemptedDeferredCreate,
    uint64_t expectedSourceSeq) const noexcept
{
    if (outAttemptedDeferredCreate) {
        *outAttemptedDeferredCreate = false;
    }
    if (outRealToken) {
        *outRealToken = {};
    }
    if (slotIndex >= heap.LogicalCount()) {
        return false;
    }
    Heap::PendingRawSlot* entry = heap.GetPendingRawSlot(slotIndex);
    if (!entry) {
        // No slot was published at the time of this lookup. Do not retire
        // a dirty bit that a concurrent first writer could just have set.
        return false;
    }
    PendingRawWriteRequest req{};
    uint64_t snapSeq = 0ull;
    bool needDecode = false;
    bool hasCachedReadyTok = false;
    CpuMirrorToken cachedReadyTok{};
    const uint64_t topologyEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
    const uint32_t curTopoEpochLow = static_cast<uint32_t>(topologyEpoch);
    {
        std::shared_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
        // A copied title token identifies a write, not the current contents of its source slot.
        if (expectedSourceSeq != 0ull && entry->seq != expectedSourceSeq) {
            return false;
        }
        if (vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
            if (commitNativeSlot && entry->state != Heap::kPendingStateEmpty) {
                heap.SetPendingRawDirty(slotIndex);
            }
            return false;
        }
        if (entry->state == Heap::kPendingStateEmpty) {
            heap.ClearPendingRawDirty(slotIndex);
            return false;
        }
        if (entry->state == Heap::kPendingStateMaterializedOk && !outResult &&
            (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire) ||
             IsCpuMirrorTokenLive(entry->cachedMirrorToken))) {
            if (outRealToken) {
                *outRealToken = entry->cachedMirrorToken;
            }
            if (!commitNativeSlot ||
                (!heap.IsPendingRawDirty(slotIndex) &&
                 heap.initialized_[slotIndex].load(std::memory_order_acquire) == Heap::kSlotStateNative)) {
                return true;
            }
            if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                entry->cachedMirrorToken.magic == kCpuMirrorTokenMagic) {
                hasCachedReadyTok = true;
                cachedReadyTok = entry->cachedMirrorToken;
            }
        } else if (entry->state == Heap::kPendingStateMaterializedNull &&
                   entry->reserved == curTopoEpochLow) {
            if (commitNativeSlot && heap.IsPendingRawDirty(slotIndex)) {
                snapSeq = entry->seq;
            } else {
                return false;
            }
        } else {
            needDecode = true;
        }
        if (needDecode || (entry->state == Heap::kPendingStateMaterializedOk &&
                           (outResult != nullptr ||
                            (commitNativeSlot &&
                             (heap.IsPendingRawDirty(slotIndex) ||
                              heap.initialized_[slotIndex].load(std::memory_order_acquire) != Heap::kSlotStateNative))))) {
            needDecode = true;
            std::memcpy(req.resBytes, entry->resBytes, entry->resLen);
            std::memcpy(req.viewBytes, entry->viewBytes, entry->viewLen);
            req.resLen = entry->resLen;
            req.viewLen = entry->viewLen;
            req.isUav = (entry->isUav != 0u);
            req.destination = static_cast<SIZE_T>(
                heap.mirrorXboxCpu_ ? heap.cpuRanges_[0].At(slotIndex) : heap.cpuRanges_[1].At(slotIndex));
            snapSeq = entry->seq;
        }
    }
    if (!needDecode) {
        PendingRawMaterializeResult nullRes{};
        CommitPendingResultToNativeSlot(heap, slotIndex, snapSeq, nullRes, CpuMirrorToken{}, topologyEpoch);
        return false;
    }
    if (hasCachedReadyTok &&
        CommitCachedMirrorTokenToNativeSlot(
            heap, slotIndex, snapSeq, cachedReadyTok, topologyEpoch,
            allowDeferredTexCreate, outAttemptedDeferredCreate)) {
        return true;
    }
    if (!outResult && cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
        uint8_t histState = Heap::kPendingStatePending;
        CpuMirrorToken histTok{};
        if (pendingRawHistory_.TryLookupMaterializedState(snapSeq, curTopoEpochLow, histState, histTok)) {
            if (histState == Heap::kPendingStateMaterializedOk && IsCpuMirrorTokenLive(histTok)) {
                bool seqMatched = false;
                {
                    std::unique_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
                    if (vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
                        if (entry->seq == snapSeq) {
                            heap.SetPendingRawDirty(slotIndex);
                        }
                        return false;
                    }
                    if (entry->seq == snapSeq) {
                        seqMatched = true;
                        entry->cachedMirrorToken = histTok;
                        entry->reserved = 0u;
                        entry->state = Heap::kPendingStateMaterializedOk;
                    }
                }
                if (!commitNativeSlot ||
                    !seqMatched ||
                    CommitCachedMirrorTokenToNativeSlot(
                        heap, slotIndex, snapSeq, histTok, topologyEpoch,
                        allowDeferredTexCreate, outAttemptedDeferredCreate)) {
                    descriptor_bridge_detail::CountRawDescriptorWork(
                        descriptor_bridge_detail::RawDescriptorWork::MatHistoryHit);
                    if (outRealToken) {
                        *outRealToken = histTok;
                    }
                    return true;
                }
            } else if (histState == Heap::kPendingStateMaterializedNull) {
                bool seqMatched = false;
                {
                    std::unique_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
                    if (vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
                        if (entry->seq == snapSeq) {
                            heap.SetPendingRawDirty(slotIndex);
                        }
                        return false;
                    }
                    if (entry->seq == snapSeq) {
                        seqMatched = true;
                        entry->cachedMirrorToken = CpuMirrorToken{};
                        entry->reserved = curTopoEpochLow;
                        entry->state = Heap::kPendingStateMaterializedNull;
                    }
                }
                if (commitNativeSlot && seqMatched) {
                    PendingRawMaterializeResult nullRes{};
                    CommitPendingResultToNativeSlot(heap, slotIndex, snapSeq, nullRes, CpuMirrorToken{}, topologyEpoch);
                }
                return false;
            }
        }
    }
    PendingRawMaterializeFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::shared_lock cbLock(pendingRawMatLock_);
        fn = pendingRawMatFn_.load(std::memory_order_relaxed);
        ctx = pendingRawMatCtx_;
    }
    if (!fn) {
        // The dirty bit is retained until native publication; no requeue needed.
        return false;
    }
    PendingRawMaterializeResult matRes{};
    const bool allowDirectCommit = commitNativeSlot && !cpuCopyMirrorEnabled_.load(std::memory_order_acquire);
    descriptor_bridge_detail::CountRawDescriptorWork(
        descriptor_bridge_detail::RawDescriptorWork::MatDecode);
    (void)fn(ctx, req, allowDirectCommit, matRes);
    CpuMirrorToken realTok{};
    if (matRes.ok && !matRes.wroteDirect && cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
        (void)InternTokenFromPendingResult(matRes, realTok);
    }
    // Register before publishing so a subsequent VA notification can find both
    // the local slot and its history, even if the slot has been overwritten.
    if (matRes.ok && matRes.isDeferredUmaTex && matRes.deferredUmaTex.titleAddr != 0ull) {
        TrackDeferredVaSlot(matRes.deferredUmaTex.titleAddr, heap.heapId_, slotIndex, snapSeq);
    }
    const bool historyPublished = pendingRawHistory_.UpdateMaterialized(
        snapSeq, matRes.ok, realTok, vaTopologyEpoch_, topologyEpoch);
    bool seqMatched = false;
    {
        std::unique_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
        if (!historyPublished || vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
            if (entry->seq == snapSeq) {
                heap.SetPendingRawDirty(slotIndex);
            }
            return false;
        }
        if (entry->seq == snapSeq) {
            seqMatched = true;
            entry->cachedMirrorToken = realTok;
            entry->reserved = matRes.ok ? 0u : curTopoEpochLow;
            entry->state = matRes.ok ? Heap::kPendingStateMaterializedOk
                                     : Heap::kPendingStateMaterializedNull;
            // Decoded history is not native publication. The commit path retires
            // dirty only after native bytes and metadata are both installed.
        }
    }
    if (seqMatched && commitNativeSlot && !matRes.wroteDirect) {
        CommitPendingResultToNativeSlot(
            heap, slotIndex, snapSeq, matRes, realTok, topologyEpoch,
            allowDeferredTexCreate, outAttemptedDeferredCreate);
    }
    if (vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
        return false;
    }
    if (outRealToken) {
        *outRealToken = realTok;
    }
    if (outResult) {
        *outResult = std::move(matRes);
        return outResult->ok;
    }
    return matRes.ok;
}

void ScarlettDescriptorBridge::CommitPendingResultToNativeSlot(Heap& heap, UINT slot, uint64_t expectedSeq,
    const PendingRawMaterializeResult& res,
    const CpuMirrorToken& realTok,
    uint64_t expectedTopologyEpoch,
    bool allowDeferredTexCreate,
    bool* outAttemptedDeferredCreate) const noexcept
{
    if (outAttemptedDeferredCreate) {
        *outAttemptedDeferredCreate = false;
    }
    if (res.wroteDirect || !device_ || slot >= heap.LogicalCount()) {
        return;
    }
    ComPtr<ID3D12Resource> deferredMatRes;
    D3D12_SHADER_RESOURCE_VIEW_DESC deferredMatSrv{};
    bool hasDeferredMat = false;
    if (res.ok && res.isDeferredUmaTex &&
        realTok.magic == kCpuMirrorTokenMagic) {
        hasDeferredMat = PreMaterializeDeferredUmaTexToken(
            realTok, deferredMatRes, deferredMatSrv, nullptr, /*allowCreate=*/false);
        if (!hasDeferredMat && allowDeferredTexCreate) {
            if (outAttemptedDeferredCreate) {
                *outAttemptedDeferredCreate = true;
            }
            hasDeferredMat = PreMaterializeDeferredUmaTexToken(
                realTok, deferredMatRes, deferredMatSrv, nullptr, /*allowCreate=*/true);
        }
    }
    std::shared_ptr<const NativeView> displacedView;
    {
        std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
        if (Heap::PendingRawSlot* cur = heap.GetPendingRawSlot(slot)) {
            if (std::atomic_ref<uint64_t>(cur->seq).load(std::memory_order_acquire) != expectedSeq) {
                return;
            }
        }
        if (vaTopologyEpoch_.load(std::memory_order_acquire) != expectedTopologyEpoch) {
            heap.SetPendingRawDirty(slot);
            return;
        }
        uint64_t mirrorSig = 0ull;
        if (!heap.IsPendingRawDirty(slot)) {
            return; // A competing materializer already completed this sequence.
        }
        if (!ReadPendingRawSlotSignature(heap, slot, expectedSeq, mirrorSig)) {
            CpuMirrorToken current{};
            if (ReadCpuMirrorSlotToken(heap, slot, current) &&
                (!IsPendingRawToken(current) || current.view.reserved != expectedSeq ||
                 current.view.recordId != (kPendingRawRecordFlag | slot) ||
                 current.view.encodedStride != static_cast<uint32_t>(heap.heapId_))) {
                // The title replaced this token; mirror sync owns the new contents.
                FinishPendingRawNativeSlotLocked(heap, slot, expectedSeq, expectedTopologyEpoch);
            }
            return;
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
        if (!res.ok) {
            if (heap.nullDescriptor_.ptr != 0u) {
                device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                if (copyVisible) {
                    device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                }
            }
            if (heap.HasRawTwinStaging()) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
            }
            if (copyVisible && heap.HasRawTwinSlot(slot)) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
            }
            updateSlotShadowLocked(UavShadowEntry{});
            displacedView = ResetNativeViewLocked(heap, slot);
            heap.SetEncodedStride(slot, 0u);
            heap.initialized_[slot].store(
                heap.nullDescriptor_.ptr ? Heap::kSlotStateNative : Heap::kSlotStateUninitialized,
                std::memory_order_release);
            syncMirrorSigLocked(false);
            heap.ClearDeferredTexPending(slot);
        } else if (res.isDeferredUmaTex) {
            updateSlotShadowLocked(UavShadowEntry{});
            if (hasDeferredMat && deferredMatRes) {
                device_->CreateShaderResourceView(deferredMatRes.Get(), &deferredMatSrv, dstStaging);
                if (copyVisible) {
                    device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                }
                if (heap.HasRawTwinStaging()) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                }
                if (copyVisible && heap.HasRawTwinSlot(slot)) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                }
                try {
                    auto view = std::make_shared<NativeView>();
                    view->resource = std::move(deferredMatRes);
                    view->srv = deferredMatSrv;
                    view->unordered = false;
                    displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                    heap.SetDirty(slot, false);
                    heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                } catch (const std::bad_alloc&) {
                    displacedView = ResetNativeViewLocked(heap, slot);
                }
                syncMirrorSigLocked(true);
                heap.ClearDeferredTexPending(slot);
            } else {
                const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = MakeNullDeferredTexSrvDesc(res.deferredUmaTex);
                device_->CreateShaderResourceView(nullptr, &nullSrv, dstStaging);
                if (copyVisible) {
                    device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                }
                if (heap.HasRawTwinStaging()) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                }
                if (copyVisible && heap.HasRawTwinSlot(slot)) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                }
                displacedView = ResetNativeViewLocked(heap, slot);
                if (!allowDeferredTexCreate) {
                    // Speculative bulk sweep deferred VRAM creation: leave mirror sig at 0
                    // and enqueue into deferredTexPendingBits_ so bindless shaders always get
                    // their world textures materialized by DrainDeferredTexPendingLocked.
                    if (copyVisible) {
                        (void)heap.EnsureLastSyncedTokenSigs();
                        heap.StoreLastSyncedTokenSig(slot, 0ull);
                        heap.SetDeferredTexPending(slot);
                    }
                } else {
                    syncMirrorSigLocked(false);
                    heap.ClearDeferredTexPending(slot);
                }
            }
            heap.SetEncodedStride(slot, 0u);
            heap.initialized_[slot].store(
                (!hasDeferredMat && !allowDeferredTexCreate)
                    ? Heap::kSlotStateUninitialized : Heap::kSlotStateNative,
                std::memory_order_release);
        } else if (res.isUav) {
            ID3D12Resource* natRes = res.resource.Get();
            ID3D12Resource* natCounter = res.counter.Get();
            if (natRes) {
                natRes = ScarlettResource::UnwrapIfMaterialized(natRes);
            }
            if (natCounter) {
                natCounter = ScarlettResource::UnwrapIfMaterialized(natCounter);
            }
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavPtr = res.useDefaultDesc ? nullptr : &res.uavDesc;
            if (natRes || res.isNull) {
                device_->CreateUnorderedAccessView(natRes, natCounter, uavPtr, dstStaging);
                if (copyVisible) {
                    device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
                }
                UavShadowEntry slotShadow = res.uavShadow;
                if (heap.HasRawTwinStaging() || (copyVisible && heap.HasRawTwinSlot(slot))) {
                    WriteRawTwinUavToHandles(
                        heap, natRes, uavPtr,
                        heap.RawTwinStagingCpuAt(slot),
                        copyVisible ? heap.RawTwinVisibleCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{},
                        nullptr, &slotShadow);
                }
                if (natRes) {
                    GpuWrittenResourceTracker::Instance().MarkUavWritten(natRes, uavPtr);
                }
                const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(uavPtr);
                if (natRes || natCounter) {
                    try {
                        auto view = std::make_shared<NativeView>();
                        view->resource = natRes;
                        view->counter = natCounter;
                        if (uavPtr) {
                            view->uav = *uavPtr;
                        }
                        view->unordered = true;
                        displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                        heap.SetDirty(slot, false);
                        heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                    } catch (const std::bad_alloc&) {
                        displacedView = ResetNativeViewLocked(heap, slot);
                    }
                } else {
                    displacedView = ResetNativeViewLocked(heap, slot);
                }
                heap.SetEncodedStride(slot, stride);
                updateSlotShadowLocked(slotShadow);
                heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                syncMirrorSigLocked(true);
                heap.ClearDeferredTexPending(slot);
            } else if (heap.nullDescriptor_.ptr != 0u) {
                device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                if (copyVisible) {
                    device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                }
                if (heap.HasRawTwinStaging()) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                }
                if (copyVisible && heap.HasRawTwinSlot(slot)) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                }
                updateSlotShadowLocked(UavShadowEntry{});
                displacedView = ResetNativeViewLocked(heap, slot);
                heap.SetEncodedStride(slot, 0u);
                heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                syncMirrorSigLocked(false);
                heap.ClearDeferredTexPending(slot);
            }
        } else {
            ID3D12Resource* natRes = res.resource.Get();
            if (natRes) {
                natRes = ScarlettResource::UnwrapIfMaterialized(natRes);
            }
            const D3D12_SHADER_RESOURCE_VIEW_DESC* srvPtr = res.useDefaultDesc ? nullptr : &res.srvDesc;
            device_->CreateShaderResourceView(natRes, srvPtr, dstStaging);
            if (copyVisible) {
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
            }
            UavShadowEntry slotShadow = res.uavShadow;
            if (heap.HasRawTwinStaging() || (copyVisible && heap.HasRawTwinSlot(slot))) {
                WriteRawTwinSrvToHandles(
                    heap, natRes, srvPtr,
                    heap.RawTwinStagingCpuAt(slot),
                    copyVisible ? heap.RawTwinVisibleCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{},
                    nullptr, &slotShadow);
            }
            const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(srvPtr);
            if (natRes) {
                try {
                    auto view = std::make_shared<NativeView>();
                    view->resource = natRes;
                    if (srvPtr) {
                        view->srv = *srvPtr;
                    }
                    view->unordered = false;
                    displacedView = StoreNativeViewLocked(heap, slot, std::move(view));
                    heap.SetDirty(slot, false);
                    heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
                } catch (const std::bad_alloc&) {
                    displacedView = ResetNativeViewLocked(heap, slot);
                }
            } else {
                displacedView = ResetNativeViewLocked(heap, slot);
            }
            heap.SetEncodedStride(slot, stride);
            updateSlotShadowLocked(slotShadow);
            heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
            syncMirrorSigLocked(natRes != nullptr || res.isNull);
            heap.ClearDeferredTexPending(slot);
        }
        if (heap.initialized_[slot].load(std::memory_order_acquire) != Heap::kSlotStatePendingRaw) {
            FinishPendingRawNativeSlotLocked(heap, slot, expectedSeq, expectedTopologyEpoch);
        }
    }
    displacedView.reset();
}

bool ScarlettDescriptorBridge::ResolvePendingRawToken(const CpuMirrorToken& tok,
    bool allowMaterialize,
    CpuMirrorToken& outRealToken,
    PendingRawMaterializeResult* outResult) const noexcept
{
    outRealToken = {};
    if (!IsPendingRawToken(tok)) {
        return false;
    }
    const UINT srcSlot = tok.view.recordId & ~kPendingRawRecordFlag;
    const uint32_t heapIdLow = tok.view.encodedStride;
    const uint64_t seq = tok.view.reserved;
    if (seq == 0ull) {
        return false;
    }
    const uint64_t topologyEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
    const uint32_t curTopoEpochLow = static_cast<uint32_t>(topologyEpoch);
    // External metadata consumers used to force a fresh decode even for an
    // immutable deferred texture record. Reconstruct only the exact metadata
    // represented by that record; lazy/shadow/native results keep their
    // original decode semantics.
    const auto reuseReady = [&](const CpuMirrorToken& ready) noexcept {
        if (!outResult) {
            if (!IsCpuMirrorTokenLive(ready) ||
                vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
                return false;
            }
        } else {
            if (ready.magic != kCpuMirrorTokenMagic ||
                UnpackKind(ready.kindAndGen) != kCpuMirrorKindDeferredUmaTex) {
                return false;
            }
            const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
            const auto record = store
                ? store->Lookup(ready.view.recordId, UnpackGen(ready.kindAndGen)) : nullptr;
            if (!record || record->kind != kCpuMirrorKindDeferredUmaTex ||
                !record->deferredUmaTex ||
                vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
                return false;
            }
            *outResult = {};
            outResult->ok = true;
            outResult->isDeferredUmaTex = true;
            outResult->deferredUmaTex = *record->deferredUmaTex;
        }
        outRealToken = ready;
        descriptor_bridge_detail::CountRawDescriptorWork(
            descriptor_bridge_detail::RawDescriptorWork::MatHistoryHit);
        return true;
    };
    BridgeSharedLockGuard lock(*this);
    if (Heap* srcHeap = FindHeapByLowIdLocked(heapIdLow)) {
        if (srcSlot < srcHeap->LogicalCount()) {
            if (Heap::PendingRawSlot* entry = srcHeap->GetPendingRawSlot(srcSlot)) {
                bool matchedPending = false;
                {
                    std::shared_lock stripeLock(srcHeap->PendingRawStripe(srcSlot).lock);
                    if (vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
                        return false;
                    }
                    if (entry->seq == seq) {
                        if (entry->state == Heap::kPendingStateMaterializedOk &&
                            reuseReady(entry->cachedMirrorToken)) {
                            return true;
                        }
                        if (entry->state == Heap::kPendingStateMaterializedNull &&
                            entry->reserved == curTopoEpochLow) {
                            return false;
                        }
                        if (entry->state != Heap::kPendingStateEmpty) {
                            matchedPending = true;
                        }
                    }
                }
                if (matchedPending && allowMaterialize) {
                    // For metadata requests, another slot with the same raw
                    // content may have already decoded the deferred view.
                    if (outResult) {
                        uint8_t state = Heap::kPendingStatePending;
                        CpuMirrorToken ready{};
                        if (pendingRawHistory_.TryLookupMaterializedState(seq, curTopoEpochLow, state, ready) &&
                            state == Heap::kPendingStateMaterializedOk && reuseReady(ready)) {
                            return true;
                        }
                    }
                    // MaterializePendingRawSlotLocked already handles the history cache.
                    if (MaterializePendingRawSlotLocked(*srcHeap, srcSlot, false, &outRealToken,
                                                        outResult, true, nullptr, seq)) {
                        return outResult ? true : (outRealToken.magic == kCpuMirrorTokenMagic);
                    }
                    // If concurrently overwritten, check history below before returning false.
                }
                // A non-materializing lookup may still reuse a decoded history
                // entry even if this particular source slot remains pending.
            }
        }
    }
    Heap::PendingRawSlot hist{};
    if (!pendingRawHistory_.Lookup(seq, hist)) {
        return false;
    }
    if (vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
        return false;
    }
    if (hist.state == Heap::kPendingStateMaterializedOk &&
        reuseReady(hist.cachedMirrorToken)) {
        return true;
    }
    if (hist.state == Heap::kPendingStateMaterializedNull &&
        hist.reserved == curTopoEpochLow) {
        return false;
    }
    if (!allowMaterialize) {
        return false;
    }
    PendingRawMaterializeFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::shared_lock cbLock(pendingRawMatLock_);
        fn = pendingRawMatFn_.load(std::memory_order_relaxed);
        ctx = pendingRawMatCtx_;
    }
    if (!fn) {
        return false;
    }
    PendingRawWriteRequest req{};
    std::memcpy(req.resBytes, hist.resBytes, hist.resLen);
    std::memcpy(req.viewBytes, hist.viewBytes, hist.viewLen);
    req.resLen = hist.resLen;
    req.viewLen = hist.viewLen;
    req.isUav = (hist.isUav != 0u);
    req.destination = 0u;
    PendingRawMaterializeResult matRes{};
    descriptor_bridge_detail::CountRawDescriptorWork(
        descriptor_bridge_detail::RawDescriptorWork::MatDecode);
    (void)fn(ctx, req, false, matRes);
    CpuMirrorToken realTok{};
    if (matRes.ok && cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
        (void)InternTokenFromPendingResult(matRes, realTok);
    }
    if (matRes.ok && matRes.isDeferredUmaTex && matRes.deferredUmaTex.titleAddr != 0ull) {
        TrackDeferredVaSlot(matRes.deferredUmaTex.titleAddr, 0ull, 0u, seq);
    }
    if (!pendingRawHistory_.UpdateMaterialized(seq, matRes.ok, realTok, vaTopologyEpoch_, topologyEpoch) ||
        vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
        return false;
    }
    outRealToken = realTok;
    if (outResult) {
        *outResult = std::move(matRes);
        return outResult->ok;
    }
    return matRes.ok && (outRealToken.magic == kCpuMirrorTokenMagic);
}

void ScarlettDescriptorBridge::UpgradeMaterializedLazySlotsInRange(Heap& heap, UINT index, UINT count) const noexcept
{
    if (!heap.metaBits_ || count == 0u || index >= heap.LogicalCount()) {
        return;
    }
    const UINT clampedCount = (std::min)(count, heap.LogicalCount() - index);
    const UINT last = index + clampedCount - 1u;
    const UINT firstWord = index >> 6u;
    const UINT lastWord = last >> 6u;
    if (lastWord >= heap.metaWordCount_) {
        return;
    }
    struct PendingLazySlot {
        UINT slot = 0u;
        bool isUav = false;
        LazySrvSlot srv{};
        LazyUavSlot uav{};
    };
    std::vector<PendingLazySlot> pending;
    try {
        std::shared_lock heapLock(heap.heapMutex_);
        const bool checkSrv = !heap.lazySrvSlots_.empty();
        const bool checkUav = !heap.lazyUavSlots_.empty();
        if (!checkSrv && !checkUav) {
            return;
        }
        for (UINT word = firstWord; word <= lastWord; ++word) {
            uint64_t bits = heap.metaBits_[word].load(std::memory_order_acquire);
            while (bits) {
                const UINT slot = (word << 6u) + static_cast<UINT>(std::countr_zero(bits));
                bits &= bits - 1u;
                if (slot < index || slot > last) {
                    continue;
                }
                if (checkSrv) {
                    const auto it = heap.lazySrvSlots_.find(slot);
                    if (it != heap.lazySrvSlots_.end()) {
                        PendingLazySlot entry{};
                        entry.slot = slot;
                        entry.isUav = false;
                        entry.srv = it->second;
                        pending.push_back(std::move(entry));
                        continue;
                    }
                }
                if (checkUav) {
                    const auto it = heap.lazyUavSlots_.find(slot);
                    if (it != heap.lazyUavSlots_.end()) {
                        PendingLazySlot entry{};
                        entry.slot = slot;
                        entry.isUav = true;
                        entry.uav = it->second;
                        pending.push_back(std::move(entry));
                    }
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return;
    }
    for (const auto& cand : pending) {
        const Span span{&heap, cand.slot, 1u};
        if (!CanMirror(span)) {
            continue;
        }
        if (!cand.isUav) {
            if (!cand.srv.resourceHandle) {
                continue;
            }
            ComPtr<ScarlettResource> sr = cand.srv.resourceHandle->AcquireStrong();
            if (!sr || !sr->IsMaterialized()) {
                continue;
            }
            ID3D12Resource* const nativeRes = ScarlettResource::UnwrapIfMaterialized(sr.Get());
            if (!nativeRes) {
                continue;
            }
            const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc =
                cand.srv.hasRawDesc ? &cand.srv.rawDesc : nullptr;
            D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
            ScarlettViewReconcileResult srvDiag{};
            const D3D12_SHADER_RESOURCE_VIEW_DESC* effDesc = ReconcileDesktopSrvDesc(
                *device_.Get(), sr.Get(), rawDesc, reconciled, DXGI_FORMAT_UNKNOWN, &srvDiag,
                /*allowCrossFormatSrvBacking=*/true);
            if (srvDiag.descReadFailed || srvDiag.unsupportedOnDevice) {
                continue;
            }
            const UINT encodedStride = ViewStride(effDesc);
            ID3D12Resource* boundRes = nativeRes;
            ComPtr<ID3D12Resource> packedHdrTwin;
            ComPtr<ID3D12Resource> unalignedShadowRes;
            UavShadowEntry unalignedShadowEntry{};
            if (srvDiag.requiresCrossFormatSrvBacking) {
                // Publish a typed null if the packed HDR twin cannot be created.
                boundRes = view_reconcile_detail::TryCreatePackedHdrSrvTwin(
                    *device_.Get(), nativeRes, reconciled.Format, packedHdrTwin) ? packedHdrTwin.Get() : nullptr;
            } else if (effDesc != nullptr) {
                if (effDesc != &reconciled) {
                    reconciled = *effDesc;
                }
                if (TryConvertStructuredBufferSrvToRaw(reconciled)) {
                    effDesc = &reconciled;
                } else {
                    UINT64 startBytes = 0ull;
                    UINT64 spanBytes = 0ull;
                    bool needsUnalignedShadow = false;
                    if (TryComputeRawBufferSrvRange(reconciled, startBytes, spanBytes, needsUnalignedShadow) &&
                        needsUnalignedShadow &&
                        GetOrCreateUnalignedRawBufferShadow(
                            nativeRes, startBytes, spanBytes, false, unalignedShadowRes)) {
                        unalignedShadowEntry = BuildBufferRangeShadowEntry(
                            unalignedShadowRes, nativeRes, startBytes, spanBytes, true);
                        reconciled = MakeOffsetZeroRawSrvDesc(spanBytes, reconciled.Shader4ComponentMapping);
                        boundRes = unalignedShadowRes.Get();
                        effDesc = &reconciled;
                    }
                }
            }
            std::lock_guard viewLock(heap.ViewStripe(cand.slot).mutex);
            std::unique_lock heapLock(heap.heapMutex_);
            const auto it = heap.lazySrvSlots_.find(cand.slot);
            if (it == heap.lazySrvSlots_.end() || !it->second.Matches(cand.srv)) {
                continue;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(cand.slot);
            device_->CreateShaderResourceView(boundRes, effDesc, nativeSlot);
            if (heap.HasRawTwinStaging()) {
                WriteRawTwinSrvToHandles(
                    heap, boundRes, effDesc, heap.RawTwinStagingCpuAt(cand.slot), {},
                    nullptr, &unalignedShadowEntry);
            }
            if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
                CpuMirrorToken mirrorTok{};
                const bool hasTok = InternSrvMirrorToken(boundRes, effDesc, encodedStride, mirrorTok);
                if (!Publish(span, nullptr, 0u, nullptr, nullptr, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                    continue;
                }
            } else {
                if (!Publish(span)) {
                    continue;
                }
            }
            heap.SetEncodedStride(cand.slot, encodedStride);
            if (unalignedShadowEntry.shadowResource) {
                try {
                    heap.SetUavShadowLocked(cand.slot, std::move(unalignedShadowEntry));
                    heap.SetMetaBit(cand.slot);
                } catch (const std::bad_alloc&) {
                }
            }
            try {
                auto view = std::make_shared<NativeView>();
                view->resource = boundRes;
                view->unordered = false;
                if (effDesc) {
                    std::memcpy(&view->srv, effDesc, sizeof(*effDesc));
                }
                const UINT byteCount = heap.cpuRanges_[1].increment;
                if (effDesc && byteCount <= 64u &&
                    descriptor_bridge_detail::SehCopyMemory(
                        view->bytes.data(), reinterpret_cast<const void*>(nativeSlot.ptr), byteCount)) {
                    view->key = nextNativeViewKey_.fetch_add(1u, std::memory_order_relaxed);
                }
                const uint64_t quickKey = view->key ? view->key : 1u;
                (void)StoreNativeViewLocked(heap, cand.slot, std::move(view));
                heap.SetDirty(cand.slot, false);
                heap.slotQuickKeys_[cand.slot].store(quickKey, std::memory_order_release);
            } catch (const std::bad_alloc&) {
                (void)ResetNativeViewLocked(heap, cand.slot);
            }
            heap.lazySrvSlots_.erase(it);
            heap.lazySrvCount_.store(
                static_cast<uint32_t>(heap.lazySrvSlots_.size()), std::memory_order_release);
            const bool stillHasMeta =
                (!heap.uavShadowSlots_.empty() &&
                 heap.uavShadowSlots_.find(cand.slot) != heap.uavShadowSlots_.end()) ||
                (!heap.lazyUavSlots_.empty() &&
                 heap.lazyUavSlots_.find(cand.slot) != heap.lazyUavSlots_.end());
            if (!stillHasMeta) {
                heap.ClearMetaBit(cand.slot);
            }
            heap.InvalidateWriteMemo(cand.slot);
            continue;
        }

        if (!cand.uav.resourceHandle) {
            continue;
        }
        ComPtr<ScarlettResource> sr = cand.uav.resourceHandle->AcquireStrong();
        if (!sr || !sr->IsMaterialized()) {
            continue;
        }
        ID3D12Resource* const nativeRes = ScarlettResource::UnwrapIfMaterialized(sr.Get());
        if (!nativeRes) {
            continue;
        }
        ComPtr<ScarlettResource> counterSr;
        ID3D12Resource* counterNative = cand.uav.eagerCounter.Get();
        if (cand.uav.counterHandle) {
            counterSr = cand.uav.counterHandle->AcquireStrong();
            if (!counterSr || !counterSr->IsMaterialized()) {
                continue;
            }
            counterNative = ScarlettResource::UnwrapIfMaterialized(counterSr.Get());
            if (!counterNative) {
                continue;
            }
        } else if (counterNative) {
            if (auto* csr = ScarlettResource::TryFromResource(counterNative); csr && !csr->IsMaterialized()) {
                continue;
            }
            counterNative = ScarlettResource::UnwrapIfMaterialized(counterNative);
        }
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc =
            cand.uav.hasRawDesc ? &cand.uav.rawDesc : nullptr;
        D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult uavDiag{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = ReconcileDesktopUavDesc(
            *device_.Get(), sr.Get(), rawDesc, reconciled, DXGI_FORMAT_UNKNOWN, &uavDiag);
        if (uavDiag.descReadFailed) {
            continue;
        }
        const D3D12_RESOURCE_DESC resDesc = nativeRes->GetDesc();
        const bool needsShadow =
            !(resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            uavDiag.requiresTypelessResource ||
            uavDiag.unsupportedOnDevice ||
            resDesc.SampleDesc.Count > 1u ||
            (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
             effDesc && effDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
             effDesc->Texture2DArray.ArraySize != UINT_MAX &&
             (UINT64{effDesc->Texture2DArray.FirstArraySlice} + UINT64{effDesc->Texture2DArray.ArraySize}) >
                 resDesc.DepthOrArraySize);
        if (!needsShadow) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* finalDesc =
                ClampUavDescToResource(resDesc, effDesc, clampedDesc);
            const UINT encodedStride = ViewStride(finalDesc);
            ID3D12Resource* boundRes = nativeRes;
            ComPtr<ID3D12Resource> unalignedShadowRes;
            UavShadowEntry unalignedShadowEntry{};
            if (counterNative == nullptr && finalDesc != nullptr) {
                if (finalDesc != &clampedDesc) {
                    clampedDesc = *finalDesc;
                }
                if (TryConvertStructuredBufferUavToRaw(clampedDesc)) {
                    finalDesc = &clampedDesc;
                } else {
                    UINT64 startBytes = 0ull;
                    UINT64 spanBytes = 0ull;
                    bool needsUnalignedShadow = false;
                    if (TryComputeRawBufferUavRange(clampedDesc, startBytes, spanBytes, needsUnalignedShadow) &&
                        needsUnalignedShadow &&
                        GetOrCreateUnalignedRawBufferShadow(
                            nativeRes, startBytes, spanBytes, true, unalignedShadowRes)) {
                        unalignedShadowEntry = BuildBufferRangeShadowEntry(
                            unalignedShadowRes, nativeRes, startBytes, spanBytes, false);
                        clampedDesc = MakeOffsetZeroRawUavDesc(spanBytes);
                        boundRes = unalignedShadowRes.Get();
                        finalDesc = &clampedDesc;
                    }
                }
            }
            std::lock_guard viewLock(heap.ViewStripe(cand.slot).mutex);
            std::unique_lock heapLock(heap.heapMutex_);
            const auto it = heap.lazyUavSlots_.find(cand.slot);
            if (it == heap.lazyUavSlots_.end() || !it->second.Matches(cand.uav)) {
                continue;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(cand.slot);
            device_->CreateUnorderedAccessView(boundRes, counterNative, finalDesc, nativeSlot);
            if (heap.HasRawTwinStaging()) {
                WriteRawTwinUavToHandles(
                    heap, boundRes, finalDesc, heap.RawTwinStagingCpuAt(cand.slot), {},
                    nullptr, &unalignedShadowEntry);
            }
            if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
                CpuMirrorToken mirrorTok{};
                const bool hasTok = InternUavMirrorToken(
                    boundRes, counterNative, finalDesc, encodedStride, mirrorTok);
                if (!Publish(span, nullptr, 0u, nullptr, nullptr, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                    continue;
                }
            } else {
                if (!Publish(span)) {
                    continue;
                }
            }
            heap.SetEncodedStride(cand.slot, encodedStride);
            if (unalignedShadowEntry.shadowResource) {
                try {
                    heap.SetUavShadowLocked(cand.slot, std::move(unalignedShadowEntry));
                    heap.SetMetaBit(cand.slot);
                } catch (const std::bad_alloc&) {
                }
            }
            try {
                auto view = std::make_shared<NativeView>();
                view->resource = boundRes;
                view->counter = counterNative;
                view->unordered = true;
                if (finalDesc) {
                    std::memcpy(&view->uav, finalDesc, sizeof(*finalDesc));
                }
                const UINT byteCount = heap.cpuRanges_[1].increment;
                if (finalDesc && byteCount <= 64u &&
                    descriptor_bridge_detail::SehCopyMemory(
                        view->bytes.data(), reinterpret_cast<const void*>(nativeSlot.ptr), byteCount)) {
                    view->key = nextNativeViewKey_.fetch_add(1u, std::memory_order_relaxed);
                }
                const uint64_t quickKey = view->key ? view->key : 1u;
                (void)StoreNativeViewLocked(heap, cand.slot, std::move(view));
                heap.SetDirty(cand.slot, false);
                heap.slotQuickKeys_[cand.slot].store(quickKey, std::memory_order_release);
            } catch (const std::bad_alloc&) {
                (void)ResetNativeViewLocked(heap, cand.slot);
            }
            heap.lazyUavSlots_.erase(it);
            heap.lazyUavCount_.store(
                static_cast<uint32_t>(heap.lazyUavSlots_.size()), std::memory_order_release);
            const bool stillHasMeta =
                (!heap.uavShadowSlots_.empty() &&
                 heap.uavShadowSlots_.find(cand.slot) != heap.uavShadowSlots_.end()) ||
                (!heap.lazySrvSlots_.empty() &&
                 heap.lazySrvSlots_.find(cand.slot) != heap.lazySrvSlots_.end());
            if (!stillHasMeta) {
                heap.ClearMetaBit(cand.slot);
            }
            heap.InvalidateWriteMemo(cand.slot);
            continue;
        }

        const DXGI_FORMAT requestedViewFmt = cand.uav.hasRawDesc
            ? TranslateScarlettFormatToDesktop(cand.uav.rawDesc.Format, ScarlettFormatUse::UnorderedAccess)
            : DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_DESC shadowDesc = resDesc;
        shadowDesc.Alignment = 0;
        shadowDesc.SampleDesc = {1u, 0u};
        shadowDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            shadowDesc.Format = DXGI_FORMAT_UNKNOWN;
            shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        } else {
            shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            shadowDesc.Format = MapShadowUavResourceFormat(shadowDesc.Format, requestedViewFmt);
            if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                effDesc && effDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
                const UINT64 requestedCount = effDesc->Texture2DArray.ArraySize == UINT_MAX
                    ? 1ull
                    : (std::max)(UINT64{1u}, UINT64{effDesc->Texture2DArray.ArraySize});
                const UINT64 slices = UINT64{effDesc->Texture2DArray.FirstArraySlice} + requestedCount;
                if (slices > shadowDesc.DepthOrArraySize && slices <= 2048ull) {
                    shadowDesc.DepthOrArraySize = static_cast<UINT16>(slices);
                }
            }
        }
        const D3D12_HEAP_PROPERTIES defaultHeap{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
        ComPtr<ID3D12Resource> shadowResource;
        const D3D12_RESOURCE_STATES shadowInitialState =
            (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                ? D3D12_RESOURCE_STATE_COMMON
                : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (FAILED(device_->CreateCommittedResource(
                &defaultHeap, D3D12_HEAP_FLAG_NONE, &shadowDesc, shadowInitialState,
                nullptr, IID_PPV_ARGS(shadowResource.GetAddressOf()))) || !shadowResource) {
            continue;
        }
        static_cast<void>(shadowResource->SetName(L"Scarlett UAV shadow"));
        D3D12_UNORDERED_ACCESS_VIEW_DESC shadowInputDesc{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowRawInput = rawDesc;
        if (cand.uav.hasRawDesc) {
            shadowInputDesc = cand.uav.rawDesc;
            shadowInputDesc.Format = MapShadowUavViewFormat(requestedViewFmt);
            shadowRawInput = &shadowInputDesc;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC shadowReconciled{};
        ScarlettViewReconcileResult shadowDiag{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc = ReconcileDesktopUavDesc(
            *device_.Get(), shadowResource.Get(), shadowRawInput, shadowReconciled, DXGI_FORMAT_UNKNOWN, &shadowDiag);
        if (shadowDiag.descReadFailed || shadowDiag.unsupportedOnDevice) {
            continue;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC clampedShadowDesc{};
        shadowUavDesc = ClampUavDescToResource(shadowResource->GetDesc(), shadowUavDesc, clampedShadowDesc);
        ID3D12Resource* effectiveCounter = counterNative;
        if (effectiveCounter &&
            (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
             !shadowUavDesc || shadowUavDesc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
             shadowUavDesc->Buffer.StructureByteStride == 0u ||
             !(effectiveCounter->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
            effectiveCounter = nullptr;
        }
        const UINT encodedStride = ViewStride(shadowUavDesc);
        if (effectiveCounter == nullptr && shadowUavDesc != nullptr) {
            if (shadowUavDesc != &clampedShadowDesc) {
                clampedShadowDesc = *shadowUavDesc;
            }
            if (TryConvertStructuredBufferUavToRaw(clampedShadowDesc)) {
                shadowUavDesc = &clampedShadowDesc;
            }
        }
        std::lock_guard viewLock(heap.ViewStripe(cand.slot).mutex);
        std::unique_lock heapLock(heap.heapMutex_);
        const auto it = heap.lazyUavSlots_.find(cand.slot);
        if (it == heap.lazyUavSlots_.end() || !it->second.Matches(cand.uav)) {
            continue;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(cand.slot);
        (void)ResetNativeViewLocked(heap, cand.slot);
        device_->CreateUnorderedAccessView(shadowResource.Get(), effectiveCounter, shadowUavDesc, nativeSlot);
        if (heap.HasRawTwinStaging()) {
            WriteRawTwinUavToHandles(
                heap, shadowResource.Get(), shadowUavDesc, heap.RawTwinStagingCpuAt(cand.slot), {});
        }
        UavShadowEntry shadowEntry = BuildUavShadowEntry(
            std::move(shadowResource), nativeRes, resDesc,
            cand.uav.hasRawDesc ? &cand.uav.rawDesc : effDesc, shadowUavDesc);
        if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
            CpuMirrorToken mirrorTok{};
            const bool hasTok = InternUavMirrorToken(
                shadowEntry.shadowResource.Get(), effectiveCounter, shadowUavDesc, encodedStride, mirrorTok, &shadowEntry);
            if (!Publish(span, nullptr, 0u, nullptr, nullptr, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                continue;
            }
        } else {
            if (!Publish(span)) {
                continue;
            }
        }
        heap.SetEncodedStride(cand.slot, encodedStride);
        try {
            heap.SetUavShadowLocked(cand.slot, std::move(shadowEntry));
        } catch (const std::bad_alloc&) {
        }
        heap.lazyUavSlots_.erase(it);
        heap.lazyUavCount_.store(
            static_cast<uint32_t>(heap.lazyUavSlots_.size()), std::memory_order_release);
        heap.SetMetaBit(cand.slot);
        heap.InvalidateWriteMemo(cand.slot);
    }
}

bool ScarlettDescriptorBridge::MaterializeCpuMirrorTokenIntoSlot(const CpuMirrorToken& tok,
    D3D12_CPU_DESCRIPTOR_HANDLE dstVis,
    D3D12_CPU_DESCRIPTOR_HANDLE dstStaging,
    ComPtr<ID3D12Resource>& outRetainedRes,
    ComPtr<ID3D12Resource>& outRetainedCounter,
    uint32_t& outEncodedStride,
    UavShadowEntry* outShadowEntry,
    D3D12_SHADER_RESOURCE_VIEW_DESC* outSrvDesc,
    bool halfViewOverride,
    const Heap* rawTwinHeap,
    D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis,
    D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
    ComPtr<ID3D12Resource>* outExtraShadowRes) const noexcept
{
    outRetainedRes.Reset();
    outRetainedCounter.Reset();
    outEncodedStride = 0u;
    if (outExtraShadowRes) {
        outExtraShadowRes->Reset();
    }
    const bool writeRawTwin = (rawTwinHeap != nullptr) && (dstRawVis.ptr != 0u || dstRawStaging.ptr != 0u);
    if (outShadowEntry) {
        *outShadowEntry = {};
    }
    if (outSrvDesc) {
        *outSrvDesc = {};
    }
    if (tok.magic != kCpuMirrorTokenMagic) {
        return false;
    }
    CpuMirrorToken effectiveTok = tok;
    if (IsPendingRawToken(tok)) {
        CpuMirrorToken resolved{};
        if (!ResolvePendingRawToken(tok, true, resolved, nullptr)) {
            return false;
        }
        effectiveTok = resolved;
        if (effectiveTok.magic != kCpuMirrorTokenMagic) {
            return false;
        }
    }
    const uint8_t kind = UnpackKind(effectiveTok.kindAndGen);
    const uint32_t gen = UnpackGen(effectiveTok.kindAndGen);
    if (gen == 0u) {
        return false;
    }
    if (kind == kCpuMirrorKindCbv) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{effectiveTok.cbv.gpuVa, effectiveTok.cbv.alignedSize};
        if (gen != CbvTokenCheck(effectiveTok) ||
            (!IsValidCbvDesc(cbvDesc) && !IsStageableUnalignedCbvDesc(cbvDesc))) {
            return false;
        }
        bool restaged = false;
        if (cbvRestageFn_.load(std::memory_order_acquire) != nullptr &&
            effectiveTok.cbv.titleAddr != 0ull && effectiveTok.cbv.titleSize != 0u) {
            CbvRestageFn fn = nullptr;
            void* ctx = nullptr;
            {
                std::shared_lock cbvLock(cbvRestageLock_);
                fn = cbvRestageFn_.load(std::memory_order_relaxed);
                ctx = cbvRestageCtx_;
            }
            if (fn) {
                D3D12_CONSTANT_BUFFER_VIEW_DESC refreshed{};
                if (FAILED(fn(ctx, effectiveTok.cbv.titleAddr, effectiveTok.cbv.titleSize, refreshed)) ||
                    !IsValidCbvDesc(refreshed)) {
                    return false;
                }
                cbvDesc = refreshed;
                restaged = true;
            }
        }
        if (!restaged && !IsValidCbvDesc(cbvDesc)) {
            const UINT64 srcAddr =
                (effectiveTok.cbv.titleAddr != 0ull) ? effectiveTok.cbv.titleAddr : cbvDesc.BufferLocation;
            const UINT srcSize =
                (effectiveTok.cbv.titleSize != 0u) ? effectiveTok.cbv.titleSize : cbvDesc.SizeInBytes;
            D3D12_CONSTANT_BUFFER_VIEW_DESC staged{};
            ComPtr<ID3D12Resource> scratchRes;
            if (!StageUnalignedCbvToScratch(srcAddr, srcSize, staged, &scratchRes)) {
                return false;
            }
            cbvDesc = staged;
            outRetainedRes = std::move(scratchRes);
        }
        if (dstStaging.ptr != 0u) {
            device_->CreateConstantBufferView(&cbvDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateConstantBufferView(&cbvDesc, dstVis);
        }
        if (writeRawTwin) {
            WriteRawTwinCbvToHandles(*rawTwinHeap, &cbvDesc, dstRawStaging, dstRawVis);
        }
        cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    if (!store) {
        return false;
    }
    const std::shared_ptr<const MirrorViewRecord> rec = store->Lookup(effectiveTok.view.recordId, gen);
    if (!rec || rec->kind != kind) {
        return false;
    }
    if (kind == kCpuMirrorKindSrv) {
        const D3D12_SHADER_RESOURCE_VIEW_DESC* srvDesc = rec->useDefaultDesc ? nullptr : &rec->srv;
        D3D12_SHADER_RESOURCE_VIEW_DESC halfTwinSrv{};
        HalfViewReinterpretInfo halfInfo{};
        bool reinterpretedHalf = false;
        if (halfViewOverride && srvDesc != nullptr) {
            halfTwinSrv = *srvDesc;
            reinterpretedHalf = TryReinterpretBufferSrvForHalfView(halfTwinSrv, &halfInfo);
            if (reinterpretedHalf) {
                srvDesc = &halfTwinSrv;
            }
        }
        if (!reinterpretedHalf && dstStaging.ptr != 0u) {
            device_->CreateShaderResourceView(rec->resource.Get(), srvDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateShaderResourceView(rec->resource.Get(), srvDesc, dstVis);
        }
        if (writeRawTwin) {
            WriteRawTwinSrvToHandles(
                *rawTwinHeap, rec->resource.Get(), srvDesc,
                reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                dstRawVis, outExtraShadowRes, outShadowEntry);
        }
        if (outShadowEntry && rec->uavShadow.shadowResource) {
            *outShadowEntry = rec->uavShadow;
        }
        if (outSrvDesc && srvDesc) {
            *outSrvDesc = *srvDesc;
        }
        outRetainedRes = rec->resource;
        outEncodedStride = reinterpretedHalf ? halfInfo.encodedStride : rec->encodedStride;
        cpuMirrorStats_.srvMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    if (kind == kCpuMirrorKindUav) {
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavDesc = rec->useDefaultDesc ? nullptr : &rec->uav;
        D3D12_UNORDERED_ACCESS_VIEW_DESC halfTwinUav{};
        HalfViewReinterpretInfo halfInfo{};
        bool reinterpretedHalf = false;
        if (halfViewOverride && uavDesc != nullptr) {
            halfTwinUav = *uavDesc;
            reinterpretedHalf = TryReinterpretBufferUavForHalfView(halfTwinUav, &halfInfo);
            if (reinterpretedHalf) {
                uavDesc = &halfTwinUav;
            }
        }
        if (!reinterpretedHalf && dstStaging.ptr != 0u) {
            device_->CreateUnorderedAccessView(rec->resource.Get(), rec->counter.Get(), uavDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateUnorderedAccessView(rec->resource.Get(), rec->counter.Get(), uavDesc, dstVis);
        }
        if (writeRawTwin) {
            WriteRawTwinUavToHandles(
                *rawTwinHeap, rec->resource.Get(), uavDesc,
                reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                dstRawVis, outExtraShadowRes, outShadowEntry);
        }
        GpuWrittenResourceTracker::Instance().MarkUavWritten(rec->resource.Get(), uavDesc);
        if (outShadowEntry && rec->uavShadow.shadowResource) {
            *outShadowEntry = rec->uavShadow;
        }
        outRetainedRes = rec->resource;
        outRetainedCounter = rec->counter;
        outEncodedStride = reinterpretedHalf ? halfInfo.encodedStride : rec->encodedStride;
        cpuMirrorStats_.uavMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    if (kind == kCpuMirrorKindLazySrv) {
        if (!rec->lazyHandle) {
            return false;
        }
        ComPtr<ScarlettResource> sr = rec->lazyHandle->AcquireStrong();
        if (!sr) {
            return false;
        }
        ID3D12Resource* nativeRes = sr->NativeResourceIfMaterialized();
        if (!nativeRes) {
            nativeRes = sr->EnsureNative();
        }
        if (!nativeRes) {
            return false;
        }
        if (rec->resolvedLazySrvState.load(std::memory_order_acquire) == 2u &&
            rec->resolvedLazySrvExpectedNative == nativeRes &&
            !rec->resolvedLazySrvNeedsUnalignedShadow) {
            const D3D12_SHADER_RESOURCE_VIEW_DESC* cachedDesc =
                rec->resolvedLazySrvUseDefault ? nullptr : &rec->resolvedLazySrvDesc;
            D3D12_SHADER_RESOURCE_VIEW_DESC halfTwinSrv{};
            HalfViewReinterpretInfo halfInfo{};
            bool reinterpretedHalf = false;
            if (halfViewOverride && cachedDesc != nullptr) {
                halfTwinSrv = *cachedDesc;
                reinterpretedHalf = TryReinterpretBufferSrvForHalfView(halfTwinSrv, &halfInfo);
                if (reinterpretedHalf) {
                    cachedDesc = &halfTwinSrv;
                }
            }
            if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                device_->CreateShaderResourceView(nativeRes, cachedDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateShaderResourceView(nativeRes, cachedDesc, dstVis);
            }
            if (writeRawTwin) {
                WriteRawTwinSrvToHandles(
                    *rawTwinHeap, nativeRes, cachedDesc,
                    reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                    dstRawVis, outExtraShadowRes, outShadowEntry);
            }
            if (outSrvDesc && cachedDesc) {
                *outSrvDesc = *cachedDesc;
            }
            outRetainedRes = nativeRes;
            outEncodedStride =
                reinterpretedHalf ? halfInfo.encodedStride : rec->resolvedLazySrvEncodedStride;
            cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult srvDiag{};
        const D3D12_SHADER_RESOURCE_VIEW_DESC* effDesc = ReconcileDesktopSrvDesc(
            *device_.Get(), sr.Get(), rec->useDefaultDesc ? nullptr : &rec->srv,
            reconciled, DXGI_FORMAT_UNKNOWN, &srvDiag, /*allowCrossFormatSrvBacking=*/true);
        if (srvDiag.descReadFailed || srvDiag.unsupportedOnDevice) {
            return false;
        }
        UINT encodedStride = ViewStride(effDesc);
        HalfViewReinterpretInfo halfInfo{};
        bool reinterpretedHalf = false;
        if (halfViewOverride && effDesc != nullptr) {
            if (effDesc != &reconciled) {
                reconciled = *effDesc;
            }
            reinterpretedHalf = TryReinterpretBufferSrvForHalfView(reconciled, &halfInfo);
            if (reinterpretedHalf) {
                effDesc = &reconciled;
                encodedStride = halfInfo.encodedStride;
            }
        }
        ID3D12Resource* boundRes = nativeRes;
        ComPtr<ID3D12Resource> packedHdrTwin;
        ComPtr<ID3D12Resource> unalignedShadowRes;
        bool usedUnalignedShadow = false;
        if (srvDiag.requiresCrossFormatSrvBacking) {
            boundRes = view_reconcile_detail::TryCreatePackedHdrSrvTwin(
                *device_.Get(), nativeRes, reconciled.Format, packedHdrTwin) ? packedHdrTwin.Get() : nullptr;
        } else if (effDesc != nullptr) {
            if (effDesc != &reconciled) {
                reconciled = *effDesc;
            }
            if (TryConvertStructuredBufferSrvToRaw(reconciled)) {
                effDesc = &reconciled;
            } else {
                UINT64 startBytes = 0ull;
                UINT64 spanBytes = 0ull;
                bool needsShadow = false;
                if (TryComputeRawBufferSrvRange(reconciled, startBytes, spanBytes, needsShadow) &&
                    needsShadow &&
                    GetOrCreateUnalignedRawBufferShadow(
                        nativeRes, startBytes, spanBytes, false, unalignedShadowRes)) {
                    if (outShadowEntry) {
                        *outShadowEntry = BuildBufferRangeShadowEntry(
                            unalignedShadowRes, nativeRes, startBytes, spanBytes, true);
                    }
                    reconciled = MakeOffsetZeroRawSrvDesc(spanBytes, reconciled.Shader4ComponentMapping);
                    boundRes = unalignedShadowRes.Get();
                    effDesc = &reconciled;
                    usedUnalignedShadow = true;
                }
            }
        }
        // The descriptor cache binds nativeRes. Packed HDR views require their twin.
        if (!srvDiag.requiresCrossFormatSrvBacking && !usedUnalignedShadow && !reinterpretedHalf &&
            rec->resolvedLazySrvState.load(std::memory_order_relaxed) == 0u) {
            uint8_t expected = 0u;
            if (rec->resolvedLazySrvState.compare_exchange_strong(
                    expected, 1u, std::memory_order_acq_rel)) {
                rec->resolvedLazySrvExpectedNative = nativeRes;
                rec->resolvedLazySrvUseDefault = (effDesc == nullptr);
                if (effDesc != nullptr) {
                    rec->resolvedLazySrvDesc = *effDesc;
                }
                rec->resolvedLazySrvNeedsUnalignedShadow = false;
                rec->resolvedLazySrvEncodedStride = encodedStride;
                rec->resolvedLazySrvState.store(2u, std::memory_order_release);
            }
        }
        if (!reinterpretedHalf && dstStaging.ptr != 0u) {
            device_->CreateShaderResourceView(boundRes, effDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateShaderResourceView(boundRes, effDesc, dstVis);
        }
        if (writeRawTwin) {
            WriteRawTwinSrvToHandles(
                *rawTwinHeap, boundRes, effDesc,
                reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                dstRawVis, outExtraShadowRes, outShadowEntry);
        }
        if (outSrvDesc && effDesc) {
            *outSrvDesc = *effDesc;
        }
        outRetainedRes = boundRes;
        outEncodedStride = encodedStride;
        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    if (kind == kCpuMirrorKindLazyUav) {
        if (!rec->lazyHandle) {
            return false;
        }
        ComPtr<ScarlettResource> sr = rec->lazyHandle->AcquireStrong();
        if (!sr) {
            return false;
        }
        ID3D12Resource* nativeRes = sr->NativeResourceIfMaterialized();
        if (!nativeRes) {
            nativeRes = sr->EnsureNative();
        }
        if (!nativeRes) {
            return false;
        }
        ComPtr<ScarlettResource> counterSr;
        ID3D12Resource* counterNative = rec->counter.Get();
        if (rec->counterLazyHandle) {
            counterSr = rec->counterLazyHandle->AcquireStrong();
            if (!counterSr) {
                return false;
            }
            counterNative = counterSr->NativeResourceIfMaterialized();
            if (!counterNative) {
                counterNative = counterSr->EnsureNative();
            }
            if (!counterNative) {
                return false;
            }
        } else if (counterNative) {
            counterNative = ScarlettResource::Unwrap(counterNative);
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult uavDiag{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = ReconcileDesktopUavDesc(
            *device_.Get(), sr.Get(), rec->useDefaultDesc ? nullptr : &rec->uav,
            reconciled, DXGI_FORMAT_UNKNOWN, &uavDiag);
        if (uavDiag.descReadFailed) {
            return false;
        }
        const D3D12_RESOURCE_DESC resDesc = nativeRes->GetDesc();
        const bool needsShadow =
            !(resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            uavDiag.requiresTypelessResource ||
            uavDiag.unsupportedOnDevice ||
            resDesc.SampleDesc.Count > 1u ||
            (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
             effDesc && effDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
             effDesc->Texture2DArray.ArraySize != UINT_MAX &&
             (UINT64{effDesc->Texture2DArray.FirstArraySlice} + UINT64{effDesc->Texture2DArray.ArraySize}) >
                 resDesc.DepthOrArraySize);
        if (!needsShadow) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* finalDesc =
                ClampUavDescToResource(resDesc, effDesc, clampedDesc);
            UINT encodedStride = ViewStride(finalDesc);
            HalfViewReinterpretInfo halfInfo{};
            bool reinterpretedHalf = false;
            if (halfViewOverride && finalDesc != nullptr) {
                if (finalDesc != &clampedDesc) {
                    clampedDesc = *finalDesc;
                }
                reinterpretedHalf = TryReinterpretBufferUavForHalfView(clampedDesc, &halfInfo);
                if (reinterpretedHalf) {
                    finalDesc = &clampedDesc;
                    encodedStride = halfInfo.encodedStride;
                }
            }
            ID3D12Resource* boundRes = nativeRes;
            ComPtr<ID3D12Resource> unalignedShadowRes;
            if (counterNative == nullptr && finalDesc != nullptr) {
                if (finalDesc != &clampedDesc) {
                    clampedDesc = *finalDesc;
                }
                if (TryConvertStructuredBufferUavToRaw(clampedDesc)) {
                    finalDesc = &clampedDesc;
                } else {
                    UINT64 startBytes = 0ull;
                    UINT64 spanBytes = 0ull;
                    bool needsUnalignedShadow = false;
                    if (TryComputeRawBufferUavRange(clampedDesc, startBytes, spanBytes, needsUnalignedShadow) &&
                        needsUnalignedShadow &&
                        GetOrCreateUnalignedRawBufferShadow(
                            nativeRes, startBytes, spanBytes, true, unalignedShadowRes)) {
                        if (outShadowEntry) {
                            *outShadowEntry = BuildBufferRangeShadowEntry(
                                unalignedShadowRes, nativeRes, startBytes, spanBytes, false);
                        }
                        clampedDesc = MakeOffsetZeroRawUavDesc(spanBytes);
                        boundRes = unalignedShadowRes.Get();
                        finalDesc = &clampedDesc;
                    }
                }
            }
            if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                device_->CreateUnorderedAccessView(boundRes, counterNative, finalDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateUnorderedAccessView(boundRes, counterNative, finalDesc, dstVis);
            }
            if (writeRawTwin) {
                WriteRawTwinUavToHandles(
                    *rawTwinHeap, boundRes, finalDesc,
                    reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                    dstRawVis, outExtraShadowRes, outShadowEntry);
            }
            GpuWrittenResourceTracker::Instance().MarkUavWritten(boundRes, finalDesc);
            outRetainedRes = boundRes;
            outRetainedCounter = counterNative;
            outEncodedStride = encodedStride;
            cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        const DXGI_FORMAT requestedViewFmt = !rec->useDefaultDesc
            ? TranslateScarlettFormatToDesktop(rec->uav.Format, ScarlettFormatUse::UnorderedAccess)
            : DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_DESC shadowDesc = resDesc;
        shadowDesc.Alignment = 0;
        shadowDesc.SampleDesc = {1u, 0u};
        shadowDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            shadowDesc.Format = DXGI_FORMAT_UNKNOWN;
            shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        } else {
            shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            shadowDesc.Format = MapShadowUavResourceFormat(shadowDesc.Format, requestedViewFmt);
            if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                effDesc && effDesc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
                const UINT64 requestedCount = effDesc->Texture2DArray.ArraySize == UINT_MAX
                    ? 1ull
                    : (std::max)(UINT64{1u}, UINT64{effDesc->Texture2DArray.ArraySize});
                const UINT64 slices = UINT64{effDesc->Texture2DArray.FirstArraySlice} + requestedCount;
                if (slices > shadowDesc.DepthOrArraySize && slices <= 2048ull) {
                    shadowDesc.DepthOrArraySize = static_cast<UINT16>(slices);
                }
            }
        }
        const D3D12_HEAP_PROPERTIES defaultHeap{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0u, 0u};
        ComPtr<ID3D12Resource> shadowResource;
        const D3D12_RESOURCE_STATES shadowInitialState =
            (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                ? D3D12_RESOURCE_STATE_COMMON
                : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (FAILED(device_->CreateCommittedResource(
                &defaultHeap, D3D12_HEAP_FLAG_NONE, &shadowDesc, shadowInitialState,
                nullptr, IID_PPV_ARGS(shadowResource.GetAddressOf()))) || !shadowResource) {
            return false;
        }
        static_cast<void>(shadowResource->SetName(L"Scarlett UAV shadow"));
        D3D12_UNORDERED_ACCESS_VIEW_DESC shadowInputDesc{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowRawInput = rec->useDefaultDesc ? nullptr : &rec->uav;
        if (!rec->useDefaultDesc) {
            shadowInputDesc = rec->uav;
            shadowInputDesc.Format = MapShadowUavViewFormat(requestedViewFmt);
            shadowRawInput = &shadowInputDesc;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC shadowReconciled{};
        ScarlettViewReconcileResult shadowDiag{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc = ReconcileDesktopUavDesc(
            *device_.Get(), shadowResource.Get(), shadowRawInput, shadowReconciled, DXGI_FORMAT_UNKNOWN, &shadowDiag);
        if (shadowDiag.descReadFailed || shadowDiag.unsupportedOnDevice) {
            return false;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC clampedShadowDesc{};
        shadowUavDesc = ClampUavDescToResource(shadowResource->GetDesc(), shadowUavDesc, clampedShadowDesc);
        ID3D12Resource* effectiveCounter = counterNative;
        if (effectiveCounter &&
            (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
             !shadowUavDesc || shadowUavDesc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
             shadowUavDesc->Buffer.StructureByteStride == 0u ||
             !(effectiveCounter->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
            effectiveCounter = nullptr;
        }
        UINT encodedStride = ViewStride(shadowUavDesc);
        HalfViewReinterpretInfo halfInfo{};
        bool reinterpretedHalf = false;
        if (halfViewOverride && shadowUavDesc != nullptr) {
            if (shadowUavDesc != &clampedShadowDesc) {
                clampedShadowDesc = *shadowUavDesc;
            }
            reinterpretedHalf = TryReinterpretBufferUavForHalfView(clampedShadowDesc, &halfInfo);
            if (reinterpretedHalf) {
                shadowUavDesc = &clampedShadowDesc;
                encodedStride = halfInfo.encodedStride;
            }
        }
        if (effectiveCounter == nullptr && shadowUavDesc != nullptr) {
            if (shadowUavDesc != &clampedShadowDesc) {
                clampedShadowDesc = *shadowUavDesc;
            }
            if (TryConvertStructuredBufferUavToRaw(clampedShadowDesc)) {
                shadowUavDesc = &clampedShadowDesc;
            }
        }
        if (!reinterpretedHalf && dstStaging.ptr != 0u) {
            device_->CreateUnorderedAccessView(shadowResource.Get(), effectiveCounter, shadowUavDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateUnorderedAccessView(shadowResource.Get(), effectiveCounter, shadowUavDesc, dstVis);
        }
        if (writeRawTwin) {
            WriteRawTwinUavToHandles(
                *rawTwinHeap, shadowResource.Get(), shadowUavDesc,
                reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                dstRawVis, outExtraShadowRes, nullptr);
        }
        if (outShadowEntry) {
            *outShadowEntry = BuildUavShadowEntry(
                shadowResource, nativeRes, resDesc,
                rec->useDefaultDesc ? effDesc : &rec->uav, shadowUavDesc);
        }
        outRetainedRes = std::move(shadowResource);
        outRetainedCounter = effectiveCounter;
        outEncodedStride = encodedStride;
        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    if (kind == kCpuMirrorKindDeferredUmaTex) {
        if (!rec->deferredUmaTex) {
            return false;
        }
        DeferredUmaTexMaterializeFn fn = nullptr;
        void* ctx = nullptr;
        if (deferredTexMatFn_.load(std::memory_order_acquire) != nullptr) {
            std::shared_lock texLock(deferredTexMatLock_);
            fn = deferredTexMatFn_.load(std::memory_order_relaxed);
            ctx = deferredTexMatCtx_;
        }
        if (!fn) {
            return false;
        }
        ComPtr<ID3D12Resource> res;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        if (FAILED(fn(ctx, *rec->deferredUmaTex, true, res, srvDesc)) || !res) {
            return false;
        }
        if (dstStaging.ptr != 0u) {
            device_->CreateShaderResourceView(res.Get(), &srvDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateShaderResourceView(res.Get(), &srvDesc, dstVis);
        }
        if (writeRawTwin) {
            CopyNullRawTwinToHandle(*rawTwinHeap, dstRawStaging);
            CopyNullRawTwinToHandle(*rawTwinHeap, dstRawVis);
        }
        outRetainedRes = std::move(res);
        outEncodedStride = 0u;
        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool ScarlettDescriptorBridge::SyncDirectMirroredSlot(Heap& heap, UINT slot, const CpuMirrorToken& tok,
    bool allowForceCbvRestage,
    uint64_t sigOverride,
    uint64_t pendingSeq,
    bool rematerializeIfUninit,
    bool allowDeferredTexCreate,
    uint64_t resolvedTopologyEpoch) const noexcept
{
    if (slot >= heap.LogicalCount() || heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        return false;
    }
    const bool copyVisible = (slot < heap.DirectVisibleCount());
    const uint64_t sig = (sigOverride != 0ull)
        ? sigOverride
        : ((tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull);
    const bool forceCbvRestage = allowForceCbvRestage && (sig != 0ull) && IsRestageableCbvToken(tok);
    const bool isCbvTok =
        (sig != 0ull && tok.magic == kCpuMirrorTokenMagic &&
         UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv);
    std::atomic<uint64_t>* sigs = heap.EnsureLastSyncedTokenSigs();
    if (sigs && slot < heap.lastSyncedTokenSigCount_) {
        const bool slotStillNative =
            !rematerializeIfUninit || (sig == 0ull) ||
            heap.initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
        if (!forceCbvRestage && slotStillNative) {
            const uint64_t curSig = sigs[slot].load(std::memory_order_acquire);
            if (curSig == sig ||
                (isCbvTok && curSig != 0ull &&
                 curSig != ComputeFailedTokenSig(sig) && curSig != ComputeEvictedTokenSig(sig) &&
                 (curSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                return false;
            }
        }
    } else if (sig == 0ull) {
        return false;
    }
    const uint64_t topologyEpoch = resolvedTopologyEpoch != 0ull ? resolvedTopologyEpoch :
        vaTopologyEpoch_.load(std::memory_order_acquire);
    CpuMirrorToken effectiveTok = tok;
    const uint64_t effectivePendingSeq =
        (pendingSeq != 0ull) ? pendingSeq : (IsPendingRawToken(tok) ? tok.view.reserved : 0ull);
    if (IsPendingRawToken(tok)) {
        CpuMirrorToken resolved{};
        if (ResolvePendingRawToken(tok, allowDeferredTexCreate, resolved, nullptr)) {
            effectiveTok = resolved;
        } else if (!allowDeferredTexCreate) {
            // Pending raw view not yet resolved and materialization is disallowed:
            // skip without overwriting the slot with NULL or marking it failed.
            return false;
        } else {
            effectiveTok = CpuMirrorToken{};
        }
    }
    const bool effectiveValid = (effectiveTok.magic == kCpuMirrorTokenMagic);
    // Pre-materialize deferred UMA textures AND lazy SRV/UAV resources OUTSIDE
    // heap.ViewStripe(slot).mutex so any proactive VRAM eviction callback
    // (-> ForgetMirroredResource -> PurgeNativeViewResource) never contends on
    // or re-enters the stripe lock during resource allocation.
    const uint8_t effKind = effectiveValid ? UnpackKind(effectiveTok.kindAndGen) : 0u;
    const uint32_t effGen = effectiveValid ? UnpackGen(effectiveTok.kindAndGen) : 0u;
    const bool isDeferredUmaTex = (effectiveValid && effKind == kCpuMirrorKindDeferredUmaTex);
    ComPtr<ID3D12Resource> preMatDeferredRes;
    D3D12_SHADER_RESOURCE_VIEW_DESC preMatDeferredSrv{};
    UINT64 deferredTitleAddr = 0ull;
    bool preMatDeferredOk = false;
    if (isDeferredUmaTex) {
        preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
            effectiveTok, preMatDeferredRes, preMatDeferredSrv,
            &deferredTitleAddr, allowDeferredTexCreate);
        if (!preMatDeferredOk && !allowDeferredTexCreate) {
            return false;
        }
        if (deferredTitleAddr != 0ull) {
            TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, effectivePendingSeq, sig);
        }
    }
    ComPtr<ScarlettResource> preMatLazyKeep;
    ComPtr<ScarlettResource> preMatLazyCounterKeep;
    if (effectiveValid && effGen != 0u &&
        (effKind == kCpuMirrorKindLazySrv || effKind == kCpuMirrorKindLazyUav)) {
        if (CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
            if (const auto rec = store->Lookup(effectiveTok.view.recordId, effGen);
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
    bool synced = true;
    {
        std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
        CpuMirrorToken currentToken{};
        if (!ReadCpuMirrorSlotToken(heap, slot, currentToken) ||
            (currentToken.magic == kCpuMirrorTokenMagic
                ? ComputeCpuMirrorTokenSig(currentToken) : 0ull) != sig) {
            return false;
        }
        // Deferred and pending views are resolved outside the stripe. If the VA
        // topology changed during that work, retry instead of publishing the old backing.
        if ((isDeferredUmaTex || effectivePendingSeq != 0ull) &&
            vaTopologyEpoch_.load(std::memory_order_acquire) != topologyEpoch) {
            if (copyVisible) {
                heap.EnqueueVaRebindDirtySlot(slot);
            }
            return false;
        }
        const uint64_t lockedSig = sigs && slot < heap.lastSyncedTokenSigCount_
            ? sigs[slot].load(std::memory_order_acquire) : 0ull;
        const bool wasEvicted = sig != 0ull && lockedSig == ComputeEvictedTokenSig(sig);
        if (sigs && slot < heap.lastSyncedTokenSigCount_) {
            const bool slotStillNativeLocked =
                !rematerializeIfUninit || (sig == 0ull) ||
                heap.initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
            if (!forceCbvRestage && slotStillNativeLocked) {
                if (lockedSig == sig ||
                    (isCbvTok && lockedSig != 0ull &&
                     lockedSig != ComputeFailedTokenSig(sig) && !wasEvicted &&
                     (lockedSig & kCbvBaseSigMask) == (sig & kCbvBaseSigMask))) {
                    return false;
                }
            }
        }
        if (wasEvicted && (!effectiveValid || (isDeferredUmaTex && !preMatDeferredOk))) {
            // The cold slot is already null. Keep its retry marker until an
            // actual resource is available, even if today's table lookup failed.
            return false;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis = copyVisible
            ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
            : D3D12_CPU_DESCRIPTOR_HANDLE{};
        const auto clearStaleUavShadowLocked = [&]() noexcept {
            if (heap.HasMetaBit(slot) &&
                heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                std::unique_lock heapLock(heap.heapMutex_);
                heap.EraseUavShadowAndRefreshMetaLocked(slot);
            }
        };
        if (!effectiveValid) {
            if (heap.nullDescriptor_.ptr != 0u) {
                device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                if (copyVisible) {
                    device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                }
            }
            if (heap.HasRawTwinStaging()) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
            }
            if (copyVisible && heap.HasRawTwinSlot(slot)) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
            }
            clearStaleUavShadowLocked();
            displacedView = ResetNativeViewLocked(heap, slot);
            heap.SetEncodedStride(slot, 0u);
            heap.initialized_[slot].store(Heap::kSlotStateUninitialized, std::memory_order_release);
            // A nonempty token that failed resolution is not a successful null write.
            heap.StoreLastSyncedTokenSig(slot, sig == 0ull ? 0ull : ComputeFailedTokenSig(sig));
            heap.ClearDeferredTexPending(slot);
            cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            ComPtr<ID3D12Resource> retainedRes;
            ComPtr<ID3D12Resource> retainedCounter;
            uint32_t encodedStride = 0u;
            UavShadowEntry shadowEntry{};
            D3D12_SHADER_RESOURCE_VIEW_DESC materializedSrvDesc{};
            bool materializedOk = false;
            if (isDeferredUmaTex) {
                if (preMatDeferredOk && preMatDeferredRes) {
                    if (dstStaging.ptr != 0u) {
                        device_->CreateShaderResourceView(
                            preMatDeferredRes.Get(), &preMatDeferredSrv, dstStaging);
                        if (copyVisible) {
                            device_->CopyDescriptorsSimple(
                                1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        }
                    } else if (copyVisible) {
                        device_->CreateShaderResourceView(
                            preMatDeferredRes.Get(), &preMatDeferredSrv, dstVis);
                    }
                    if (heap.HasRawTwinStaging()) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                    }
                    if (copyVisible && heap.HasRawTwinSlot(slot)) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                    }
                    retainedRes = std::move(preMatDeferredRes);
                    encodedStride = 0u;
                    cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                    materializedOk = true;
                }
            } else {
                const D3D12_CPU_DESCRIPTOR_HANDLE matPrimary = copyVisible ? dstVis : dstStaging;
                const D3D12_CPU_DESCRIPTOR_HANDLE matStaging =
                    copyVisible ? dstStaging : D3D12_CPU_DESCRIPTOR_HANDLE{};
                const D3D12_CPU_DESCRIPTOR_HANDLE rawPrimary = copyVisible
                    ? heap.RawTwinVisibleCpuAt(slot)
                    : heap.RawTwinStagingCpuAt(slot);
                const D3D12_CPU_DESCRIPTOR_HANDLE rawStaging =
                    copyVisible ? heap.RawTwinStagingCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
                const Heap* rawHeap =
                    (rawPrimary.ptr != 0u || rawStaging.ptr != 0u) ? &heap : nullptr;
                if (matPrimary.ptr != 0u) {
                    materializedOk = MaterializeCpuMirrorTokenIntoSlot(
                        effectiveTok, matPrimary, matStaging,
                        retainedRes, retainedCounter, encodedStride, &shadowEntry,
                        &materializedSrvDesc, false, rawHeap, rawPrimary, rawStaging);
                }
            }
            if (materializedOk) {
                if (shadowEntry.shadowResource) {
                    std::unique_lock heapLock(heap.heapMutex_);
                    try {
                        heap.SetUavShadowLocked(slot, std::move(shadowEntry));
                        heap.SetMetaBit(slot);
                    } catch (const std::bad_alloc&) {
                    }
                } else {
                    clearStaleUavShadowLocked();
                }
                if (retainedRes || retainedCounter) {
                    try {
                        auto view = std::make_shared<NativeView>();
                        view->resource = std::move(retainedRes);
                        view->counter = std::move(retainedCounter);
                        const uint8_t kind = UnpackKind(effectiveTok.kindAndGen);
                        view->unordered = (kind == kCpuMirrorKindUav || kind == kCpuMirrorKindLazyUav);
                        if (!view->unordered) {
                            view->srv = isDeferredUmaTex ? preMatDeferredSrv : materializedSrvDesc;
                        }
                        view->key = 0ull;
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
                if (encodedStride != 0u && heap.liveStrideMapped_.load(std::memory_order_acquire) == nullptr) {
                    (void)heap.AcquireLiveStrideBuffer(device_.Get());
                }
                heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                heap.StoreLastSyncedTokenSig(slot, sig, forceCbvRestage);
                heap.ClearDeferredTexPending(slot);
                if (wasEvicted) {
                    d3d12_internal::cmdlist3d::uma_internal::NoteColdBindlessSlotRestored();
                }
                // A direct table/mirror sync can publish the local pending write
                // before the bindless dirty sweep reaches it. Retire that exact
                // write here, never a copied token's source slot or a newer write.
                if (IsPendingRawToken(tok) &&
                    tok.view.recordId == (kPendingRawRecordFlag | slot) &&
                    tok.view.encodedStride == static_cast<uint32_t>(heap.heapId_) &&
                    tok.view.reserved == effectivePendingSeq) {
                    FinishPendingRawNativeSlotLocked(heap, slot, effectivePendingSeq, topologyEpoch);
                }
            } else {
                if (heap.nullDescriptor_.ptr != 0u) {
                    device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                    if (copyVisible) {
                        device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                    }
                }
                if (heap.HasRawTwinStaging()) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                }
                if (copyVisible && heap.HasRawTwinSlot(slot)) {
                    CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                }
                clearStaleUavShadowLocked();
                displacedView = ResetNativeViewLocked(heap, slot);
                heap.SetEncodedStride(slot, 0u);
                heap.initialized_[slot].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                // Preserve a cold marker across a failed on-demand upload. A
                // rolling scan must not turn it into an eager topology retry.
                heap.StoreLastSyncedTokenSig(slot, forceCbvRestage ? 0ull :
                    (wasEvicted ? lockedSig : ComputeFailedTokenSig(sig)));
                heap.ClearDeferredTexPending(slot);
                cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }
    displacedView.reset();
    return synced;
}

} // namespace pc_compat
