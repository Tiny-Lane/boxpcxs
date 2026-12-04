#include "scarlett_page_directory_internal.h"

namespace pc_compat {

using namespace page_dir_detail;

// ============================================================================
// Upload Pipeline: Snapshot Under Short Lock, Record D3D12 Outside Lock
// ============================================================================

bool ScarlettTranslatedPageDirectory::Impl::SnapshotPendingUploadsLocked(
    ID3D12GraphicsCommandList* cmdList,
    bool listStartedCommon,
    bool finishInCommon,
    PendingUploadSnapshot& out)
{
    out = {};
    if (!initialized || !device || !directoryGpuBuffer) {
        return false;
    }

    // 1. Snapshot dirty 64 KiB page-directory chunks (coalesced runs).
    uint32_t dirtyChunks = 0u;
    for (uint64_t word : dirtyDirectoryChunks) {
        dirtyChunks += static_cast<uint32_t>(std::popcount(word));
    }
    if (dirtyChunks != 0u) {
        out.directoryDesc = directoryGpuBuffer->GetDesc();
        out.directoryPayload.Allocate(static_cast<size_t>(uint64_t{dirtyChunks} * kDirectoryChunkBytes));

        uint32_t chunksCopied = 0u;
        uint32_t c = 0u;
        while (c < kDirectoryChunkCount) {
            const bool isDirty =
                ((dirtyDirectoryChunks[c >> 6u] >> (c & 63u)) & 1ull) != 0ull;
            if (!isDirty) {
                ++c;
                continue;
            }
            const uint32_t runStart = c;
            while (c < kDirectoryChunkCount &&
                   (((dirtyDirectoryChunks[c >> 6u] >> (c & 63u)) & 1ull) != 0ull)) {
                ++c;
            }
            const uint32_t runLen = c - runStart;
            const uint64_t byteOffset = uint64_t{runStart} * kDirectoryChunkBytes;
            const uint64_t byteCount = uint64_t{runLen} * kDirectoryChunkBytes;
            const uint64_t uploadOffset = uint64_t{chunksCopied} * kDirectoryChunkBytes;
            for (uint32_t idx = 0u; idx < runLen; ++idx) {
                uint8_t* dst = out.directoryPayload.data() + uploadOffset +
                    uint64_t{idx} * kDirectoryChunkBytes;
                if (const uint8_t* src = directoryShadow.ChunkBytes(runStart + idx)) {
                    std::memcpy(dst, src, kDirectoryChunkBytes);
                } else {
                    std::memset(dst, 0, kDirectoryChunkBytes);
                }
            }
            out.directoryRuns.push_back({byteOffset, uploadOffset, byteCount});
            chunksCopied += runLen;
        }
        dirtyDirectoryChunks.fill(0ull);
        gpuDirectorySynced = (populatedPageCount > 0u);
        ++directorySyncs;
        directoryChunksUploaded += chunksCopied;
    }

    // 2. Snapshot dirty arena DWORD deltas (preserving untouched GPU-written DWORDs).
    if (!dirtyArenaPages.empty()) {
        struct DirtyArenaItem {
            uint32_t arenaIndex = 0u;
            uint32_t offsetInArena = 0u;
            HeldArenaPage* page = nullptr;
        };
        std::vector<DirtyArenaItem> items;
        items.reserve(dirtyArenaPages.size());
        out.pageLeases.reserve(dirtyArenaPages.size());
        for (uint64_t page : dirtyArenaPages) {
            auto& held = heldArenaPages.at(page);
            if (!held.IsInitialDeferred()) {
                if (!held.lifetimeLease) {
                    held.lifetimeLease = std::make_shared<const uint8_t>(uint8_t{0});
                }
                out.pageLeases.push_back(held.lifetimeLease);
                items.push_back(DirtyArenaItem{held.arenaIndex, held.offsetInArena, &held});
            }
        }
        if (!items.empty()) {
            std::sort(items.begin(), items.end(),
                [](const DirtyArenaItem& a, const DirtyArenaItem& b) noexcept {
                    if (a.arenaIndex != b.arenaIndex) {
                        return a.arenaIndex < b.arenaIndex;
                    }
                    return a.offsetInArena < b.offsetInArena;
                });

            uint64_t stagingBytes = 0ull;
            uint32_t lastArenaIdx = UINT32_MAX;
            for (const auto& item : items) {
                const auto& page = *item.page;
                const auto append = [&](uint32_t firstByte, uint32_t byteCount) {
                    const uint64_t dest = uint64_t{item.offsetInArena} + firstByte;
                    if (lastArenaIdx != item.arenaIndex) {
                        lastArenaIdx = item.arenaIndex;
                        const Arena& arena = arenas[item.arenaIndex];
                        const D3D12_RESOURCE_STATES beforeState =
                            (!listStartedCommon &&
                             cmdList != nullptr &&
                             arena.lastStateCmdList == cmdList &&
                             arena.lastStateFrame == currentFrame)
                                ? arena.currentState
                                : D3D12_RESOURCE_STATE_COMMON;
                        out.touchedArenas.push_back({item.arenaIndex, arena.gpuBuffer, beforeState});
                    }
                    if (!out.arenaSpans.empty() &&
                        out.arenaSpans.back().arenaIndex == item.arenaIndex &&
                        out.arenaSpans.back().destination + out.arenaSpans.back().byteCount == dest) {
                        out.arenaSpans.back().byteCount += byteCount;
                    } else {
                        out.arenaSpans.push_back({item.arenaIndex, dest, stagingBytes, byteCount});
                    }
                    stagingBytes += byteCount;
                };
                if (page.IsNeverUploaded()) {
                    append(0u, kPageBytes);
                    continue;
                }
                for (uint32_t wordIndex = 0u; wordIndex < page.dirtyDwords.size(); ++wordIndex) {
                    uint64_t bits = page.dirtyDwords[wordIndex];
                    while (bits != 0u) {
                        const auto start = static_cast<uint32_t>(std::countr_zero(bits));
                        const auto count = static_cast<uint32_t>(std::countr_one(bits >> start));
                        const uint32_t dword = wordIndex * HeldArenaPage::kDirtyWordBits + start;
                        append(dword * sizeof(uint32_t), count * sizeof(uint32_t));
                        const uint32_t end = start + count;
                        bits = (end == HeldArenaPage::kDirtyWordBits) ? 0u : ((bits >> end) << end);
                    }
                }
            }

            if (stagingBytes != 0ull) {
                out.arenaPayload.Allocate(static_cast<size_t>(stagingBytes));
                // GPU destinations remain coalesced, but CPU baselines
                // may occupy shared or relocated mirror slots. Walk the
                // same sorted dirty pages to gather each span exactly.
                size_t itemIndex = 0u;
                for (const auto& span : out.arenaSpans) {
                    uint64_t copied = 0ull;
                    while (copied < span.byteCount) {
                        const uint64_t dest = span.destination + copied;
                        while (itemIndex < items.size() &&
                            (items[itemIndex].arenaIndex < span.arenaIndex ||
                             (items[itemIndex].arenaIndex == span.arenaIndex &&
                              uint64_t{items[itemIndex].offsetInArena} + kPageBytes <= dest))) {
                            ++itemIndex;
                        }
                        if (itemIndex == items.size() ||
                            items[itemIndex].arenaIndex != span.arenaIndex ||
                            items[itemIndex].offsetInArena > dest) {
                            throw std::logic_error("arena upload span has no CPU baseline");
                        }
                        const auto& item = items[itemIndex];
                        const uint64_t within = dest - item.offsetInArena;
                        const uint64_t count = (std::min)(span.byteCount - copied, kPageBytes - within);
                        std::memcpy(out.arenaPayload.data() + span.stagingOffset + copied,
                            ArenaMirrorDataLocked(item.page->mirrorSlot) + within,
                            static_cast<size_t>(count));
                        copied += count;
                    }
                }
                const D3D12_RESOURCE_STATES afterState = finishInCommon
                    ? D3D12_RESOURCE_STATE_COMMON
                    : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                for (const auto& touched : out.touchedArenas) {
                    Arena& arena = arenas[touched.arenaIndex];
                    arena.currentState = afterState;
                    arena.lastStateCmdList = finishInCommon ? nullptr : cmdList;
                    arena.lastStateFrame = finishInCommon ? UINT64_MAX : currentFrame;
                }
                out.uploadedArenaPages = items.size();
                arenaPageUploads += items.size();
            }

            for (const auto& item : items) {
                item.page->dirtyIndex = SIZE_MAX;
                item.page->MarkUploadedActive();
                item.page->dirtyDwords.fill(0ull);
            }
        }

        // Compact remaining deferred pages in place.
        size_t retained = 0u;
        for (uint64_t page : dirtyArenaPages) {
            auto& held = heldArenaPages.at(page);
            if (held.IsInitialDeferred()) {
                held.dirtyIndex = retained;
                dirtyArenaPages[retained++] = page;
            }
        }
        dirtyArenaPages.resize(retained);
    }

    hasDirtyGpuWorkAtomic.store(!dirtyArenaPages.empty(), std::memory_order_release);

    if (!out.HasWork()) {
        return false;
    }
    out.device = device;
    out.directoryGpuBuffer = directoryGpuBuffer;
    out.faultBuffer = faultBuffer;
    return true;
}

HRESULT ScarlettTranslatedPageDirectory::Impl::RecordUploadSnapshotToCommandList(
    PendingUploadSnapshot& snapshot,
    ID3D12GraphicsCommandList* cmdList,
    D3D12_COMMAND_LIST_TYPE listType,
    bool finishInCommon,
    D3D12_RESOURCE_STATES* inoutDirectoryState,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outRetainedResources,
    std::vector<Microsoft::WRL::ComPtr<IUnknown>>* outLeaseHolders) noexcept
try
{
    if (!cmdList || !snapshot.device) {
        return E_INVALIDARG;
    }
    const D3D12_RANGE noRead{0u, 0u};
    // Match uploadStagingPool maxEntryBytes (8 MiB) so large arena/directory bursts
    // always reuse pooled persistently-mapped staging slabs instead of creating and
    // retiring unpooled multi-tens-of-MiB UPLOAD resources.
    constexpr uint64_t kMaxStageChunkBytes = kUploadStageChunkBytes;

    struct ChunkCopyOp {
        ID3D12Resource* dstBuffer = nullptr;
        uint64_t dstOffset = 0ull;
        uint64_t localStageOffset = 0ull;
        uint64_t byteCount = 0ull;
    };
    auto flushStageChunk = [&](RawByteBuffer& payload,
                               uint64_t payloadOffset,
                               uint64_t chunkBytes,
                               std::vector<ChunkCopyOp>& ops) -> HRESULT {
        if (chunkBytes == 0ull || ops.empty()) {
            ops.clear();
            return S_OK;
        }
        pool_core::PooledBufferRecycler::AcquiredBuffer stage{};
        const HRESULT hr = uploadStagingPool.Acquire(
            snapshot.device.Get(), chunkBytes, stage);
        if (FAILED(hr) || !stage.resource || !stage.mapped) {
            return FAILED(hr) ? hr : E_OUTOFMEMORY;
        }
        std::memcpy(
            stage.mapped,
            payload.data() + payloadOffset,
            static_cast<size_t>(chunkBytes));
        // GPU staging now owns these bytes. Release the CPU-side commit before
        // allocating another staging slab, while keeping all remaining bytes immutable.
        const size_t released = payload.ReleaseConsumedPrefix(
            static_cast<size_t>(payloadOffset + chunkBytes));
        if (released) uploadSnapshotDecommittedBytes.fetch_add(released, std::memory_order_relaxed);
        if (!stage.pooled) {
            stage.resource->Unmap(0u, &noRead);
        }
        for (const auto& op : ops) {
            cmdList->CopyBufferRegion(
                op.dstBuffer,
                op.dstOffset,
                stage.resource.Get(),
                op.localStageOffset,
                op.byteCount);
        }
        outRetainedResources.push_back(stage.resource);
        if (outLeaseHolders && stage.lease) {
            outLeaseHolders->push_back(stage.lease);
        }
        ops.clear();
        return S_OK;
    };

    // 1. Directory chunk upload.
    if (!snapshot.directoryRuns.empty() && !snapshot.directoryPayload.empty()) {
        outRetainedResources.push_back(snapshot.directoryGpuBuffer);
        if (snapshot.faultBuffer) {
            outRetainedResources.push_back(snapshot.faultBuffer);
        }

        const D3D12_RESOURCE_STATES finalState = finishInCommon
            ? D3D12_RESOURCE_STATE_COMMON
            : (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE)
                ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                : (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const D3D12_RESOURCE_STATES beforeState =
            inoutDirectoryState ? *inoutDirectoryState : D3D12_RESOURCE_STATE_COMMON;

        if (beforeState != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER toDest{};
            toDest.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toDest.Transition.pResource = snapshot.directoryGpuBuffer.Get();
            toDest.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toDest.Transition.StateBefore = beforeState;
            toDest.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            cmdList->ResourceBarrier(1u, &toDest);
        }
        std::vector<ChunkCopyOp> dirChunkOps;
        dirChunkOps.reserve(snapshot.directoryRuns.size());
        uint64_t dirChunkPayloadOff = 0ull;
        uint64_t dirChunkBytes = 0ull;
        for (const auto& run : snapshot.directoryRuns) {
            uint64_t runDone = 0ull;
            while (runDone < run.byteCount) {
                if (dirChunkBytes == kMaxStageChunkBytes) {
                    const HRESULT flushHr = flushStageChunk(
                        snapshot.directoryPayload, dirChunkPayloadOff, dirChunkBytes, dirChunkOps);
                    if (FAILED(flushHr)) {
                        return flushHr;
                    }
                    dirChunkPayloadOff += dirChunkBytes;
                    dirChunkBytes = 0ull;
                }
                const uint64_t curPayloadOff = run.uploadOffset + runDone;
                if (dirChunkBytes != 0ull && curPayloadOff != dirChunkPayloadOff + dirChunkBytes) {
                    const HRESULT flushHr = flushStageChunk(
                        snapshot.directoryPayload, dirChunkPayloadOff, dirChunkBytes, dirChunkOps);
                    if (FAILED(flushHr)) {
                        return flushHr;
                    }
                    dirChunkPayloadOff = curPayloadOff;
                    dirChunkBytes = 0ull;
                } else if (dirChunkBytes == 0ull) {
                    dirChunkPayloadOff = curPayloadOff;
                }
                const uint64_t slice = (std::min)(kMaxStageChunkBytes - dirChunkBytes, run.byteCount - runDone);
                dirChunkOps.push_back({
                    snapshot.directoryGpuBuffer.Get(),
                    run.byteOffset + runDone,
                    dirChunkBytes,
                    slice});
                dirChunkBytes += slice;
                runDone += slice;
            }
        }
        if (dirChunkBytes != 0ull) {
            const HRESULT flushHr = flushStageChunk(
                snapshot.directoryPayload, dirChunkPayloadOff, dirChunkBytes, dirChunkOps);
            if (FAILED(flushHr)) {
                return flushHr;
            }
        }
        D3D12_RESOURCE_BARRIER toRead{};
        toRead.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRead.Transition.pResource = snapshot.directoryGpuBuffer.Get();
        toRead.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toRead.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        toRead.Transition.StateAfter = finalState;
        cmdList->ResourceBarrier(1u, &toRead);
        if (inoutDirectoryState) {
            *inoutDirectoryState = finalState;
        }
    }

    // 2. Arena delta upload.
    if (!snapshot.arenaSpans.empty() && !snapshot.arenaPayload.empty()) {
        // Build lookup from arenaIndex -> gpuBuffer via touchedArenas (sorted by arenaIndex).
        std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
        preBarriers.reserve(snapshot.touchedArenas.size());
        for (const auto& touched : snapshot.touchedArenas) {
            if (touched.beforeState != D3D12_RESOURCE_STATE_COPY_DEST) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = touched.gpuBuffer.Get();
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = touched.beforeState;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                preBarriers.push_back(b);
            }
        }
        if (!preBarriers.empty()) {
            cmdList->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());
        }

        std::vector<ChunkCopyOp> arenaChunkOps;
        arenaChunkOps.reserve(snapshot.arenaSpans.size());
        size_t touchedCursor = 0u;
        uint64_t arenaChunkPayloadOff = 0ull;
        uint64_t arenaChunkBytes = 0ull;
        for (const auto& span : snapshot.arenaSpans) {
            while (touchedCursor < snapshot.touchedArenas.size() &&
                   snapshot.touchedArenas[touchedCursor].arenaIndex != span.arenaIndex) {
                ++touchedCursor;
            }
            if (touchedCursor >= snapshot.touchedArenas.size()) {
                continue;
            }
            ID3D12Resource* const dstBuffer = snapshot.touchedArenas[touchedCursor].gpuBuffer.Get();
            uint64_t spanDone = 0ull;
            while (spanDone < span.byteCount) {
                if (arenaChunkBytes == kMaxStageChunkBytes) {
                    const HRESULT flushHr = flushStageChunk(
                        snapshot.arenaPayload, arenaChunkPayloadOff, arenaChunkBytes, arenaChunkOps);
                    if (FAILED(flushHr)) {
                        return flushHr;
                    }
                    arenaChunkPayloadOff += arenaChunkBytes;
                    arenaChunkBytes = 0ull;
                }
                const uint64_t curPayloadOff = span.stagingOffset + spanDone;
                if (arenaChunkBytes != 0ull && curPayloadOff != arenaChunkPayloadOff + arenaChunkBytes) {
                    const HRESULT flushHr = flushStageChunk(
                        snapshot.arenaPayload, arenaChunkPayloadOff, arenaChunkBytes, arenaChunkOps);
                    if (FAILED(flushHr)) {
                        return flushHr;
                    }
                    arenaChunkPayloadOff = curPayloadOff;
                    arenaChunkBytes = 0ull;
                } else if (arenaChunkBytes == 0ull) {
                    arenaChunkPayloadOff = curPayloadOff;
                }
                const uint64_t slice = (std::min)(kMaxStageChunkBytes - arenaChunkBytes, span.byteCount - spanDone);
                arenaChunkOps.push_back({
                    dstBuffer,
                    span.destination + spanDone,
                    arenaChunkBytes,
                    slice});
                arenaChunkBytes += slice;
                spanDone += slice;
            }
        }
        if (arenaChunkBytes != 0ull) {
            const HRESULT flushHr = flushStageChunk(
                snapshot.arenaPayload, arenaChunkPayloadOff, arenaChunkBytes, arenaChunkOps);
            if (FAILED(flushHr)) {
                return flushHr;
            }
        }

        const D3D12_RESOURCE_STATES postState = finishInCommon
            ? D3D12_RESOURCE_STATE_COMMON
            : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
        postBarriers.reserve(snapshot.touchedArenas.size());
        for (const auto& touched : snapshot.touchedArenas) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = touched.gpuBuffer.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = postState;
            postBarriers.push_back(b);
            outRetainedResources.push_back(touched.gpuBuffer);
        }
        if (!postBarriers.empty()) {
            cmdList->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());
        }
    }

    // Retain every snapshotted arena page's lifetime lease through command-list
    // recording and GPU fence retirement so slots cannot be reclaimed in flight.
    if (!snapshot.pageLeases.empty() && outLeaseHolders) {
        auto holder = Microsoft::WRL::Make<PageLeaseHolder>(snapshot.pageLeases);
        if (!holder) {
            return E_OUTOFMEMORY;
        }
        outLeaseHolders->push_back(std::move(holder));
    }

    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT ScarlettTranslatedPageDirectory::Impl::RecordSyncLocked(
    ID3D12GraphicsCommandList* cmdList,
    D3D12_COMMAND_LIST_TYPE listType,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* transferKeepAlive,
    D3D12_RESOURCE_STATES* inoutDirectoryState,
    bool finishInCommon)
{
    if (!initialized || !cmdList || !device) {
        return E_INVALIDARG;
    }
    const bool listStartedCommon =
        (!inoutDirectoryState || *inoutDirectoryState == D3D12_RESOURCE_STATE_COMMON);
    PendingUploadSnapshot snapshot;
    if (!SnapshotPendingUploadsLocked(cmdList, listStartedCommon, finishInCommon, snapshot)) {
        return S_OK;
    }
    auto& retainDest = transferKeepAlive ? *transferKeepAlive : internalUploadRetain;
    const HRESULT hr = RecordUploadSnapshotToCommandList(
        snapshot, cmdList, listType, finishInCommon, inoutDirectoryState, retainDest);
    if (FAILED(hr)) {
        submissionSyncFailed.store(true, std::memory_order_release);
    }
    return hr;
}

HRESULT ScarlettTranslatedPageDirectory::Impl::PrepareSubmissionUploadImpl(
    D3D12_COMMAND_LIST_TYPE type,
    SubmissionUpload& upload,
    const std::unordered_set<uint64_t>* referencedArenaPages,
    std::span<RecordingReferences* const> recordings,
    bool retainNativeBackings)
{
    upload = {};
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        type != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return E_INVALIDARG;
    }
    if (submissionSyncFailed.load(std::memory_order_acquire)) {
        return E_FAIL;
    }
    if (!retainNativeBackings && recordings.empty() &&
        (!referencedArenaPages || referencedArenaPages->empty()) &&
        !hasDirtyGpuWorkAtomic.load(std::memory_order_acquire)) {
        return S_FALSE;
    }

    const uint64_t lockWaitStart = QpcNow();
    std::unique_lock<std::mutex> lock(mutex);
    arenaLockWaitUs += QpcDeltaUs(lockWaitStart, QpcNow());
    if (!initialized || shuttingDown || !device) {
        return E_NOT_VALID_STATE;
    }

    ReapNativeDescriptorRetirementsLocked();
    if (retainNativeBackings) {
        // Even a clean directory can be read by this submission. Retain its
        // native epoch independently of whether an upload list is required.
        upload.nativeLifetime = nativeSubmissionEpoch;
    }

    uint32_t submissionRoArmBudget = 2048u;
    bool hasExplicitReferenceSet = (referencedArenaPages != nullptr);

    // Numeric references have no recording lease of their own. Protect them
    // from eviction while a late packed source is mapped in the same submission.
    std::vector<std::shared_ptr<const void>> explicitLeases;
    if (!recordings.empty() && referencedArenaPages) {
        explicitLeases.reserve(referencedArenaPages->size());
        for (const uint64_t page : *referencedArenaPages) {
            const auto it = heldArenaPages.find(page);
            if (it == heldArenaPages.end()) {
                return E_NOT_VALID_STATE;
            }
            if (!it->second.lifetimeLease) {
                it->second.lifetimeLease = std::make_shared<const uint8_t>(uint8_t{0});
            }
            explicitLeases.push_back(it->second.lifetimeLease);
        }
    }

    // Phase 1: Revalidate late packed BLAS sources outside the lock and map
    // newly arrived pages before refreshing all pending + referenced pages.
    if (!recordings.empty()) {
        struct PackedCandidate {
            RecordingReferences* refs = nullptr;
            uint64_t address = 0ull;
            uint64_t size = 0ull;
            uint64_t headerQword = 0ull;
        };
        std::vector<PackedCandidate> packedCandidates;
        for (auto* refs : recordings) {
            if (!refs) {
                continue;
            }
            hasExplicitReferenceSet = true;
            for (const auto& candidate : refs->packedSourceCandidates) {
                const uint64_t address = candidate.first;
                const uint64_t page = address >> kPageShift;
                if (IsNativeTitlePageLocked(page)) {
                    continue;
                }
                packedCandidates.push_back({refs, address, 0ull, 0ull});
            }
        }
        if (!packedCandidates.empty()) {
            {
                ScopedUnlockedOp unlocked(*this, lock);
                if (!unlocked.Active()) {
                    return E_NOT_VALID_STATE;
                }
                for (auto& cand : packedCandidates) {
                    const auto hdr = ProbePackedSourceUnlocked(cand.address);
                    cand.size = hdr.valid ? hdr.byteLength : 0ull;
                    cand.headerQword = hdr.valid ? hdr.rawHeader : 0ull;
                }
            }
            if (!initialized || shuttingDown) {
                return E_NOT_VALID_STATE;
            }
            for (const auto& cand : packedCandidates) {
                if (cand.size == 0ull) {
                    continue;
                }
                const uint64_t page = cand.address >> kPageShift;
                if (IsNativeTitlePageLocked(page)) {
                    continue;
                }
                const HRESULT mapHr = MapPackedSource(
                    lock, cand.address, cand.size, cand.refs, true, &submissionRoArmBudget,
                    cand.headerQword, /*submissionForceWhole=*/true);
                if (FAILED(mapHr)) {
                    sync_diag::Note(
                        sync_diag::ArenaFailure, page, 6, cand.size, static_cast<DWORD>(mapHr));
                    // No upload snapshot has been consumed. Any pages mapped
                    // before the failure remain pending for a later attempt.
                    return mapHr;
                }
            }
        }
        for (auto* refs : recordings) {
            if (!refs) {
                continue;
            }
            for (auto* heap : refs->heaps) {
                if (!BuildBindingForHeapLocked(heap).ready) {
                    return E_NOT_VALID_STATE;
                }
            }
        }
    }

    // Drain any mid-frame GPU page faults that landed since the last submission
    // so newly faulted pages upload in this submission's prologue immediately.
    if (currentFrame != UINT64_MAX &&
        frameFaultPagesServiced < config.maxFaultPagesPerFrame &&
        (faultBacklog.Size() > 0u || HasMappedFaultEntriesLocked())) {
        ServiceFaultPagesLocked(lock, currentFrame, submissionRoArmBudget);
        if (!initialized || shuttingDown) {
            return E_NOT_VALID_STATE;
        }
    }

    // Phase 2: Build out-of-lock sample jobs for all pending dirty pages and
    // referenced clean pages, deduplicating across multiple recordings in O(1)
    // via monotonic submitSequence without heap-allocating temporary sets.
    std::vector<PageSampleJob> workList;
    size_t reserveCount = dirtyArenaPages.size() +
        (referencedArenaPages ? referencedArenaPages->size() : 0u);
    for (auto* refs : recordings) {
        if (refs) {
            reserveCount += refs->pages.size();
        }
    }
    workList.reserve(reserveCount);

    auto& readOnlyPageGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    const uint64_t curXmemGen = mapped_identity::MappingGeneration();
    const uint64_t nowMs = GetTickCount64();
    const uint64_t curSubmitSeq = ++submitSequence;

    const auto enqueuePage = [&](uint64_t page, HeldArenaPage& held, bool required,
                                 unsigned int diagnosticStage) {
        if (!required && held.IsInitialDeferred() && nowMs < held.retryReadAfterMs) {
            return;
        }
        held.lastTouchedFrame = currentFrame;
        if (IsHeldRoGuardFastCleanLocked(page, held, readOnlyPageGuard, curXmemGen)) {
            ++arenaGuardCleanSkips;
            ++arenaGuardFastGenSkips;
            ++arenaSubmitRefreshPages;
            held.lastLookedFrame = currentFrame;
            held.failedReadFrame = UINT64_MAX;
            held.retryReadAfterMs = 0ull;
            return;
        }
        workList.push_back(BuildPageSampleJobLocked(
            page, held, currentFrame, /*submissionInitialRefresh=*/true, required, diagnosticStage));
    };

    // Enqueue explicit required referenced pages first (O(1) dedup across
    // multiple recordings + referencedArenaPages via held.lastSubmitSeq).
    auto enqueueRequiredRef = [&](uint64_t page) -> bool {
        const auto it = heldArenaPages.find(page);
        if (it == heldArenaPages.end()) {
            return false;
        }
        HeldArenaPage& held = it->second;
        if (held.lastSubmitSeq == curSubmitSeq) {
            return true;
        }
        held.lastSubmitSeq = curSubmitSeq;
        enqueuePage(page, held, /*required=*/true, held.IsDirtyForGpuUpload() ? 1u : 2u);
        return true;
    };
    for (auto* refs : recordings) {
        if (!refs) {
            continue;
        }
        for (const auto& [page, lease] : refs->pages) {
            if (!enqueueRequiredRef(page)) {
                return E_NOT_VALID_STATE;
            }
        }
    }
    if (referencedArenaPages) {
        for (const uint64_t page : *referencedArenaPages) {
            if (!enqueueRequiredRef(page)) {
                return E_NOT_VALID_STATE;
            }
        }
    }
    // Enqueue any remaining pending dirty arena pages not already visited above.
    const bool dirtyPagesAreRequired = !hasExplicitReferenceSet;
    for (const uint64_t page : dirtyArenaPages) {
        const auto it = heldArenaPages.find(page);
        if (it != heldArenaPages.end() &&
            it->second.lastSubmitSeq != curSubmitSeq &&
            it->second.IsDirtyForGpuUpload()) {
            it->second.lastSubmitSeq = curSubmitSeq;
            enqueuePage(page, it->second, dirtyPagesAreRequired, 1u);
        }
    }

    // Run all OS syscalls and 64 KiB CPU memory reads completely outside mutex
    // through the single authoritative sample-validate-retry batch pipeline.
    const SampleBatchResult batchResult = ExecuteArenaSampleBatch(
        lock, std::move(workList), currentFrame, /*submissionMode=*/true, &submissionRoArmBudget);
    if (FAILED(batchResult.hr)) {
        return batchResult.hr;
    }

    if (submissionSyncFailed.load(std::memory_order_acquire)) {
        return E_FAIL;
    }
    if (!hasDirtyGpuWorkAtomic.load(std::memory_order_relaxed)) {
        return S_FALSE;
    }
    const bool readyDirectory = std::any_of(
        dirtyDirectoryChunks.begin(), dirtyDirectoryChunks.end(),
        [](uint64_t word) noexcept { return word != 0ull; });
    const bool readyArena = std::any_of(
        dirtyArenaPages.begin(), dirtyArenaPages.end(),
        [&](uint64_t page) { return !heldArenaPages.at(page).IsInitialDeferred(); });
    if (!readyDirectory && !readyArena) {
        return S_FALSE;
    }

    // Phase 3: Snapshot pending dirty bytes under short lock, then build and
    // record the D3D12 upload prologue completely outside the directory mutex.
    try {
        const uint64_t syncStart = QpcNow();
        PendingUploadSnapshot snapshot;
        if (!SnapshotPendingUploadsLocked(nullptr, /*listStartedCommon=*/true, /*finishInCommon=*/true, snapshot)) {
            return S_FALSE;
        }

        HRESULT hr = S_OK;
        {
            ScopedUnlockedOp unlocked(*this, lock);
            if (!unlocked.Active()) {
                submissionSyncFailed.store(true, std::memory_order_release);
                return E_NOT_VALID_STATE;
            }
            Microsoft::WRL::ComPtr<pool_core::ResourcePoolLeaseToken> recorderLease;
            hr = transferRecorderPool.Acquire(
                snapshot.device.Get(), type, upload.allocator, upload.list, recorderLease);
            if (SUCCEEDED(hr)) {
                D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
                hr = RecordUploadSnapshotToCommandList(
                    snapshot, upload.list.Get(), type, /*finishInCommon=*/true,
                    &state, upload.resources, &upload.leaseHolders);
            }
            if (SUCCEEDED(hr)) {
                hr = upload.list->Close();
                if (SUCCEEDED(hr) && recorderLease) {
                    recorderLease->MarkClosed(true);
                    upload.leaseHolders.push_back(std::move(recorderLease));
                }
            }
        }
        arenaSyncRecordUs += QpcDeltaUs(syncStart, QpcNow());
        if (FAILED(hr)) {
            submissionSyncFailed.store(true, std::memory_order_release);
            return hr;
        }

        upload.keepAlive.reserve(upload.resources.size() + upload.leaseHolders.size() + 1u);
        upload.keepAlive.push_back(upload.allocator.Get());
        for (const auto& resource : upload.resources) {
            upload.keepAlive.push_back(resource.Get());
        }
        for (const auto& lease : upload.leaseHolders) {
            upload.keepAlive.push_back(lease.Get());
        }
        return S_OK;
    } catch (...) {
        // The snapshot can consume pending directory or arena deltas before
        // the command list is ready. Fail closed once this phase has started.
        submissionSyncFailed.store(true, std::memory_order_release);
        throw;
    }
}

// ============================================================================
// Readback Pipeline: Prepare Slabs & Command Lists Outside Lock
// ============================================================================

HRESULT ScarlettTranslatedPageDirectory::Impl::PrepareArenaReadbackImpl(
    D3D12_COMMAND_LIST_TYPE type,
    const std::unordered_set<uint64_t>& pages,
    ArenaReadbackBatch& batch)
{
    batch = {};
    if (pages.empty()) {
        return S_FALSE;
    }
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        type != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return E_INVALIDARG;
    }
    if (submissionSyncFailed.load(std::memory_order_acquire)) {
        return E_FAIL;
    }

    struct ReadbackPageCandidate {
        uint64_t page = 0ull;
        uint64_t pageStart = 0ull;
        uint32_t offsetInArena = 0u;
        uint64_t physicalPfn = 0ull;
        uint64_t mappingRevision = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> gpuBuffer;
        std::shared_ptr<const void> lifetimeLease;
        mapped_identity::PageIdentity liveIdentity{};
    };

    Microsoft::WRL::ComPtr<ID3D12Device> localDevice;
    std::vector<ReadbackPageCandidate> candidates;
    std::unique_lock<std::mutex> lock(mutex);
    if (!initialized || shuttingDown || !device) {
        return E_NOT_VALID_STATE;
    }
    localDevice = device;
    candidates.reserve(pages.size());

    for (const uint64_t page : pages) {
        const auto it = heldArenaPages.find(page);
        if (it == heldArenaPages.end()) {
            continue;
        }
        auto& held = it->second;
        if (!held.lifetimeLease) {
            held.lifetimeLease = std::make_shared<const uint8_t>(uint8_t{0});
        }
        ReadbackPageCandidate cand{};
        cand.page = page;
        cand.pageStart = page << kPageShift;
        cand.offsetInArena = held.offsetInArena;
        cand.physicalPfn = held.physicalPfn;
        cand.mappingRevision = held.mappingRevision;
        cand.gpuBuffer = arenas[held.arenaIndex].gpuBuffer;
        cand.lifetimeLease = held.lifetimeLease;
        candidates.push_back(std::move(cand));
    }
    if (candidates.empty()) {
        return S_FALSE;
    }

    // Query live PFN identity for every candidate outside the mutex.
    {
        ScopedUnlockedOp unlocked(*this, lock);
        if (!unlocked.Active()) {
            return E_NOT_VALID_STATE;
        }
        for (auto& cand : candidates) {
            cand.liveIdentity = mapped_identity::QueryPageIdentity(
                cand.pageStart, kPageBytes, TranslateScarlettUmaAlias(cand.pageStart));
        }
    }
    if (!initialized || shuttingDown) {
        return E_NOT_VALID_STATE;
    }

    // Adopt any physical PFN replacement under the lock before capturing.
    for (auto& cand : candidates) {
        if (cand.liveIdentity.kind < 0) {
            sync_diag::Note(
                sync_diag::ArenaFailure, cand.page, 3, cand.physicalPfn, cand.mappingRevision);
            return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
        }
        if (cand.liveIdentity.pfn != cand.physicalPfn) {
            bool complete = false;
            const uint64_t singlePage = cand.page;
            (void)RefreshArenaPagesBatch(lock, {&singlePage, 1u}, currentFrame, true, &complete);
            if (!initialized || shuttingDown) {
                return E_NOT_VALID_STATE;
            }
            const auto it = heldArenaPages.find(cand.page);
            if (!complete || it == heldArenaPages.end()) {
                sync_diag::Note(
                    sync_diag::ArenaFailure, cand.page, 4,
                    cand.physicalPfn, cand.mappingRevision, cand.liveIdentity.pfn);
                return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
            }
            cand.physicalPfn = it->second.physicalPfn;
            cand.mappingRevision = it->second.mappingRevision;
            cand.offsetInArena = it->second.offsetInArena;
            cand.gpuBuffer = arenas[it->second.arenaIndex].gpuBuffer;
            if (!it->second.lifetimeLease) {
                it->second.lifetimeLease = std::make_shared<const uint8_t>(uint8_t{0});
            }
            cand.lifetimeLease = it->second.lifetimeLease;
        }
    }

    // Build readback records, allocate readback slabs, and record before/after
    // command lists completely outside the directory mutex.
    ArenaReadbackBatch next;
    HRESULT outHr = S_OK;
    {
        ScopedUnlockedOp unlocked(*this, lock);
        if (!unlocked.Active()) {
            return E_NOT_VALID_STATE;
        }

        std::vector<uint32_t> offsets;
        offsets.reserve(candidates.size());
        next.records.reserve(candidates.size());

        for (const auto& cand : candidates) {
            PlacedBufferReadback rb{};
            rb.source = cand.gpuBuffer;
            rb.titleBacking = reinterpret_cast<void*>(static_cast<uintptr_t>(cand.pageStart));
            rb.rawArenaBackingBytes = kPageBytes;
            rb.rowBytes = rb.titlePitch = kPageBytes;
            rb.hostFootprint = {0ull, {DXGI_FORMAT_UNKNOWN, kPageBytes, 1u, 1u, kPageBytes}};
            rb.rawArenaMappingRevision = cand.mappingRevision;
            if (!rb.CaptureRawArenaPage(
                    cand.pageStart,
                    cand.liveIdentity.aliasVa,
                    cand.liveIdentity.pfn,
                    cand.liveIdentity.stableMappingGen) ||
                !rb.ValidateRawArenaPhysicalPage(cand.physicalPfn, cand.mappingRevision)) {
                sync_diag::Note(
                    sync_diag::ArenaFailure, cand.page, 5,
                    cand.physicalPfn, cand.mappingRevision, cand.liveIdentity.pfn);
                return HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
            }
            rb.rawArenaLease = cand.lifetimeLease;
            offsets.push_back(cand.offsetInArena);
            next.records.push_back(std::move(rb));
        }

        constexpr size_t kPagesPerSlab = 64u; // at most 8 MiB per resource
        std::vector<Microsoft::WRL::ComPtr<IUnknown>> slabLeases;
        for (size_t first = 0u; first < next.records.size(); first += kPagesPerSlab) {
            const size_t count = (std::min)(kPagesPerSlab, next.records.size() - first);
            pool_core::PooledBufferRecycler::AcquiredBuffer rbSlab{};
            outHr = readbackSlabPool.Acquire(
                localDevice.Get(), 2ull * kPageBytes * count, rbSlab);
            if (FAILED(outHr) || !rbSlab.resource) {
                return FAILED(outHr) ? outHr : E_OUTOFMEMORY;
            }
            if (rbSlab.lease) {
                slabLeases.push_back(rbSlab.lease);
            }
            for (size_t i = 0u; i < count; ++i) {
                auto& rb = next.records[first + i];
                rb.readback = rbSlab.resource;
                rb.compareBeforeOffset = 2ull * kPageBytes * i;
                rb.hostFootprint.Offset = rb.compareBeforeOffset + kPageBytes;
            }
        }

        const auto record = [&](SubmissionUpload& transfer, bool after) -> HRESULT {
            Microsoft::WRL::ComPtr<pool_core::ResourcePoolLeaseToken> recorderLease;
            HRESULT hr = transferRecorderPool.Acquire(
                localDevice.Get(), type, transfer.allocator, transfer.list, recorderLease);
            if (FAILED(hr)) {
                return hr;
            }
            transfer.keepAlive.push_back(transfer.allocator.Get());
            for (const auto& slabLease : slabLeases) {
                transfer.leaseHolders.push_back(slabLease);
                transfer.keepAlive.push_back(slabLease.Get());
            }
            std::unordered_set<ID3D12Resource*> sources;
            std::vector<D3D12_RESOURCE_BARRIER> restore;
            ID3D12Resource* retainedSlab = nullptr;
            for (size_t i = 0u; i < next.records.size(); ++i) {
                const auto& rb = next.records[i];
                if (sources.insert(rb.source.Get()).second) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition = {
                        rb.source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    transfer.list->ResourceBarrier(1u, &b);
                    transfer.resources.push_back(rb.source);
                    transfer.keepAlive.push_back(rb.source.Get());
                    if (!after) {
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        restore.push_back(b);
                    }
                }
                transfer.list->CopyBufferRegion(
                    rb.readback.Get(),
                    after ? rb.hostFootprint.Offset : rb.compareBeforeOffset,
                    rb.source.Get(), offsets[i], kPageBytes);
                if (retainedSlab != rb.readback.Get()) {
                    retainedSlab = rb.readback.Get();
                    transfer.resources.push_back(rb.readback);
                    transfer.keepAlive.push_back(retainedSlab);
                }
            }
            if (!restore.empty()) {
                transfer.list->ResourceBarrier(static_cast<UINT>(restore.size()), restore.data());
            }
            hr = transfer.list->Close();
            if (SUCCEEDED(hr) && recorderLease) {
                recorderLease->MarkClosed(true);
                transfer.leaseHolders.push_back(recorderLease);
                transfer.keepAlive.push_back(recorderLease.Get());
            }
            return hr;
        };

        outHr = record(next.before, false);
        if (SUCCEEDED(outHr)) {
            outHr = record(next.after, true);
        }
    }

    if (FAILED(outHr)) {
        return outHr;
    }
    batch = std::move(next);
    return S_OK;
}

HRESULT ScarlettTranslatedPageDirectory::Impl::PublishArenaReadbackImpl(
    const PlacedBufferReadback& record) noexcept
{
    if (!record.rawArenaLease || record.rawArenaBackingBytes != kPageBytes) {
        return E_INVALIDARG;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (!initialized) {
        return E_NOT_VALID_STATE;
    }
    const uint64_t base = reinterpret_cast<uintptr_t>(record.titleBacking);
    const auto it = heldArenaPages.find(base >> kPageShift);
    if (it == heldArenaPages.end() ||
        it->second.lifetimeLease != record.rawArenaLease ||
        it->second.IsNeverUploaded()) {
        return S_FALSE;
    }
    auto& held = it->second;
    auto& arena = arenas[held.arenaIndex];
    if (!record.ValidateRawArenaPhysicalPage(held.physicalPfn, held.mappingRevision) ||
        arena.gpuBuffer.Get() != record.source.Get() ||
        (base & (kPageBytes - 1u)) != 0ull) {
        return S_FALSE;
    }

    // GPU-origin CPU publications must update the CPU baseline and bump
    // sampleCommitSeq under the directory mutex so concurrent out-of-lock
    // samplers retry instead of re-uploading stale bytes over newer GPU output.
    // Publication can change the historical CPU baseline of this VA.
    // Split a shared baseline before touching title memory; on allocation
    // failure leave the publication retryable and do not alter either VA.
    if (!EnsureWritableArenaMirrorLocked(held)) return E_OUTOFMEMORY;
    struct MirrorUpdate {
        uint64_t base = 0ull;
        uint8_t* mirror = nullptr;
        HeldArenaPage* page = nullptr;
        bool updated = false;
    } update{base, ArenaMirrorDataLocked(held.mirrorSlot), &held, false};

    const HRESULT hr = record.Publish(
        [](void* context, UINT64 address, const std::byte* bytes, size_t count) noexcept {
            auto& target = *static_cast<MirrorUpdate*>(context);
            const size_t offset = static_cast<size_t>(address - target.base);
            if (offset > kPageBytes || count > kPageBytes - offset) {
                return;
            }
            std::memcpy(target.mirror + offset, bytes, count);
            for (size_t dword = offset / sizeof(uint32_t);
                 dword < (offset + count) / sizeof(uint32_t);
                 ++dword) {
                target.page->dirtyDwords[dword / HeldArenaPage::kDirtyWordBits] &=
                    ~(uint64_t{1} << (dword % HeldArenaPage::kDirtyWordBits));
            }
            target.updated = true;
        },
        &update);

    if (update.updated) {
        // Publication disarms RO-guard on the destination range; reflect that
        // in held metadata and advance OCC sequence so concurrent readers resync.
        held.ClearRoGuardState();
        ++held.sampleCommitSeq;
    }
    return hr;
}

// ============================================================================
// Public Transfer & Readback Entrypoints
// ============================================================================

HRESULT ScarlettTranslatedPageDirectory::PrepareSubmissionUpload(
    D3D12_COMMAND_LIST_TYPE type,
    SubmissionUpload& upload,
    const std::unordered_set<uint64_t>* referencedArenaPages,
    std::span<RecordingReferences* const> recordings,
    bool retainNativeBackings) noexcept
try
{
    upload = {};
    if (!impl_) {
        return E_INVALIDARG;
    }
    return impl_->PrepareSubmissionUploadImpl(type, upload, referencedArenaPages, recordings,
                                               retainNativeBackings);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT ScarlettTranslatedPageDirectory::PrepareArenaReadback(
    D3D12_COMMAND_LIST_TYPE type,
    const std::unordered_set<uint64_t>& pages,
    ArenaReadbackBatch& batch) noexcept
try
{
    batch = {};
    if (!impl_) {
        return E_INVALIDARG;
    }
    return impl_->PrepareArenaReadbackImpl(type, pages, batch);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT ScarlettTranslatedPageDirectory::PublishArenaReadback(
    const PlacedBufferReadback& record) noexcept
{
    if (!impl_) {
        return E_INVALIDARG;
    }
    return impl_->PublishArenaReadbackImpl(record);
}

void ScarlettTranslatedPageDirectory::InvalidateSubmissionSync() noexcept
{
    if (impl_) {
        impl_->submissionSyncFailed.store(true, std::memory_order_release);
    }
}

HRESULT ScarlettTranslatedPageDirectory::RecordSync(
    ID3D12GraphicsCommandList* cmdList,
    D3D12_COMMAND_LIST_TYPE listType,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* transferKeepAlive,
    D3D12_RESOURCE_STATES* inoutDirectoryState) noexcept
try
{
    if (!impl_) {
        return E_NOT_VALID_STATE;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->RecordSyncLocked(cmdList, listType, transferKeepAlive, inoutDirectoryState);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT ScarlettTranslatedPageDirectory::RecordFaultReadbackAndClear(
    ID3D12GraphicsCommandList* cmdList,
    D3D12_RESOURCE_STATES* inoutFaultState) noexcept
{
    if (!impl_) {
        return E_NOT_VALID_STATE;
    }
    Impl& m = *impl_;
    std::lock_guard<std::mutex> lock(m.mutex);
    if (!m.initialized || !cmdList || !m.faultBuffer) {
        return E_INVALIDARG;
    }
    if (m.faultBufferCpuMapped || !m.faultReadbackBuffer || !m.faultZeroUploadBuffer) {
        return S_FALSE;
    }
    const D3D12_RESOURCE_STATES beforeState =
        inoutFaultState ? *inoutFaultState : D3D12_RESOURCE_STATE_COMMON;
    if (beforeState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = m.faultBuffer.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = beforeState;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmdList->ResourceBarrier(1u, &b);
    }
    cmdList->CopyBufferRegion(m.faultReadbackBuffer.Get(), 0ull, m.faultBuffer.Get(), 0ull, kFaultBytes);

    D3D12_RESOURCE_BARRIER toDest{};
    toDest.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toDest.Transition.pResource = m.faultBuffer.Get();
    toDest.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    toDest.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    toDest.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    cmdList->ResourceBarrier(1u, &toDest);

    cmdList->CopyBufferRegion(m.faultBuffer.Get(), 0ull, m.faultZeroUploadBuffer.Get(), 0ull, kFaultBytes);

    D3D12_RESOURCE_BARRIER toCommon{};
    toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCommon.Transition.pResource = m.faultBuffer.Get();
    toCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    cmdList->ResourceBarrier(1u, &toCommon);
    if (inoutFaultState) {
        *inoutFaultState = D3D12_RESOURCE_STATE_COMMON;
    }
    return S_OK;
}

} // namespace pc_compat

