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

// Supported ExecuteIndirect command payload kinds for GPU record conversion.
enum class IndirectArgumentKind : UINT {
    DrawInstanced = 0u, // 4 dwords: VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation
    DrawIndexed = 1u,   // 5 dwords: IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation
    Dispatch = 2u,      // 3 dwords: ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ
    DispatchMesh = 3u,  // 3 dwords: ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ
};

// Converts Xbox ExecuteIndirect records into desktop D3D12 records in
// device-local scratch. The source arguments and count buffer remain read-only.
class ScarlettIndirectClampPass final {
public:
    static constexpr UINT kFlagHasCountBuffer = 1u << 0;
    static constexpr UINT kFlagXboxDispatchX = 1u << 1;
    static constexpr UINT kFlagPreservePrefix = 1u << 2;
    static constexpr UINT kFlagXboxMeshX = 1u << 6;
    static constexpr UINT kXboxMeshXArgumentBytes = 4u * sizeof(UINT);

    static constexpr UINT kXboxDispatchXArgumentBytes = 4u * sizeof(UINT);
    static constexpr UINT kMaxRecordsPerCall = 64u * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    static constexpr UINT kMaxBatchJobs = 256u;
    static constexpr UINT kMaxBatchInputBuffers = 20u;
    static constexpr UINT kMaxBatchTotalRecords = 32768u;
    static constexpr UINT kLiveBatchHeaderBytes = 16u;
    static constexpr UINT kBudgetBytes = 2u * sizeof(UINT32);
    static constexpr UINT kMeshProbeBytes = 6u * sizeof(UINT32);
    static constexpr UINT kFlagMeshProbe = 1u << 30;
    static bool MeshProbeEnabled() noexcept;
    static constexpr UINT kLiveBatchJobDescBytes = 64u;
    static constexpr UINT kLiveBatchTableBytes =
        kLiveBatchHeaderBytes + kMaxBatchJobs * kLiveBatchJobDescBytes;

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

    // Returns the expected console source payload size in bytes for the given
    // argument kind and console extension flags (kFlagXboxDispatchX / kFlagXboxMeshX).
    static constexpr UINT SourcePayloadSizeBytes(IndirectArgumentKind kind, UINT flags) noexcept
    {
        if ((flags & kFlagXboxMeshX) != 0u) {
            return kXboxMeshXArgumentBytes;
        }
        if ((flags & kFlagXboxDispatchX) != 0u) {
            return kXboxDispatchXArgumentBytes;
        }
        return PayloadSizeBytes(kind);
    }

    // Optional pre-validated buffer metadata supplied by the caller to avoid
    // repeated GetDesc / GetHeapProperties / GetGPUVirtualAddress COM calls.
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
        // Source payload offset; the native payload is emitted at byte zero.
        UINT payloadOffsetBytes = 0u;
        UINT maxRecords = 0u;
        UINT64 srcArgsOffsetBytes = 0ull;
        UINT64 dstArgsOffsetBytes = 0ull;
        UINT flags = 0u;
        UINT64 countOffsetBytes = 0ull;
        // Append the active count for this chunk after the packed argument records.
        bool writeCountToScratch = false;
        // Emit a UAV barrier (batched with the scratch argument transition) before
        // clamping so all prior GPU writes to source/count (including aliased buffers)
        // are visible to the clamp shader's SRV reads.
        bool syncSourceUavBeforeRead = false;
        // A counted chunk observes the remaining producer count after earlier records.
        UINT countRecordBase = 0u;
        // DispatchL2 flags come from the signature; DispatchX flags come from each record.
        UINT dispatchFlags = 0u;
        std::array<UINT, 3> threadGroupSize{1u, 1u, 1u};
        // Optional pre-validated source/count buffer descriptors (valid==false uses full COM query).
        KnownBufferInfo knownSource{};
        KnownBufferInfo knownCount{};
    };

    // One ordered indirect-clamp job for GPU batched clamping.
    struct BatchJob {
        ID3D12Resource* source = nullptr;
        ID3D12Resource* count = nullptr;
        Options options{};
    };

    // Optional pre-bound input buffer descriptor for OpenLiveBatch().
    struct LiveBatchInputSpec {
        ID3D12Resource* resource = nullptr;
        UINT64 baseShift = 0ull;
        bool syncUavBeforeRead = true;
    };

    enum class LiveBatchAppendStatus {
        Ready,
        EpochChanged,
        InputLayoutChanged,
        InvalidOrFull,
    };

    // Per-command-list DEFAULT-heap scratch storage.
    // Own one ListScratch per in-flight command list; reuse or recycle only after GPU completion.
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
        ID3D12Resource* BudgetProbe() const noexcept { return budgetProbe_.Get(); }
        bool HasMeshProbe() const noexcept { return hasMeshProbe_; }
        // Transfer a finalized scratch's budget when growing within the
        // same recording. Earlier GPU work still references this resource.
        void ContinueBudgetFrom(ListScratch& previous) noexcept
        {
            budget_.Swap(previous.budget_);
            std::swap(budgetNeedsReset_, previous.budgetNeedsReset_);
            std::swap(budgetInUav_, previous.budgetInUav_);
            std::swap(hasMeshProbe_, previous.hasMeshProbe_);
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

        // Optional 4-byte-aligned bump reservation within the scratch argument buffer.
        // Cursor resets automatically in BeginList and FinalizeListToCommon.
        bool TryReserveRange(UINT byteCount, UINT64& outDstOffsetBytes) noexcept;
        // Resets the bump cursor to 0 for safe in-place reuse after the preceding ExecuteIndirect
        // (Record transitions the full scratch argument buffer INDIRECT_ARGUMENT -> UAV before writing).
        void ResetCursor() noexcept
        {
            CloseLiveBatch();
            cursorBytes_ = 0u;
        }

        // Closes any active live batch on CPU without emitting GPU commands.
        // Previously appended jobs remain intact in the upload job table for GPU execution.
        void CloseLiveBatch() noexcept;
        bool HasOpenLiveBatch() const noexcept { return liveBatch_ != nullptr && liveBatch_->open; }
        UINT LiveBatchJobCount() const noexcept { return HasOpenLiveBatch() ? liveBatch_->jobCount : 0u; }
        UINT LiveBatchTotalRecords() const noexcept { return HasOpenLiveBatch() ? liveBatch_->totalRecords : 0u; }
        // UPLOAD and GPU_UPLOAD inputs use GENERIC_READ and cannot be GPU write targets.
        bool IsLiveBatchGpuImmutableInputsOnly() const noexcept
        {
            return HasOpenLiveBatch() && liveBatch_->gpuImmutableInputsOnly;
        }
        // Returns true when an open live batch references resource in any bound input slot.
        bool LiveBatchTracksResource(const ID3D12Resource* resource) const noexcept;
        // Invalidates any open live-batch input slot referencing resource without
        // closing the batch for unrelated inputs. Closes the batch when no valid
        // input slots remain. Returns true if resource matched a tracked slot.
        bool InvalidateLiveBatchResource(const ID3D12Resource* resource) noexcept;
        // Includes prebound streams that a subsequent append can read.
        bool LiveBatchInputsMayBeWritten(
            std::span<ID3D12Resource* const> writers, bool unknownWrites) const noexcept;
        // Check the recording epoch and the input root SRVs fixed by the earlier dispatch.
        LiveBatchAppendStatus CheckLiveBatchAppend(
            UINT64 epoch,
            UINT64 recordingGeneration,
            UINT32 ownerThreadId,
            const BatchJob& job) const noexcept;

    private:
        friend class ScarlettIndirectClampPass;
        struct LiveBatchInputKey {
            ID3D12Resource* resource = nullptr;
            UINT64 baseShift = 0ull;
        };
        struct LiveBatchDstRange {
            UINT64 start = 0ull;
            UINT64 end = 0ull;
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
        };
        void ReleaseBatchJobTableMapping() noexcept;
        void ResetRecordingCursors(UINT64 recordingGeneration) noexcept;
        UINT FindLiveBatchInputSlot(const ID3D12Resource* resource, UINT64 baseShift) const noexcept;
        bool HasOverlappingLiveBatchDstRange(UINT64 start, UINT64 end) const noexcept;
        UINT64 TotalFootprintBytes() const noexcept
        {
            return static_cast<UINT64>(capacityBytes_) +
                   static_cast<UINT64>(batchJobTableCapacityBytes_);
        }
        Microsoft::WRL::ComPtr<ID3D12Resource> arguments_;
        Microsoft::WRL::ComPtr<ID3D12Resource> budget_;
        Microsoft::WRL::ComPtr<ID3D12Resource> budgetProbe_;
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
        std::unique_ptr<LiveBatchState> liveBatch_;
    };

    // Keep the pass, input resources, and ListScratch alive until the submission fence completes.
    // Record on a DIRECT or COMPUTE command list. The caller supplies SRV-readable input states
    // and restores its compute pipeline/root-signature state afterwards.
    explicit ScarlettIndirectClampPass(ID3D12Device* device) noexcept;
    ~ScarlettIndirectClampPass() noexcept = default;

    ScarlettIndirectClampPass(const ScarlettIndirectClampPass&) = delete;
    ScarlettIndirectClampPass& operator=(const ScarlettIndirectClampPass&) = delete;

    // Returns the internal 4-byte dummy buffer once the pipeline is initialized.
    ID3D12Resource* DummyResource() const noexcept { return dummy_.Get(); }

    // Controls whether diagnostic budget counters (g_budget UAV + NoteGroupWork)
    // are compiled and bound. Call before first BeginList/Record/OpenLiveBatch.
    // Defaults to true for standalone callers/tests; runtime disables unless
    // sync_diag or mesh probe is active.
    void SetDiagnosticBudgetEnabled(bool enabled) noexcept
    {
        if (!pipelineReady_.load(std::memory_order_acquire) &&
            !batchPipelineReady_.load(std::memory_order_acquire)) {
            diagnosticBudgetEnabled_ = enabled || MeshProbeEnabled();
        }
    }
    [[nodiscard]] bool DiagnosticBudgetEnabled() const noexcept { return diagnosticBudgetEnabled_; }

    // Acquires a pooled ListScratch with at least minCapacityBytes, or creates one if needed.
    HRESULT AcquireListScratch(UINT minCapacityBytes, ListScratch& scratch) noexcept;

    // Returns a finalized ListScratch to the device-local scratch pool. If GPU submissions still
    // hold references, queues it in the bounded in-flight pool for automatic reuse after completion.
    void RecycleListScratch(ListScratch&& scratch) noexcept;

    // Starts recording with fresh scratch ranges. Emits no GPU work.
    HRESULT BeginList(ListScratch& scratch, UINT64 recordingGeneration) noexcept;

    // Clamps up to options.maxRecords indirect records from source into scratch.Arguments().
    // Never mutates source or count. Leaves scratch.Arguments() in INDIRECT_ARGUMENT state.
    HRESULT Record(
        ID3D12GraphicsCommandList* list,
        ListScratch& scratch,
        ID3D12Resource* source,
        ID3D12Resource* count,
        const Options& options) noexcept;

    // Ensures the batched compute pipeline and upload job-table capacity for one live
    // open batch (kLiveBatchTableBytes) are ready so the caller can retain outTableResource
    // before any GPU commands are emitted. Closes any previously open live batch.
    HRESULT PrepareLiveBatchTable(
        ListScratch& scratch,
        ID3D12Resource*& outTableResource) noexcept;

    // Opens a new live batch on list by emitting one batched compute dispatch that reads
    // its job count and descriptors from the persistently mapped upload table, writes
    // firstJob as job 0, and leaves scratch.Arguments() in INDIRECT_ARGUMENT state.
    // Subsequent non-conflicting jobs in the same write/barrier epoch can then be appended
    // via AppendLiveBatchJob() with zero additional GPU dispatches or barriers.
    HRESULT OpenLiveBatch(
        ID3D12GraphicsCommandList* list,
        ListScratch& scratch,
        UINT64 epoch,
        UINT64 recordingGeneration,
        UINT32 ownerThreadId,
        const LiveBatchInputSpec* extraInputs,
        UINT extraInputCount,
        const BatchJob& firstJob) noexcept;

    // Appends one job to the currently open live batch without emitting GPU commands.
    HRESULT AppendLiveBatchJob(
        ListScratch& scratch,
        UINT64 epoch,
        UINT64 recordingGeneration,
        UINT32 ownerThreadId,
        const BatchJob& job) noexcept;

    [[nodiscard]] Microsoft::WRL::ComPtr<ID3D12Resource> CreateBudgetProbe() const noexcept;
    // Restores the scratch states before Close. The caller retains an opt-in probe with the recording.
    void FinalizeListToCommon(ID3D12GraphicsCommandList* list, ListScratch& scratch,
                              ID3D12Resource* budgetProbe = nullptr) noexcept;

private:
    static constexpr size_t kMaxPooledScratches = 64u;
    static constexpr size_t kMaxInFlightScratches = 128u;
    static constexpr UINT64 kMaxPooledTotalBytes = 64ull * 1024ull * 1024ull;

    HRESULT CreateListScratch(UINT capacityBytes, ListScratch& scratch) noexcept;
    HRESULT EnsurePipeline() noexcept;
    HRESULT EnsureBatchPipeline() noexcept;
    // Emits merged pre-dispatch barriers (a VA-safe global nullptr UAV barrier
    // whenever any input requires UAV sync, covering aliased placed views,
    // UmaRootBufferPool windows, and SLOT_MEMORY writers) and handles optional
    // diagnostic budget reset. Returns true when the caller must reset the
    // budget inline inside its upcoming single-group dispatch.
    bool BeginClampDispatch(
        ID3D12GraphicsCommandList* list,
        ListScratch& scratch,
        bool syncSourceUavBeforeRead,
        bool canInlineBudgetReset) noexcept;
    void EndClampDispatch(ID3D12GraphicsCommandList* list, ListScratch& scratch) noexcept;
    HRESULT EnsureBatchJobTableCapacity(
        ListScratch& scratch,
        UINT byteCount) noexcept;
    HRESULT AllocateBatchJobTableSlice(
        ListScratch& scratch,
        UINT byteCount,
        ID3D12Resource*& outResource,
        UINT64& outOffsetBytes,
        void*& outCpuPtr) noexcept;
    void SweepCompletedInFlightLocked() noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> batchRoot_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> batchPipeline_;
    Microsoft::WRL::ComPtr<ID3D12Resource> dummy_;
    UINT64 dummyGpuVa_ = 0ull;
    bool diagnosticBudgetEnabled_ = true;
    std::atomic<bool> pipelineReady_{false};
    std::atomic<bool> batchPipelineReady_{false};
    std::mutex pipelineMutex_;
    std::mutex batchPipelineMutex_;
    std::mutex poolMutex_;
    std::array<ListScratch, kMaxPooledScratches> scratchPool_{};
    size_t scratchPoolCount_ = 0u;
    std::array<ListScratch, kMaxInFlightScratches> inFlightPool_{};
    size_t inFlightPoolCount_ = 0u;
    UINT64 pooledBytes_ = 0ull;
};

} // namespace pc_compat
