#include "translated_indirect_clamp.h"
#include "translated_indirect_shader.h"
#include "translated_runtime_helpers.h"
#include "../memory/scarlett_resource_pool_core.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <cstdio>
#include <cwchar>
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
constexpr UINT kSingleGroupRecordLimit = 64u;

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
    UINT srcSlot, UINT countSlot, UINT firstRecord,
    UINT extraInternalFlags = 0u) noexcept
{
    // MeshX affects source layout validation only. Both mesh layouts
    // produce the same one-dimensional native dispatch.
    const UINT gpuFlags = options.flags & ~ScarlettIndirectClampPass::kFlagXboxMeshX;
    return {
        static_cast<UINT>(options.kind), options.strideBytes, options.payloadOffsetBytes,
        options.maxRecords, srcOffset, dstOffset,
        gpuFlags | (options.writeCountToScratch ? kInternalFlagWriteCount : 0u) | extraInternalFlags,
        countOffset, options.countRecordBase, options.dispatchFlags,
        options.threadGroupSize, srcSlot, countSlot, firstRecord
    };
}

HRESULT AcquireClampShaderBytecode(
    const char* /*sourceName*/,
    const char* logPrefix,
    const D3D_SHADER_MACRO* defines,
    std::vector<uint8_t>& outBytecode) noexcept
{
    outBytecode.clear();
    constexpr UINT kCompileFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
    std::string errorText;
    if (!translated_detail::CompileOrLoadCachedDxbc(
            "indirect_clamp",
            kIndirectConversionHlsl,
            sizeof(kIndirectConversionHlsl) - 1u,
            "Main",
            "cs_5_1",
            kCompileFlags,
            defines,
            outBytecode,
            &errorText) ||
        outBytecode.empty()) {
        if (!errorText.empty()) {
            std::fprintf(stderr, "%s %s\n", logPrefix, errorText.c_str());
        }
        return E_FAIL;
    }
    return S_OK;
}

HRESULT CompileAndCreateClampPipeline(
    ID3D12Device* device,
    const char* sourceName,
    const char* logPrefix,
    const D3D_SHADER_MACRO* defines,
    const D3D12_ROOT_PARAMETER* params,
    UINT paramCount,
    ComPtr<ID3D12RootSignature>& outRoot,
    ComPtr<ID3D12PipelineState>& outPipeline) noexcept
{
    if (!device) {
        return E_POINTER;
    }
    const auto& serializer = translated_detail::GetSystemD3D12Serialize();
    if (FAILED(serializer.status)) {
        return serializer.status;
    }

    std::vector<uint8_t> shaderBytes;
    HRESULT hr = AcquireClampShaderBytecode(sourceName, logPrefix, defines, shaderBytes);
    if (FAILED(hr) || shaderBytes.empty()) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = paramCount;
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
    hr = device->CreateRootSignature(
        0u,
        rootBlob->GetBufferPointer(),
        rootBlob->GetBufferSize(),
        IID_PPV_ARGS(root.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS.pShaderBytecode = shaderBytes.data();
    psoDesc.CS.BytecodeLength = shaderBytes.size();

    ComPtr<ID3D12PipelineState> pipeline;
    hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pipeline.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    outRoot.Swap(root);
    outPipeline.Swap(pipeline);
    return S_OK;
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
    const bool xboxDispatchX = (options.flags & ScarlettIndirectClampPass::kFlagXboxDispatchX) != 0u;
    // Validate the console record size even when conversion reads only X.
    // DispatchX also needs its per-record flags before any trailing padding.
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
        ((options.flags & ScarlettIndirectClampPass::kFlagMeshProbe) &&
         (options.kind != IndirectArgumentKind::DispatchMesh || options.maxRecords != 1u || outHasCount ||
          !ScarlettIndirectClampPass::MeshProbeEnabled())) ||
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
      budgetProbe_(std::move(other.budgetProbe_)),
      budgetNeedsReset_(other.budgetNeedsReset_),
      budgetInUav_(other.budgetInUav_),
      hasMeshProbe_(other.hasMeshProbe_),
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
      argumentState_(other.argumentState_)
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
    budgetProbe_ = std::move(other.budgetProbe_);
    budgetNeedsReset_ = other.budgetNeedsReset_;
    budgetInUav_ = other.budgetInUav_;
    hasMeshProbe_ = other.hasMeshProbe_;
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
    return *this;
}

bool ScarlettIndirectClampPass::ListScratch::HasInFlightExternalReferences() const noexcept
{
    auto hasExternalRef = [](ID3D12Resource* res) noexcept -> bool {
        return res != nullptr && !pool_core::IsComExclusivelyOwned(res);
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
    // Reclaim the unused tail of the open slice when it sits at the end of the
    // active upload table. The GPU batch shader reads only the 16-byte header
    // plus liveBatch_->jobCount 64-byte descriptors, keeping 16-byte alignment.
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
}

void ScarlettIndirectClampPass::ListScratch::ResetRecordingCursors(
    UINT64 recordingGeneration) noexcept
{
    CloseLiveBatch();
    cursorBytes_ = 0u;
    batchJobTableCursorBytes_ = 0u;
    retainedBatchJobTable_ = nullptr;
    recordingGeneration_ = recordingGeneration;
}

UINT ScarlettIndirectClampPass::ListScratch::FindLiveBatchInputSlot(
    const ID3D12Resource* resource,
    UINT64 baseShift) const noexcept
{
    if (!HasOpenLiveBatch() || !resource) {
        return kMaxBatchInputBuffers;
    }
    for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
        if (liveBatch_->inputs[s].resource == resource &&
            liveBatch_->inputs[s].baseShift == baseShift) {
            return s;
        }
    }
    return kMaxBatchInputBuffers;
}

bool ScarlettIndirectClampPass::ListScratch::HasOverlappingLiveBatchDstRange(
    UINT64 start,
    UINT64 end) const noexcept
{
    if (!HasOpenLiveBatch()) {
        return false;
    }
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

bool ScarlettIndirectClampPass::ListScratch::InvalidateLiveBatchResource(
    const ID3D12Resource* resource) noexcept
{
    if (!resource || !HasOpenLiveBatch()) {
        return false;
    }
    bool matched = false;
    UINT remainingValid = 0u;
    for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
        if (liveBatch_->inputs[s].resource == resource) {
            liveBatch_->inputs[s].resource = nullptr;
            liveBatch_->inputs[s].baseShift = 0ull;
            matched = true;
        } else if (liveBatch_->inputs[s].resource != nullptr) {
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
    if (!HasOpenLiveBatch() || IsLiveBatchGpuImmutableInputsOnly()) {
        return false;
    }
    return unknownWrites || std::any_of(writers.begin(), writers.end(), [this](auto* writer) {
        return LiveBatchTracksResource(writer);
    });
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
    if (HasOverlappingLiveBatchDstRange(dstStart, dstEnd)) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }

    UINT64 srcBaseShift = 0ull;
    UINT srcRel = 0u;
    if (!SplitBufferOffsetForRawView(job.options.srcArgsOffsetBytes, recordBytes, srcBaseShift, srcRel)) {
        return LiveBatchAppendStatus::InvalidOrFull;
    }
    if (FindLiveBatchInputSlot(job.source, srcBaseShift) >= liveBatch_->inputCount) {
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
        if (FindLiveBatchInputSlot(job.count, countBaseShift) >= liveBatch_->inputCount) {
            return LiveBatchAppendStatus::InputLayoutChanged;
        }
    }
    return LiveBatchAppendStatus::Ready;
}

ScarlettIndirectClampPass::ScarlettIndirectClampPass(ID3D12Device* device) noexcept
    : device_(device)
{
}

bool ScarlettIndirectClampPass::MeshProbeEnabled() noexcept
{
    static const bool enabled = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE", value, 2u) == 1u && value[0] == L'1';
    }();
    return enabled;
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

    const bool diagBudget = diagnosticBudgetEnabled_ || MeshProbeEnabled();
    const bool meshProbe = MeshProbeEnabled();
    D3D_SHADER_MACRO defines[3]{};
    UINT defCount = 0u;
    if (diagBudget) {
        defines[defCount++] = {"INDIRECT_DIAG_BUDGET", "1"};
    }
    if (meshProbe) {
        defines[defCount++] = {"INDIRECT_MESH_PROBE", "1"};
    }
    defines[defCount] = {nullptr, nullptr};

    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    HRESULT hr = CompileAndCreateClampPipeline(
        device_.Get(),
        "scarlett_indirect_clamp.hlsl",
        "[indirect]",
        defCount > 0u ? defines : nullptr,
        params,
        diagBudget ? 5u : 4u,
        root,
        pipeline);
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<ID3D12Resource> dummy;
    hr = translated_detail::CreateDefaultBuffer(device_.Get(), 4ull, false, dummy);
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

    const bool diagBudget = diagnosticBudgetEnabled_ || MeshProbeEnabled();
    const bool meshProbe = MeshProbeEnabled();
    D3D_SHADER_MACRO defines[4]{};
    UINT defCount = 0u;
    defines[defCount++] = {"INDIRECT_BATCH", "1"};
    if (diagBudget) {
        defines[defCount++] = {"INDIRECT_DIAG_BUDGET", "1"};
    }
    if (meshProbe) {
        defines[defCount++] = {"INDIRECT_MESH_PROBE", "1"};
    }
    defines[defCount] = {nullptr, nullptr};

    // Root layout:
    //   [0]              t0: jobTable Root SRV
    //   [1..N]           t1..tN: kMaxBatchInputBuffers input Root SRVs
    //   [1+N]            u0: dstArgs Root UAV
    //   [2+N] (optional) u1: budget Root UAV (diagnostic/probe builds only)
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

    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    const HRESULT hr = CompileAndCreateClampPipeline(
        device_.Get(),
        "scarlett_indirect_clamp_batch.hlsl",
        "[indirect batch]",
        defines,
        params,
        diagBudget ? kBatchRootParamCount : (kBatchRootParamCount - 1u),
        root,
        pipeline);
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
    const UINT budgetBytes = MeshProbeEnabled() ? kMeshProbeBytes : kBudgetBytes;
    const HRESULT budgetHr = translated_detail::CreateDefaultBuffer(device_.Get(), budgetBytes, true, budget);
    if (FAILED(budgetHr)) return budgetHr;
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
    if (!scratch.IsReadyForPool()) {
        return;
    }

    scratch.liveBatch_.reset();
    scratch.ResetRecordingCursors(0ull);
    scratch.budgetProbe_.Reset();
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
    scratch.retiredBatchJobTables_.clear();
    scratch.ResetRecordingCursors(recordingGeneration);
    scratch.budgetProbe_.Reset();
    scratch.budgetNeedsReset_ = true;
    scratch.budgetInUav_ = false;
    return S_OK;
}

bool ScarlettIndirectClampPass::BeginClampDispatch(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    ID3D12Resource* const* syncUavInputs,
    UINT syncUavInputCount,
    bool forceGlobalUavSync,
    bool canInlineBudgetReset) noexcept
{
    // Emit targeted UAV barriers for all known UAV-capable input buffers instead of
    // global nullptr GPU pipeline drains. Batch all barriers into one API call.
    constexpr UINT kMaxTargetedSync = kMaxBatchInputBuffers;
    D3D12_RESOURCE_BARRIER preBarriers[kMaxTargetedSync + 3u]{};
    UINT preBarrierCount = 0u;
    bool emittedGlobalUav = false;
    if (forceGlobalUavSync || syncUavInputCount > kMaxTargetedSync) {
        preBarriers[preBarrierCount++] = translated_detail::MakeUavBarrier(nullptr);
        emittedGlobalUav = true;
    } else if (syncUavInputs && syncUavInputCount > 0u) {
        for (UINT i = 0u; i < syncUavInputCount; ++i) {
            if (syncUavInputs[i]) {
                preBarriers[preBarrierCount++] = translated_detail::MakeUavBarrier(syncUavInputs[i]);
            }
        }
    }
    if (scratch.argumentState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        preBarriers[preBarrierCount++] = translated_detail::MakeTransitionBarrier(
            scratch.arguments_.Get(), scratch.argumentState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    const bool diagBudget = diagnosticBudgetEnabled_ || MeshProbeEnabled();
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

    if (!diagBudget || !scratch.budgetNeedsReset_) {
        return false;
    }
    if (canInlineBudgetReset) {
        scratch.budgetNeedsReset_ = false;
        return true;
    }
    // Multi-group dispatches cannot rely on an intra-group barrier to share a
    // reset across threadgroups; run a 1-group reset pass before the main dispatch.
    IndirectJobGpuDesc reset{};
    reset.flags = kInternalFlagResetBudget;
    list->SetPipelineState(pipeline_.Get());
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRoot32BitConstants(0u, static_cast<UINT>(sizeof(reset) / sizeof(UINT)), &reset, 0u);
    list->SetComputeRootShaderResourceView(1u, dummyGpuVa_);
    list->SetComputeRootShaderResourceView(2u, dummyGpuVa_);
    list->SetComputeRootUnorderedAccessView(3u, scratch.argumentsGpuVa_);
    list->SetComputeRootUnorderedAccessView(4u, scratch.budget_->GetGPUVirtualAddress());
    list->Dispatch(1u, 1u, 1u);
    scratch.budgetNeedsReset_ = false;
    const auto barrier = translated_detail::MakeUavBarrier(scratch.budget_.Get());
    list->ResourceBarrier(1u, &barrier);
    return false;
}

void ScarlettIndirectClampPass::EndClampDispatch(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch) noexcept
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
    if (!list || !scratch.IsValid() || scratch.recordingGeneration_ == 0ull ||
        !pipeline_ || !root_ || !dummy_) {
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
    const bool canInlineReset = options.maxRecords <= kSingleGroupRecordLimit;
    ID3D12Resource* syncInputs[2]{};
    UINT syncCount = 0u;
    if (options.syncSourceUavBeforeRead) {
        if (!info.srcIsUploadHeap && info.srcAllowUav && source) {
            syncInputs[syncCount++] = source;
        }
        if (info.hasCount && !info.countIsUploadHeap && info.countAllowUav &&
            count && count != source) {
            syncInputs[syncCount++] = count;
        }
    }
    const bool inlineResetBudget = BeginClampDispatch(
        list, scratch, syncInputs, syncCount, /*forceGlobalUavSync=*/false, canInlineReset);
    const IndirectJobGpuDesc job = MakeGpuJob(
        options, info.srcRelOffset, info.dstRelOffset, info.countRelOffset, 0u, 1u, 0u,
        inlineResetBudget ? kInternalFlagResetBudget : 0u);

    const bool diagBudget = diagnosticBudgetEnabled_ || MeshProbeEnabled();
    list->SetPipelineState(pipeline_.Get());
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRoot32BitConstants(0u, static_cast<UINT>(sizeof(job) / sizeof(UINT)), &job, 0u);
    list->SetComputeRootShaderResourceView(1u, info.srcGpuVa + info.srcBaseShift);
    list->SetComputeRootShaderResourceView(2u, info.countGpuVa + info.countBaseShift);
    list->SetComputeRootUnorderedAccessView(3u, scratch.argumentsGpuVa_ + info.dstBaseShift);
    if (diagBudget) {
        list->SetComputeRootUnorderedAccessView(4u, scratch.budget_->GetGPUVirtualAddress());
    }
    list->Dispatch((options.maxRecords + (kSingleGroupRecordLimit - 1u)) / kSingleGroupRecordLimit, 1u, 1u);
    EndClampDispatch(list, scratch);
    scratch.hasMeshProbe_ |= (options.flags & kFlagMeshProbe) != 0u;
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
                inputSlots[s].allowUav = inputSlots[s].allowUav || allowUav;
                inputSlots[s].syncUav = inputSlots[s].syncUav || syncUav;
                return true;
            }
        }
        if (inputSlotCount >= kMaxBatchInputBuffers) {
            return false;
        }
        outSlot = inputSlotCount;
        inputSlots[inputSlotCount++] = InputSlot{res, baseShift, gpuVa + baseShift, isUploadHeap, allowUav, syncUav};
        return true;
    };
    UINT srcSlot = 0u;
    if (!findOrAddInput(firstJob.source, info.srcBaseShift, info.srcGpuVa, info.srcIsUploadHeap,
                        info.srcAllowUav, firstJob.options.syncSourceUavBeforeRead, srcSlot)) {
        return E_INVALIDARG;
    }
    UINT countSlot = 0u;
    if (info.hasCount) {
        if (!findOrAddInput(firstJob.count, info.countBaseShift, info.countGpuVa, info.countIsUploadHeap,
                            info.countAllowUav, firstJob.options.syncSourceUavBeforeRead, countSlot)) {
            return E_INVALIDARG;
        }
    }
    for (UINT i = 0u; i < extraInputCount && inputSlotCount < kMaxBatchInputBuffers; ++i) {
        const LiveBatchInputSpec& extra = extraInputs[i];
        if (!extra.resource || extra.resource == args ||
            (extra.baseShift & 3ull) != 0ull) {
            continue;
        }
        bool alreadyBound = false;
        for (UINT s = 0u; s < inputSlotCount; ++s) {
            if (inputSlots[s].resource == extra.resource && inputSlots[s].baseShift == extra.baseShift) {
                inputSlots[s].syncUav = inputSlots[s].syncUav || extra.syncUavBeforeRead;
                alreadyBound = true;
                break;
            }
        }
        if (alreadyBound) {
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
        static_cast<void>(findOrAddInput(
            extra.resource, extra.baseShift, extraGpuVa, extraIsUploadHeap,
            extraAllowUav, extra.syncUavBeforeRead, extraSlot));
    }
    bool allSlotsGpuImmutableUpload = (inputSlotCount > 0u);
    std::array<ID3D12Resource*, kMaxBatchInputBuffers> syncUavResources{};
    UINT syncUavCount = 0u;
    for (UINT s = 0u; s < inputSlotCount; ++s) {
        if (!inputSlots[s].isUploadHeap) {
            allSlotsGpuImmutableUpload = false;
            if (inputSlots[s].syncUav && inputSlots[s].allowUav && inputSlots[s].resource) {
                bool dup = false;
                for (UINT k = 0u; k < syncUavCount; ++k) {
                    if (syncUavResources[k] == inputSlots[s].resource) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    syncUavResources[syncUavCount++] = inputSlots[s].resource;
                }
            }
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

    // The first conversion is the ordering boundary for every job appended
    // later. The caller must close the batch across intervening producers.
    // OpenLiveBatch always runs as a single 256-lane threadgroup, so budget
    // reset is always handled inline via header.flags.
    const bool inlineResetBudget = BeginClampDispatch(
        list, scratch, syncUavResources.data(), syncUavCount, /*forceGlobalUavSync=*/false, true);
    const UINT headerFlags = inlineResetBudget ? kInternalFlagResetBudget : 0u;

    auto* const jobsCpu = static_cast<uint8_t*>(jobTableCpu) + kLiveBatchHeaderBytes;
    std::memcpy(jobsCpu, &desc, sizeof(desc));
    const LiveBatchTableHeader header{1u, firstJob.options.maxRecords, headerFlags, 0u};
    std::memcpy(jobTableCpu, &header, sizeof(header));

    const bool diagBudget = diagnosticBudgetEnabled_ || MeshProbeEnabled();
    list->SetPipelineState(batchPipeline_.Get());
    list->SetComputeRootSignature(batchRoot_.Get());
    list->SetComputeRootShaderResourceView(0u, scratch.batchJobTableGpuVa_ + jobTableOffset);

    for (UINT slot = 0u; slot < kMaxBatchInputBuffers; ++slot) {
        const UINT64 slotVa = (slot < inputSlotCount) ? inputSlots[slot].gpuVa : dummyGpuVa_;
        list->SetComputeRootShaderResourceView(1u + slot, slotVa);
    }
    list->SetComputeRootUnorderedAccessView(1u + kMaxBatchInputBuffers, scratch.argumentsGpuVa_);
    if (diagBudget) {
        list->SetComputeRootUnorderedAccessView(2u + kMaxBatchInputBuffers, scratch.budget_->GetGPUVirtualAddress());
    }

    list->Dispatch(1u, 1u, 1u);
    EndClampDispatch(list, scratch);
    scratch.hasMeshProbe_ |= (firstJob.options.flags & kFlagMeshProbe) != 0u;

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
    if (scratch.HasOverlappingLiveBatchDstRange(dstStart, dstEnd)) {
        return E_INVALIDARG;
    }

    const UINT srcSlot = scratch.FindLiveBatchInputSlot(job.source, info.srcBaseShift);
    if (srcSlot >= live.inputCount) {
        return E_INVALIDARG;
    }

    UINT countSlot = 0u;
    if (info.hasCount) {
        countSlot = scratch.FindLiveBatchInputSlot(job.count, info.countBaseShift);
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

    const LiveBatchTableHeader header{live.jobCount, live.totalRecords, live.headerFlags, 0u};
    std::memcpy(live.headerCpu, &header, sizeof(header));
    scratch.hasMeshProbe_ |= (job.options.flags & kFlagMeshProbe) != 0u;
    return S_OK;
}

ComPtr<ID3D12Resource> ScarlettIndirectClampPass::CreateBudgetProbe() const noexcept
{
    ComPtr<ID3D12Resource> probe;
    if (device_) {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = MeshProbeEnabled() ? kMeshProbeBytes : kBudgetBytes;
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

void ScarlettIndirectClampPass::FinalizeListToCommon(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    ID3D12Resource* budgetProbe) noexcept
{
    scratch.CloseLiveBatch();
    if (!list || !scratch.NeedsFinalizeToCommon()) {
        return;
    }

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
    if (barrierCount > 0u) {
        list->ResourceBarrier(barrierCount, barriers);
    }
    if (copyBudget) {
        scratch.budgetProbe_ = budgetProbe;
        list->CopyBufferRegion(budgetProbe, 0ull, scratch.budget_.Get(), 0ull,
                               scratch.hasMeshProbe_ ? kMeshProbeBytes : kBudgetBytes);
        const auto restore = translated_detail::MakeTransitionBarrier(
            scratch.budget_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1u, &restore);
    }
    scratch.ResetRecordingCursors(0ull);
}

} // namespace pc_compat
