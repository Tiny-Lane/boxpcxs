#include "translated_indirect_clamp.h"
#include "translated_indirect_shader.h"
#include "translated_runtime_helpers.h"
#include "../memory/scarlett_native_allocation_telemetry.h"
#include "../memory/scarlett_resource_pool_core.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace pc_compat {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kInternalFlagWriteCount = 1u << 3;
constexpr UINT kInternalFlagResetBudget = 1u << 31;

NativeAllocationCounters g_indirectArguments;
NativeAllocationCounters g_indirectBudget;
NativeAllocationCounters g_indirectBatchUpload;
std::atomic<uint64_t> g_indirectMemoryTrackingFailures{0ull};

void TrackIndirectAllocation(ID3D12Device& device, ID3D12Resource* resource,
                             NativeAllocationCounters& counters) noexcept
{
    if (!resource) return;
    constexpr GUID key{0x2d6a2c47u, 0x63b8u, 0x421du,
        {0xa7u, 0xa5u, 0x26u, 0xb4u, 0xc1u, 0x6du, 0x35u, 0x29u}};
    NativeAllocationTelemetryTag::Attach(device, *resource, key, counters, g_indirectMemoryTrackingFailures);
}

struct IndirectJobGpuDesc {
    UINT kind;
    UINT strideBytes;
    UINT payloadOffsetBytes;
    UINT maxRecords;
    UINT srcArgsOffsetBytes;
    UINT dstArgsOffsetBytes;
    UINT flags;
    UINT countOffsetBytes;
    UINT countRecordBase;
    UINT dispatchFlags;
    std::array<UINT, 3> threadGroupSize;
    UINT srcSlot;
    UINT countSlot;
    UINT firstRecord;
};
static_assert(sizeof(IndirectJobGpuDesc) == ScarlettIndirectClampPass::kLiveBatchJobDescBytes);

struct LiveBatchTableHeader {
    UINT jobCount;
    UINT totalRecords;
    UINT flags;
    UINT reserved1;
};
static_assert(sizeof(LiveBatchTableHeader) == ScarlettIndirectClampPass::kLiveBatchHeaderBytes);

IndirectJobGpuDesc MakeGpuJob(
    const ScarlettIndirectClampPass::Options& options,
    UINT srcOffset, UINT dstOffset, UINT countOffset,
    UINT srcSlot, UINT countSlot, UINT firstRecord) noexcept
{
    const UINT gpuFlags = options.flags & ~ScarlettIndirectClampPass::kFlagXboxMeshX;
    return {
        static_cast<UINT>(options.kind), options.strideBytes, options.payloadOffsetBytes,
        options.maxRecords, srcOffset, dstOffset,
        gpuFlags | (options.writeCountToScratch ? kInternalFlagWriteCount : 0u),
        countOffset, options.countRecordBase, options.dispatchFlags,
        options.threadGroupSize, srcSlot, countSlot, firstRecord
    };
}

HRESULT CreateUploadBuffer(
    ID3D12Device* device,
    UINT64 bytes,
    ComPtr<ID3D12Resource>& out) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    return device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(out.ReleaseAndGetAddressOf()));
}

bool CoversBufferRange(
    ID3D12Resource* resource,
    UINT64 offset,
    UINT64 size,
    bool requireSrvReadable,
    bool* outAllowUav = nullptr,
    UINT64* outGpuVa = nullptr,
    bool* outIsUploadHeap = nullptr) noexcept
{
    if (outAllowUav) *outAllowUav = false;
    if (outGpuVa) *outGpuVa = 0ull;
    if (outIsUploadHeap) *outIsUploadHeap = false;
    if (!resource) return false;
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return false;
    bool isCpuUpload = false;
    if (requireSrvReadable || outIsUploadHeap) {
        if (requireSrvReadable && (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
            return false;
        }
        D3D12_HEAP_PROPERTIES heapProps{};
        if (SUCCEEDED(resource->GetHeapProperties(&heapProps, nullptr))) {
            if (requireSrvReadable && heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
                return false;
            }
            isCpuUpload = heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
                heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD;
        }
    }
    const UINT64 gpuVa = resource->GetGPUVirtualAddress();
    if (!gpuVa) return false;
    if (outAllowUav && !isCpuUpload &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
        *outAllowUav = true;
    }
    if (outGpuVa) *outGpuVa = gpuVa;
    if (outIsUploadHeap) *outIsUploadHeap = isCpuUpload;
    return offset <= desc.Width && size <= (desc.Width - offset);
}

bool CoversBufferRangeFast(
    ID3D12Resource* resource,
    UINT64 offset,
    UINT64 size,
    const ScarlettIndirectClampPass::KnownBufferInfo& known,
    bool* outAllowUav = nullptr,
    UINT64* outGpuVa = nullptr,
    bool* outIsUploadHeap = nullptr) noexcept
{
    if (!known.valid) {
        return CoversBufferRange(resource, offset, size, true, outAllowUav, outGpuVa, outIsUploadHeap);
    }
    if (outAllowUav) *outAllowUav = false;
    if (outGpuVa) *outGpuVa = 0ull;
    if (outIsUploadHeap) *outIsUploadHeap = false;
    if (!resource || !known.gpuVa || (known.gpuVa & 3ull) != 0ull) return false;
    if (offset > known.widthBytes || size > (known.widthBytes - offset)) return false;
    if (outAllowUav) *outAllowUav = !known.isUploadHeap && known.allowUav;
    if (outGpuVa) *outGpuVa = known.gpuVa;
    if (outIsUploadHeap) *outIsUploadHeap = known.isUploadHeap;
    return true;
}

bool SplitBufferOffsetForRawView(
    UINT64 byteOffset,
    UINT64 accessBytes,
    UINT64& outBaseShift,
    UINT& outRelativeOffset) noexcept
{
    if (accessBytes > 0xFFFFFFFFull) return false;
    const UINT64 baseShift = ScarlettIndirectClampPass::ComputeRawViewBaseShift(byteOffset, accessBytes);
    const UINT64 relative = byteOffset - baseShift;
    if (relative > (0xFFFFFFFFull - accessBytes)) return false;
    outBaseShift = baseShift;
    outRelativeOffset = static_cast<UINT>(relative);
    return true;
}

struct ValidatedJobInfo {
    bool hasCount = false;
    bool srcAllowUav = false;
    bool countAllowUav = false;
    bool srcIsUploadHeap = false;
    bool countIsUploadHeap = false;
    UINT64 recordBytes = 0ull;
    UINT64 scratchBytes = 0ull;
    UINT64 srcBaseShift = 0ull;
    UINT64 countBaseShift = 0ull;
    UINT srcRelOffset = 0u;
    UINT dstRelOffset = 0u;
    UINT countRelOffset = 0u;
    UINT64 srcGpuVa = 0ull;
    UINT64 countGpuVa = 0ull;
};

bool ValidateOptionsBasic(
    const ScarlettIndirectClampPass::Options& options,
    UINT64& outRecordBytes,
    UINT64& outScratchBytes,
    bool& outHasCount) noexcept
{
    outRecordBytes = 0ull;
    outScratchBytes = 0ull;
    const bool xboxMeshX = (options.flags & ScarlettIndirectClampPass::kFlagXboxMeshX) != 0u;
    const bool xboxDispatchX = (options.flags & ScarlettIndirectClampPass::kFlagXboxDispatchX) != 0u;
    const bool sampleMesh = (options.flags & ScarlettIndirectClampPass::kFlagMeshProbe) != 0u;
    const UINT payloadBytes =
        ScarlettIndirectClampPass::SourcePayloadSizeBytes(options.kind, options.flags);
    outHasCount = (options.flags & ScarlettIndirectClampPass::kFlagHasCountBuffer) != 0u;
    constexpr UINT kAllowedFlags =
        ScarlettIndirectClampPass::kFlagHasCountBuffer |
        ScarlettIndirectClampPass::kFlagXboxDispatchX |
        ScarlettIndirectClampPass::kFlagPreservePrefix |
        ScarlettIndirectClampPass::kFlagXboxMeshX |
        ScarlettIndirectClampPass::kFlagMeshProbe;

    if (payloadBytes == 0u ||
        (sampleMesh && (options.kind != IndirectArgumentKind::DispatchMesh ||
                        options.maxRecords != 1u || outHasCount)) ||
        (xboxMeshX && options.kind != IndirectArgumentKind::DispatchMesh) ||
        ((xboxDispatchX || options.dispatchFlags != 0u) &&
         options.kind != IndirectArgumentKind::Dispatch) ||
        (options.kind == IndirectArgumentKind::Dispatch &&
         (options.threadGroupSize[0] == 0u || options.threadGroupSize[1] == 0u ||
          options.threadGroupSize[2] == 0u)) ||
        (options.flags & ~kAllowedFlags) != 0u ||
        (options.writeCountToScratch && (!outHasCount || options.maxRecords == 0u)) ||
        (options.countRecordBase != 0u && (!outHasCount || !options.writeCountToScratch)) ||
        ((options.strideBytes | options.payloadOffsetBytes) & 3u) != 0u ||
        ((options.srcArgsOffsetBytes | options.dstArgsOffsetBytes | options.countOffsetBytes) & 3ull) != 0ull ||
        options.payloadOffsetBytes > options.strideBytes ||
        payloadBytes > (options.strideBytes - options.payloadOffsetBytes) ||
        options.maxRecords > ScarlettIndirectClampPass::kMaxRecordsPerCall) {
        return false;
    }

    if (options.maxRecords == 0u) return true;
    outRecordBytes = static_cast<UINT64>(options.strideBytes) * options.maxRecords;
    const UINT64 extraCount = options.writeCountToScratch ? sizeof(UINT) : 0ull;
    if (outRecordBytes > (UINT64_MAX - extraCount)) return false;
    outScratchBytes = outRecordBytes + extraCount;
    return true;
}

bool ValidateJobAgainstScratch(
    const ScarlettIndirectClampPass::BatchJob& job,
    ID3D12Resource* args,
    UINT64 argsCapacityBytes,
    UINT64 argsGpuVa,
    UINT64 dummyGpuVa,
    ValidatedJobInfo& out) noexcept
{
    out = {};
    if (!ValidateOptionsBasic(job.options, out.recordBytes, out.scratchBytes, out.hasCount)) {
        return false;
    }
    if (job.options.maxRecords == 0u) return true;
    if (job.source == args ||
        !CoversBufferRangeFast(
            job.source, job.options.srcArgsOffsetBytes, out.recordBytes,
            job.options.knownSource, &out.srcAllowUav, &out.srcGpuVa, &out.srcIsUploadHeap) ||
        !args || !argsGpuVa ||
        job.options.dstArgsOffsetBytes > argsCapacityBytes ||
        out.scratchBytes > (argsCapacityBytes - job.options.dstArgsOffsetBytes)) {
        return false;
    }
    if (out.hasCount) {
        if (job.count == args ||
            !CoversBufferRangeFast(
                job.count, job.options.countOffsetBytes, 4ull,
                job.options.knownCount, &out.countAllowUav, &out.countGpuVa, &out.countIsUploadHeap)) {
            return false;
        }
    } else {
        out.countGpuVa = dummyGpuVa;
    }
    UINT64 dstBaseShift = 0ull;
    if (!SplitBufferOffsetForRawView(
            job.options.srcArgsOffsetBytes, out.recordBytes, out.srcBaseShift, out.srcRelOffset) ||
        !SplitBufferOffsetForRawView(
            job.options.dstArgsOffsetBytes, out.scratchBytes, dstBaseShift, out.dstRelOffset) ||
        dstBaseShift != 0ull) {
        return false;
    }
    if (out.hasCount &&
        !SplitBufferOffsetForRawView(
            job.options.countOffsetBytes, 4ull, out.countBaseShift, out.countRelOffset)) {
        return false;
    }
    return out.srcGpuVa != 0ull && out.countGpuVa != 0ull &&
           ((out.srcGpuVa | argsGpuVa | out.countGpuVa) & 3ull) == 0ull;
}

bool RangesOverlap(UINT64 aStart, UINT64 aEnd, UINT64 bStart, UINT64 bEnd) noexcept
{
    return aStart < bEnd && bStart < aEnd;
}

bool OptionsMatchWindowParams(
    const ScarlettIndirectClampPass::Options& opts,
    IndirectArgumentKind kind,
    UINT strideBytes,
    UINT payloadOffsetBytes,
    UINT flags,
    UINT dispatchFlags,
    const std::array<UINT, 3>& threadGroupSize) noexcept
{
    return opts.kind == kind &&
           opts.strideBytes == strideBytes &&
           opts.payloadOffsetBytes == payloadOffsetBytes &&
           opts.flags == flags &&
           opts.dispatchFlags == dispatchFlags &&
           opts.threadGroupSize == threadGroupSize;
}

} // namespace

int FormatIndirectMemoryTelemetry(char* buffer, size_t bufferSize) noexcept
{
    if (!NativeAllocationTelemetryEnabled()) return 0;

    const auto args = g_indirectArguments.Snapshot();
    const auto budget = g_indirectBudget.Snapshot();
    const auto batchUpload = g_indirectBatchUpload.Snapshot();
    const auto ull = [](uint64_t value) { return static_cast<unsigned long long>(value); };
    return std::snprintf(
        buffer, bufferSize,
        "[pc_compat][indirect_memory] trackingFailures=%llu "
        "args(liveCount=%llu liveBytes=%llu allocatedBytes=%llu releasedBytes=%llu) "
        "budget(liveCount=%llu liveBytes=%llu allocatedBytes=%llu releasedBytes=%llu) "
        "batchUpload(liveCount=%llu liveBytes=%llu allocatedBytes=%llu releasedBytes=%llu)\n",
        ull(g_indirectMemoryTrackingFailures.load(std::memory_order_relaxed)),
        ull(args.liveCount), ull(args.liveBytes), ull(args.allocatedBytes), ull(args.releasedBytes),
        ull(budget.liveCount), ull(budget.liveBytes), ull(budget.allocatedBytes), ull(budget.releasedBytes),
        ull(batchUpload.liveCount), ull(batchUpload.liveBytes), ull(batchUpload.allocatedBytes),
        ull(batchUpload.releasedBytes));
}

// ---------------------------------------------------------------------------
// ListScratch
// ---------------------------------------------------------------------------

void ScarlettIndirectClampPass::ListScratch::ReleaseBatchJobTableMapping() noexcept
{
    CloseLiveBatch();
    if (batchJobTable_ && batchJobTableMapped_) {
        batchJobTable_->Unmap(0u, nullptr);
        batchJobTableMapped_ = nullptr;
    }
}

ScarlettIndirectClampPass::ListScratch::~ListScratch() noexcept
{
    ReleaseBatchJobTableMapping();
}

ScarlettIndirectClampPass::ListScratch::ListScratch(ListScratch&& other) noexcept
    : arguments_(std::move(other.arguments_)),
      budget_(std::move(other.budget_)),
      budgetProbe_(std::move(other.budgetProbe_)),
      meshCaptureProbes_(std::move(other.meshCaptureProbes_)),
      budgetProbeGeneration_(std::exchange(other.budgetProbeGeneration_, 0ull)),
      meshCaptureGeneration_(std::exchange(other.meshCaptureGeneration_, 0ull)),
      budgetNeedsReset_(other.budgetNeedsReset_),
      budgetInUav_(other.budgetInUav_),
      hasMeshProbe_(std::exchange(other.hasMeshProbe_, false)),
      batchJobTable_(std::move(other.batchJobTable_)),
      retiredBatchJobTables_(std::move(other.retiredBatchJobTables_)),
      batchJobTableMapped_(other.batchJobTableMapped_),
      argumentsGpuVa_(other.argumentsGpuVa_),
      batchJobTableGpuVa_(other.batchJobTableGpuVa_),
      retainedBatchJobTable_(other.retainedBatchJobTable_),
      capacityBytes_(other.capacityBytes_),
      batchJobTableCapacityBytes_(other.batchJobTableCapacityBytes_),
      batchJobTableCursorBytes_(other.batchJobTableCursorBytes_),
      cursorBytes_(other.cursorBytes_),
      recordingGeneration_(other.recordingGeneration_),
      retainedGeneration_(other.retainedGeneration_),
      argumentState_(other.argumentState_),
      pendingMergedExec_(other.pendingMergedExec_),
      hasGlobalUavSync_(other.hasGlobalUavSync_),
      dirtyUavSyncOverflow_(other.dirtyUavSyncOverflow_),
      syncedBarrierEpoch_(other.syncedBarrierEpoch_),
      dirtyUavSyncResources_(other.dirtyUavSyncResources_),
      dirtyUavSyncCount_(other.dirtyUavSyncCount_),
      syncedUavResources_(other.syncedUavResources_),
      syncedUavResourceCount_(other.syncedUavResourceCount_),
      syncedUavResourcesEpoch_(other.syncedUavResourcesEpoch_),
      recentInputs_(other.recentInputs_),
      recentInputCount_(other.recentInputCount_),
      lastOpenEmittedGlobalUav_(other.lastOpenEmittedGlobalUav_),
      lastOpenEmittedTargetedUav_(other.lastOpenEmittedTargetedUav_)
{
    other.batchJobTableMapped_ = nullptr;
    other.argumentsGpuVa_ = 0ull;
    other.batchJobTableGpuVa_ = 0ull;
    other.retainedBatchJobTable_ = nullptr;
    other.capacityBytes_ = 0u;
    other.batchJobTableCapacityBytes_ = 0u;
    other.batchJobTableCursorBytes_ = 0u;
    other.cursorBytes_ = 0u;
    other.recordingGeneration_ = 0ull;
    other.retainedGeneration_ = 0ull;
    other.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    other.pendingMergedExec_ = {};
    other.hasGlobalUavSync_ = false;
    other.dirtyUavSyncOverflow_ = false;
    other.syncedBarrierEpoch_ = 0ull;
    other.dirtyUavSyncCount_ = 0u;
    other.syncedUavResourceCount_ = 0u;
    other.syncedUavResourcesEpoch_ = 0ull;
    other.recentInputCount_ = 0u;
    other.lastOpenEmittedGlobalUav_ = false;
    other.lastOpenEmittedTargetedUav_ = false;
    other.liveBatch_.reset();
}

ScarlettIndirectClampPass::ListScratch&
ScarlettIndirectClampPass::ListScratch::operator=(ListScratch&& other) noexcept
{
    if (this == &other) return *this;
    ReleaseBatchJobTableMapping();
    arguments_ = std::move(other.arguments_);
    budget_ = std::move(other.budget_);
    budgetProbe_ = std::move(other.budgetProbe_);
    meshCaptureProbes_ = std::move(other.meshCaptureProbes_);
    budgetProbeGeneration_ = std::exchange(other.budgetProbeGeneration_, 0ull);
    meshCaptureGeneration_ = std::exchange(other.meshCaptureGeneration_, 0ull);
    budgetNeedsReset_ = other.budgetNeedsReset_;
    budgetInUav_ = other.budgetInUav_;
    hasMeshProbe_ = std::exchange(other.hasMeshProbe_, false);
    batchJobTable_ = std::move(other.batchJobTable_);
    retiredBatchJobTables_ = std::move(other.retiredBatchJobTables_);
    batchJobTableMapped_ = other.batchJobTableMapped_;
    argumentsGpuVa_ = other.argumentsGpuVa_;
    batchJobTableGpuVa_ = other.batchJobTableGpuVa_;
    retainedBatchJobTable_ = other.retainedBatchJobTable_;
    capacityBytes_ = other.capacityBytes_;
    batchJobTableCapacityBytes_ = other.batchJobTableCapacityBytes_;
    batchJobTableCursorBytes_ = other.batchJobTableCursorBytes_;
    cursorBytes_ = other.cursorBytes_;
    recordingGeneration_ = other.recordingGeneration_;
    retainedGeneration_ = other.retainedGeneration_;
    argumentState_ = other.argumentState_;
    pendingMergedExec_ = other.pendingMergedExec_;
    hasGlobalUavSync_ = other.hasGlobalUavSync_;
    dirtyUavSyncOverflow_ = other.dirtyUavSyncOverflow_;
    syncedBarrierEpoch_ = other.syncedBarrierEpoch_;
    dirtyUavSyncResources_ = other.dirtyUavSyncResources_;
    dirtyUavSyncCount_ = other.dirtyUavSyncCount_;
    syncedUavResources_ = other.syncedUavResources_;
    syncedUavResourceCount_ = other.syncedUavResourceCount_;
    syncedUavResourcesEpoch_ = other.syncedUavResourcesEpoch_;
    recentInputs_ = other.recentInputs_;
    recentInputCount_ = other.recentInputCount_;
    lastOpenEmittedGlobalUav_ = other.lastOpenEmittedGlobalUav_;
    lastOpenEmittedTargetedUav_ = other.lastOpenEmittedTargetedUav_;
    liveBatch_.reset();

    other.batchJobTableMapped_ = nullptr;
    other.argumentsGpuVa_ = 0ull;
    other.batchJobTableGpuVa_ = 0ull;
    other.retainedBatchJobTable_ = nullptr;
    other.capacityBytes_ = 0u;
    other.batchJobTableCapacityBytes_ = 0u;
    other.batchJobTableCursorBytes_ = 0u;
    other.cursorBytes_ = 0u;
    other.recordingGeneration_ = 0ull;
    other.retainedGeneration_ = 0ull;
    other.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    other.pendingMergedExec_ = {};
    other.hasGlobalUavSync_ = false;
    other.dirtyUavSyncOverflow_ = false;
    other.syncedBarrierEpoch_ = 0ull;
    other.dirtyUavSyncCount_ = 0u;
    other.syncedUavResourceCount_ = 0u;
    other.syncedUavResourcesEpoch_ = 0ull;
    other.recentInputCount_ = 0u;
    other.lastOpenEmittedGlobalUav_ = false;
    other.lastOpenEmittedTargetedUav_ = false;
    other.liveBatch_.reset();
    return *this;
}

bool ScarlettIndirectClampPass::ListScratch::HasInFlightExternalReferences() const noexcept
{
    auto hasExternal = [](ID3D12Resource* res) noexcept -> bool {
        return res != nullptr && !pool_core::IsComExclusivelyOwned(res);
    };
    if (hasExternal(arguments_.Get()) || hasExternal(budget_.Get()) ||
        hasExternal(batchJobTable_.Get())) {
        return true;
    }
    for (const auto& retired : retiredBatchJobTables_) {
        if (hasExternal(retired.Get())) return true;
    }
    return false;
}

bool ScarlettIndirectClampPass::ListScratch::TrackMeshCaptureProbe(ID3D12Resource* probe) noexcept
try
{
    meshCaptureProbes_.emplace_back(probe);
    meshCaptureGeneration_ = recordingGeneration_;
    return true;
}
catch (...) { return false; }

bool ScarlettIndirectClampPass::ListScratch::TryReserveRange(
    UINT byteCount,
    UINT64& outDstOffsetBytes) noexcept
{
    if (!arguments_ || (byteCount & 3u) != 0u ||
        byteCount > capacityBytes_ || cursorBytes_ > (capacityBytes_ - byteCount)) {
        return false;
    }
    outDstOffsetBytes = static_cast<UINT64>(cursorBytes_);
    cursorBytes_ += byteCount;
    return true;
}

void ScarlettIndirectClampPass::ListScratch::CloseLiveBatch() noexcept
{
    if (!liveBatch_) return;
    if (liveBatch_->open &&
        liveBatch_->jobTableResource == batchJobTable_.Get() &&
        liveBatch_->sliceOffsetBytes <= batchJobTableCapacityBytes_ &&
        kLiveBatchTableBytes <= (batchJobTableCapacityBytes_ - liveBatch_->sliceOffsetBytes) &&
        batchJobTableCursorBytes_ == (liveBatch_->sliceOffsetBytes + kLiveBatchTableBytes)) {
        const UINT usedSliceBytes =
            kLiveBatchHeaderBytes + liveBatch_->jobCount * kLiveBatchJobDescBytes;
        if (usedSliceBytes <= kLiveBatchTableBytes) {
            batchJobTableCursorBytes_ = liveBatch_->sliceOffsetBytes + usedSliceBytes;
        }
    }
    liveBatch_->open = false;
    liveBatch_->gpuImmutableInputsOnly = false;
    liveBatch_->epoch = 0ull;
    liveBatch_->recordingGeneration = 0ull;
    liveBatch_->ownerThreadId = 0u;
    liveBatch_->sliceOffsetBytes = 0u;
    liveBatch_->headerFlags = 0u;
    liveBatch_->jobTableResource = nullptr;
    liveBatch_->headerCpu = nullptr;
    liveBatch_->jobsCpu = nullptr;
    liveBatch_->jobCount = 0u;
    liveBatch_->totalRecords = 0u;
    liveBatch_->inputCount = 0u;
    liveBatch_->dstRangeCount = 0u;
    liveBatch_->dedupCount = 0u;
    liveBatch_->writeLogCount = 0u;
    liveBatch_->window = {};
    liveBatch_->lastSingle = {};
}

void ScarlettIndirectClampPass::ListScratch::ResetRecordingCursors(
    UINT64 recordingGeneration) noexcept
{
    CloseLiveBatch();
    cursorBytes_ = 0u;
    batchJobTableCursorBytes_ = 0u;
    retainedBatchJobTable_ = nullptr;
    pendingMergedExec_ = {};
    if (recordingGeneration != 0ull && pendingGlobalUavGen_ == recordingGeneration) {
        hasGlobalUavSync_ = true;
        syncedBarrierEpoch_ = pendingGlobalUavEpoch_;
    } else {
        hasGlobalUavSync_ = false;
        syncedBarrierEpoch_ = 0ull;
    }
    pendingGlobalUavGen_ = 0ull;
    pendingGlobalUavEpoch_ = 0ull;
    dirtyUavSyncOverflow_ = false;
    dirtyUavSyncCount_ = 0u;
    syncedUavResourceCount_ = 0u;
    syncedUavResourcesEpoch_ = 0ull;
    recentInputCount_ = 0u;
    lastOpenEmittedGlobalUav_ = false;
    lastOpenEmittedTargetedUav_ = false;
    recordingGeneration_ = recordingGeneration;
}

UINT ScarlettIndirectClampPass::ListScratch::FindLiveBatchInputSlot(
    const ID3D12Resource* resource,
    UINT64 baseShift) const noexcept
{
    if (!HasOpenLiveBatch() || !resource) return kMaxBatchInputBuffers;
    for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
        if (liveBatch_->inputs[s].resource == resource &&
            liveBatch_->inputs[s].baseShift == baseShift) {
            return s;
        }
    }
    return kMaxBatchInputBuffers;
}

void ScarlettIndirectClampPass::ListScratch::ExpandInputReadRange(
    UINT slot, UINT64 begin, UINT64 end) noexcept
{
    if (!HasOpenLiveBatch() || slot >= liveBatch_->inputCount || begin >= end) return;
    auto& inp = liveBatch_->inputs[slot];
    if (inp.readBegin > begin) inp.readBegin = begin;
    if (inp.readEnd < end) inp.readEnd = end;
}

bool ScarlettIndirectClampPass::ListScratch::HasOverlappingWriteLog(
    const ID3D12Resource* resource, UINT64 begin, UINT64 end) const noexcept
{
    if (!HasOpenLiveBatch() || !resource || begin >= end) return false;
    for (UINT i = 0u; i < liveBatch_->writeLogCount; ++i) {
        const auto& w = liveBatch_->writeLog[i];
        if ((w.resource == nullptr || w.resource == resource) &&
            RangesOverlap(begin, end, w.begin, w.end)) {
            return true;
        }
    }
    return false;
}

bool ScarlettIndirectClampPass::ListScratch::HasOverlappingLiveBatchDstRange(
    UINT64 start, UINT64 end) const noexcept
{
    if (!HasOpenLiveBatch()) return false;
    for (UINT i = 0u; i < liveBatch_->dstRangeCount; ++i) {
        if (RangesOverlap(start, end, liveBatch_->dstRanges[i].start, liveBatch_->dstRanges[i].end)) {
            return true;
        }
    }
    return false;
}

bool ScarlettIndirectClampPass::ListScratch::LiveBatchTracksResource(
    const ID3D12Resource* resource) const noexcept
{
    if (!resource || !HasOpenLiveBatch()) return false;
    for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
        if (liveBatch_->inputs[s].resource == resource) return true;
    }
    return false;
}

bool ScarlettIndirectClampPass::ListScratch::InvalidateLiveBatchResource(
    const ID3D12Resource* resource) noexcept
{
    NotePotentialResourceUavWrite(resource);
    return InvalidateLiveBatchRange(resource, 0ull, UINT64_MAX);
}

bool ScarlettIndirectClampPass::ListScratch::InvalidateLiveBatchRange(
    const ID3D12Resource* resource, UINT64 begin, UINT64 end) noexcept
{
    if (!HasOpenLiveBatch()) return false;
    if (!resource) {
        if (!liveBatch_->gpuImmutableInputsOnly) {
            CloseLiveBatch();
            return true;
        }
        return false;
    }
    if (begin >= end) return false;

    const bool fullResource = (begin == 0ull && end == UINT64_MAX);
    bool matched = false;

    // Clear walking window if its source range overlaps the modified bytes.
    if (liveBatch_->window.active && liveBatch_->window.resource == resource &&
        (fullResource || RangesOverlap(begin, end, liveBatch_->window.srcBegin, liveBatch_->window.srcEnd))) {
        liveBatch_->window = {};
        matched = true;
    }
    if (liveBatch_->lastSingle.valid && liveBatch_->lastSingle.resource == resource) {
        const UINT64 lsBegin = liveBatch_->lastSingle.srcOffset;
        const UINT64 lsEnd = lsBegin + liveBatch_->lastSingle.strideBytes;
        if (fullResource || RangesOverlap(begin, end, lsBegin, lsEnd)) {
            liveBatch_->lastSingle = {};
        }
    }

    // Prune dedup entries overlapping the modified range.
    for (UINT i = 0u; i < liveBatch_->dedupCount; ++i) {
        auto& d = liveBatch_->dedupKeys[i];
        bool conflict = false;
        if (d.source == resource) {
            const UINT64 dEnd = d.srcOffset + static_cast<UINT64>(d.maxRecords) * d.strideBytes;
            if (fullResource || RangesOverlap(begin, end, d.srcOffset, dEnd)) {
                conflict = true;
            }
        }
        if (!conflict && d.count == resource) {
            if (fullResource || RangesOverlap(begin, end, d.countOffset, d.countOffset + 4ull)) {
                conflict = true;
            }
        }
        if (conflict) {
            d.source = nullptr;
            d.count = nullptr;
            matched = true;
        }
    }

    // Record sub-range write in the batch WriteLog so future appends reading the
    // modified bytes reopen cleanly after the write, while disjoint byte ranges
    // on the same buffer can continue using the open live batch.
    bool logOverflowed = false;
    if (!fullResource) {
        if (liveBatch_->writeLogCount < kMaxWriteLogEntries) {
            liveBatch_->writeLog[liveBatch_->writeLogCount++] = WriteLogEntry{resource, begin, end};
        } else {
            logOverflowed = true;
        }
    }

    UINT remainingValid = 0u;
    for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
        auto& inp = liveBatch_->inputs[s];
        if (inp.resource == resource) {
            const bool unread = (inp.readBegin >= inp.readEnd);
            const bool overlapsSlot =
                fullResource || logOverflowed || unread ||
                RangesOverlap(begin, end, inp.readBegin, inp.readEnd);
            if (overlapsSlot) {
                inp.resource = nullptr;
                inp.baseShift = 0ull;
                inp.readBegin = UINT64_MAX;
                inp.readEnd = 0ull;
                matched = true;
            } else {
                ++remainingValid;
            }
        } else if (inp.resource != nullptr) {
            ++remainingValid;
        }
    }
    if (matched && remainingValid == 0u) {
        CloseLiveBatch();
    }
    return matched;
}

bool ScarlettIndirectClampPass::ListScratch::LiveBatchInputsMayBeWritten(
    std::span<ID3D12Resource* const> writers, bool unknownWrites) const noexcept
{
    if (!HasOpenLiveBatch() || IsLiveBatchGpuImmutableInputsOnly()) return false;
    return unknownWrites || std::any_of(writers.begin(), writers.end(), [this](auto* writer) {
        return LiveBatchTracksResource(writer);
    });
}

ScarlettIndirectClampPass::LiveBatchAppendStatus
ScarlettIndirectClampPass::ListScratch::CheckLiveBatchAppend(
    UINT64 epoch,
    UINT64 recordingGeneration,
    UINT32 ownerThreadId,
    const BatchJob& job) const noexcept
{
    if (!HasOpenLiveBatch() ||
        liveBatch_->recordingGeneration != recordingGeneration ||
        liveBatch_->ownerThreadId != ownerThreadId) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }
    if (liveBatch_->epoch != epoch) {
        return LiveBatchAppendStatus::EpochChanged;
    }
    if (!IsValid() ||
        argumentState_ != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        !liveBatch_->jobTableResource ||
        liveBatch_->jobTableResource != batchJobTable_.Get() ||
        !liveBatch_->headerCpu || !liveBatch_->jobsCpu ||
        liveBatch_->jobCount == 0u || liveBatch_->jobCount >= kMaxBatchJobs ||
        job.options.maxRecords == 0u ||
        job.options.maxRecords > kMaxBatchTotalRecords ||
        liveBatch_->totalRecords > (kMaxBatchTotalRecords - job.options.maxRecords)) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }

    UINT64 recordBytes = 0ull;
    UINT64 scratchBytes = 0ull;
    bool hasCount = false;
    if (!ValidateOptionsBasic(job.options, recordBytes, scratchBytes, hasCount) ||
        !job.source || (hasCount && !job.count)) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }
    if (job.options.dstArgsOffsetBytes > (0xFFFFFFFFull - scratchBytes) ||
        job.options.dstArgsOffsetBytes > static_cast<UINT64>(capacityBytes_) ||
        scratchBytes > (static_cast<UINT64>(capacityBytes_) - job.options.dstArgsOffsetBytes)) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }
    if (liveBatch_->gpuImmutableInputsOnly) {
        if ((job.options.knownSource.valid && !job.options.knownSource.isUploadHeap) ||
            (hasCount && job.options.knownCount.valid && !job.options.knownCount.isUploadHeap)) {
            return LiveBatchAppendStatus::InputLayoutChanged;
        }
    }

    const UINT64 srcEnd = job.options.srcArgsOffsetBytes + recordBytes;
    if (HasOverlappingWriteLog(job.source, job.options.srcArgsOffsetBytes, srcEnd)) {
        return LiveBatchAppendStatus::EpochChanged;
    }
    if (hasCount &&
        HasOverlappingWriteLog(job.count, job.options.countOffsetBytes, job.options.countOffsetBytes + 4ull)) {
        return LiveBatchAppendStatus::EpochChanged;
    }

    const UINT64 dstStart = job.options.dstArgsOffsetBytes;
    if (HasOverlappingLiveBatchDstRange(dstStart, dstStart + scratchBytes)) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }

    UINT64 srcBaseShift = 0ull;
    UINT srcRel = 0u;
    if (!SplitBufferOffsetForRawView(job.options.srcArgsOffsetBytes, recordBytes, srcBaseShift, srcRel)) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }
    if (FindLiveBatchInputSlot(job.source, srcBaseShift) >= liveBatch_->inputCount) {
        return LiveBatchAppendStatus::InputLayoutChanged;
    }

    if (hasCount) {
        UINT64 countBaseShift = 0ull;
        UINT countRel = 0u;
        if (!SplitBufferOffsetForRawView(job.options.countOffsetBytes, 4ull, countBaseShift, countRel)) {
            return LiveBatchAppendStatus::InvalidOrFull;
        }
        if (FindLiveBatchInputSlot(job.count, countBaseShift) >= liveBatch_->inputCount) {
            return LiveBatchAppendStatus::InputLayoutChanged;
        }
    }
    return LiveBatchAppendStatus::Ready;
}

bool ScarlettIndirectClampPass::ListScratch::TryFindDuplicateLiveBatchJob(
    UINT64 epoch,
    UINT64 recordingGeneration,
    UINT32 ownerThreadId,
    const BatchJob& job,
    UINT64& outDstOffsetBytes) const noexcept
{
    outDstOffsetBytes = 0ull;
    if (!HasOpenLiveBatch() ||
        liveBatch_->epoch != epoch ||
        liveBatch_->recordingGeneration != recordingGeneration ||
        liveBatch_->ownerThreadId != ownerThreadId ||
        argumentState_ != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        !job.source || job.options.maxRecords == 0u) {
        return false;
    }
    const bool hasCount = (job.options.flags & kFlagHasCountBuffer) != 0u;
    const UINT64 recordBytes = static_cast<UINT64>(job.options.strideBytes) * job.options.maxRecords;
    if (HasOverlappingWriteLog(job.source, job.options.srcArgsOffsetBytes,
                               job.options.srcArgsOffsetBytes + recordBytes)) {
        return false;
    }
    if (hasCount &&
        HasOverlappingWriteLog(job.count, job.options.countOffsetBytes, job.options.countOffsetBytes + 4ull)) {
        return false;
    }
    for (UINT i = 0u; i < liveBatch_->dedupCount; ++i) {
        const auto& d = liveBatch_->dedupKeys[i];
        if (d.source == job.source &&
            d.count == (hasCount ? job.count : nullptr) &&
            d.srcOffset == job.options.srcArgsOffsetBytes &&
            (!hasCount || d.countOffset == job.options.countOffsetBytes) &&
            d.kind == job.options.kind &&
            d.strideBytes == job.options.strideBytes &&
            d.payloadOffsetBytes == job.options.payloadOffsetBytes &&
            d.maxRecords == job.options.maxRecords &&
            d.flags == job.options.flags &&
            d.countRecordBase == job.options.countRecordBase &&
            d.dispatchFlags == job.options.dispatchFlags &&
            d.threadGroupSize == job.options.threadGroupSize &&
            d.writeCountToScratch == job.options.writeCountToScratch) {
            outDstOffsetBytes = d.dstOffset;
            return true;
        }
    }
    return false;
}

bool ScarlettIndirectClampPass::ListScratch::TryLookupWalkingWindow(
    UINT64 epoch,
    UINT64 recordingGeneration,
    UINT32 ownerThreadId,
    const ID3D12Resource* source,
    UINT64 srcOffset,
    const Options& options,
    UINT64& outDstOffsetBytes) const noexcept
{
    outDstOffsetBytes = 0ull;
    if (!HasOpenLiveBatch() ||
        !liveBatch_->window.active ||
        liveBatch_->epoch != epoch ||
        liveBatch_->recordingGeneration != recordingGeneration ||
        liveBatch_->ownerThreadId != ownerThreadId ||
        argumentState_ != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        options.maxRecords != 1u ||
        (options.flags & kFlagHasCountBuffer) != 0u ||
        options.writeCountToScratch) {
        return false;
    }
    const auto& w = liveBatch_->window;
    if (w.resource != source ||
        !OptionsMatchWindowParams(
            options, w.kind, w.strideBytes, w.payloadOffsetBytes,
            w.flags, w.dispatchFlags, w.threadGroupSize) ||
        srcOffset < w.srcBegin || srcOffset >= w.srcEnd) {
        return false;
    }
    const UINT64 relBytes = srcOffset - w.srcBegin;
    if ((relBytes % static_cast<UINT64>(w.strideBytes)) != 0ull) {
        return false;
    }
    if (HasOverlappingWriteLog(source, srcOffset, srcOffset + static_cast<UINT64>(w.strideBytes))) {
        return false;
    }
    outDstOffsetBytes = w.dstBase + relBytes;
    return true;
}

bool ScarlettIndirectClampPass::ListScratch::ShouldOpenWalkingWindow(
    const ID3D12Resource* source,
    UINT64 srcOffset,
    const Options& options) const noexcept
{
    if (!HasOpenLiveBatch() || !source || options.maxRecords != 1u ||
        (options.flags & kFlagHasCountBuffer) != 0u ||
        options.writeCountToScratch || options.strideBytes == 0u) {
        return false;
    }
    const auto& last = liveBatch_->lastSingle;
    if (!last.valid || last.resource != source) return false;
    if (!OptionsMatchWindowParams(
            options, last.kind, last.strideBytes, last.payloadOffsetBytes,
            last.flags, last.dispatchFlags, last.threadGroupSize)) {
        return false;
    }
    return srcOffset == (last.srcOffset + static_cast<UINT64>(last.strideBytes));
}

void ScarlettIndirectClampPass::ListScratch::NoteSingleRecordClamped(
    const ID3D12Resource* source,
    UINT64 srcOffset,
    const Options& options) noexcept
{
    if (!HasOpenLiveBatch() || !source || options.maxRecords != 1u ||
        (options.flags & kFlagHasCountBuffer) != 0u ||
        options.writeCountToScratch) {
        return;
    }
    liveBatch_->lastSingle = LastSingleRecordState{
        true, source, srcOffset, options.kind, options.strideBytes,
        options.payloadOffsetBytes, options.flags, options.dispatchFlags,
        options.threadGroupSize
    };
}

void ScarlettIndirectClampPass::ListScratch::RegisterWalkingWindow(
    const ID3D12Resource* source,
    const Options& options,
    UINT64 srcBegin,
    UINT64 dstBase,
    UINT recordCount) noexcept
{
    if (!HasOpenLiveBatch() || !source || recordCount < 2u || options.strideBytes == 0u) {
        return;
    }
    const UINT64 spanBytes = static_cast<UINT64>(recordCount) * static_cast<UINT64>(options.strideBytes);
    liveBatch_->window = WalkingWindowState{
        true, source, options.kind, options.strideBytes, options.payloadOffsetBytes,
        options.flags, options.dispatchFlags, options.threadGroupSize,
        srcBegin, srcBegin + spanBytes, dstBase, recordCount
    };
}

void ScarlettIndirectClampPass::ListScratch::ClearWalkingWindow() noexcept
{
    if (liveBatch_) {
        liveBatch_->window = {};
        liveBatch_->lastSingle = {};
    }
}

bool ScarlettIndirectClampPass::ListScratch::TryAccumulateMergedExec(
    ID3D12CommandSignature* cmdSig,
    ID3D12Resource* argsBuffer,
    UINT64 dstOffset,
    UINT strideBytes,
    UINT64 stateEpoch,
    PendingMergedExec& outFlushed,
    bool& outDidFlush) noexcept
{
    outFlushed = {};
    outDidFlush = false;
    if (!cmdSig || !argsBuffer || strideBytes == 0u) return false;

    if (pendingMergedExec_.count > 0u) {
        const UINT64 expectedNextOffset =
            pendingMergedExec_.firstDstOffset +
            static_cast<UINT64>(pendingMergedExec_.count) * pendingMergedExec_.strideBytes;
        const bool canMerge =
            pendingMergedExec_.cmdSig == cmdSig &&
            pendingMergedExec_.argsBuffer == argsBuffer &&
            pendingMergedExec_.strideBytes == strideBytes &&
            pendingMergedExec_.stateEpoch == stateEpoch &&
            pendingMergedExec_.count < kMaxMergedExecRecords &&
            dstOffset == expectedNextOffset;
        if (canMerge) {
            ++pendingMergedExec_.count;
            return true;
        }
        outFlushed = pendingMergedExec_;
        outDidFlush = true;
    }
    pendingMergedExec_ = PendingMergedExec{
        cmdSig, argsBuffer, dstOffset, strideBytes, 1u, stateEpoch
    };
    return true;
}

bool ScarlettIndirectClampPass::ListScratch::TakePendingMergedExec(
    PendingMergedExec& outFlushed) noexcept
{
    if (pendingMergedExec_.count == 0u) {
        outFlushed = {};
        return false;
    }
    outFlushed = pendingMergedExec_;
    pendingMergedExec_ = {};
    return true;
}

// ---------------------------------------------------------------------------
// ScarlettIndirectClampPass
// ---------------------------------------------------------------------------

ScarlettIndirectClampPass::ScarlettIndirectClampPass(
    ID3D12Device* device, bool diagnosticBudget, bool sampleMesh) noexcept
    : device_(device),
      diagnosticBudgetEnabled_(diagnosticBudget),
      meshProbeEnabled_(diagnosticBudget && sampleMesh)
{
}

HRESULT ScarlettIndirectClampPass::EnsureBatchPipeline() noexcept
{
    if (batchPipelineReady_.load(std::memory_order_acquire)) return S_OK;
    const std::lock_guard lock(batchPipelineMutex_);
    if (batchPipeline_) return S_OK;
    if (!device_) return E_POINTER;

    const auto& serializer = translated_detail::GetSystemD3D12Serialize();
    if (FAILED(serializer.status) || !serializer.serializeV1) {
        return FAILED(serializer.status) ? serializer.status : E_FAIL;
    }

    const bool diagBudget = diagnosticBudgetEnabled_;
    constexpr D3D_SHADER_MACRO defines[] = {{"INDIRECT_DIAG_BUDGET", "1"}, {nullptr, nullptr}};
    constexpr D3D_SHADER_MACRO meshDefines[] = {
        {"INDIRECT_DIAG_BUDGET", "1"}, {"INDIRECT_MESH_PROBE", "1"}, {nullptr, nullptr}};
    const auto* compileDefines = meshProbeEnabled_ ? meshDefines : (diagBudget ? defines : nullptr);

    std::vector<uint8_t> shaderBytes;
    std::string errorText;
    constexpr UINT kCompileFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
    if (!translated_detail::CompileOrLoadCachedDxbc(
            "indirect_clamp_unified",
            kIndirectConversionHlsl,
            sizeof(kIndirectConversionHlsl) - 1u,
            "Main",
            "cs_5_1",
            kCompileFlags,
            compileDefines,
            shaderBytes,
            &errorText) ||
        shaderBytes.empty()) {
        if (!errorText.empty()) {
            std::fprintf(stderr, "[indirect] %s\n", errorText.c_str());
        }
        return E_FAIL;
    }

    constexpr UINT kBatchRootParamCount = 3u + kMaxBatchInputBuffers;
    D3D12_ROOT_PARAMETER params[kBatchRootParamCount]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[0].Descriptor.ShaderRegister = 0u;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (UINT slot = 0u; slot < kMaxBatchInputBuffers; ++slot) {
        params[1u + slot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1u + slot].Descriptor.ShaderRegister = 1u + slot;
        params[1u + slot].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    params[1u + kMaxBatchInputBuffers].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1u + kMaxBatchInputBuffers].Descriptor.ShaderRegister = 0u;
    params[1u + kMaxBatchInputBuffers].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2u + kMaxBatchInputBuffers] = params[1u + kMaxBatchInputBuffers];
    params[2u + kMaxBatchInputBuffers].Descriptor.ShaderRegister = 1u;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = diagBudget ? kBatchRootParamCount : (kBatchRootParamCount - 1u);
    rsDesc.pParameters = params;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3DBlob> rootErrors;
    HRESULT hr = serializer.serializeV1(
        &rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, rootBlob.GetAddressOf(), rootErrors.GetAddressOf());
    if (FAILED(hr) || !rootBlob) {
        if (rootErrors && rootErrors->GetBufferPointer()) {
            OutputDebugStringA(static_cast<const char*>(rootErrors->GetBufferPointer()));
        }
        return FAILED(hr) ? hr : E_FAIL;
    }

    ComPtr<ID3D12RootSignature> root;
    hr = device_->CreateRootSignature(
        0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
        IID_PPV_ARGS(root.GetAddressOf()));
    if (FAILED(hr)) return hr;

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS.pShaderBytecode = shaderBytes.data();
    psoDesc.CS.BytecodeLength = shaderBytes.size();

    ComPtr<ID3D12PipelineState> pipeline;
    hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pipeline.GetAddressOf()));
    if (FAILED(hr)) return hr;

    ComPtr<ID3D12Resource> dummy;
    hr = translated_detail::CreateDefaultBuffer(device_.Get(), 4ull, false, dummy);
    if (FAILED(hr)) return hr;
    const UINT64 dummyGpuVa = dummy->GetGPUVirtualAddress();
    if (!dummyGpuVa || (dummyGpuVa & 3ull) != 0ull) return E_FAIL;

    dummy_.Swap(dummy);
    dummyGpuVa_ = dummyGpuVa;
    batchRoot_.Swap(root);
    batchPipeline_.Swap(pipeline);
    batchPipelineReady_.store(true, std::memory_order_release);
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::EnsureBatchJobTableCapacity(
    ListScratch& scratch, UINT byteCount) noexcept
{
    if (!device_ || byteCount == 0u || (byteCount & 15u) != 0u) return E_INVALIDARG;
    const bool needAlloc =
        !scratch.batchJobTable_ || !scratch.batchJobTableMapped_ ||
        byteCount > scratch.batchJobTableCapacityBytes_ ||
        scratch.batchJobTableCursorBytes_ > (scratch.batchJobTableCapacityBytes_ - byteCount);
    if (!needAlloc) return S_OK;

    constexpr UINT64 kMinPage = 65536ull;
    const UINT64 doubled = static_cast<UINT64>(scratch.batchJobTableCapacityBytes_) * 2ull;
    const UINT64 roundedReq = (static_cast<UINT64>(byteCount) + (kMinPage - 1ull)) & ~(kMinPage - 1ull);
    const UINT64 newCap64 = (std::max)(kMinPage, (std::max)(doubled, roundedReq));
    if (newCap64 > static_cast<UINT64>(UINT_MAX)) return E_OUTOFMEMORY;
    const UINT newCap = static_cast<UINT>(newCap64);

    ComPtr<ID3D12Resource> newTable;
    HRESULT hr = CreateUploadBuffer(device_.Get(), newCap, newTable);
    if (FAILED(hr)) return hr;
    // The same tag follows a replaced table into retiredBatchJobTables_ and
    // any submitted keep-alive references until final native release.
    TrackIndirectAllocation(*device_.Get(), newTable.Get(), g_indirectBatchUpload);
    static_cast<void>(newTable->SetName(L"Scarlett indirect clamp batch job table"));
    D3D12_RANGE emptyRead{0u, 0u};
    void* mapped = nullptr;
    hr = newTable->Map(0u, &emptyRead, &mapped);
    if (FAILED(hr) || !mapped) return FAILED(hr) ? hr : E_FAIL;

    if (scratch.batchJobTable_) {
        scratch.ReleaseBatchJobTableMapping();
        try {
            scratch.retiredBatchJobTables_.push_back(std::move(scratch.batchJobTable_));
        } catch (...) {
            newTable->Unmap(0u, nullptr);
            return E_OUTOFMEMORY;
        }
    }
    scratch.batchJobTable_.Swap(newTable);
    scratch.batchJobTableMapped_ = mapped;
    scratch.batchJobTableGpuVa_ = scratch.batchJobTable_->GetGPUVirtualAddress();
    scratch.retainedBatchJobTable_ = nullptr;
    scratch.batchJobTableCapacityBytes_ = newCap;
    scratch.batchJobTableCursorBytes_ = 0u;
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::AllocateBatchJobTableSlice(
    ListScratch& scratch,
    UINT byteCount,
    ID3D12Resource*& outResource,
    UINT64& outOffsetBytes,
    void*& outCpuPtr) noexcept
{
    outResource = nullptr;
    outOffsetBytes = 0ull;
    outCpuPtr = nullptr;
    const HRESULT capHr = EnsureBatchJobTableCapacity(scratch, byteCount);
    if (FAILED(capHr)) return capHr;
    outResource = scratch.batchJobTable_.Get();
    outOffsetBytes = static_cast<UINT64>(scratch.batchJobTableCursorBytes_);
    outCpuPtr = static_cast<uint8_t*>(scratch.batchJobTableMapped_) + scratch.batchJobTableCursorBytes_;
    scratch.batchJobTableCursorBytes_ += byteCount;
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::CreateListScratch(
    UINT capacityBytes, ListScratch& scratch) noexcept
{
    if (!device_ || scratch.arguments_ || capacityBytes == 0u || (capacityBytes & 3u) != 0u) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Resource> args;
    HRESULT hr = translated_detail::CreateDefaultBuffer(device_.Get(), capacityBytes, true, args);
    if (FAILED(hr)) return hr;
    TrackIndirectAllocation(*device_.Get(), args.Get(), g_indirectArguments);
    static_cast<void>(args->SetName(L"Scarlett indirect argument scratch"));
    const UINT64 argsGpuVa = args->GetGPUVirtualAddress();
    if (!argsGpuVa || (argsGpuVa & 3ull) != 0ull) return E_FAIL;

    ComPtr<ID3D12Resource> budget;
    const UINT budgetBytes = meshProbeEnabled_ ? kMeshProbeBytes : kBudgetBytes;
    hr = translated_detail::CreateDefaultBuffer(device_.Get(), budgetBytes, true, budget);
    if (FAILED(hr)) return hr;
    TrackIndirectAllocation(*device_.Get(), budget.Get(), g_indirectBudget);
    static_cast<void>(budget->SetName(L"Scarlett indirect recording budget"));

    scratch.budget_.Swap(budget);
    scratch.budgetNeedsReset_ = true;
    scratch.budgetInUav_ = false;
    scratch.arguments_.Swap(args);
    scratch.argumentsGpuVa_ = argsGpuVa;
    scratch.capacityBytes_ = capacityBytes;
    scratch.retiredBatchJobTables_.clear();
    scratch.retainedGeneration_ = 0ull;
    scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    scratch.ResetRecordingCursors(0ull);
    return S_OK;
}

void ScarlettIndirectClampPass::SweepCompletedInFlightLocked() noexcept
{
    size_t i = 0u;
    while (i < inFlightPoolCount_) {
        if (!inFlightPool_[i].IsReadyForPool()) {
            const UINT64 fp = inFlightPool_[i].TotalFootprintBytes();
            const size_t lastIdx = inFlightPoolCount_ - 1u;
            if (i != lastIdx) inFlightPool_[i] = std::move(inFlightPool_[lastIdx]);
            inFlightPool_[lastIdx] = ListScratch{};
            inFlightPoolCount_ = lastIdx;
            pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
            continue;
        }
        if (inFlightPool_[i].HasInFlightExternalReferences()) {
            ++i;
            continue;
        }
        ListScratch completed = std::move(inFlightPool_[i]);
        const size_t lastIdx = inFlightPoolCount_ - 1u;
        if (i != lastIdx) inFlightPool_[i] = std::move(inFlightPool_[lastIdx]);
        inFlightPool_[lastIdx] = ListScratch{};
        inFlightPoolCount_ = lastIdx;
        completed.retiredBatchJobTables_.clear();
        completed.retainedGeneration_ = 0ull;
        completed.ResetRecordingCursors(0ull);
        if (scratchPoolCount_ < kMaxPooledScratches) {
            scratchPool_[scratchPoolCount_++] = std::move(completed);
        } else {
            const UINT64 fp = completed.TotalFootprintBytes();
            pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
        }
    }
}

HRESULT ScarlettIndirectClampPass::AcquireListScratch(
    UINT minCapacityBytes, ListScratch& scratch) noexcept
{
    if (!device_ || scratch.arguments_ || minCapacityBytes == 0u || (minCapacityBytes & 3u) != 0u) {
        return E_INVALIDARG;
    }
    const UINT64 maxReuseCap64 = (std::max)(static_cast<UINT64>(minCapacityBytes) * 4ull, 4ull * 1024ull * 1024ull);
    const UINT maxReuseCap = (maxReuseCap64 > UINT_MAX) ? UINT_MAX : static_cast<UINT>(maxReuseCap64);

    {
        const std::lock_guard lock(poolMutex_);
        SweepCompletedInFlightLocked();
        size_t bestIdx = SIZE_MAX;
        UINT bestCap = UINT_MAX;
        size_t i = 0u;
        while (i < scratchPoolCount_) {
            if (!scratchPool_[i].IsReadyForPool() || scratchPool_[i].HasInFlightExternalReferences()) {
                ListScratch displaced = std::move(scratchPool_[i]);
                const size_t lastIdx = scratchPoolCount_ - 1u;
                if (i != lastIdx) scratchPool_[i] = std::move(scratchPool_[lastIdx]);
                scratchPool_[lastIdx] = ListScratch{};
                scratchPoolCount_ = lastIdx;
                if (displaced.IsReadyForPool() && inFlightPoolCount_ < kMaxInFlightScratches) {
                    inFlightPool_[inFlightPoolCount_++] = std::move(displaced);
                } else {
                    const UINT64 fp = displaced.TotalFootprintBytes();
                    pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
                }
                if (bestIdx == lastIdx) bestIdx = i;
                continue;
            }
            const UINT cap = scratchPool_[i].capacityBytes_;
            if (cap >= minCapacityBytes && cap <= maxReuseCap && cap < bestCap) {
                bestCap = cap;
                bestIdx = i;
            }
            ++i;
        }
        if (bestIdx != SIZE_MAX && bestIdx < scratchPoolCount_) {
            scratch = std::move(scratchPool_[bestIdx]);
            const UINT64 fp = scratch.TotalFootprintBytes();
            pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
            const size_t lastIdx = scratchPoolCount_ - 1u;
            if (bestIdx != lastIdx) scratchPool_[bestIdx] = std::move(scratchPool_[lastIdx]);
            scratchPool_[lastIdx] = ListScratch{};
            scratchPoolCount_ = lastIdx;
            scratch.retiredBatchJobTables_.clear();
            scratch.retainedGeneration_ = 0ull;
            scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
            scratch.ResetRecordingCursors(0ull);
            return S_OK;
        }
    }
    return CreateListScratch(minCapacityBytes, scratch);
}

void ScarlettIndirectClampPass::RecycleListScratch(ListScratch&& scratch) noexcept
{
    if (!scratch.IsReadyForPool()) return;
    scratch.liveBatch_.reset();
    scratch.ResetRecordingCursors(0ull);
    scratch.budgetProbe_.Reset();
    scratch.budgetProbeGeneration_ = 0ull;
    scratch.hasMeshProbe_ = false;
    scratch.retainedGeneration_ = 0ull;
    const UINT64 footprint = scratch.TotalFootprintBytes();
    const std::lock_guard lock(poolMutex_);
    SweepCompletedInFlightLocked();
    if (scratch.HasInFlightExternalReferences()) {
        if (inFlightPoolCount_ < kMaxInFlightScratches &&
            footprint <= kMaxPooledTotalBytes &&
            pooledBytes_ <= kMaxPooledTotalBytes - footprint) {
            inFlightPool_[inFlightPoolCount_++] = std::move(scratch);
            pooledBytes_ += footprint;
        }
        return;
    }
    scratch.retiredBatchJobTables_.clear();
    if (footprint > kMaxPooledTotalBytes) return;
    while (scratchPoolCount_ > 0u && pooledBytes_ > kMaxPooledTotalBytes - footprint) {
        size_t largestIdx = 0u;
        for (size_t i = 1u; i < scratchPoolCount_; ++i) {
            if (scratchPool_[i].capacityBytes_ > scratchPool_[largestIdx].capacityBytes_) {
                largestIdx = i;
            }
        }
        if (scratchPool_[largestIdx].capacityBytes_ <= scratch.capacityBytes_) break;
        const UINT64 evictedFp = scratchPool_[largestIdx].TotalFootprintBytes();
        const size_t lastIdx = scratchPoolCount_ - 1u;
        if (largestIdx != lastIdx) scratchPool_[largestIdx] = std::move(scratchPool_[lastIdx]);
        scratchPool_[lastIdx] = ListScratch{};
        scratchPoolCount_ = lastIdx;
        pooledBytes_ = (pooledBytes_ >= evictedFp) ? (pooledBytes_ - evictedFp) : 0ull;
    }
    if (scratchPoolCount_ < kMaxPooledScratches &&
        pooledBytes_ <= kMaxPooledTotalBytes - footprint) {
        scratchPool_[scratchPoolCount_++] = std::move(scratch);
        pooledBytes_ += footprint;
    }
}

HRESULT ScarlettIndirectClampPass::BeginList(
    ListScratch& scratch, UINT64 recordingGeneration) noexcept
{
    if (!scratch.IsReadyForPool() || recordingGeneration == 0ull) return E_INVALIDARG;
    const HRESULT hr = EnsureBatchPipeline();
    if (FAILED(hr)) return hr;
    scratch.retiredBatchJobTables_.clear();
    scratch.ResetRecordingCursors(recordingGeneration);
    scratch.budgetProbe_.Reset();
    scratch.meshCaptureProbes_.clear();
    scratch.budgetProbeGeneration_ = 0ull;
    scratch.meshCaptureGeneration_ = 0ull;
    scratch.hasMeshProbe_ = false;
    scratch.budgetNeedsReset_ = true;
    scratch.budgetInUav_ = false;
    return S_OK;
}

bool ScarlettIndirectClampPass::BeginClampDispatch(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    bool syncSourceUavBeforeRead,
    bool targetedSourceUavBarrier,
    ID3D12Resource* const* targetedUavResources,
    UINT targetedUavCount) noexcept
{
    D3D12_RESOURCE_BARRIER preBarriers[kMaxBatchInputBuffers + 2u]{};
    UINT preBarrierCount = 0u;
    bool emittedGlobalUav = false;
    bool emittedTargetedUav = false;
    if (syncSourceUavBeforeRead) {
        if (targetedSourceUavBarrier && targetedUavResources && targetedUavCount > 0u) {
            const UINT count = (std::min)(targetedUavCount, kMaxBatchInputBuffers);
            for (UINT i = 0u; i < count; ++i) {
                if (targetedUavResources[i]) {
                    preBarriers[preBarrierCount++] = translated_detail::MakeUavBarrier(targetedUavResources[i]);
                    emittedTargetedUav = true;
                }
            }
            if (!emittedTargetedUav) {
                preBarriers[preBarrierCount++] = translated_detail::MakeUavBarrier(nullptr);
                emittedGlobalUav = true;
            }
        } else {
            preBarriers[preBarrierCount++] = translated_detail::MakeUavBarrier(nullptr);
            emittedGlobalUav = true;
        }
    }
    scratch.lastOpenEmittedGlobalUav_ = emittedGlobalUav;
    scratch.lastOpenEmittedTargetedUav_ = emittedTargetedUav;
    if (scratch.argumentState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        preBarriers[preBarrierCount++] = translated_detail::MakeTransitionBarrier(
            scratch.arguments_.Get(), scratch.argumentState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    const bool diagBudget = diagnosticBudgetEnabled_;
    if (diagBudget) {
        if (!scratch.budgetInUav_) {
            preBarriers[preBarrierCount++] = translated_detail::MakeTransitionBarrier(
                scratch.budget_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            scratch.budgetInUav_ = true;
        } else if (!emittedGlobalUav) {
            preBarriers[preBarrierCount++] = translated_detail::MakeUavBarrier(scratch.budget_.Get());
        }
    }
    if (preBarrierCount > 0u) {
        list->ResourceBarrier(preBarrierCount, preBarriers);
    }
    if (!diagBudget || !scratch.budgetNeedsReset_) return false;
    scratch.budgetNeedsReset_ = false;
    return true;
}

void ScarlettIndirectClampPass::EndClampDispatch(
    ID3D12GraphicsCommandList* list, ListScratch& scratch) noexcept
{
    const D3D12_RESOURCE_BARRIER postBarrier = translated_detail::MakeTransitionBarrier(
        scratch.arguments_.Get(),
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    list->ResourceBarrier(1u, &postBarrier);
    scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
}

HRESULT ScarlettIndirectClampPass::Record(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    ID3D12Resource* source,
    ID3D12Resource* count,
    const Options& options) noexcept
{
    scratch.CloseLiveBatch();
    if (!list || !scratch.IsValid() || scratch.recordingGeneration_ == 0ull) {
        return E_INVALIDARG;
    }
    if (options.maxRecords == 0u) {
        UINT64 recBytes = 0ull, scrBytes = 0ull;
        bool hasCnt = false;
        return ValidateOptionsBasic(options, recBytes, scrBytes, hasCnt) ? S_FALSE : E_INVALIDARG;
    }
    const BatchJob job{source, count, options};
    const HRESULT hr = OpenLiveBatch(
        list, scratch, /*epoch=*/0ull, scratch.recordingGeneration_,
        static_cast<UINT32>(GetCurrentThreadId()), nullptr, 0u, job);
    scratch.CloseLiveBatch();
    return hr;
}

HRESULT ScarlettIndirectClampPass::PrepareLiveBatchTable(
    ListScratch& scratch, ID3D12Resource*& outTableResource) noexcept
{
    outTableResource = nullptr;
    if (!device_ || !scratch.IsValid()) return E_INVALIDARG;
    const HRESULT pipeHr = EnsureBatchPipeline();
    if (FAILED(pipeHr)) return pipeHr;
    scratch.CloseLiveBatch();
    if (!scratch.liveBatch_) {
        scratch.liveBatch_.reset(new (std::nothrow) ListScratch::LiveBatchState{});
        if (!scratch.liveBatch_) return E_OUTOFMEMORY;
    }
    const HRESULT capHr = EnsureBatchJobTableCapacity(scratch, kLiveBatchTableBytes);
    if (FAILED(capHr)) return capHr;
    outTableResource = scratch.batchJobTable_.Get();
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::OpenLiveBatch(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    UINT64 epoch,
    UINT64 recordingGeneration,
    UINT32 ownerThreadId,
    const LiveBatchInputSpec* extraInputs,
    UINT extraInputCount,
    const BatchJob& firstJob,
    bool dedicatedMeshProbe) noexcept
{
    scratch.CloseLiveBatch();
    const bool validArgState =
        scratch.argumentState_ == D3D12_RESOURCE_STATE_COMMON ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!list || !scratch.IsValid() ||
        scratch.recordingGeneration_ != recordingGeneration ||
        !validArgState ||
        firstJob.options.maxRecords == 0u ||
        firstJob.options.maxRecords > kMaxBatchTotalRecords ||
        (extraInputCount > 0u && !extraInputs)) {
        return E_INVALIDARG;
    }

    const HRESULT pipeHr = EnsureBatchPipeline();
    if (FAILED(pipeHr)) return pipeHr;

    auto* const args = scratch.arguments_.Get();
    const bool sampleMesh = (firstJob.options.flags & kFlagMeshProbe) != 0u;
    if (sampleMesh && (!meshProbeEnabled_ || scratch.hasMeshProbe_)) return E_INVALIDARG;
    ValidatedJobInfo info{};
    if (!ValidateJobAgainstScratch(
            firstJob, args, scratch.capacityBytes_, scratch.argumentsGpuVa_, dummyGpuVa_, info)) {
        return E_INVALIDARG;
    }
    if (!scratch.liveBatch_) {
        scratch.liveBatch_.reset(new (std::nothrow) ListScratch::LiveBatchState{});
        if (!scratch.liveBatch_) return E_OUTOFMEMORY;
    }

    struct InputSlot {
        ID3D12Resource* resource = nullptr;
        UINT64 baseShift = 0ull;
        UINT64 gpuVa = 0ull;
        bool isUploadHeap = false;
        bool allowUav = false;
        bool syncUav = false;
    };
    std::array<InputSlot, kMaxBatchInputBuffers> inputSlots{};
    UINT inputSlotCount = 0u;

    auto findOrAddInput = [&](
        ID3D12Resource* res, UINT64 baseShift, UINT64 gpuVa, bool isUploadHeap,
        bool allowUav, bool syncUav, UINT& outSlot) noexcept -> bool {
        for (UINT s = 0u; s < inputSlotCount; ++s) {
            if (inputSlots[s].resource == res && inputSlots[s].baseShift == baseShift) {
                outSlot = s;
                inputSlots[s].isUploadHeap = inputSlots[s].isUploadHeap && isUploadHeap;
                inputSlots[s].allowUav = inputSlots[s].allowUav && allowUav;
                inputSlots[s].syncUav = inputSlots[s].syncUav || syncUav;
                return true;
            }
        }
        if (inputSlotCount >= kMaxBatchInputBuffers) return false;
        outSlot = inputSlotCount;
        inputSlots[inputSlotCount++] = InputSlot{
            res, baseShift, gpuVa + baseShift, isUploadHeap, allowUav, syncUav
        };
        return true;
    };

    UINT srcSlot = 0u;
    if (!findOrAddInput(firstJob.source, info.srcBaseShift, info.srcGpuVa, info.srcIsUploadHeap,
                        info.srcAllowUav, firstJob.options.syncSourceUavBeforeRead, srcSlot)) {
        return E_INVALIDARG;
    }
    UINT countSlot = 0u;
    if (info.hasCount &&
        !findOrAddInput(firstJob.count, info.countBaseShift, info.countGpuVa, info.countIsUploadHeap,
                        info.countAllowUav, firstJob.options.syncSourceUavBeforeRead, countSlot)) {
        return E_INVALIDARG;
    }
    for (UINT i = 0u; i < extraInputCount && inputSlotCount < kMaxBatchInputBuffers; ++i) {
        const LiveBatchInputSpec& extra = extraInputs[i];
        if (!extra.resource || extra.resource == args || (extra.baseShift & 3ull) != 0ull) continue;
        bool alreadyBound = false;
        for (UINT s = 0u; s < inputSlotCount; ++s) {
            if (inputSlots[s].resource == extra.resource && inputSlots[s].baseShift == extra.baseShift) {
                inputSlots[s].syncUav = inputSlots[s].syncUav || extra.syncUavBeforeRead;
                alreadyBound = true;
                break;
            }
        }
        if (alreadyBound) continue;
        bool extraAllowUav = false;
        UINT64 extraGpuVa = 0ull;
        bool extraIsUploadHeap = false;
        if (!CoversBufferRangeFast(extra.resource, extra.baseShift, 4ull, extra.knownInfo,
                                   &extraAllowUav, &extraGpuVa, &extraIsUploadHeap) ||
            !extraGpuVa || extra.baseShift > UINT64_MAX - extraGpuVa ||
            ((extraGpuVa + extra.baseShift) & 3ull) != 0ull) {
            continue;
        }
        UINT extraSlot = 0u;
        static_cast<void>(findOrAddInput(
            extra.resource, extra.baseShift, extraGpuVa, extraIsUploadHeap,
            extraAllowUav, extra.syncUavBeforeRead, extraSlot));
    }

    bool allSlotsGpuImmutableUpload = (inputSlotCount > 0u);
    bool syncSourceUavBeforeRead = false;
    bool allSyncedSlotsAllowUav = true;
    std::array<ID3D12Resource*, kMaxBatchInputBuffers> targetedUavResources{};
    UINT targetedUavCount = 0u;
    for (UINT s = 0u; s < inputSlotCount; ++s) {
        if (!inputSlots[s].isUploadHeap) {
            allSlotsGpuImmutableUpload = false;
            if (inputSlots[s].syncUav) {
                syncSourceUavBeforeRead = true;
                if (!inputSlots[s].allowUav) {
                    allSyncedSlotsAllowUav = false;
                } else {
                    bool dup = false;
                    for (UINT u = 0u; u < targetedUavCount; ++u) {
                        if (targetedUavResources[u] == inputSlots[s].resource) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup && targetedUavCount < targetedUavResources.size()) {
                        targetedUavResources[targetedUavCount++] = inputSlots[s].resource;
                    }
                }
            }
        }
    }

    ID3D12Resource* jobTableRes = nullptr;
    UINT64 jobTableOffset = 0ull;
    void* jobTableCpu = nullptr;
    const HRESULT allocHr = AllocateBatchJobTableSlice(
        scratch, kLiveBatchTableBytes, jobTableRes, jobTableOffset, jobTableCpu);
    if (FAILED(allocHr)) return allocHr;

    const IndirectJobGpuDesc desc = MakeGpuJob(
        firstJob.options, info.srcRelOffset, info.dstRelOffset, info.countRelOffset,
        srcSlot, countSlot, 0u);

    const bool targetedUav =
        syncSourceUavBeforeRead &&
        firstJob.options.targetedSourceUavBarrier &&
        allSyncedSlotsAllowUav &&
        targetedUavCount > 0u;
    const bool inlineResetBudget = BeginClampDispatch(
        list, scratch, syncSourceUavBeforeRead, targetedUav,
        targetedUavResources.data(), targetedUavCount);
    const UINT headerFlags = inlineResetBudget ? kInternalFlagResetBudget : 0u;

    auto* const jobsCpu = static_cast<uint8_t*>(jobTableCpu) + kLiveBatchHeaderBytes;
    std::memcpy(jobsCpu, &desc, sizeof(desc));
    const LiveBatchTableHeader header{1u, firstJob.options.maxRecords, headerFlags, 0u};
    std::memcpy(jobTableCpu, &header, sizeof(header));

    const bool diagBudget = diagnosticBudgetEnabled_;
    list->SetPipelineState(batchPipeline_.Get());
    list->SetComputeRootSignature(batchRoot_.Get());
    list->SetComputeRootShaderResourceView(0u, scratch.batchJobTableGpuVa_ + jobTableOffset);
    for (UINT slot = 0u; slot < kMaxBatchInputBuffers; ++slot) {
        const UINT64 slotVa = (slot < inputSlotCount) ? inputSlots[slot].gpuVa : dummyGpuVa_;
        list->SetComputeRootShaderResourceView(1u + slot, slotVa);
    }
    list->SetComputeRootUnorderedAccessView(1u + kMaxBatchInputBuffers, scratch.argumentsGpuVa_);
    if (diagBudget) {
        list->SetComputeRootUnorderedAccessView(
            2u + kMaxBatchInputBuffers, scratch.budget_->GetGPUVirtualAddress());
    }
    list->Dispatch(1u, 1u, 1u);
    EndClampDispatch(list, scratch);
    // Dedicated diagnostic draws use a closed batch and immediately copy the
    // budget record. The same UAV can then serve another draw in this recording.
    scratch.hasMeshProbe_ |= sampleMesh && !dedicatedMeshProbe;

    auto& live = *scratch.liveBatch_;
    live.open = true;
    live.gpuImmutableInputsOnly = allSlotsGpuImmutableUpload;
    live.epoch = epoch;
    live.recordingGeneration = recordingGeneration;
    live.ownerThreadId = ownerThreadId;
    live.sliceOffsetBytes = static_cast<UINT>(jobTableOffset);
    live.headerFlags = headerFlags;
    live.jobTableResource = jobTableRes;
    live.headerCpu = jobTableCpu;
    live.jobsCpu = jobsCpu;
    live.jobCount = 1u;
    live.totalRecords = firstJob.options.maxRecords;
    live.inputCount = inputSlotCount;
    for (UINT s = 0u; s < inputSlotCount; ++s) {
        live.inputs[s] = ListScratch::LiveBatchInputKey{
            inputSlots[s].resource, inputSlots[s].baseShift, UINT64_MAX, 0ull
        };
    }
    scratch.ExpandInputReadRange(
        srcSlot, firstJob.options.srcArgsOffsetBytes,
        firstJob.options.srcArgsOffsetBytes + info.recordBytes);
    if (info.hasCount) {
        scratch.ExpandInputReadRange(
            countSlot, firstJob.options.countOffsetBytes,
            firstJob.options.countOffsetBytes + 4ull);
    }
    live.dstRangeCount = 1u;
    live.dstRanges[0] = ListScratch::LiveBatchDstRange{
        firstJob.options.dstArgsOffsetBytes,
        firstJob.options.dstArgsOffsetBytes + info.scratchBytes
    };
    live.dedupCount = 1u;
    live.dedupKeys[0] = ListScratch::JobDedupKey{
        firstJob.source,
        info.hasCount ? firstJob.count : nullptr,
        firstJob.options.srcArgsOffsetBytes,
        info.hasCount ? firstJob.options.countOffsetBytes : 0ull,
        firstJob.options.dstArgsOffsetBytes,
        firstJob.options.kind,
        firstJob.options.strideBytes,
        firstJob.options.payloadOffsetBytes,
        firstJob.options.maxRecords,
        firstJob.options.flags,
        firstJob.options.countRecordBase,
        firstJob.options.dispatchFlags,
        firstJob.options.threadGroupSize,
        firstJob.options.writeCountToScratch
    };
    live.writeLogCount = 0u;
    live.window = {};
    live.lastSingle = {};
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::AppendLiveBatchJob(
    ListScratch& scratch,
    UINT64 epoch,
    UINT64 recordingGeneration,
    UINT32 ownerThreadId,
    const BatchJob& job) noexcept
{
    if (!scratch.liveBatch_) return E_INVALIDARG;
    auto& live = *scratch.liveBatch_;
    if (!live.open ||
        live.epoch != epoch ||
        live.recordingGeneration != recordingGeneration ||
        live.ownerThreadId != ownerThreadId ||
        !scratch.IsValid() ||
        scratch.recordingGeneration_ != recordingGeneration ||
        scratch.argumentState_ != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        !live.jobTableResource ||
        live.jobTableResource != scratch.batchJobTable_.Get() ||
        !live.headerCpu || !live.jobsCpu || !dummy_ ||
        live.jobCount == 0u || live.jobCount >= kMaxBatchJobs ||
        job.options.maxRecords == 0u ||
        job.options.maxRecords > kMaxBatchTotalRecords ||
        live.totalRecords > (kMaxBatchTotalRecords - job.options.maxRecords)) {
        return E_INVALIDARG;
    }

    auto* const args = scratch.arguments_.Get();
    const bool sampleMesh = (job.options.flags & kFlagMeshProbe) != 0u;
    if (sampleMesh && (!meshProbeEnabled_ || scratch.hasMeshProbe_)) return E_INVALIDARG;
    ValidatedJobInfo info{};
    if (!ValidateJobAgainstScratch(
            job, args, scratch.capacityBytes_, scratch.argumentsGpuVa_, dummyGpuVa_, info)) {
        return E_INVALIDARG;
    }
    if (live.gpuImmutableInputsOnly &&
        (!info.srcIsUploadHeap || (info.hasCount && !info.countIsUploadHeap))) {
        return E_INVALIDARG;
    }
    if (scratch.HasOverlappingWriteLog(
            job.source, job.options.srcArgsOffsetBytes,
            job.options.srcArgsOffsetBytes + info.recordBytes) ||
        (info.hasCount && scratch.HasOverlappingWriteLog(
            job.count, job.options.countOffsetBytes, job.options.countOffsetBytes + 4ull))) {
        return E_INVALIDARG;
    }

    const UINT64 dstStart = job.options.dstArgsOffsetBytes;
    const UINT64 dstEnd = dstStart + info.scratchBytes;
    if (scratch.HasOverlappingLiveBatchDstRange(dstStart, dstEnd)) return E_INVALIDARG;

    const UINT srcSlot = scratch.FindLiveBatchInputSlot(job.source, info.srcBaseShift);
    if (srcSlot >= live.inputCount) return E_INVALIDARG;

    UINT countSlot = 0u;
    if (info.hasCount) {
        countSlot = scratch.FindLiveBatchInputSlot(job.count, info.countBaseShift);
        if (countSlot >= live.inputCount) return E_INVALIDARG;
    }

    const IndirectJobGpuDesc desc = MakeGpuJob(
        job.options, info.srcRelOffset, info.dstRelOffset, info.countRelOffset,
        srcSlot, countSlot, live.totalRecords);
    auto* const dstDesc = static_cast<uint8_t*>(live.jobsCpu) +
        static_cast<size_t>(live.jobCount) * sizeof(IndirectJobGpuDesc);
    std::memcpy(dstDesc, &desc, sizeof(desc));

    scratch.ExpandInputReadRange(
        srcSlot, job.options.srcArgsOffsetBytes,
        job.options.srcArgsOffsetBytes + info.recordBytes);
    if (info.hasCount) {
        scratch.ExpandInputReadRange(
            countSlot, job.options.countOffsetBytes, job.options.countOffsetBytes + 4ull);
    }

    live.dstRanges[live.dstRangeCount++] = ListScratch::LiveBatchDstRange{dstStart, dstEnd};
    if (live.dedupCount < kMaxBatchJobs) {
        live.dedupKeys[live.dedupCount++] = ListScratch::JobDedupKey{
            job.source,
            info.hasCount ? job.count : nullptr,
            job.options.srcArgsOffsetBytes,
            info.hasCount ? job.options.countOffsetBytes : 0ull,
            job.options.dstArgsOffsetBytes,
            job.options.kind,
            job.options.strideBytes,
            job.options.payloadOffsetBytes,
            job.options.maxRecords,
            job.options.flags,
            job.options.countRecordBase,
            job.options.dispatchFlags,
            job.options.threadGroupSize,
            job.options.writeCountToScratch
        };
    }
    live.jobCount += 1u;
    live.totalRecords += job.options.maxRecords;

    const LiveBatchTableHeader header{live.jobCount, live.totalRecords, live.headerFlags, 0u};
    std::memcpy(live.headerCpu, &header, sizeof(header));
    scratch.hasMeshProbe_ |= sampleMesh;
    return S_OK;
}

ComPtr<ID3D12Resource> ScarlettIndirectClampPass::CreateBudgetProbe(
    bool withMeshStatistics, UINT64 meshPayloadBytes) const noexcept
{
    ComPtr<ID3D12Resource> probe;
    if (device_) {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = withMeshStatistics ? kMeshStatisticsBytes + meshPayloadBytes :
            meshProbeEnabled_ ? kMeshProbeBytes : kBudgetBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        (void)device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(probe.GetAddressOf()));
    }
    return probe;
}

bool ScarlettIndirectClampPass::CopyMeshProbe(
    ID3D12GraphicsCommandList& list, ListScratch& scratch, ID3D12Resource& readback) const noexcept
{
    if (!meshProbeEnabled_ || !scratch.budgetInUav_ || scratch.HasOpenLiveBatch()) return false;
    const auto transition = translated_detail::MakeTransitionBarrier(scratch.budget_.Get(),
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list.ResourceBarrier(1u, &transition);
    list.CopyBufferRegion(&readback, 0u, scratch.budget_.Get(), 0u, kMeshProbeBytes);
    const auto restore = translated_detail::MakeTransitionBarrier(scratch.budget_.Get(),
        D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list.ResourceBarrier(1u, &restore);
    return true;
}

void ScarlettIndirectClampPass::FinalizeListToCommon(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    ID3D12Resource* budgetProbe) noexcept
{
    scratch.CloseLiveBatch();
    if (!list || !scratch.NeedsFinalizeToCommon()) return;

    D3D12_RESOURCE_BARRIER barriers[2]{};
    UINT barrierCount = 0u;
    if (scratch.argumentState_ != D3D12_RESOURCE_STATE_COMMON) {
        barriers[barrierCount++] = translated_detail::MakeTransitionBarrier(
            scratch.arguments_.Get(), scratch.argumentState_, D3D12_RESOURCE_STATE_COMMON);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    }
    const bool copyBudget = scratch.budgetInUav_ && budgetProbe;
    if (scratch.budgetInUav_) {
        barriers[barrierCount++] = translated_detail::MakeTransitionBarrier(
            scratch.budget_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            copyBudget ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COMMON);
        scratch.budgetInUav_ = false;
    }
    if (barrierCount > 0u) list->ResourceBarrier(barrierCount, barriers);
    if (copyBudget) {
        scratch.budgetProbe_ = budgetProbe;
        // Finalize resets the scratch cursors. The recorded copy still belongs to this recording.
        scratch.budgetProbeGeneration_ = scratch.RecordingGeneration();
        list->CopyBufferRegion(budgetProbe, 0ull, scratch.budget_.Get(), 0ull,
                               scratch.hasMeshProbe_ ? kMeshProbeBytes : kBudgetBytes);
        const auto restore = translated_detail::MakeTransitionBarrier(
            scratch.budget_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1u, &restore);
    }
    scratch.ResetRecordingCursors(0ull);
}

} // namespace pc_compat
