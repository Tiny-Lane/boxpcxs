#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace pc_compat {

// A single optional snapshot of native allocations owned by indirect recording.
int FormatIndirectMemoryTelemetry(char* buffer, size_t bufferSize) noexcept;

enum class IndirectArgumentKind : UINT {
    DrawInstanced = 0u, // 4 dwords
    DrawIndexed = 1u,   // 5 dwords
    Dispatch = 2u,      // 3 dwords
    DispatchMesh = 3u,  // 3 dwords
};

// Unified GPU ExecuteIndirect record converter (single batched compute pipeline).
// Converts Xbox indirect records into desktop D3D12 records in device-local scratch
// while keeping source argument and count buffers strictly read-only.
class ScarlettIndirectClampPass final {
public:
    static constexpr UINT kFlagHasCountBuffer = 1u << 0;
    static constexpr UINT kFlagXboxDispatchX = 1u << 1;
    static constexpr UINT kFlagPreservePrefix = 1u << 2;
    static constexpr UINT kFlagXboxMeshX = 1u << 6;
    static constexpr UINT kFlagMeshProbe = 1u << 30;
    static constexpr UINT kXboxDispatchXArgumentBytes = 4u * sizeof(UINT);
    static constexpr UINT kXboxMeshXArgumentBytes = 4u * sizeof(UINT);
    static constexpr UINT kMaxRecordsPerCall = 64u * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    static constexpr UINT kMaxBatchJobs = 256u;
    static constexpr UINT kMaxBatchInputBuffers = 20u;
    static constexpr UINT kMaxBatchTotalRecords = 65536u;
    static constexpr UINT kMaxWalkingWindowRecords = 64u;
    static constexpr UINT kMaxMergedExecRecords = 64u;
    static constexpr UINT kLiveBatchHeaderBytes = 16u;
    static constexpr UINT kLiveBatchJobDescBytes = 64u;
    static constexpr UINT kLiveBatchTableBytes =
        kLiveBatchHeaderBytes + kMaxBatchJobs * kLiveBatchJobDescBytes;
    static constexpr UINT kBudgetBytes = 2u * sizeof(UINT32);
    static constexpr UINT kMeshProbeBytes = kBudgetBytes + 4u * sizeof(UINT32);
    // ResolveQueryData requires an eight-byte aligned destination.
    static constexpr UINT kMeshStatisticsOffset = kMeshProbeBytes;
    static_assert(kMeshStatisticsOffset % 8u == 0u);
    static constexpr UINT kMeshStatisticsBytes =
        kMeshStatisticsOffset + sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);

    static constexpr UINT PayloadSizeBytes(IndirectArgumentKind kind) noexcept
    {
        switch (kind) {
        case IndirectArgumentKind::DrawInstanced: return 16u;
        case IndirectArgumentKind::DrawIndexed:   return 20u;
        case IndirectArgumentKind::Dispatch:      return 12u;
        case IndirectArgumentKind::DispatchMesh:  return 12u;
        }
        return 0u;
    }

    static constexpr UINT SourcePayloadSizeBytes(IndirectArgumentKind kind, UINT flags) noexcept
    {
        if ((flags & kFlagXboxMeshX) != 0u) return kXboxMeshXArgumentBytes;
        if ((flags & kFlagXboxDispatchX) != 0u) return kXboxDispatchXArgumentBytes;
        return PayloadSizeBytes(kind);
    }

    struct KnownBufferInfo {
        UINT64 widthBytes = 0ull;
        UINT64 gpuVa = 0ull;
        bool allowUav = false;
        bool isUploadHeap = false;
        bool valid = false;
    };

    struct Options {
        IndirectArgumentKind kind = IndirectArgumentKind::DrawIndexed;
        UINT strideBytes = 0u;
        UINT payloadOffsetBytes = 0u;
        UINT maxRecords = 0u;
        UINT64 srcArgsOffsetBytes = 0ull;
        UINT64 dstArgsOffsetBytes = 0ull;
        UINT flags = 0u;
        UINT64 countOffsetBytes = 0ull;
        bool writeCountToScratch = false;
        bool syncSourceUavBeforeRead = false;
        bool targetedSourceUavBarrier = false;
        UINT countRecordBase = 0u;
        UINT dispatchFlags = 0u;
        std::array<UINT, 3> threadGroupSize{1u, 1u, 1u};
        KnownBufferInfo knownSource{};
        KnownBufferInfo knownCount{};
    };

    struct BatchJob {
        ID3D12Resource* source = nullptr;
        ID3D12Resource* count = nullptr;
        Options options{};
    };

    struct LiveBatchInputSpec {
        ID3D12Resource* resource = nullptr;
        UINT64 baseShift = 0ull;
        bool syncUavBeforeRead = true;
        KnownBufferInfo knownInfo{};
    };

    static constexpr UINT64 ComputeRawViewBaseShift(UINT64 byteOffset, UINT64 accessBytes) noexcept
    {
        if (accessBytes > 0xFFFFFFFFull) return 0ull;
        if (byteOffset <= (0xFFFFFFFFull - accessBytes)) return 0ull;
        return byteOffset & ~255ull;
    }

    enum class LiveBatchAppendStatus {
        Ready,
        EpochChanged,
        InputLayoutChanged,
        InvalidOrFull,
    };

    // Contiguous 1-record ExecuteIndirect merge helper (used when caller guarantees
    // no intervening pipeline/root/barrier/write state changes between adjacent calls).
    struct PendingMergedExec {
        ID3D12CommandSignature* cmdSig = nullptr;
        ID3D12Resource* argsBuffer = nullptr;
        UINT64 firstDstOffset = 0ull;
        UINT strideBytes = 0u;
        UINT count = 0u;
        UINT64 stateEpoch = 0ull;
    };

    class ListScratch final {
    public:
        ListScratch() noexcept = default;
        ~ListScratch() noexcept;
        ListScratch(ListScratch&& other) noexcept;
        ListScratch& operator=(ListScratch&& other) noexcept;
        ListScratch(const ListScratch&) = delete;
        ListScratch& operator=(const ListScratch&) = delete;

        ID3D12Resource* Arguments() const noexcept { return arguments_.Get(); }
        ID3D12Resource* Budget() const noexcept { return budget_.Get(); }
        ID3D12Resource* BudgetProbe(UINT64 recordingGeneration) const noexcept
        {
            return budgetProbeGeneration_ == recordingGeneration ? budgetProbe_.Get() : nullptr;
        }
        void SetMeshStatisticsProbe(ID3D12Resource* probe) noexcept
        {
            budgetProbe_ = probe;
            budgetProbeGeneration_ = RecordingGeneration();
        }
        bool HasMeshProbe() const noexcept { return hasMeshProbe_; }
        bool TrackMeshCaptureProbe(ID3D12Resource* probe) noexcept;
        std::span<const Microsoft::WRL::ComPtr<ID3D12Resource>> MeshCaptureProbes(UINT64 generation) const noexcept
        {
            if (meshCaptureGeneration_ != generation) return {};
            return meshCaptureProbes_;
        }
        void ContinueBudgetFrom(ListScratch& previous) noexcept
        {
            budget_.Swap(previous.budget_);
            std::swap(budgetNeedsReset_, previous.budgetNeedsReset_);
            std::swap(budgetInUav_, previous.budgetInUav_);
            std::swap(hasMeshProbe_, previous.hasMeshProbe_);
            budgetProbe_.Swap(previous.budgetProbe_);
            std::swap(budgetProbeGeneration_, previous.budgetProbeGeneration_);
            meshCaptureProbes_.swap(previous.meshCaptureProbes_);
            std::swap(meshCaptureGeneration_, previous.meshCaptureGeneration_);
            hasGlobalUavSync_ = previous.hasGlobalUavSync_;
            dirtyUavSyncOverflow_ = previous.dirtyUavSyncOverflow_;
            syncedBarrierEpoch_ = previous.syncedBarrierEpoch_;
            dirtyUavSyncResources_ = previous.dirtyUavSyncResources_;
            dirtyUavSyncCount_ = previous.dirtyUavSyncCount_;
            syncedUavResources_ = previous.syncedUavResources_;
            syncedUavResourceCount_ = previous.syncedUavResourceCount_;
            syncedUavResourcesEpoch_ = previous.syncedUavResourcesEpoch_;
            recentInputs_ = previous.recentInputs_;
            recentInputCount_ = previous.recentInputCount_;
            lastOpenEmittedGlobalUav_ = previous.lastOpenEmittedGlobalUav_;
            lastOpenEmittedTargetedUav_ = previous.lastOpenEmittedTargetedUav_;
            pendingGlobalUavGen_ = previous.pendingGlobalUavGen_;
            pendingGlobalUavEpoch_ = previous.pendingGlobalUavEpoch_;
        }
        ID3D12Resource* BatchJobTable() const noexcept { return batchJobTable_.Get(); }
        UINT BatchJobTableCapacityBytes() const noexcept { return batchJobTableCapacityBytes_; }
        UINT BatchJobTableUsedBytes() const noexcept { return batchJobTableCursorBytes_; }
        UINT CapacityBytes() const noexcept { return capacityBytes_; }
        UINT UsedBytes() const noexcept { return cursorBytes_; }
        bool IsValid() const noexcept { return arguments_ != nullptr && budget_ != nullptr; }
        UINT64 RecordingGeneration() const noexcept { return recordingGeneration_; }
        UINT64 RetainedGeneration() const noexcept { return retainedGeneration_; }
        void SetRetainedGeneration(UINT64 generation) noexcept { retainedGeneration_ = generation; }
        ID3D12Resource* RetainedBatchJobTable() const noexcept { return retainedBatchJobTable_; }
        void SetRetainedBatchJobTable(ID3D12Resource* table) noexcept { retainedBatchJobTable_ = table; }
        bool HasInFlightExternalReferences() const noexcept;
        bool IsReadyForPool() const noexcept
        {
            return IsValid() && argumentState_ == D3D12_RESOURCE_STATE_COMMON && !budgetInUav_;
        }
        bool NeedsFinalizeToCommon() const noexcept
        {
            return argumentState_ != D3D12_RESOURCE_STATE_COMMON || budgetInUav_;
        }

        bool TryReserveRange(UINT byteCount, UINT64& outDstOffsetBytes) noexcept;
        void ResetCursor() noexcept
        {
            CloseLiveBatch();
            cursorBytes_ = 0u;
        }

        void CloseLiveBatch() noexcept;
        bool HasOpenLiveBatch() const noexcept { return liveBatch_ != nullptr && liveBatch_->open; }
        UINT LiveBatchJobCount() const noexcept { return HasOpenLiveBatch() ? liveBatch_->jobCount : 0u; }
        UINT LiveBatchTotalRecords() const noexcept { return HasOpenLiveBatch() ? liveBatch_->totalRecords : 0u; }
        bool IsLiveBatchGpuImmutableInputsOnly() const noexcept
        {
            return HasOpenLiveBatch() && liveBatch_->gpuImmutableInputsOnly;
        }
        bool LiveBatchTracksResource(const ID3D12Resource* resource) const noexcept;
        bool InvalidateLiveBatchResource(const ID3D12Resource* resource) noexcept;
        // Byte-range invalidation: only evicts open batch slots / walking windows whose
        // read byte range on resource overlaps [begin, end).
        bool InvalidateLiveBatchRange(const ID3D12Resource* resource, UINT64 begin, UINT64 end) noexcept;
        bool LiveBatchInputsMayBeWritten(
            std::span<ID3D12Resource* const> writers, bool unknownWrites) const noexcept;
        LiveBatchAppendStatus CheckLiveBatchAppend(
            UINT64 epoch,
            UINT64 recordingGeneration,
            UINT32 ownerThreadId,
            const BatchJob& job) const noexcept;

        // O(1) duplicate-job lookup inside the active open live batch (zero scratch growth).
        bool TryFindDuplicateLiveBatchJob(
            UINT64 epoch,
            UINT64 recordingGeneration,
            UINT32 ownerThreadId,
            const BatchJob& job,
            UINT64& outDstOffsetBytes) const noexcept;

        // Walking stride window (<= 64 records) for consecutive 1-record non-counted sweeps.
        bool TryLookupWalkingWindow(
            UINT64 epoch,
            UINT64 recordingGeneration,
            UINT32 ownerThreadId,
            const ID3D12Resource* source,
            UINT64 srcOffset,
            const Options& options,
            UINT64& outDstOffsetBytes) const noexcept;
        bool ShouldOpenWalkingWindow(
            const ID3D12Resource* source,
            UINT64 srcOffset,
            const Options& options) const noexcept;
        void NoteSingleRecordClamped(
            const ID3D12Resource* source,
            UINT64 srcOffset,
            const Options& options) noexcept;
        void RegisterWalkingWindow(
            const ID3D12Resource* source,
            const Options& options,
            UINT64 srcBegin,
            UINT64 dstBase,
            UINT recordCount) noexcept;
        void ClearWalkingWindow() noexcept;

        // Consecutive 1-record ExecuteIndirect merge accumulator (flushes on mismatch/cap/barrier).
        bool TryAccumulateMergedExec(
            ID3D12CommandSignature* cmdSig,
            ID3D12Resource* argsBuffer,
            UINT64 dstOffset,
            UINT strideBytes,
            UINT64 stateEpoch,
            PendingMergedExec& outFlushed,
            bool& outDidFlush) noexcept;
        bool TakePendingMergedExec(PendingMergedExec& outFlushed) noexcept;
        bool HasPendingMergedExec() const noexcept { return pendingMergedExec_.count > 0u; }

        struct RecentInputEntry {
            ID3D12Resource* resource = nullptr;
            UINT64 baseShift = 0ull;
            KnownBufferInfo knownInfo{};
            bool forCompute = false;
        };
        static constexpr UINT kMaxRecentInputEntries = 8u;

        void RecordRecentInput(
            ID3D12Resource* resource,
            UINT64 baseShift,
            const KnownBufferInfo& knownInfo,
            bool forCompute) noexcept
        {
            if (!resource || !knownInfo.valid || resource == arguments_.Get()) return;
            UINT found = recentInputCount_;
            for (UINT i = 0u; i < recentInputCount_; ++i) {
                if (recentInputs_[i].resource == resource &&
                    recentInputs_[i].baseShift == baseShift &&
                    recentInputs_[i].forCompute == forCompute) {
                    found = i;
                    break;
                }
            }
            const UINT shiftEnd = (found < recentInputCount_)
                ? found
                : (recentInputCount_ < kMaxRecentInputEntries ? recentInputCount_++ : (kMaxRecentInputEntries - 1u));
            for (UINT i = shiftEnd; i > 0u; --i) {
                recentInputs_[i] = recentInputs_[i - 1u];
            }
            recentInputs_[0] = RecentInputEntry{resource, baseShift, knownInfo, forCompute};
        }
        std::span<const RecentInputEntry> RecentInputs() const noexcept
        {
            return {recentInputs_.data(), recentInputCount_};
        }
        bool LastOpenEmittedGlobalUav() const noexcept { return lastOpenEmittedGlobalUav_; }
        bool LastOpenEmittedTargetedUav() const noexcept { return lastOpenEmittedTargetedUav_; }

        // Per-list UAV-sync tracking to avoid redundant global MakeUavBarrier(nullptr)
        // pipeline drains between consecutive read-only indirect mesh/graphics clamp batches.
        void NoteGlobalUavBarrierEmitted(UINT64 barrierEpoch) noexcept
        {
            hasGlobalUavSync_ = true;
            syncedBarrierEpoch_ = barrierEpoch;
            pendingGlobalUavGen_ = 0ull;
            pendingGlobalUavEpoch_ = 0ull;
            dirtyUavSyncOverflow_ = false;
            dirtyUavSyncCount_ = 0u;
            syncedUavResourceCount_ = 0u;
            syncedUavResourcesEpoch_ = barrierEpoch;
        }
        void NoteGlobalUavBarrierEmittedForGeneration(
            UINT64 listRecordingGen, UINT64 barrierEpoch) noexcept
        {
            if (listRecordingGen == 0ull) return;
            if (recordingGeneration_ == listRecordingGen) {
                NoteGlobalUavBarrierEmitted(barrierEpoch);
                return;
            }
            pendingGlobalUavGen_ = listRecordingGen;
            pendingGlobalUavEpoch_ = barrierEpoch;
        }
        void PeekPendingGlobalUav(UINT64& outGen, UINT64& outEpoch) const noexcept
        {
            outGen = pendingGlobalUavGen_;
            outEpoch = pendingGlobalUavEpoch_;
        }
        void NoteResourceUavBarrierEmitted(const ID3D12Resource* resource) noexcept
        {
            if (!resource) {
                dirtyUavSyncOverflow_ = false;
                dirtyUavSyncCount_ = 0u;
                return;
            }
            for (UINT i = 0u; i < dirtyUavSyncCount_; ++i) {
                if (dirtyUavSyncResources_[i] == resource) {
                    dirtyUavSyncResources_[i] = dirtyUavSyncResources_[--dirtyUavSyncCount_];
                    return;
                }
            }
        }
        void NoteResourceUavBarrierEmittedForEpoch(
            const ID3D12Resource* resource, UINT64 barrierEpoch) noexcept
        {
            NoteResourceUavBarrierEmitted(resource);
            if (!resource || barrierEpoch == 0ull) return;
            if (syncedUavResourcesEpoch_ != barrierEpoch) {
                syncedUavResourceCount_ = 0u;
                syncedUavResourcesEpoch_ = barrierEpoch;
            }
            for (UINT i = 0u; i < syncedUavResourceCount_; ++i) {
                if (syncedUavResources_[i] == resource) return;
            }
            if (syncedUavResourceCount_ < syncedUavResources_.size()) {
                syncedUavResources_[syncedUavResourceCount_++] = resource;
            } else {
                for (UINT i = 1u; i < syncedUavResources_.size(); ++i) {
                    syncedUavResources_[i - 1u] = syncedUavResources_[i];
                }
                syncedUavResources_[syncedUavResources_.size() - 1u] = resource;
            }
        }
        void NotePotentialResourceUavWrite(const ID3D12Resource* resource) noexcept
        {
            pendingGlobalUavGen_ = 0ull;
            pendingGlobalUavEpoch_ = 0ull;
            if (!resource) {
                dirtyUavSyncOverflow_ = true;
                syncedUavResourceCount_ = 0u;
                return;
            }
            for (UINT i = 0u; i < syncedUavResourceCount_; ++i) {
                if (syncedUavResources_[i] == resource) {
                    syncedUavResources_[i] = syncedUavResources_[--syncedUavResourceCount_];
                    break;
                }
            }
            for (UINT i = 0u; i < dirtyUavSyncCount_; ++i) {
                if (dirtyUavSyncResources_[i] == resource) return;
            }
            if (dirtyUavSyncCount_ < dirtyUavSyncResources_.size()) {
                dirtyUavSyncResources_[dirtyUavSyncCount_++] = resource;
            } else {
                dirtyUavSyncOverflow_ = true;
            }
        }
        bool IsResourceUavSynced(
            UINT64 barrierEpoch,
            bool externalNativeUnwrapActive,
            const ID3D12Resource* resource) const noexcept
        {
            if (!resource) return true;
            if (externalNativeUnwrapActive) return false;
            if (hasGlobalUavSync_ && syncedBarrierEpoch_ == barrierEpoch && !dirtyUavSyncOverflow_) {
                for (UINT i = 0u; i < dirtyUavSyncCount_; ++i) {
                    if (dirtyUavSyncResources_[i] == resource) return false;
                }
                return true;
            }
            if (syncedUavResourcesEpoch_ == barrierEpoch) {
                for (UINT i = 0u; i < syncedUavResourceCount_; ++i) {
                    if (syncedUavResources_[i] == resource) return true;
                }
            }
            return false;
        }
        bool NeedsSourceUavSync(
            UINT64 barrierEpoch,
            bool externalNativeUnwrapActive,
            const ID3D12Resource* src,
            const ID3D12Resource* cnt,
            bool& outNeedsGlobal) const noexcept
        {
            outNeedsGlobal = false;
            const bool srcSynced = IsResourceUavSynced(barrierEpoch, externalNativeUnwrapActive, src);
            const bool cntSynced = IsResourceUavSynced(barrierEpoch, externalNativeUnwrapActive, cnt);
            return !srcSynced || !cntSynced;
        }

    private:
        friend class ScarlettIndirectClampPass;
        struct LiveBatchInputKey {
            ID3D12Resource* resource = nullptr;
            UINT64 baseShift = 0ull;
            UINT64 readBegin = UINT64_MAX;
            UINT64 readEnd = 0ull;
        };
        struct LiveBatchDstRange {
            UINT64 start = 0ull;
            UINT64 end = 0ull;
        };
        struct WriteLogEntry {
            const ID3D12Resource* resource = nullptr;
            UINT64 begin = 0ull;
            UINT64 end = 0ull;
        };
        static constexpr UINT kMaxWriteLogEntries = 32u;
        struct JobDedupKey {
            const ID3D12Resource* source = nullptr;
            const ID3D12Resource* count = nullptr;
            UINT64 srcOffset = 0ull;
            UINT64 countOffset = 0ull;
            UINT64 dstOffset = 0ull;
            IndirectArgumentKind kind = IndirectArgumentKind::DrawIndexed;
            UINT strideBytes = 0u;
            UINT payloadOffsetBytes = 0u;
            UINT maxRecords = 0u;
            UINT flags = 0u;
            UINT countRecordBase = 0u;
            UINT dispatchFlags = 0u;
            std::array<UINT, 3> threadGroupSize{1u, 1u, 1u};
            bool writeCountToScratch = false;
        };
        struct WalkingWindowState {
            bool active = false;
            const ID3D12Resource* resource = nullptr;
            IndirectArgumentKind kind = IndirectArgumentKind::DrawIndexed;
            UINT strideBytes = 0u;
            UINT payloadOffsetBytes = 0u;
            UINT flags = 0u;
            UINT dispatchFlags = 0u;
            std::array<UINT, 3> threadGroupSize{1u, 1u, 1u};
            UINT64 srcBegin = 0ull;
            UINT64 srcEnd = 0ull;
            UINT64 dstBase = 0ull;
            UINT recordCount = 0u;
        };
        struct LastSingleRecordState {
            bool valid = false;
            const ID3D12Resource* resource = nullptr;
            UINT64 srcOffset = 0ull;
            IndirectArgumentKind kind = IndirectArgumentKind::DrawIndexed;
            UINT strideBytes = 0u;
            UINT payloadOffsetBytes = 0u;
            UINT flags = 0u;
            UINT dispatchFlags = 0u;
            std::array<UINT, 3> threadGroupSize{1u, 1u, 1u};
        };
        struct LiveBatchState {
            bool open = false;
            bool gpuImmutableInputsOnly = false;
            UINT64 epoch = 0ull;
            UINT64 recordingGeneration = 0ull;
            UINT32 ownerThreadId = 0u;
            UINT sliceOffsetBytes = 0u;
            UINT headerFlags = 0u;
            ID3D12Resource* jobTableResource = nullptr;
            void* headerCpu = nullptr;
            void* jobsCpu = nullptr;
            UINT jobCount = 0u;
            UINT totalRecords = 0u;
            std::array<LiveBatchInputKey, kMaxBatchInputBuffers> inputs{};
            UINT inputCount = 0u;
            std::array<LiveBatchDstRange, kMaxBatchJobs> dstRanges{};
            UINT dstRangeCount = 0u;
            std::array<JobDedupKey, kMaxBatchJobs> dedupKeys{};
            UINT dedupCount = 0u;
            std::array<WriteLogEntry, kMaxWriteLogEntries> writeLog{};
            UINT writeLogCount = 0u;
            WalkingWindowState window{};
            LastSingleRecordState lastSingle{};
        };

        void ReleaseBatchJobTableMapping() noexcept;
        void ResetRecordingCursors(UINT64 recordingGeneration) noexcept;
        UINT FindLiveBatchInputSlot(const ID3D12Resource* resource, UINT64 baseShift) const noexcept;
        void ExpandInputReadRange(UINT slot, UINT64 begin, UINT64 end) noexcept;
        bool HasOverlappingWriteLog(const ID3D12Resource* resource, UINT64 begin, UINT64 end) const noexcept;
        bool HasOverlappingLiveBatchDstRange(UINT64 start, UINT64 end) const noexcept;
        UINT64 TotalFootprintBytes() const noexcept
        {
            return static_cast<UINT64>(capacityBytes_) +
                   static_cast<UINT64>(batchJobTableCapacityBytes_);
        }

        Microsoft::WRL::ComPtr<ID3D12Resource> arguments_;
        Microsoft::WRL::ComPtr<ID3D12Resource> budget_;
        Microsoft::WRL::ComPtr<ID3D12Resource> budgetProbe_;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> meshCaptureProbes_;
        UINT64 budgetProbeGeneration_ = 0ull;
        UINT64 meshCaptureGeneration_ = 0ull;
        bool budgetNeedsReset_ = true;
        bool budgetInUav_ = false;
        bool hasMeshProbe_ = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> batchJobTable_;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> retiredBatchJobTables_;
        void* batchJobTableMapped_ = nullptr;
        UINT64 argumentsGpuVa_ = 0ull;
        UINT64 batchJobTableGpuVa_ = 0ull;
        ID3D12Resource* retainedBatchJobTable_ = nullptr;
        UINT capacityBytes_ = 0u;
        UINT batchJobTableCapacityBytes_ = 0u;
        UINT batchJobTableCursorBytes_ = 0u;
        UINT cursorBytes_ = 0u;
        UINT64 recordingGeneration_ = 0ull;
        UINT64 retainedGeneration_ = 0ull;
        D3D12_RESOURCE_STATES argumentState_ = D3D12_RESOURCE_STATE_COMMON;
        PendingMergedExec pendingMergedExec_{};
        bool hasGlobalUavSync_ = false;
        bool dirtyUavSyncOverflow_ = false;
        UINT64 syncedBarrierEpoch_ = 0ull;
        UINT64 pendingGlobalUavGen_ = 0ull;
        UINT64 pendingGlobalUavEpoch_ = 0ull;
        std::array<const ID3D12Resource*, 16u> dirtyUavSyncResources_{};
        UINT dirtyUavSyncCount_ = 0u;
        std::array<const ID3D12Resource*, 24u> syncedUavResources_{};
        UINT syncedUavResourceCount_ = 0u;
        UINT64 syncedUavResourcesEpoch_ = 0ull;
        std::array<RecentInputEntry, kMaxRecentInputEntries> recentInputs_{};
        UINT recentInputCount_ = 0u;
        bool lastOpenEmittedGlobalUav_ = false;
        bool lastOpenEmittedTargetedUav_ = false;
        std::unique_ptr<LiveBatchState> liveBatch_;
    };

    explicit ScarlettIndirectClampPass(ID3D12Device* device, bool diagnosticBudget,
                                       bool sampleMesh = false) noexcept;
    ~ScarlettIndirectClampPass() noexcept = default;
    ScarlettIndirectClampPass(const ScarlettIndirectClampPass&) = delete;
    ScarlettIndirectClampPass& operator=(const ScarlettIndirectClampPass&) = delete;

    ID3D12Resource* DummyResource() const noexcept { return dummy_.Get(); }

    [[nodiscard]] bool DiagnosticBudgetEnabled() const noexcept { return diagnosticBudgetEnabled_; }

    HRESULT AcquireListScratch(UINT minCapacityBytes, ListScratch& scratch) noexcept;
    void RecycleListScratch(ListScratch&& scratch) noexcept;
    HRESULT BeginList(ListScratch& scratch, UINT64 recordingGeneration) noexcept;

    // Convenience single-job wrapper over the unified batched pipeline.
    HRESULT Record(
        ID3D12GraphicsCommandList* list,
        ListScratch& scratch,
        ID3D12Resource* source,
        ID3D12Resource* count,
        const Options& options) noexcept;

    HRESULT PrepareLiveBatchTable(
        ListScratch& scratch,
        ID3D12Resource*& outTableResource) noexcept;

    HRESULT OpenLiveBatch(
        ID3D12GraphicsCommandList* list,
        ListScratch& scratch,
        UINT64 epoch,
        UINT64 recordingGeneration,
        UINT32 ownerThreadId,
        const LiveBatchInputSpec* extraInputs,
        UINT extraInputCount,
        const BatchJob& firstJob,
        bool dedicatedMeshProbe = false) noexcept;

    HRESULT AppendLiveBatchJob(
        ListScratch& scratch,
        UINT64 epoch,
        UINT64 recordingGeneration,
        UINT32 ownerThreadId,
        const BatchJob& job) noexcept;

    [[nodiscard]] Microsoft::WRL::ComPtr<ID3D12Resource> CreateBudgetProbe(
        bool withMeshStatistics = false, UINT64 meshPayloadBytes = 0u) const noexcept;
    bool CopyMeshProbe(ID3D12GraphicsCommandList& list, ListScratch& scratch,
                       ID3D12Resource& readback) const noexcept;
    void FinalizeListToCommon(ID3D12GraphicsCommandList* list, ListScratch& scratch,
                              ID3D12Resource* budgetProbe = nullptr) noexcept;

private:
    static constexpr size_t kMaxPooledScratches = 64u;
    static constexpr size_t kMaxInFlightScratches = 128u;
    static constexpr UINT64 kMaxPooledTotalBytes = 64ull * 1024ull * 1024ull;

    HRESULT CreateListScratch(UINT capacityBytes, ListScratch& scratch) noexcept;
    HRESULT EnsureBatchPipeline() noexcept;
    // Emits either targeted UAV barriers on known UAV-capable inputs or a VA-safe global
    // nullptr UAV barrier whenever syncSourceUavBeforeRead is true.
    bool BeginClampDispatch(
        ID3D12GraphicsCommandList* list,
        ListScratch& scratch,
        bool syncSourceUavBeforeRead,
        bool targetedSourceUavBarrier = false,
        ID3D12Resource* const* targetedUavResources = nullptr,
        UINT targetedUavCount = 0u) noexcept;
    void EndClampDispatch(ID3D12GraphicsCommandList* list, ListScratch& scratch) noexcept;
    HRESULT EnsureBatchJobTableCapacity(ListScratch& scratch, UINT byteCount) noexcept;
    HRESULT AllocateBatchJobTableSlice(
        ListScratch& scratch,
        UINT byteCount,
        ID3D12Resource*& outResource,
        UINT64& outOffsetBytes,
        void*& outCpuPtr) noexcept;
    void SweepCompletedInFlightLocked() noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> batchRoot_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> batchPipeline_;
    Microsoft::WRL::ComPtr<ID3D12Resource> dummy_;
    UINT64 dummyGpuVa_ = 0ull;
    const bool diagnosticBudgetEnabled_;
    const bool meshProbeEnabled_;
    std::atomic<bool> batchPipelineReady_{false};
    std::mutex batchPipelineMutex_;
    std::mutex poolMutex_;
    std::array<ListScratch, kMaxPooledScratches> scratchPool_{};
    size_t scratchPoolCount_ = 0u;
    std::array<ListScratch, kMaxInFlightScratches> inFlightPool_{};
    size_t inFlightPoolCount_ = 0u;
    UINT64 pooledBytes_ = 0ull;
};

} // namespace pc_compat
