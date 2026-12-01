#include "translated_indirect_clamp.h"
#include "translated_indirect_shader.h"
#include "translated_runtime_helpers.h"

#include <bit>
#include <cstring>
#include <cstdio>
#include <new>
#include <utility>

namespace pc_compat {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kInternalFlagWriteCount = 1u << 3;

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
    UINT reserved0;
    UINT reserved1;
};
static_assert(sizeof(LiveBatchTableHeader) == ScarlettIndirectClampPass::kLiveBatchHeaderBytes);

IndirectJobGpuDesc MakeGpuJob(
    const ScarlettIndirectClampPass::Options& options,
    UINT srcOffset, UINT dstOffset, UINT countOffset,
    UINT srcSlot, UINT countSlot, UINT firstRecord) noexcept
{
    return {
        static_cast<UINT>(options.kind), options.strideBytes, options.payloadOffsetBytes,
        options.maxRecords, srcOffset, dstOffset,
        options.flags | (options.writeCountToScratch ? kInternalFlagWriteCount : 0u),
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
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,
        IID_PPV_ARGS(out.ReleaseAndGetAddressOf()));
}

void TransitionResource(
    ID3D12GraphicsCommandList* list,
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept
{
    if (before == after) {
        return;
    }
    const D3D12_RESOURCE_BARRIER barrier =
        translated_detail::MakeTransitionBarrier(resource, before, after);
    list->ResourceBarrier(1u, &barrier);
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
    if (outAllowUav) {
        *outAllowUav = false;
    }
    if (outGpuVa) {
        *outGpuVa = 0ull;
    }
    if (outIsUploadHeap) {
        *outIsUploadHeap = false;
    }
    if (!resource) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    bool isCpuUpload = false;
    if (requireSrvReadable || outIsUploadHeap) {
        if ((desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
            if (requireSrvReadable) {
                return false;
            }
        }
        D3D12_HEAP_PROPERTIES heapProps{};
        if (SUCCEEDED(resource->GetHeapProperties(&heapProps, nullptr))) {
            if (heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
                if (requireSrvReadable) {
                    return false;
                }
            }
            isCpuUpload = heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
                heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD;
        }
    }
    const UINT64 gpuVa = resource->GetGPUVirtualAddress();
    if (!gpuVa) {
        return false;
    }
    if (outAllowUav && !isCpuUpload &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
        *outAllowUav = true;
    }
    if (outGpuVa) {
        *outGpuVa = gpuVa;
    }
    if (outIsUploadHeap) {
        *outIsUploadHeap = isCpuUpload;
    }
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
    if (outAllowUav) {
        *outAllowUav = false;
    }
    if (outGpuVa) {
        *outGpuVa = 0ull;
    }
    if (outIsUploadHeap) {
        *outIsUploadHeap = false;
    }
    if (!resource || !known.gpuVa || (known.gpuVa & 3ull) != 0ull) {
        return false;
    }
    if (offset > known.widthBytes || size > (known.widthBytes - offset)) {
        return false;
    }
    if (outAllowUav) {
        *outAllowUav = !known.isUploadHeap && known.allowUav;
    }
    if (outGpuVa) {
        *outGpuVa = known.gpuVa;
    }
    if (outIsUploadHeap) {
        *outIsUploadHeap = known.isUploadHeap;
    }
    return true;
}

bool SplitBufferOffsetForRawView(
    UINT64 byteOffset,
    UINT64 accessBytes,
    UINT64& outBaseShift,
    UINT& outRelativeOffset) noexcept
{
    if (accessBytes > 0xFFFFFFFFull) {
        return false;
    }
    if (byteOffset <= (0xFFFFFFFFull - accessBytes)) {
        outBaseShift = 0ull;
        outRelativeOffset = static_cast<UINT>(byteOffset);
        return true;
    }
    // Shift the root SRV/UAV GPU VA by a 256-byte-aligned base so the shader's
    // 32-bit ByteAddressBuffer byte offset never overflows even on >4 GiB buffers.
    const UINT64 baseShift = byteOffset & ~255ull;
    const UINT64 relative = byteOffset - baseShift;
    if (relative > (0xFFFFFFFFull - accessBytes)) {
        return false;
    }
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
    UINT64 dstBaseShift = 0ull;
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
    const UINT payloadBytes = xboxMeshX
        ? ScarlettIndirectClampPass::kXboxMeshXArgumentBytes
        : ((options.flags & ScarlettIndirectClampPass::kFlagXboxDispatchX) != 0u
            ? ScarlettIndirectClampPass::kXboxDispatchXArgumentBytes
            : ScarlettIndirectClampPass::PayloadSizeBytes(options.kind));
    outHasCount = (options.flags & ScarlettIndirectClampPass::kFlagHasCountBuffer) != 0u;
    constexpr UINT kAllowedFlags =
        ScarlettIndirectClampPass::kFlagHasCountBuffer |
        ScarlettIndirectClampPass::kFlagXboxDispatchX |
        ScarlettIndirectClampPass::kFlagXboxMeshX;

    if (payloadBytes == 0u ||
        (xboxMeshX && options.kind != IndirectArgumentKind::DispatchMesh) ||
        (((options.flags & ScarlettIndirectClampPass::kFlagXboxDispatchX) != 0u ||
           options.dispatchFlags != 0u) && options.kind != IndirectArgumentKind::Dispatch) ||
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

    if (options.maxRecords == 0u) {
        return true;
    }

    outRecordBytes = static_cast<UINT64>(options.strideBytes) * options.maxRecords;
    const UINT64 extraCount = options.writeCountToScratch ? sizeof(UINT) : 0ull;
    if (outRecordBytes > (UINT64_MAX - extraCount)) {
        return false;
    }
    outScratchBytes = outRecordBytes + extraCount;
    return true;
}

bool ValidateJobAgainstScratch(
    const ScarlettIndirectClampPass::BatchJob& job,
    ID3D12Resource* args,
    UINT64 argsCapacityBytes,
    UINT64 argsGpuVa,
    UINT64 dummyGpuVa,
    bool requireDstBaseZero,
    ValidatedJobInfo& out) noexcept
{
    out = {};
    if (!ValidateOptionsBasic(job.options, out.recordBytes, out.scratchBytes, out.hasCount)) {
        return false;
    }
    if (job.options.maxRecords == 0u) {
        return true;
    }
    if (job.source == args ||
        !CoversBufferRangeFast(
            job.source, job.options.srcArgsOffsetBytes, out.recordBytes,
            job.options.knownSource, &out.srcAllowUav, &out.srcGpuVa, &out.srcIsUploadHeap) ||
        !args ||
        !argsGpuVa ||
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
    if (!SplitBufferOffsetForRawView(
            job.options.srcArgsOffsetBytes, out.recordBytes, out.srcBaseShift, out.srcRelOffset) ||
        !SplitBufferOffsetForRawView(
            job.options.dstArgsOffsetBytes, out.scratchBytes, out.dstBaseShift, out.dstRelOffset)) {
        return false;
    }
    if (requireDstBaseZero && out.dstBaseShift != 0ull) {
        return false;
    }
    if (out.hasCount) {
        if (!SplitBufferOffsetForRawView(
                job.options.countOffsetBytes, 4ull, out.countBaseShift, out.countRelOffset)) {
            return false;
        }
    }
    if (!out.srcGpuVa || !out.countGpuVa ||
        ((out.srcGpuVa | argsGpuVa | out.countGpuVa) & 3ull) != 0ull) {
        return false;
    }
    return true;
}

bool RangesOverlap(UINT64 aStart, UINT64 aEnd, UINT64 bStart, UINT64 bEnd) noexcept
{
    return aStart < bEnd && bStart < aEnd;
}

} // namespace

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
      budgetNeedsReset_(other.budgetNeedsReset_),
      budgetInUav_(other.budgetInUav_),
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
      cachedWindows_(other.cachedWindows_),
      nextWindowSlot_(other.nextWindowSlot_),
      lastSingleSource_(other.lastSingleSource_),
      lastSingleOffsetBytes_(other.lastSingleOffsetBytes_),
      lastSingleNextOffsetBytes_(other.lastSingleNextOffsetBytes_),
      lastSingleEpoch_(other.lastSingleEpoch_),
      lastSingleStrideBytes_(other.lastSingleStrideBytes_),
      lastSingleStepBytes_(other.lastSingleStepBytes_),
      lastSinglePayloadOffsetBytes_(other.lastSinglePayloadOffsetBytes_),
      lastSingleFlags_(other.lastSingleFlags_),
      sequentialStreak_(other.sequentialStreak_),
      lastSingleKind_(other.lastSingleKind_),
      hasLastSingle_(other.hasLastSingle_),
      lastSingleIsUploadHeap_(other.lastSingleIsUploadHeap_)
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
    other.liveBatch_.reset();
    other.InvalidateWindowCache();
}

ScarlettIndirectClampPass::ListScratch&
ScarlettIndirectClampPass::ListScratch::operator=(ListScratch&& other) noexcept
{
    if (this == &other) {
        return *this;
    }
    ReleaseBatchJobTableMapping();
    arguments_ = std::move(other.arguments_);
    budget_ = std::move(other.budget_);
    budgetNeedsReset_ = other.budgetNeedsReset_;
    budgetInUav_ = other.budgetInUav_;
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
    cachedWindows_ = other.cachedWindows_;
    nextWindowSlot_ = other.nextWindowSlot_;
    lastSingleSource_ = other.lastSingleSource_;
    lastSingleOffsetBytes_ = other.lastSingleOffsetBytes_;
    lastSingleNextOffsetBytes_ = other.lastSingleNextOffsetBytes_;
    lastSingleEpoch_ = other.lastSingleEpoch_;
    lastSingleStrideBytes_ = other.lastSingleStrideBytes_;
    lastSingleStepBytes_ = other.lastSingleStepBytes_;
    lastSinglePayloadOffsetBytes_ = other.lastSinglePayloadOffsetBytes_;
    lastSingleFlags_ = other.lastSingleFlags_;
    sequentialStreak_ = other.sequentialStreak_;
    lastSingleKind_ = other.lastSingleKind_;
    hasLastSingle_ = other.hasLastSingle_;
    lastSingleIsUploadHeap_ = other.lastSingleIsUploadHeap_;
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
    other.liveBatch_.reset();
    other.InvalidateWindowCache();
    return *this;
}

bool ScarlettIndirectClampPass::ListScratch::HasInFlightExternalReferences() const noexcept
{
    auto hasExternalRef = [](ID3D12Resource* res) noexcept -> bool {
        if (!res) {
            return false;
        }
        const ULONG refsAfterAdd = res->AddRef();
        res->Release();
        // refsAfterAdd == 2 means only this ComPtr holds a reference.
        return refsAfterAdd > 2u;
    };
    if (hasExternalRef(arguments_.Get()) || hasExternalRef(budget_.Get()) ||
        hasExternalRef(batchJobTable_.Get())) {
        return true;
    }
    for (const auto& retired : retiredBatchJobTables_) {
        if (hasExternalRef(retired.Get())) {
            return true;
        }
    }
    return false;
}

bool ScarlettIndirectClampPass::ListScratch::TryReserveRange(
    UINT byteCount,
    UINT64& outDstOffsetBytes) noexcept
{
    if (!arguments_ || (byteCount & 3u) != 0u) {
        return false;
    }
    if (byteCount > capacityBytes_ || cursorBytes_ > (capacityBytes_ - byteCount)) {
        return false;
    }
    outDstOffsetBytes = static_cast<UINT64>(cursorBytes_);
    cursorBytes_ += byteCount;
    return true;
}

void ScarlettIndirectClampPass::ListScratch::CloseLiveBatch() noexcept
{
    if (!liveBatch_) {
        return;
    }
    liveBatch_->open = false;
    liveBatch_->gpuImmutableInputsOnly = false;
    liveBatch_->epoch = 0ull;
    liveBatch_->recordingGeneration = 0ull;
    liveBatch_->ownerThreadId = 0u;
    liveBatch_->jobTableResource = nullptr;
    liveBatch_->headerCpu = nullptr;
    liveBatch_->jobsCpu = nullptr;
    liveBatch_->jobCount = 0u;
    liveBatch_->totalRecords = 0u;
    liveBatch_->inputCount = 0u;
    liveBatch_->dstRangeCount = 0u;
}

bool ScarlettIndirectClampPass::ListScratch::LiveBatchTracksResource(
    const ID3D12Resource* resource) const noexcept
{
    if (!resource || !HasOpenLiveBatch()) {
        return false;
    }
    for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
        if (liveBatch_->inputs[s].resource == resource) {
            return true;
        }
    }
    return false;
}

ScarlettIndirectClampPass::LiveBatchAppendStatus ScarlettIndirectClampPass::ListScratch::CheckLiveBatchAppend(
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
        !liveBatch_->headerCpu ||
        !liveBatch_->jobsCpu ||
        liveBatch_->jobCount == 0u ||
        liveBatch_->jobCount >= kMaxBatchJobs ||
        job.options.maxRecords == 0u ||
        job.options.maxRecords > kMaxBatchTotalRecords ||
        liveBatch_->totalRecords > (kMaxBatchTotalRecords - job.options.maxRecords)) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }

    UINT64 recordBytes = 0ull;
    UINT64 scratchBytes = 0ull;
    bool hasCount = false;
    if (!ValidateOptionsBasic(job.options, recordBytes, scratchBytes, hasCount) ||
        !job.source ||
        (hasCount && !job.count)) {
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

    const UINT64 dstStart = job.options.dstArgsOffsetBytes;
    const UINT64 dstEnd = dstStart + scratchBytes;
    for (UINT i = 0u; i < liveBatch_->dstRangeCount; ++i) {
        if (RangesOverlap(dstStart, dstEnd, liveBatch_->dstRanges[i].start, liveBatch_->dstRanges[i].end)) {
            return LiveBatchAppendStatus::InvalidOrFull;
        }
    }

    UINT64 srcBaseShift = 0ull;
    UINT srcRel = 0u;
    if (!SplitBufferOffsetForRawView(job.options.srcArgsOffsetBytes, recordBytes, srcBaseShift, srcRel)) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }
    bool srcFound = false;
    for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
        if (liveBatch_->inputs[s].resource == job.source &&
            liveBatch_->inputs[s].baseShift == srcBaseShift) {
            srcFound = true;
            break;
        }
    }
    if (!srcFound) {
        // The earlier clamp dispatch has already recorded its root SRVs. A
        // new GPU VA cannot be introduced by changing the CPU job table.
        return LiveBatchAppendStatus::InputLayoutChanged;
    }

    if (hasCount) {
        UINT64 countBaseShift = 0ull;
        UINT countRel = 0u;
        if (!SplitBufferOffsetForRawView(job.options.countOffsetBytes, 4ull, countBaseShift, countRel)) {
            return LiveBatchAppendStatus::InvalidOrFull;
        }
        bool countFound = false;
        for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
            if (liveBatch_->inputs[s].resource == job.count &&
                liveBatch_->inputs[s].baseShift == countBaseShift) {
                countFound = true;
                break;
            }
        }
        if (!countFound) {
            return LiveBatchAppendStatus::InputLayoutChanged;
        }
    }
    return LiveBatchAppendStatus::Ready;
}

void ScarlettIndirectClampPass::ListScratch::InvalidateWindowCache() noexcept
{
    CloseLiveBatch();
    cachedWindows_ = {};
    nextWindowSlot_ = 0u;
    lastSingleSource_ = nullptr;
    lastSingleOffsetBytes_ = 0ull;
    lastSingleNextOffsetBytes_ = 0ull;
    lastSingleEpoch_ = 0ull;
    lastSingleStrideBytes_ = 0u;
    lastSingleStepBytes_ = 0u;
    lastSinglePayloadOffsetBytes_ = 0u;
    lastSingleFlags_ = 0u;
    sequentialStreak_ = 0u;
    lastSingleKind_ = IndirectArgumentKind::DrawIndexed;
    hasLastSingle_ = false;
    lastSingleIsUploadHeap_ = false;
}

void ScarlettIndirectClampPass::ListScratch::InvalidateCachedWindowsForSource(
    ID3D12Resource* source) noexcept
{
    if (!source) {
        return;
    }
    if (LiveBatchTracksResource(source)) {
        CloseLiveBatch();
    }
    for (auto& w : cachedWindows_) {
        if (w.valid && w.source == source) {
            w.valid = false;
        }
    }
    if (hasLastSingle_ && lastSingleSource_ == source) {
        hasLastSingle_ = false;
        sequentialStreak_ = 0u;
        lastSingleIsUploadHeap_ = false;
    }
}

void ScarlettIndirectClampPass::ListScratch::InvalidateMutableCachedWindowsOnly() noexcept
{
    for (auto& w : cachedWindows_) {
        if (w.valid && !w.isUploadHeap) {
            w.valid = false;
        }
    }
    if (hasLastSingle_ && !lastSingleIsUploadHeap_) {
        hasLastSingle_ = false;
        sequentialStreak_ = 0u;
    }
}

void ScarlettIndirectClampPass::ListScratch::InvalidateMutableCachedWindows() noexcept
{
    if (HasOpenLiveBatch() && !liveBatch_->gpuImmutableInputsOnly) {
        CloseLiveBatch();
    }
    InvalidateMutableCachedWindowsOnly();
}

void ScarlettIndirectClampPass::ListScratch::InvalidateOverlappingWindows(
    UINT64 dstOffsetBytes,
    UINT64 byteLength) noexcept
{
    if (byteLength == 0ull) {
        return;
    }
    const UINT64 writeEnd = (dstOffsetBytes <= UINT64_MAX - byteLength)
        ? (dstOffsetBytes + byteLength)
        : UINT64_MAX;
    for (auto& w : cachedWindows_) {
        if (!w.valid || w.recordCount == 0u || w.strideBytes == 0u) {
            continue;
        }
        const UINT step = (w.stepBytes >= w.strideBytes) ? w.stepBytes : w.strideBytes;
        const UINT64 wBytes = static_cast<UINT64>(w.recordCount) * step;
        const UINT64 wStart = w.dstOffsetBytes;
        const UINT64 wEnd = (wStart <= UINT64_MAX - wBytes) ? (wStart + wBytes) : UINT64_MAX;
        if (dstOffsetBytes < wEnd && wStart < writeEnd) {
            w.valid = false;
        }
    }
}

bool ScarlettIndirectClampPass::ListScratch::TryLookupCachedWindow(
    ID3D12Resource* source,
    UINT64 srcOffsetBytes,
    IndirectArgumentKind kind,
    UINT strideBytes,
    UINT payloadOffsetBytes,
    UINT flags,
    UINT64 epoch,
    UINT64& outDstOffsetBytes) const noexcept
{
    outDstOffsetBytes = 0ull;
    if (!source ||
        !IsValid() ||
        argumentState_ != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        strideBytes == 0u) {
        return false;
    }
    for (const auto& w : cachedWindows_) {
        if (!w.valid ||
            w.source != source ||
            w.kind != kind ||
            w.strideBytes != strideBytes ||
            w.payloadOffsetBytes != payloadOffsetBytes ||
            w.flags != flags ||
            w.epoch != epoch ||
            w.recordCount == 0u ||
            srcOffsetBytes < w.srcOffsetBytes) {
            continue;
        }
        const UINT64 delta = srcOffsetBytes - w.srcOffsetBytes;
        const UINT step = (w.stepBytes >= w.strideBytes) ? w.stepBytes : w.strideBytes;
        const UINT64 windowBytes = static_cast<UINT64>(w.recordCount) * step;
        if (delta < windowBytes && (delta % step) == 0ull) {
            outDstOffsetBytes = w.dstOffsetBytes + delta;
            return true;
        }
    }
    return false;
}

UINT ScarlettIndirectClampPass::ListScratch::RecommendSingleRecordWindow(
    ID3D12Resource* source,
    UINT64 srcOffsetBytes,
    IndirectArgumentKind kind,
    UINT strideBytes,
    UINT payloadOffsetBytes,
    UINT flags,
    UINT64 epoch,
    UINT maxAvailableRecords,
    UINT* outStepBytes) noexcept
{
    if (outStepBytes) {
        *outStepBytes = strideBytes;
    }
    if (!source || strideBytes == 0u || maxAvailableRecords == 0u) {
        return 1u;
    }
    bool isSequential = false;
    UINT detectedStep = strideBytes;
    if (hasLastSingle_ &&
        lastSingleSource_ == source &&
        lastSingleKind_ == kind &&
        lastSingleStrideBytes_ == strideBytes &&
        lastSinglePayloadOffsetBytes_ == payloadOffsetBytes &&
        lastSingleFlags_ == flags &&
        lastSingleEpoch_ == epoch) {
        const UINT prevStep =
            (lastSingleStepBytes_ >= strideBytes && (lastSingleStepBytes_ & 3u) == 0u)
                ? lastSingleStepBytes_
                : strideBytes;
        if (srcOffsetBytes == lastSingleNextOffsetBytes_) {
            isSequential = true;
            detectedStep = prevStep;
        } else if (srcOffsetBytes > lastSingleOffsetBytes_) {
            const UINT64 step = srcOffsetBytes - lastSingleOffsetBytes_;
            const UINT64 maxStep = static_cast<UINT64>(strideBytes) * 4ull;
            if (outStepBytes &&
                step >= strideBytes && step <= 256ull && (step & 3ull) == 0ull &&
                (sequentialStreak_ <= 1u || step == prevStep)) {
                isSequential = true;
                detectedStep = static_cast<UINT>(step);
            } else if (step <= maxStep && (step % strideBytes) == 0ull) {
                isSequential = true;
                detectedStep = strideBytes;
            }
        }
    }
    sequentialStreak_ = isSequential
        ? ((sequentialStreak_ < 64u) ? (sequentialStreak_ + 1u) : 64u)
        : 1u;
    lastSingleSource_ = source;
    lastSingleOffsetBytes_ = srcOffsetBytes;
    lastSingleNextOffsetBytes_ = (srcOffsetBytes <= UINT64_MAX - detectedStep)
        ? (srcOffsetBytes + detectedStep)
        : UINT64_MAX;
    lastSingleEpoch_ = epoch;
    lastSingleStrideBytes_ = strideBytes;
    lastSingleStepBytes_ = detectedStep;
    lastSinglePayloadOffsetBytes_ = payloadOffsetBytes;
    lastSingleFlags_ = flags;
    lastSingleKind_ = kind;
    hasLastSingle_ = true;

    if (outStepBytes) {
        *outStepBytes = detectedStep;
    }
    if (maxAvailableRecords <= 1u || sequentialStreak_ <= 1u) {
        return 1u;
    }
    const UINT target = (sequentialStreak_ == 2u) ? 64u : 128u;
    return (target < maxAvailableRecords) ? target : maxAvailableRecords;
}

void ScarlettIndirectClampPass::ListScratch::RecordCachedWindow(
    ID3D12Resource* source,
    UINT64 srcOffsetBytes,
    UINT64 dstOffsetBytes,
    UINT recordCount,
    IndirectArgumentKind kind,
    UINT strideBytes,
    UINT payloadOffsetBytes,
    UINT flags,
    UINT64 epoch,
    UINT stepBytes,
    bool isUploadHeap) noexcept
{
    if (!source || recordCount == 0u || strideBytes == 0u) {
        return;
    }
    const UINT effectiveStep =
        (stepBytes >= strideBytes && (stepBytes & 3u) == 0u) ? stepBytes : strideBytes;
    const UINT64 spanBytes = static_cast<UINT64>(recordCount) * effectiveStep;
    if (hasLastSingle_ &&
        lastSingleSource_ == source &&
        lastSingleKind_ == kind &&
        lastSingleStrideBytes_ == strideBytes &&
        lastSinglePayloadOffsetBytes_ == payloadOffsetBytes &&
        lastSingleFlags_ == flags &&
        lastSingleOffsetBytes_ == srcOffsetBytes) {
        lastSingleEpoch_ = epoch;
        lastSingleStepBytes_ = effectiveStep;
        lastSingleIsUploadHeap_ = isUploadHeap;
        lastSingleNextOffsetBytes_ = (srcOffsetBytes <= UINT64_MAX - spanBytes)
            ? (srcOffsetBytes + spanBytes)
            : UINT64_MAX;
    }
    if (recordCount <= 1u) {
        return;
    }
    size_t slot = kMaxCachedWindows;
    for (size_t i = 0u; i < kMaxCachedWindows; ++i) {
        if (cachedWindows_[i].valid &&
            cachedWindows_[i].source == source &&
            cachedWindows_[i].kind == kind &&
            cachedWindows_[i].strideBytes == strideBytes &&
            cachedWindows_[i].payloadOffsetBytes == payloadOffsetBytes &&
            cachedWindows_[i].flags == flags) {
            slot = i;
            break;
        }
    }
    if (slot == kMaxCachedWindows) {
        for (size_t i = 0u; i < kMaxCachedWindows; ++i) {
            if (!cachedWindows_[i].valid) {
                slot = i;
                break;
            }
        }
    }
    if (slot == kMaxCachedWindows) {
        slot = nextWindowSlot_ % kMaxCachedWindows;
        nextWindowSlot_ = (slot + 1u) % kMaxCachedWindows;
    }
    cachedWindows_[slot] = CachedWindow{
        source,
        srcOffsetBytes,
        dstOffsetBytes,
        epoch,
        recordCount,
        strideBytes,
        effectiveStep,
        payloadOffsetBytes,
        flags,
        kind,
        true,
        isUploadHeap
    };
}

ScarlettIndirectClampPass::ScarlettIndirectClampPass(ID3D12Device* device) noexcept
    : device_(device)
{
}

HRESULT ScarlettIndirectClampPass::EnsurePipeline() noexcept
{
    if (pipelineReady_.load(std::memory_order_acquire)) {
        return S_OK;
    }
    const std::lock_guard lock(pipelineMutex_);
    if (pipeline_) {
        return S_OK;
    }
    if (!device_) {
        return E_POINTER;
    }

    const auto& compiler = translated_detail::GetSystemD3DCompiler();
    if (FAILED(compiler.status)) {
        return compiler.status;
    }
    const auto& serializer = translated_detail::GetSystemD3D12Serialize();
    if (FAILED(serializer.status)) {
        return serializer.status;
    }

    ComPtr<ID3DBlob> shader;
    ComPtr<ID3DBlob> errors;
    HRESULT hr = compiler.compile(
        kIndirectConversionHlsl,
        sizeof(kIndirectConversionHlsl) - 1u,
        "scarlett_indirect_clamp.hlsl",
        nullptr,
        nullptr,
        "Main",
        "cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
        0u,
        shader.GetAddressOf(),
        errors.GetAddressOf());
    if (FAILED(hr)) {
        if (errors && errors->GetBufferPointer()) {
            const auto* message = static_cast<const char*>(errors->GetBufferPointer());
            OutputDebugStringA(message);
            std::fprintf(stderr, "[indirect] %s\n", message);
        }
        return hr;
    }

    D3D12_ROOT_PARAMETER params[5]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0u;
    params[0].Constants.RegisterSpace = 0u;
    params[0].Constants.Num32BitValues = static_cast<UINT>(sizeof(IndirectJobGpuDesc) / sizeof(UINT));
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0u;
    params[1].Descriptor.RegisterSpace = 0u;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[2].Descriptor.ShaderRegister = 1u;
    params[2].Descriptor.RegisterSpace = 0u;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[3].Descriptor.ShaderRegister = 0u;
    params[3].Descriptor.RegisterSpace = 0u;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[4] = params[3];
    params[4].Descriptor.ShaderRegister = 1u;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = static_cast<UINT>(std::size(params));
    rsDesc.pParameters = params;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3DBlob> rootErrors;
    hr = serializer.serializeV1(
        &rsDesc,
        D3D_ROOT_SIGNATURE_VERSION_1,
        rootBlob.GetAddressOf(),
        rootErrors.GetAddressOf());
    if (FAILED(hr)) {
        if (rootErrors && rootErrors->GetBufferPointer()) {
            OutputDebugStringA(static_cast<const char*>(rootErrors->GetBufferPointer()));
        }
        return hr;
    }

    ComPtr<ID3D12RootSignature> root;
    hr = device_->CreateRootSignature(
        0u,
        rootBlob->GetBufferPointer(),
        rootBlob->GetBufferSize(),
        IID_PPV_ARGS(root.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<ID3D12Resource> dummy;
    hr = translated_detail::CreateDefaultBuffer(device_.Get(), 4ull, false, dummy);
    if (FAILED(hr)) {
        return hr;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS.pShaderBytecode = shader->GetBufferPointer();
    psoDesc.CS.BytecodeLength = shader->GetBufferSize();

    ComPtr<ID3D12PipelineState> pipeline;
    hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pipeline.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    const UINT64 dummyGpuVa = dummy->GetGPUVirtualAddress();
    if (!dummyGpuVa || (dummyGpuVa & 3ull) != 0ull) {
        return E_FAIL;
    }

    root_.Swap(root);
    dummy_.Swap(dummy);
    dummyGpuVa_ = dummyGpuVa;
    pipeline_.Swap(pipeline);
    pipelineReady_.store(true, std::memory_order_release);
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::EnsureBatchPipeline() noexcept
{
    if (batchPipelineReady_.load(std::memory_order_acquire)) {
        return S_OK;
    }
    const HRESULT baseHr = EnsurePipeline();
    if (FAILED(baseHr)) {
        return baseHr;
    }
    const std::lock_guard lock(batchPipelineMutex_);
    if (batchPipeline_) {
        return S_OK;
    }
    if (!device_) {
        return E_POINTER;
    }

    const auto& compiler = translated_detail::GetSystemD3DCompiler();
    if (FAILED(compiler.status)) {
        return compiler.status;
    }
    const auto& serializer = translated_detail::GetSystemD3D12Serialize();
    if (FAILED(serializer.status)) {
        return serializer.status;
    }

    ComPtr<ID3DBlob> shader;
    ComPtr<ID3DBlob> errors;
    const D3D_SHADER_MACRO defines[]{{"INDIRECT_BATCH", "1"}, {nullptr, nullptr}};
    HRESULT hr = compiler.compile(
        kIndirectConversionHlsl,
        sizeof(kIndirectConversionHlsl) - 1u,
        "scarlett_indirect_clamp_batch.hlsl",
        defines,
        nullptr,
        "Main",
        "cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
        0u,
        shader.GetAddressOf(),
        errors.GetAddressOf());
    if (FAILED(hr)) {
        if (errors && errors->GetBufferPointer()) {
            const auto* message = static_cast<const char*>(errors->GetBufferPointer());
            OutputDebugStringA(message);
            std::fprintf(stderr, "[indirect batch] %s\n", message);
        }
        return hr;
    }

    // Root layout:
    //   [0]     t0: jobTable Root SRV
    //   [1..8]  t1..t8: 8 input buffer Root SRVs
    //   [9]     u0: dstArgs Root UAV
    constexpr UINT kBatchRootParamCount = 3u + kMaxBatchInputBuffers;
    D3D12_ROOT_PARAMETER params[kBatchRootParamCount]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[0].Descriptor.ShaderRegister = 0u;
    params[0].Descriptor.RegisterSpace = 0u;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    for (UINT slot = 0u; slot < kMaxBatchInputBuffers; ++slot) {
        params[1u + slot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1u + slot].Descriptor.ShaderRegister = 1u + slot;
        params[1u + slot].Descriptor.RegisterSpace = 0u;
        params[1u + slot].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }

    params[1u + kMaxBatchInputBuffers].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1u + kMaxBatchInputBuffers].Descriptor.ShaderRegister = 0u;
    params[1u + kMaxBatchInputBuffers].Descriptor.RegisterSpace = 0u;
    params[1u + kMaxBatchInputBuffers].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2u + kMaxBatchInputBuffers] = params[1u + kMaxBatchInputBuffers];
    params[2u + kMaxBatchInputBuffers].Descriptor.ShaderRegister = 1u;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = kBatchRootParamCount;
    rsDesc.pParameters = params;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3DBlob> rootErrors;
    hr = serializer.serializeV1(
        &rsDesc,
        D3D_ROOT_SIGNATURE_VERSION_1,
        rootBlob.GetAddressOf(),
        rootErrors.GetAddressOf());
    if (FAILED(hr)) {
        if (rootErrors && rootErrors->GetBufferPointer()) {
            OutputDebugStringA(static_cast<const char*>(rootErrors->GetBufferPointer()));
        }
        return hr;
    }

    ComPtr<ID3D12RootSignature> root;
    hr = device_->CreateRootSignature(
        0u,
        rootBlob->GetBufferPointer(),
        rootBlob->GetBufferSize(),
        IID_PPV_ARGS(root.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS.pShaderBytecode = shader->GetBufferPointer();
    psoDesc.CS.BytecodeLength = shader->GetBufferSize();

    ComPtr<ID3D12PipelineState> pipeline;
    hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pipeline.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    batchRoot_.Swap(root);
    batchPipeline_.Swap(pipeline);
    batchPipelineReady_.store(true, std::memory_order_release);
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::EnsureBatchJobTableCapacity(
    ListScratch& scratch,
    UINT byteCount) noexcept
{
    if (!device_ || byteCount == 0u || (byteCount & 15u) != 0u) {
        return E_INVALIDARG;
    }
    const bool needAlloc =
        !scratch.batchJobTable_ ||
        !scratch.batchJobTableMapped_ ||
        byteCount > scratch.batchJobTableCapacityBytes_ ||
        scratch.batchJobTableCursorBytes_ > (scratch.batchJobTableCapacityBytes_ - byteCount);
    if (needAlloc) {
        const UINT64 minPage = 65536ull;
        const UINT64 doubled = static_cast<UINT64>(scratch.batchJobTableCapacityBytes_) * 2ull;
        const UINT64 roundedReq = (static_cast<UINT64>(byteCount) + (minPage - 1ull)) & ~(minPage - 1ull);
        UINT64 newCap64 = minPage;
        if (doubled > newCap64) {
            newCap64 = doubled;
        }
        if (roundedReq > newCap64) {
            newCap64 = roundedReq;
        }
        if (newCap64 > static_cast<UINT64>(UINT_MAX)) {
            return E_OUTOFMEMORY;
        }
        const UINT newCap = static_cast<UINT>(newCap64);
        ComPtr<ID3D12Resource> newTable;
        HRESULT hr = CreateUploadBuffer(device_.Get(), newCap, newTable);
        if (FAILED(hr)) {
            return hr;
        }
        static_cast<void>(newTable->SetName(L"Scarlett indirect clamp batch job table"));
        D3D12_RANGE emptyRead{0u, 0u};
        void* mapped = nullptr;
        hr = newTable->Map(0u, &emptyRead, &mapped);
        if (FAILED(hr) || !mapped) {
            return FAILED(hr) ? hr : E_FAIL;
        }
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
    }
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
    if (FAILED(capHr)) {
        return capHr;
    }
    outResource = scratch.batchJobTable_.Get();
    outOffsetBytes = static_cast<UINT64>(scratch.batchJobTableCursorBytes_);
    outCpuPtr = static_cast<uint8_t*>(scratch.batchJobTableMapped_) + scratch.batchJobTableCursorBytes_;
    scratch.batchJobTableCursorBytes_ += byteCount;
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::CreateListScratch(
    UINT capacityBytes,
    ListScratch& scratch) noexcept
{
    if (!device_ || scratch.arguments_ || capacityBytes == 0u || (capacityBytes & 3u) != 0u) {
        return E_INVALIDARG;
    }

    ComPtr<ID3D12Resource> args;
    const HRESULT hr = translated_detail::CreateDefaultBuffer(device_.Get(), capacityBytes, true, args);
    if (FAILED(hr)) {
        return hr;
    }
    static_cast<void>(args->SetName(L"Scarlett indirect argument scratch"));
    const UINT64 argsGpuVa = args->GetGPUVirtualAddress();
    if (!argsGpuVa || (argsGpuVa & 3ull) != 0ull) {
        return E_FAIL;
    }
    ComPtr<ID3D12Resource> budget;
    const HRESULT budgetHr = translated_detail::CreateDefaultBuffer(device_.Get(), 8ull, true, budget);
    if (FAILED(budgetHr)) return budgetHr;
    static_cast<void>(budget->SetName(L"Scarlett indirect recording budget"));
    scratch.budget_.Swap(budget);
    scratch.budgetNeedsReset_ = true;
    scratch.budgetInUav_ = false;
    scratch.arguments_.Swap(args);
    scratch.argumentsGpuVa_ = argsGpuVa;
    scratch.retainedBatchJobTable_ = nullptr;
    scratch.capacityBytes_ = capacityBytes;
    scratch.cursorBytes_ = 0u;
    scratch.batchJobTableCursorBytes_ = 0u;
    scratch.retiredBatchJobTables_.clear();
    scratch.recordingGeneration_ = 0ull;
    scratch.retainedGeneration_ = 0ull;
    scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    scratch.InvalidateWindowCache();
    return S_OK;
}

void ScarlettIndirectClampPass::SweepCompletedInFlightLocked() noexcept
{
    size_t i = 0u;
    while (i < inFlightPoolCount_) {
        if (!inFlightPool_[i].IsReadyForPool()) {
            const UINT64 fp = inFlightPool_[i].TotalFootprintBytes();
            const size_t lastIdx = inFlightPoolCount_ - 1u;
            if (i != lastIdx) {
                inFlightPool_[i] = std::move(inFlightPool_[lastIdx]);
            }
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
        if (i != lastIdx) {
            inFlightPool_[i] = std::move(inFlightPool_[lastIdx]);
        }
        inFlightPool_[lastIdx] = ListScratch{};
        inFlightPoolCount_ = lastIdx;
        completed.cursorBytes_ = 0u;
        completed.batchJobTableCursorBytes_ = 0u;
        completed.retiredBatchJobTables_.clear();
        completed.retainedBatchJobTable_ = nullptr;
        completed.recordingGeneration_ = 0ull;
        completed.retainedGeneration_ = 0ull;
        completed.InvalidateWindowCache();
        if (scratchPoolCount_ < kMaxPooledScratches) {
            scratchPool_[scratchPoolCount_++] = std::move(completed);
        } else {
            const UINT64 fp = completed.TotalFootprintBytes();
            pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
        }
    }
}

HRESULT ScarlettIndirectClampPass::AcquireListScratch(
    UINT minCapacityBytes,
    ListScratch& scratch) noexcept
{
    if (!device_ || scratch.arguments_ || minCapacityBytes == 0u || (minCapacityBytes & 3u) != 0u) {
        return E_INVALIDARG;
    }

    const UINT64 scaledCap = static_cast<UINT64>(minCapacityBytes) * 4ull;
    const UINT64 floorCap = 4ull * 1024ull * 1024ull;
    const UINT64 maxReuseCap64 = (scaledCap > floorCap) ? scaledCap : floorCap;
    const UINT maxReuseCap = (maxReuseCap64 > static_cast<UINT64>(UINT_MAX))
        ? UINT_MAX
        : static_cast<UINT>(maxReuseCap64);

    {
        const std::lock_guard lock(poolMutex_);
        SweepCompletedInFlightLocked();
        size_t bestIdx = SIZE_MAX;
        UINT bestCap = UINT_MAX;
        size_t i = 0u;
        while (i < scratchPoolCount_) {
            if (!scratchPool_[i].IsReadyForPool() ||
                scratchPool_[i].HasInFlightExternalReferences()) {
                ListScratch displaced = std::move(scratchPool_[i]);
                const size_t lastIdx = scratchPoolCount_ - 1u;
                if (i != lastIdx) {
                    scratchPool_[i] = std::move(scratchPool_[lastIdx]);
                }
                scratchPool_[lastIdx] = ListScratch{};
                scratchPoolCount_ = lastIdx;
                if (displaced.IsReadyForPool() && inFlightPoolCount_ < kMaxInFlightScratches) {
                    inFlightPool_[inFlightPoolCount_++] = std::move(displaced);
                } else {
                    const UINT64 fp = displaced.TotalFootprintBytes();
                    pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
                }
                if (bestIdx == lastIdx) {
                    bestIdx = i;
                }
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
            if (bestIdx != lastIdx) {
                scratchPool_[bestIdx] = std::move(scratchPool_[lastIdx]);
            }
            scratchPool_[lastIdx] = ListScratch{};
            scratchPoolCount_ = lastIdx;
            scratch.cursorBytes_ = 0u;
            scratch.batchJobTableCursorBytes_ = 0u;
            scratch.retiredBatchJobTables_.clear();
            scratch.retainedBatchJobTable_ = nullptr;
            scratch.recordingGeneration_ = 0ull;
            scratch.retainedGeneration_ = 0ull;
            scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
            scratch.InvalidateWindowCache();
            return S_OK;
        }
    }

    return CreateListScratch(minCapacityBytes, scratch);
}

void ScarlettIndirectClampPass::RecycleListScratch(ListScratch&& scratch) noexcept
{
    if (!scratch.IsReadyForPool()) {
        return;
    }

    scratch.liveBatch_.reset();
    scratch.cursorBytes_ = 0u;
    scratch.batchJobTableCursorBytes_ = 0u;
    scratch.retainedBatchJobTable_ = nullptr;
    scratch.recordingGeneration_ = 0ull;
    scratch.retainedGeneration_ = 0ull;
    scratch.InvalidateWindowCache();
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
    if (footprint > kMaxPooledTotalBytes) {
        return;
    }
    while (scratchPoolCount_ > 0u && pooledBytes_ > kMaxPooledTotalBytes - footprint) {
        size_t largestIdx = 0u;
        for (size_t i = 1u; i < scratchPoolCount_; ++i) {
            if (scratchPool_[i].capacityBytes_ > scratchPool_[largestIdx].capacityBytes_) {
                largestIdx = i;
            }
        }
        if (scratchPool_[largestIdx].capacityBytes_ <= scratch.capacityBytes_) {
            break;
        }
        const UINT64 evictedFp = scratchPool_[largestIdx].TotalFootprintBytes();
        const size_t lastIdx = scratchPoolCount_ - 1u;
        if (largestIdx != lastIdx) {
            scratchPool_[largestIdx] = std::move(scratchPool_[lastIdx]);
        }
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
    ListScratch& scratch,
    UINT64 recordingGeneration) noexcept
{
    if (!scratch.IsReadyForPool() || recordingGeneration == 0ull) {
        return E_INVALIDARG;
    }
    const HRESULT hr = EnsurePipeline();
    if (FAILED(hr)) {
        return hr;
    }
    scratch.cursorBytes_ = 0u;
    scratch.batchJobTableCursorBytes_ = 0u;
    scratch.retiredBatchJobTables_.clear();
    scratch.retainedBatchJobTable_ = nullptr;
    scratch.recordingGeneration_ = recordingGeneration;
    scratch.budgetNeedsReset_ = true;
    scratch.budgetInUav_ = false;
    scratch.InvalidateWindowCache();
    return S_OK;
}

void ScarlettIndirectClampPass::PrepareBudget(
    ID3D12GraphicsCommandList* list, ListScratch& scratch) noexcept
{
    if (!scratch.budgetInUav_) {
        TransitionResource(list, scratch.budget_.Get(), D3D12_RESOURCE_STATE_COMMON,
                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        scratch.budgetInUav_ = true;
    }
    if (scratch.budgetNeedsReset_) {
        IndirectJobGpuDesc reset{};
        reset.flags = 1u << 31;
        list->SetPipelineState(pipeline_.Get());
        list->SetComputeRootSignature(root_.Get());
        list->SetComputeRoot32BitConstants(0u, sizeof(reset) / sizeof(UINT), &reset, 0u);
        list->SetComputeRootShaderResourceView(1u, dummyGpuVa_);
        list->SetComputeRootShaderResourceView(2u, dummyGpuVa_);
        list->SetComputeRootUnorderedAccessView(3u, scratch.argumentsGpuVa_);
        list->SetComputeRootUnorderedAccessView(4u, scratch.budget_->GetGPUVirtualAddress());
        list->Dispatch(1u, 1u, 1u);
        scratch.budgetNeedsReset_ = false;
    }
    const auto barrier = translated_detail::MakeUavBarrier(scratch.budget_.Get());
    list->ResourceBarrier(1u, &barrier);
}

HRESULT ScarlettIndirectClampPass::Record(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    ID3D12Resource* source,
    ID3D12Resource* count,
    const Options& options) noexcept
{
    scratch.CloseLiveBatch();
    if (!list || scratch.recordingGeneration_ == 0ull || !pipeline_ || !root_ || !dummy_) {
        return E_INVALIDARG;
    }
    auto* const args = scratch.arguments_.Get();
    ValidatedJobInfo info{};
    if (!ValidateJobAgainstScratch(
            BatchJob{source, count, options}, args, scratch.capacityBytes_,
            scratch.argumentsGpuVa_, dummyGpuVa_, false, info)) {
        return E_INVALIDARG;
    }
    if (options.maxRecords == 0u) {
        return S_FALSE;
    }
    const IndirectJobGpuDesc job = MakeGpuJob(
        options, info.srcRelOffset, info.dstRelOffset, info.countRelOffset, 0u, 1u, 0u);

    // Title argument production may use an opaque heap view or a different
    // backing resource. A barrier naming only the resolved SRV is not a
    // conservative ordering boundary for such UAV producers. Order UAV work
    // globally when the caller requests source synchronization. This does
    // not replace any required resource state or aliasing transitions.
    D3D12_RESOURCE_BARRIER preBarriers[2]{};
    UINT preBarrierCount = 0u;
    if (options.syncSourceUavBeforeRead) {
        preBarriers[preBarrierCount++] = translated_detail::MakeUavBarrier(nullptr);
    }
    if (scratch.argumentState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        preBarriers[preBarrierCount++] = translated_detail::MakeTransitionBarrier(
            args, scratch.argumentState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (preBarrierCount > 0u) {
        list->ResourceBarrier(preBarrierCount, preBarriers);
    }

    PrepareBudget(list, scratch);
    list->SetPipelineState(pipeline_.Get());
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRoot32BitConstants(0u, static_cast<UINT>(sizeof(job) / sizeof(UINT)), &job, 0u);
    list->SetComputeRootShaderResourceView(1u, info.srcGpuVa + info.srcBaseShift);
    list->SetComputeRootShaderResourceView(2u, info.countGpuVa + info.countBaseShift);
    list->SetComputeRootUnorderedAccessView(3u, scratch.argumentsGpuVa_ + info.dstBaseShift);
    list->SetComputeRootUnorderedAccessView(4u, scratch.budget_->GetGPUVirtualAddress());
    list->Dispatch((options.maxRecords + 63u) / 64u, 1u, 1u);

    const D3D12_RESOURCE_BARRIER postBarrier = translated_detail::MakeTransitionBarrier(
        args,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    list->ResourceBarrier(1u, &postBarrier);
    scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    scratch.InvalidateOverlappingWindows(options.dstArgsOffsetBytes, info.scratchBytes);
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::PrepareLiveBatchTable(
    ListScratch& scratch,
    ID3D12Resource*& outTableResource) noexcept
{
    outTableResource = nullptr;
    if (!device_ || !scratch.IsValid()) {
        return E_INVALIDARG;
    }
    const HRESULT pipeHr = EnsureBatchPipeline();
    if (FAILED(pipeHr)) {
        return pipeHr;
    }
    scratch.CloseLiveBatch();
    if (!scratch.liveBatch_) {
        scratch.liveBatch_.reset(new (std::nothrow) ListScratch::LiveBatchState{});
        if (!scratch.liveBatch_) {
            return E_OUTOFMEMORY;
        }
    }
    const HRESULT capHr = EnsureBatchJobTableCapacity(scratch, kLiveBatchTableBytes);
    if (FAILED(capHr)) {
        return capHr;
    }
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
    const BatchJob& firstJob) noexcept
{
    scratch.CloseLiveBatch();
    const bool validArgState =
        scratch.argumentState_ == D3D12_RESOURCE_STATE_COMMON ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!list ||
        !scratch.IsValid() ||
        scratch.recordingGeneration_ != recordingGeneration ||
        !validArgState ||
        firstJob.options.maxRecords == 0u ||
        firstJob.options.maxRecords > kMaxBatchTotalRecords ||
        (extraInputCount > 0u && !extraInputs)) {
        return E_INVALIDARG;
    }

    const HRESULT pipeHr = EnsureBatchPipeline();
    if (FAILED(pipeHr)) {
        return pipeHr;
    }

    auto* const args = scratch.arguments_.Get();

    ValidatedJobInfo info{};
    if (!ValidateJobAgainstScratch(
            firstJob, args, scratch.capacityBytes_, scratch.argumentsGpuVa_,
            dummyGpuVa_, true, info)) {
        return E_INVALIDARG;
    }
    if (!scratch.liveBatch_) {
        scratch.liveBatch_.reset(new (std::nothrow) ListScratch::LiveBatchState{});
        if (!scratch.liveBatch_) {
            return E_OUTOFMEMORY;
        }
    }

    struct InputSlot {
        ID3D12Resource* resource = nullptr;
        UINT64 baseShift = 0ull;
        UINT64 gpuVa = 0ull;
        bool isUploadHeap = false;
    };
    std::array<InputSlot, kMaxBatchInputBuffers> inputSlots{};
    UINT inputSlotCount = 0u;
    bool synchronizeUav = firstJob.options.syncSourceUavBeforeRead;

    auto findOrAddInput = [&](
        ID3D12Resource* res, UINT64 baseShift, UINT64 gpuVa, bool isUploadHeap, UINT& outSlot) noexcept -> bool {
        for (UINT s = 0u; s < inputSlotCount; ++s) {
            if (inputSlots[s].resource == res && inputSlots[s].baseShift == baseShift) {
                outSlot = s;
                inputSlots[s].isUploadHeap = inputSlots[s].isUploadHeap && isUploadHeap;
                return true;
            }
        }
        if (inputSlotCount >= kMaxBatchInputBuffers) {
            return false;
        }
        outSlot = inputSlotCount;
        inputSlots[inputSlotCount++] = InputSlot{res, baseShift, gpuVa + baseShift, isUploadHeap};
        return true;
    };
    UINT srcSlot = 0u;
    if (!findOrAddInput(firstJob.source, info.srcBaseShift, info.srcGpuVa, info.srcIsUploadHeap, srcSlot)) {
        return E_INVALIDARG;
    }
    UINT countSlot = 0u;
    if (info.hasCount) {
        if (!findOrAddInput(firstJob.count, info.countBaseShift, info.countGpuVa, info.countIsUploadHeap, countSlot)) {
            return E_INVALIDARG;
        }
    }
    for (UINT i = 0u; i < extraInputCount && inputSlotCount < kMaxBatchInputBuffers; ++i) {
        const LiveBatchInputSpec& extra = extraInputs[i];
        if (!extra.resource || extra.resource == args ||
            (extra.baseShift & 3ull) != 0ull) {
            continue;
        }
        bool extraAllowUav = false;
        UINT64 extraGpuVa = 0ull;
        bool extraIsUploadHeap = false;
        if (!CoversBufferRange(extra.resource, extra.baseShift, 4ull, true, &extraAllowUav, &extraGpuVa, &extraIsUploadHeap)) {
            continue;
        }
        if (!extraGpuVa || extra.baseShift > UINT64_MAX - extraGpuVa ||
            ((extraGpuVa + extra.baseShift) & 3ull) != 0ull) {
            continue;
        }
        UINT extraSlot = 0u;
        if (findOrAddInput(extra.resource, extra.baseShift, extraGpuVa, extraIsUploadHeap, extraSlot) &&
            extra.syncUavBeforeRead) {
            synchronizeUav = true;
        }
    }
    bool allSlotsGpuImmutableUpload = (inputSlotCount > 0u);
    for (UINT s = 0u; s < inputSlotCount; ++s) {
        if (!inputSlots[s].isUploadHeap) {
            allSlotsGpuImmutableUpload = false;
            break;
        }
    }

    ID3D12Resource* jobTableRes = nullptr;
    UINT64 jobTableOffset = 0ull;
    void* jobTableCpu = nullptr;
    const HRESULT allocHr = AllocateBatchJobTableSlice(
        scratch, kLiveBatchTableBytes, jobTableRes, jobTableOffset, jobTableCpu);
    if (FAILED(allocHr)) {
        return allocHr;
    }

    const IndirectJobGpuDesc desc = MakeGpuJob(
        firstJob.options, info.srcRelOffset, info.dstRelOffset, info.countRelOffset,
        srcSlot, countSlot, 0u);

    auto* const jobsCpu = static_cast<uint8_t*>(jobTableCpu) + kLiveBatchHeaderBytes;
    std::memcpy(jobsCpu, &desc, sizeof(desc));
    const LiveBatchTableHeader header{1u, firstJob.options.maxRecords, 0u, 0u};
    std::memcpy(jobTableCpu, &header, sizeof(header));

    // The first conversion is the ordering boundary for every job appended
    // later. The caller must close the batch across intervening producers.
    D3D12_RESOURCE_BARRIER preBarriers[2]{};
    UINT preBarrierCount = 0u;
    if (synchronizeUav) {
        preBarriers[preBarrierCount++] = translated_detail::MakeUavBarrier(nullptr);
    }
    if (scratch.argumentState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        preBarriers[preBarrierCount++] = translated_detail::MakeTransitionBarrier(
            args, scratch.argumentState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (preBarrierCount > 0u) {
        list->ResourceBarrier(preBarrierCount, preBarriers);
    }

    PrepareBudget(list, scratch);
    list->SetPipelineState(batchPipeline_.Get());
    list->SetComputeRootSignature(batchRoot_.Get());
    list->SetComputeRootShaderResourceView(0u, scratch.batchJobTableGpuVa_ + jobTableOffset);

    for (UINT slot = 0u; slot < kMaxBatchInputBuffers; ++slot) {
        const UINT64 slotVa = (slot < inputSlotCount) ? inputSlots[slot].gpuVa : dummyGpuVa_;
        list->SetComputeRootShaderResourceView(1u + slot, slotVa);
    }
    list->SetComputeRootUnorderedAccessView(1u + kMaxBatchInputBuffers, scratch.argumentsGpuVa_);
    list->SetComputeRootUnorderedAccessView(2u + kMaxBatchInputBuffers, scratch.budget_->GetGPUVirtualAddress());

    list->Dispatch(1u, 1u, 1u);

    const D3D12_RESOURCE_BARRIER postBarrier = translated_detail::MakeTransitionBarrier(
        args,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    list->ResourceBarrier(1u, &postBarrier);
    scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    scratch.InvalidateOverlappingWindows(firstJob.options.dstArgsOffsetBytes, info.scratchBytes);

    auto& live = *scratch.liveBatch_;
    live.open = true;
    live.gpuImmutableInputsOnly = allSlotsGpuImmutableUpload;
    live.epoch = epoch;
    live.recordingGeneration = recordingGeneration;
    live.ownerThreadId = ownerThreadId;
    live.jobTableResource = jobTableRes;
    live.headerCpu = jobTableCpu;
    live.jobsCpu = jobsCpu;
    live.jobCount = 1u;
    live.totalRecords = firstJob.options.maxRecords;
    live.inputCount = inputSlotCount;
    for (UINT s = 0u; s < inputSlotCount; ++s) {
        live.inputs[s] = ListScratch::LiveBatchInputKey{inputSlots[s].resource, inputSlots[s].baseShift};
    }
    live.dstRangeCount = 1u;
    live.dstRanges[0] = ListScratch::LiveBatchDstRange{
        firstJob.options.dstArgsOffsetBytes,
        firstJob.options.dstArgsOffsetBytes + info.scratchBytes
    };
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::AppendLiveBatchJob(
    ListScratch& scratch,
    UINT64 epoch,
    UINT64 recordingGeneration,
    UINT32 ownerThreadId,
    const BatchJob& job) noexcept
{
    if (!scratch.liveBatch_) {
        return E_INVALIDARG;
    }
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
        !live.headerCpu ||
        !live.jobsCpu ||
        !dummy_ ||
        live.jobCount == 0u ||
        live.jobCount >= kMaxBatchJobs ||
        job.options.maxRecords == 0u ||
        job.options.maxRecords > kMaxBatchTotalRecords ||
        live.totalRecords > (kMaxBatchTotalRecords - job.options.maxRecords)) {
        return E_INVALIDARG;
    }

    auto* const args = scratch.arguments_.Get();
    ValidatedJobInfo info{};
    if (!ValidateJobAgainstScratch(
            job, args, scratch.capacityBytes_, scratch.argumentsGpuVa_,
            dummyGpuVa_, true, info)) {
        return E_INVALIDARG;
    }
    if (live.gpuImmutableInputsOnly &&
        (!info.srcIsUploadHeap || (info.hasCount && !info.countIsUploadHeap))) {
        return E_INVALIDARG;
    }

    const UINT64 dstStart = job.options.dstArgsOffsetBytes;
    const UINT64 dstEnd = dstStart + info.scratchBytes;
    for (UINT r = 0u; r < live.dstRangeCount; ++r) {
        if (RangesOverlap(dstStart, dstEnd, live.dstRanges[r].start, live.dstRanges[r].end)) {
            return E_INVALIDARG;
        }
    }

    UINT srcSlot = kMaxBatchInputBuffers;
    for (UINT s = 0u; s < live.inputCount; ++s) {
        if (live.inputs[s].resource == job.source && live.inputs[s].baseShift == info.srcBaseShift) {
            srcSlot = s;
            break;
        }
    }
    if (srcSlot >= live.inputCount) {
        return E_INVALIDARG;
    }

    UINT countSlot = 0u;
    if (info.hasCount) {
        countSlot = kMaxBatchInputBuffers;
        for (UINT s = 0u; s < live.inputCount; ++s) {
            if (live.inputs[s].resource == job.count && live.inputs[s].baseShift == info.countBaseShift) {
                countSlot = s;
                break;
            }
        }
        if (countSlot >= live.inputCount) {
            return E_INVALIDARG;
        }
    }

    const IndirectJobGpuDesc desc = MakeGpuJob(
        job.options, info.srcRelOffset, info.dstRelOffset, info.countRelOffset,
        srcSlot, countSlot, live.totalRecords);

    auto* const dstDesc = static_cast<uint8_t*>(live.jobsCpu) +
        static_cast<size_t>(live.jobCount) * sizeof(IndirectJobGpuDesc);
    std::memcpy(dstDesc, &desc, sizeof(desc));

    live.dstRanges[live.dstRangeCount++] = ListScratch::LiveBatchDstRange{dstStart, dstEnd};
    live.jobCount += 1u;
    live.totalRecords += job.options.maxRecords;

    const LiveBatchTableHeader header{live.jobCount, live.totalRecords, 0u, 0u};
    std::memcpy(live.headerCpu, &header, sizeof(header));
    scratch.InvalidateOverlappingWindows(dstStart, info.scratchBytes);
    return S_OK;
}

void ScarlettIndirectClampPass::FinalizeListToCommon(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch) noexcept
{
    scratch.CloseLiveBatch();
    if (!list || !scratch.NeedsFinalizeToCommon()) {
        return;
    }

    TransitionResource(list, scratch.arguments_.Get(), scratch.argumentState_,
                       D3D12_RESOURCE_STATE_COMMON);
    scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    if (scratch.budgetInUav_) {
        TransitionResource(list, scratch.budget_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_COMMON);
        scratch.budgetInUav_ = false;
    }
    scratch.recordingGeneration_ = 0ull;

    scratch.cursorBytes_ = 0u;
    scratch.batchJobTableCursorBytes_ = 0u;
    scratch.retainedBatchJobTable_ = nullptr;
    scratch.InvalidateWindowCache();
}

} // namespace pc_compat
