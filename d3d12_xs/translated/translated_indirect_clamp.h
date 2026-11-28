#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace pc_compat {

// Supported ExecuteIndirect command payload kinds for GPU argument clamping.
enum class IndirectArgumentKind : UINT {
    DrawInstanced = 0u, // 4 dwords: VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation
    DrawIndexed = 1u,   // 5 dwords: IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation
    Dispatch = 2u,      // 3 dwords: ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ
    DispatchMesh = 3u,  // 3 dwords: ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ
};

// Clean-room GPU compute pass that validates and clamps ExecuteIndirect (0x1E8)
// argument buffers into device-local scratch memory before ExecuteIndirect runs.
// Prevents corrupted/stale indirect counts from causing multi-billion-vertex TDRs
// while isolating poisoned records so valid records in the same list still execute.
//
// Dynamically loads d3dcompiler_47.dll and d3d12.dll from System32 at runtime
// (zero static links to d3d12.lib or d3dcompiler.lib).
class ScarlettIndirectClampPass final {
public:
    static constexpr UINT kFlagHasCountBuffer = 1u << 0;
    static constexpr UINT kFlagPreserveRemainingAfterPoison = 1u << 1;
    static constexpr UINT kFlagXboxMeshX = 1u << 6;
    static constexpr UINT kXboxMeshXArgumentBytes = 4u * sizeof(UINT);

    static constexpr UINT kMaxVerticesOrIndices = 1u << 23;               // 8,388,608
    static constexpr UINT kMaxInstances = 1u << 26;                       // 67,108,864
    static constexpr UINT kMaxGroupsPerAxis = 65535u;
    static constexpr UINT kMaxTotalDispatchGroups = 1u << 20;             // 1,048,576
    static constexpr UINT kMaxTotalDispatchMeshGroups = (1u << 22) - 1u;  // 4,194,303
    static constexpr UINT kPerListWorkBudget = 1u << 27;                  // 134,217,728
    static constexpr UINT kDispatchWorkPerGroup = 64u;
    static constexpr UINT kDispatchMeshWorkPerGroup = 128u;
    static constexpr UINT kMaxRecordsPerCall = 64u * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;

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

    struct Options {
        IndirectArgumentKind kind = IndirectArgumentKind::DrawIndexed;
        UINT strideBytes = 0u;
        UINT payloadOffsetBytes = 0u;
        UINT maxRecords = 0u;
        UINT64 srcArgsOffsetBytes = 0ull;
        UINT64 dstArgsOffsetBytes = 0ull;
        UINT flags = kFlagPreserveRemainingAfterPoison;
        UINT64 countOffsetBytes = 0ull;
        // Append min(source count, maxRecords) after the packed argument records.
        bool writeCountToScratch = false;
        // Emit a UAV barrier (batched with the scratch argument transition) before
        // clamping so all prior GPU writes to source/count (including aliased buffers)
        // are visible to the clamp shader's SRV reads.
        bool syncSourceUavBeforeRead = false;
        // Optional tighter per-record total threadgroup cap for DispatchMesh (0 uses
        // kMaxTotalDispatchMeshGroups). Rejects unfilled sentinel records (e.g. 65535)
        // before they can trigger a GPU TDR.
        UINT maxDispatchMeshGroups = 0u;
        // Marks a speculative multi-record pre-clamp window (lookahead ahead of single-record
        // calls): unfilled tail slots with sentinel draw/instance counts are cleanly zeroed
        // without consuming the per-list work budget.
        bool aheadWindow = false;
        // For IndirectArgumentKind::Dispatch, clamp valid wide console axis counts (such as
        // 2560x1440 8x4 tile-lighting dispatches requesting >65535 groups in X) down to 65535
        // per axis instead of zeroing the entire dispatch, while still rejecting true poison.
        bool clampWideDispatchAxis = false;
    };

    // Per-command-list DEFAULT-heap scratch storage (clamped argument buffer + 4B work budget).
    // Own one ListScratch per in-flight command list; reuse or recycle only after GPU completion.
    class ListScratch final {
    public:
        ListScratch() noexcept = default;
        ListScratch(ListScratch&&) noexcept = default;
        ListScratch& operator=(ListScratch&&) noexcept = default;
        ListScratch(const ListScratch&) = delete;
        ListScratch& operator=(const ListScratch&) = delete;

        ID3D12Resource* Arguments() const noexcept { return arguments_.Get(); }
        ID3D12Resource* Budget() const noexcept { return budget_.Get(); }
        UINT CapacityBytes() const noexcept { return capacityBytes_; }
        UINT UsedBytes() const noexcept { return cursorBytes_; }
        D3D12_RESOURCE_STATES ArgumentState() const noexcept { return argumentState_; }
        bool IsBudgetReady() const noexcept { return budgetReady_; }
        bool IsValid() const noexcept { return arguments_ != nullptr && budget_ != nullptr; }
        UINT64 RecordingGeneration() const noexcept { return recordingGeneration_; }
        void SetRecordingGeneration(UINT64 generation) noexcept { recordingGeneration_ = generation; }
        UINT64 RetainedGeneration() const noexcept { return retainedGeneration_; }
        void SetRetainedGeneration(UINT64 generation) noexcept { retainedGeneration_ = generation; }
        bool HasInFlightExternalReferences() const noexcept;
        bool IsReadyForPool() const noexcept
        {
            return IsValid() &&
                   !budgetReady_ &&
                   argumentState_ == D3D12_RESOURCE_STATE_COMMON &&
                   budgetState_ == D3D12_RESOURCE_STATE_COMMON;
        }
        bool NeedsFinalizeToCommon() const noexcept
        {
            return budgetReady_ ||
                   argumentState_ != D3D12_RESOURCE_STATE_COMMON ||
                   budgetState_ != D3D12_RESOURCE_STATE_COMMON;
        }

        // Optional 4-byte-aligned bump reservation within the scratch argument buffer.
        // Cursor resets automatically in ResetListBudget and FinalizeListToCommon.
        bool TryReserveRange(UINT byteCount, UINT64& outDstOffsetBytes) noexcept;
        // Resets the bump cursor to 0 for safe in-place reuse after the preceding ExecuteIndirect
        // (Record transitions the full scratch argument buffer INDIRECT_ARGUMENT -> UAV before writing).
        void ResetCursor() noexcept
        {
            cursorBytes_ = 0u;
            InvalidateWindowCache();
        }

        // Invalidates all cached contiguous clamped windows and sequential stepping state.
        void InvalidateWindowCache() noexcept;

        // Invalidates cached contiguous windows referencing a specific source resource.
        void InvalidateCachedWindowsForSource(ID3D12Resource* source) noexcept;

        // Looks up a single-record slice inside a previously clamped contiguous window.
        // Requires scratch arguments to be in INDIRECT_ARGUMENT state and budget ready.
        bool TryLookupCachedWindow(
            ID3D12Resource* source,
            UINT64 srcOffsetBytes,
            IndirectArgumentKind kind,
            UINT strideBytes,
            UINT payloadOffsetBytes,
            UINT flags,
            UINT maxDispatchMeshGroups,
            UINT64 epoch,
            UINT64& outDstOffsetBytes) const noexcept;

        // Recommends how many contiguous records (>= 1) to clamp starting at srcOffsetBytes
        // for a single-record (maxCount==1, count==nullptr) ExecuteIndirect call.
        // When outStepBytes is provided, receives the detected 4-byte-aligned record step
        // (which may exceed strideBytes, e.g. 16B-spaced 12B DispatchMesh records).
        UINT RecommendSingleRecordWindow(
            ID3D12Resource* source,
            UINT64 srcOffsetBytes,
            IndirectArgumentKind kind,
            UINT strideBytes,
            UINT payloadOffsetBytes,
            UINT flags,
            UINT maxDispatchMeshGroups,
            UINT64 epoch,
            UINT maxAvailableRecords,
            UINT* outStepBytes = nullptr) noexcept;

        // Records a newly clamped contiguous window for subsequent sequential reuse.
        // stepBytes defaults to strideBytes when 0.
        void RecordCachedWindow(
            ID3D12Resource* source,
            UINT64 srcOffsetBytes,
            UINT64 dstOffsetBytes,
            UINT recordCount,
            IndirectArgumentKind kind,
            UINT strideBytes,
            UINT payloadOffsetBytes,
            UINT flags,
            UINT maxDispatchMeshGroups,
            UINT64 epoch,
            UINT stepBytes = 0u) noexcept;

    private:
        friend class ScarlettIndirectClampPass;
        static constexpr size_t kMaxCachedWindows = 4u;
        struct CachedWindow {
            ID3D12Resource* source = nullptr;
            UINT64 srcOffsetBytes = 0ull;
            UINT64 dstOffsetBytes = 0ull;
            UINT64 epoch = 0ull;
            UINT recordCount = 0u;
            UINT strideBytes = 0u;
            UINT stepBytes = 0u;
            UINT payloadOffsetBytes = 0u;
            UINT flags = 0u;
            UINT maxDispatchMeshGroups = 0u;
            IndirectArgumentKind kind = IndirectArgumentKind::DrawIndexed;
            bool valid = false;
        };
        void InvalidateOverlappingWindows(UINT64 dstOffsetBytes, UINT64 byteLength) noexcept;
        UINT64 TotalFootprintBytes() const noexcept { return static_cast<UINT64>(capacityBytes_) + 65536ull; }
        Microsoft::WRL::ComPtr<ID3D12Resource> arguments_;
        Microsoft::WRL::ComPtr<ID3D12Resource> budget_;
        UINT capacityBytes_ = 0u;
        UINT cursorBytes_ = 0u;
        UINT64 recordingGeneration_ = 0ull;
        UINT64 retainedGeneration_ = 0ull;
        D3D12_RESOURCE_STATES argumentState_ = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES budgetState_ = D3D12_RESOURCE_STATE_COMMON;
        bool budgetReady_ = false;
        std::array<CachedWindow, kMaxCachedWindows> cachedWindows_{};
        size_t nextWindowSlot_ = 0u;
        ID3D12Resource* lastSingleSource_ = nullptr;
        UINT64 lastSingleOffsetBytes_ = 0ull;
        UINT64 lastSingleNextOffsetBytes_ = 0ull;
        UINT64 lastSingleEpoch_ = 0ull;
        UINT lastSingleStrideBytes_ = 0u;
        UINT lastSingleStepBytes_ = 0u;
        UINT lastSinglePayloadOffsetBytes_ = 0u;
        UINT lastSingleFlags_ = 0u;
        UINT lastSingleMeshCap_ = 0u;
        UINT sequentialStreak_ = 0u;
        IndirectArgumentKind lastSingleKind_ = IndirectArgumentKind::DrawIndexed;
        bool hasLastSingle_ = false;
    };

    // Keep the pass, input resources, and ListScratch alive until the submission fence completes.
    // Record on a DIRECT or COMPUTE command list. The caller supplies SRV-readable input states
    // and restores its compute pipeline/root-signature state afterwards.
    explicit ScarlettIndirectClampPass(ID3D12Device* device) noexcept;
    ~ScarlettIndirectClampPass() noexcept = default;

    ScarlettIndirectClampPass(const ScarlettIndirectClampPass&) = delete;
    ScarlettIndirectClampPass& operator=(const ScarlettIndirectClampPass&) = delete;

    // Optional eager compilation of the compute shader and root signature.
    HRESULT PrewarmPipeline() noexcept;

    // Returns the internal 4-byte dummy buffer once the pipeline is initialized.
    ID3D12Resource* DummyResource() const noexcept { return dummy_.Get(); }

    // Creates a fresh DEFAULT-heap scratch buffer (capacityBytes, 4-byte aligned) and 4B budget UAV.
    HRESULT CreateListScratch(UINT capacityBytes, ListScratch& scratch) noexcept;

    // Acquires a pooled ListScratch with at least minCapacityBytes, or creates one if needed.
    HRESULT AcquireListScratch(UINT minCapacityBytes, ListScratch& scratch) noexcept;

    // Returns a finalized ListScratch to the device-local scratch pool. If GPU submissions still
    // hold references, queues it in the bounded in-flight pool for automatic reuse after completion.
    void RecycleListScratch(ListScratch&& scratch) noexcept;

    // Resets the per-list 4B work budget counter to 0 at the start of command-list recording.
    HRESULT ResetListBudget(ID3D12GraphicsCommandList* list, ListScratch& scratch) noexcept;

    // Clamps up to options.maxRecords indirect records from source into scratch.Arguments().
    // Never mutates source or count. Leaves scratch.Arguments() in INDIRECT_ARGUMENT state.
    HRESULT Record(
        ID3D12GraphicsCommandList* list,
        ListScratch& scratch,
        ID3D12Resource* source,
        ID3D12Resource* count,
        const Options& options) noexcept;

    // Transitions scratch resources back to COMMON in a single ResourceBarrier call before Close().
    void FinalizeListToCommon(ID3D12GraphicsCommandList* list, ListScratch& scratch) noexcept;

private:
    static constexpr size_t kMaxPooledScratches = 64u;
    static constexpr size_t kMaxInFlightScratches = 128u;
    static constexpr UINT64 kMaxPooledTotalBytes = 64ull * 1024ull * 1024ull;

    HRESULT EnsurePipeline() noexcept;
    void SweepCompletedInFlightLocked() noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12Resource> dummy_;
    std::atomic<bool> pipelineReady_{false};
    std::mutex pipelineMutex_;
    std::mutex poolMutex_;
    std::array<ListScratch, kMaxPooledScratches> scratchPool_{};
    size_t scratchPoolCount_ = 0u;
    std::array<ListScratch, kMaxInFlightScratches> inFlightPool_{};
    size_t inFlightPoolCount_ = 0u;
    UINT64 pooledBytes_ = 0ull;
};

// Flushes any deferred translated-graphics RT/DS transitions back to COMMON on desktopList.
// Safe no-op when deferred output barriers are inactive or no RT/DS transitions are pending.
void FlushTranslatedOutputBarriersForDesktopList(ID3D12GraphicsCommandList* desktopList) noexcept;

// Enables or disables deferred RT/DS output barriers across consecutive translated draws.
// Callers enabling this must invoke FlushTranslatedOutputBarriersForDesktopList() before
// ClearRTV/ClearDSV, Copy, Compute Dispatch, ResourceBarrier, and Close on the same list.
void SetTranslatedDeferredOutputBarriersEnabled(bool enabled) noexcept;

} // namespace pc_compat
