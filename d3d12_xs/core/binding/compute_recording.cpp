#include "../../scarlett_compute_binding.h"
#include "binding_internal.h"
#include "../../translated/compute_resource_access.h"
#include "uav_shadow_copy.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../uma/uma_buffer_refresh.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../srv_backing/srv_backing_formats.h"
#include "../../../common/reserve_for_append.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace pc_compat {

ScarlettTranslatedPageDirectory::BvhBuildOutput FindSlotMemoryBvhBuildOutput(
    const scarlett_compute::ComputeCommandRecording& recording, UINT headerBytes) noexcept
{
    const auto& pso = recording.ActivePso();
    if (!pso || !pso->hasHash || !pso->translatedPlan) {
        return {};
    }
    if (!headerBytes) {
        return {};
    }
    const auto& plan = *pso->translatedPlan;
    const auto output = recording.GetStagedRootDescriptor(0u);
    if (!plan.memory.Required() || !output.bound || output.titleVa == 0ull ||
        output.type != D3D12_ROOT_PARAMETER_TYPE_UAV) {
        return {};
    }
    bool hasAddressLo = false;
    bool hasAddressHi = false;
    for (const auto& ud : plan.cs.userData) {
        if (ud.slot == 0u && ud.rootKind == translated_shader_cache::kRootKindOther) {
            hasAddressLo |= ud.otherCode == translated_shader_cache::kUserRootAddressLo;
            hasAddressHi |= ud.otherCode == translated_shader_cache::kUserRootAddressHi;
        }
    }
    if (!hasAddressLo || !hasAddressHi) {
        return {};
    }
    return {output.titleVa, headerBytes};
}

} // namespace pc_compat

namespace pc_compat::scarlett_compute {

bool ResolveComputeUavTokenResource(
    const ScarlettDescriptorBridge* descriptors,
    const ScarlettDescriptorBridge::CpuMirrorToken& token,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource,
    bool& outIsNull,
    D3D12_UNORDERED_ACCESS_VIEW_DESC* outView,
    bool* mayHaveCounter) noexcept
{
    using Bridge = ScarlettDescriptorBridge;
    outResource.Reset();
    uint64_t words[4]{};
    std::memcpy(words, &token, sizeof(words));
    outIsNull = (words[0] | words[1] | words[2] | words[3]) == 0ull;
    if (mayHaveCounter) *mayHaveCounter = !outIsNull;
    if (outIsNull || !descriptors || token.magic != Bridge::kCpuMirrorTokenMagic) {
        return outIsNull;
    }
    const auto kind = token.kindAndGen & 0xFu;
    if (kind != Bridge::kCpuMirrorKindUav && kind != Bridge::kCpuMirrorKindLazyUav) {
        return false;
    }
    Bridge::CpuMirrorToken effective = token;
    if (Bridge::IsPendingRawToken(token)) {
        Bridge::PendingRawMaterializeResult result{};
        if (!descriptors->ResolvePendingRawTokenForExternal(token, effective, &result) || !result.ok) {
            return false;
        }
        if (result.isNull && (result.resource || result.counter)) return false;
        outIsNull = result.isNull;
        if (outIsNull || result.resource) {
            if (outView) *outView = result.uavDesc;
            if (mayHaveCounter) {
                *mayHaveCounter = !outIsNull && result.counter != nullptr;
                if (!outIsNull && !*mayHaveCounter && result.resolvedMirrorToken.magic == Bridge::kCpuMirrorTokenMagic) {
                    // The materializer can return an existing mirror record.
                    // Use that record to account for a lazy counter as well.
                    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                    Microsoft::WRL::ComPtr<ID3D12Resource> mirrored;
                    descriptors->InspectCpuMirrorUav(result.resolvedMirrorToken, desc, mirrored, mayHaveCounter);
                }
            }
            outResource = std::move(result.resource);
            return true;
        }
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    const auto inspection = descriptors->InspectCpuMirrorUav(effective, view, outResource, mayHaveCounter);
    if (outView) *outView = view;
    outIsNull = inspection == Bridge::UavMirrorInspection::TypedNull;
    if (outResource && kind == Bridge::kCpuMirrorKindLazyUav &&
        (outResource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u) {
        // The lazy record can still name the source of a writable shadow.
        outResource.Reset();
    }
    return outIsNull || outResource.Get() != nullptr;
}

bool RecordComputeShadowCopy(
    const ScarlettDescriptorBridge& descriptors,
    ID3D12GraphicsCommandList* desktop,
    const ScarlettDescriptorBridge::UavShadowEntry& entry,
    D3D12_RESOURCE_STATES sourceState,
    bool preDispatch,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& keepAlive,
    bool* clobberedGraphics,
    std::span<const D3D12_RESOURCE_STATES> sourceSubresourceStates,
    bool avoidDepthDraw, bool* pipelineStatisticsConflict) noexcept
{
    auto* const source = entry.sourceNativeResource.Get();
    auto* const shadow = entry.shadowResource.Get();
    if (!desktop || !source || !shadow || source == shadow || (!preDispatch && entry.readOnly)) {
        return false;
    }
    const auto shadowDesc = shadow->GetDesc();
    if (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (preDispatch) {
            return descriptors.RecordUavShadowPreSync(
                desktop, entry, sourceState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                &keepAlive, clobberedGraphics, sourceSubresourceStates, pipelineStatisticsConflict);
        }
        const bool copied = descriptors.RecordUavShadowPostSync(
            desktop, entry, sourceState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            &keepAlive, clobberedGraphics, sourceSubresourceStates, avoidDepthDraw, pipelineStatisticsConflict);
        if (copied) {
            GpuWrittenResourceTracker::Instance().MarkWritten(source);
        }
        return copied;
    }

    const auto plan = binding_common::PlanBufferShadowCopy(entry, shadowDesc);
    const UINT64 bytes = plan.bytes;
    if (bytes == 0ull) {
        return false;
    }
    if (preDispatch) {
        try {
            keepAlive.push_back(entry.sourceNativeResource);
            keepAlive.push_back(entry.shadowResource);
        } catch (const std::bad_alloc&) {
            return false;
        }
    }

    const auto shadowUseState = entry.readOnly ? D3D12_RESOURCE_STATE_COMMON
                                               : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    binding_common::RecordBufferShadowCopy(desktop, entry,
        plan.uploadSource ? D3D12_RESOURCE_STATE_GENERIC_READ : sourceState,
        shadowUseState, bytes, !preDispatch);
    if (!preDispatch) {
        d3d12_internal::RecordDeferredOrImmediateBufferGpuWrite(
            source, entry.srcByteOffset, entry.srcByteOffset + bytes);
    }
    return true;
}

void ComputeCommandRecording::BindComputePipeline(
    std::shared_ptr<const ComputePipelineRegistry::Entry> entry,
    const void* titlePso) noexcept
{
    activePso_ = std::move(entry);
    activeTitlePso_ = titlePso;
}

void ComputeCommandRecording::ClearActivePipeline() noexcept
{
    activePso_.reset();
    activeTitlePso_ = nullptr;
}

void ComputeCommandRecording::OnGraphicsPipelineBound() noexcept
{
    ClearActivePipeline();
    lastDesktopPso_ = nullptr;
    ++desktopStateEpoch_;
}

void ComputeCommandRecording::InvalidateDesktopPipeline() noexcept
{
    lastDesktopPso_ = nullptr;
    lastDesktopRoot_ = nullptr;
    lastDesktopRootGpuVas_ = {};
    ++desktopStateEpoch_;
}

void ComputeCommandRecording::BeginNativeSegment() noexcept
{
    InvalidateDesktopPipeline();
    rootNeedsRebind_ = true;
    graphicsReads_.clear();
    trackedUmaPoolStates_.clear();
}

void ComputeCommandRecording::NotifyFastTranslatedDesktopBind() noexcept
{
    lastDesktopPso_ = nullptr;
    lastDesktopRoot_ = nullptr;
    lastDesktopRootGpuVas_ = {};
}

ComputeCommandRecording::StagedTableView ComputeCommandRecording::GetStagedTable(UINT rootParamIndex) const noexcept
{
    if (rootParamIndex >= stagedTables_.size()) {
        return {};
    }
    return StagedTableView{stagedTables_[rootParamIndex].bound, stagedTables_[rootParamIndex].titleHandle};
}

ComputeCommandRecording::StagedRootDescView ComputeCommandRecording::GetStagedRootDescriptor(UINT rootParamIndex) const noexcept
{
    if (rootParamIndex >= stagedRootDescriptors_.size()) {
        return {};
    }
    const auto& s = stagedRootDescriptors_[rootParamIndex];
    return StagedRootDescView{s.bound, s.type, s.titleVa};
}

bool ComputeCommandRecording::TryGetStagedConstantsPadded(UINT rootParamIndex, const UINT32*& outPtr, UINT& outCount) const noexcept
{
    return stagedConstants_.TryGetPadded(rootParamIndex, outPtr, outCount);
}

bool ComputeCommandRecording::HasAnyStagedRootBinding() const noexcept
{
    for (const auto& t : stagedTables_) {
        if (t.bound) {
            return true;
        }
    }
    for (const auto& rd : stagedRootDescriptors_) {
        if (rd.bound) {
            return true;
        }
    }
    for (UINT p = 0u; p < StagedRootConstants::kMaxParams; ++p) {
        const UINT32* ptr = nullptr;
        UINT count = 0u;
        if (stagedConstants_.TryGetPadded(p, ptr, count)) {
            return true;
        }
    }
    return false;
}

bool ComputeCommandRecording::PrepareTranslatedUmaPoolBarriers(
    ID3D12GraphicsCommandList* desktop,
    std::span<const translated_shader_cache::DesktopRootDescriptorBind> rootDescriptors,
    std::span<const ResolvedRootGpuVa> resolvedVas,
    std::array<ID3D12Resource*, kMaxRootTables>& outRestoreResources,
    UINT& outRestoreCount,
    bool& outAliasConflict) noexcept
{
    outRestoreCount = 0u;
    outAliasConflict = false;
    if (!desktop || rootDescriptors.empty()) {
        return true;
    }
    struct UmaUse {
        ID3D12Resource* resource = nullptr;
        bool wantsUav = false;
        bool wantsSrv = false;
        bool wantsCbv = false;
    };
    std::array<UmaUse, kMaxRootTables> umaUses{};
    UINT umaUseCount = 0u;
    const size_t count = (std::min)(rootDescriptors.size(), resolvedVas.size());
    for (size_t i = 0u; i < count; ++i) {
        const auto ptype = rootDescriptors[i].paramType;
        if (!resolvedVas[i].isUmaPoolBacked || !resolvedVas[i].resource ||
            (ptype != D3D12_ROOT_PARAMETER_TYPE_UAV &&
             ptype != D3D12_ROOT_PARAMETER_TYPE_SRV &&
             ptype != D3D12_ROOT_PARAMETER_TYPE_CBV)) {
            continue;
        }
        ID3D12Resource* const res = resolvedVas[i].resource.Get();
        UINT uIdx = umaUseCount;
        for (UINT u = 0u; u < umaUseCount; ++u) {
            if (umaUses[u].resource == res) {
                uIdx = u;
                break;
            }
        }
        if (uIdx == umaUseCount) {
            if (umaUseCount >= umaUses.size()) {
                return false;
            }
            umaUses[umaUseCount++] = UmaUse{res, false, false, false};
        }
        if (ptype == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            umaUses[uIdx].wantsUav = true;
        } else if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            umaUses[uIdx].wantsSrv = true;
        } else {
            umaUses[uIdx].wantsCbv = true;
        }
    }
    if (umaUseCount == 0u) {
        return true;
    }
    for (UINT u = 0u; u < umaUseCount; ++u) {
        if (umaUses[u].wantsUav && (umaUses[u].wantsSrv || umaUses[u].wantsCbv)) {
            outAliasConflict = true;
            return false;
        }
    }
    try {
        ReserveForAppend(trackedUmaPoolStates_, umaUseCount);
    } catch (const std::bad_alloc&) {
        return false;
    }
    std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables> preBarriers{};
    UINT preBarrierCount = 0u;
    for (UINT u = 0u; u < umaUseCount; ++u) {
        ID3D12Resource* const res = umaUses[u].resource;
        const D3D12_RESOURCE_STATES needed = umaUses[u].wantsUav
            ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
            : ((umaUses[u].wantsSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON) |
               (umaUses[u].wantsCbv ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_COMMON));
        size_t tIdx = SIZE_MAX;
        for (size_t k = 0u; k < trackedUmaPoolStates_.size(); ++k) {
            if (trackedUmaPoolStates_[k].resource == res) {
                tIdx = k;
                break;
            }
        }
        if (tIdx == SIZE_MAX) {
            tIdx = trackedUmaPoolStates_.size();
            trackedUmaPoolStates_.push_back({res, D3D12_RESOURCE_STATE_COMMON});
        }
        // Shadow copies can run before the dispatch, so implicit promotion by
        // a shader access cannot establish the tracked root state here.
        if (trackedUmaPoolStates_[tIdx].state == needed) {
            if (needed == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && preBarrierCount < preBarriers.size()) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                b.UAV.pResource = res;
                preBarriers[preBarrierCount++] = b;
            }
        } else if (preBarrierCount < preBarriers.size()) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            trackedUmaPoolStates_[tIdx].state, needed};
            preBarriers[preBarrierCount++] = b;
            trackedUmaPoolStates_[tIdx].state = needed;
            if (outRestoreCount < outRestoreResources.size()) {
                outRestoreResources[outRestoreCount++] = res;
            }
        }
    }
    if (preBarrierCount > 0u) {
        desktop->ResourceBarrier(preBarrierCount, preBarriers.data());
    }
    return true;
}

D3D12_RESOURCE_STATES ComputeCommandRecording::UmaPoolStateBeforeCopy(ID3D12Resource* resource) const noexcept
{
    for (const auto& read : graphicsReads_) {
        if (read.resource == resource) return read.state;
    }
    for (const auto& tracked : trackedUmaPoolStates_) {
        if (tracked.resource == resource) {
            return tracked.state;
        }
    }
    return D3D12_RESOURCE_STATE_COMMON;
}

bool ComputeCommandRecording::PrepareNativeGraphicsRead(
    ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES readState) noexcept
{
    constexpr auto allowed = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
        D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    if (!list || !resource || !readState || (readState & allowed) != readState) return false;
    auto tracked = std::find_if(graphicsReads_.begin(), graphicsReads_.end(),
        [resource](const auto& read) { return read.resource == resource; });
    if (tracked == graphicsReads_.end()) {
        D3D12_HEAP_PROPERTIES heap{};
        if (FAILED(GetBufferBackingHeapProperties(*resource, &heap, nullptr))) return false;
        // UPLOAD and GPU_UPLOAD are permanently in GENERIC_READ.
        if (heap.Type == D3D12_HEAP_TYPE_UPLOAD || heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) return true;
        if (heap.Type == D3D12_HEAP_TYPE_READBACK) return false;
        const auto before = UmaPoolStateBeforeCopy(resource);
        try {
            graphicsReads_.push_back({resource, before});
            tracked = std::prev(graphicsReads_.end());
        } catch (...) {
            return false;
        }
    }
    if ((tracked->state & readState) != readState) {
        // IA and shader inputs can occupy different ranges in one buffer.
        // Combine read bits but never carry a write bit into the read state.
        const auto after = (tracked->state & D3D12_RESOURCE_STATE_GENERIC_READ) == tracked->state
            ? tracked->state | readState : readState;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, tracked->state, after};
        list->ResourceBarrier(1u, &barrier);
        tracked->state = after;
    }
    return true;
}

void ComputeCommandRecording::RestoreNativeGraphicsReads(ID3D12GraphicsCommandList* list) noexcept
{
    if (!list || graphicsReads_.empty()) return;
    std::array<D3D12_RESOURCE_BARRIER, 16> barriers{};
    UINT count = 0;
    for (const auto& read : graphicsReads_) {
        const auto underlying = std::find_if(trackedUmaPoolStates_.begin(), trackedUmaPoolStates_.end(),
            [&](const auto& entry) { return entry.resource == read.resource; });
        const auto before = underlying == trackedUmaPoolStates_.end()
            ? D3D12_RESOURCE_STATE_COMMON : underlying->state;
        if (read.state == before) continue;
        auto& barrier = barriers[count++];
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {read.resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, read.state, before};
        if (count == barriers.size()) {
            list->ResourceBarrier(count, barriers.data());
            count = 0;
        }
    }
    if (count) list->ResourceBarrier(count, barriers.data());
    graphicsReads_.clear();
}

void ComputeCommandRecording::RestoreTranslatedUmaPoolBarriers(
    ID3D12GraphicsCommandList* desktop,
    const std::array<ID3D12Resource*, kMaxRootTables>& restoreResources,
    UINT restoreCount) noexcept
{
    if (!desktop || restoreCount == 0u) {
        return;
    }
    std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables> restoreBarriers{};
    UINT rbCount = 0u;
    for (UINT r = 0u; r < restoreCount; ++r) {
        ID3D12Resource* const res = restoreResources[r];
        for (auto& t : trackedUmaPoolStates_) {
            if (t.resource == res && t.state != D3D12_RESOURCE_STATE_COMMON) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                t.state, D3D12_RESOURCE_STATE_COMMON};
                restoreBarriers[rbCount++] = b;
                t.state = D3D12_RESOURCE_STATE_COMMON;
                break;
            }
        }
    }
    if (rbCount > 0u) {
        desktop->ResourceBarrier(rbCount, restoreBarriers.data());
    }
}

bool ComputeCommandRecording::RetainExternalObject(IUnknown* obj) noexcept
{
    return RetainObject(obj);
}

void ComputeCommandRecording::BindComputeRootSignature(
    const void* titleRoot,
    std::shared_ptr<const RootSignatureCatalog::Entry> entry) noexcept
{
    if (titleRoot != nullptr &&
        titleRoot == activeTitleRoot_ &&
        activeRootEntry_ && entry &&
        activeRootEntry_.get() == entry.get()) {
        // Per D3D12 spec, re-setting the identical compute root signature is a no-op
        // that preserves all previously staged root arguments.
        return;
    }
    activeTitleRoot_ = titleRoot;
    activeRootEntry_ = std::move(entry);
    stagedTables_ = {};
    stagedConstants_.Reset();
    stagedConstantsDirty_ = {};
    stagedRootDescriptors_ = {};
    lastDesktopRootGpuVas_ = {};
    rootNeedsRebind_ = true;
}

void ComputeCommandRecording::StageDescriptorTable(UINT rootParamIndex, UINT64 baseDescriptor) noexcept
{
    if (rootParamIndex < stagedTables_.size()) {
        stagedTables_[rootParamIndex] = {true, true, baseDescriptor};
    }
}

HRESULT ComputeCommandRecording::StageRoot32BitConstant(UINT rootParamIndex, UINT srcData, UINT destOffset) noexcept
{
    const UINT32 value = srcData;
    return StageRoot32BitConstants(rootParamIndex, std::span<const UINT32>(&value, 1u), destOffset);
}

HRESULT ComputeCommandRecording::StageRoot32BitConstants(UINT rootParamIndex, std::span<const UINT32> src, UINT destOffset) noexcept
{
    const HRESULT hr = stagedConstants_.Stage(rootParamIndex, src, destOffset);
    if (SUCCEEDED(hr) && !src.empty()) {
        if (rootParamIndex < stagedConstantsDirty_.size()) {
            stagedConstantsDirty_[rootParamIndex] = true;
        }
    }
    return hr;
}

void ComputeCommandRecording::StageRootCbv(UINT rootParamIndex, UINT64 titleVa) noexcept
{
    if (rootParamIndex < stagedRootDescriptors_.size()) {
        stagedRootDescriptors_[rootParamIndex] = {true, true, D3D12_ROOT_PARAMETER_TYPE_CBV, titleVa};
    }
}

void ComputeCommandRecording::StageRootSrv(UINT rootParamIndex, UINT64 titleVa) noexcept
{
    if (rootParamIndex < stagedRootDescriptors_.size()) {
        stagedRootDescriptors_[rootParamIndex] = {true, true, D3D12_ROOT_PARAMETER_TYPE_SRV, titleVa};
    }
}

void ComputeCommandRecording::StageRootUav(UINT rootParamIndex, UINT64 titleVa) noexcept
{
    if (rootParamIndex < stagedRootDescriptors_.size()) {
        stagedRootDescriptors_[rootParamIndex] = {true, true, D3D12_ROOT_PARAMETER_TYPE_UAV, titleVa};
    }
}


// outBoundLeases is a caller-owned temporary for this dispatch only: leases
// actually bound by the recorded dispatch are appended there, and the caller
// registers them into its holding vector. This function never mutates the
// holding vector directly.
ComputeCommandRecording::DispatchReport ComputeCommandRecording::TryRecordNativeDispatch(
    std::vector<Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>>& outBoundLeases,
    ID3D12GraphicsCommandList* desktop,
    const ScarlettDescriptorBridge* descriptors,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
    UINT threadGroupCountX,
    UINT threadGroupCountY,
    UINT threadGroupCountZ,
    ResolveRootGpuVaFn resolveRootVa,
    void* resolveRootVaContext,
    UmaRootBufferPool* umaFallbackPool,
    RefreshTableUmaBuffersFn refreshTableUmaBuffers,
    void* refreshTableUmaBuffersContext,
    UINT dispatchFlags) noexcept
{
    if (!desktop ||
        (desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT &&
         desktop->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
        return {DispatchOutcome::StrictRejected, DXGI_ERROR_INVALID_CALL, "invalid-list"};
    }
    auto& counters = GetComputeDispatchCounters();
    auto rejectOrMock = [&counters](
        const char* reason,
        std::atomic<UINT64>* skipCounter = nullptr,
        UINT failedParamIndex = UINT_MAX,
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
        UINT64 failedTitleVa = 0ull) noexcept -> DispatchReport {
        const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
        const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
        if (skipCounter) {
            skipCounter->fetch_add(1ull, std::memory_order_relaxed);
        }
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        return DispatchReport{
            DispatchOutcome::StrictRejected, E_NOTIMPL, reason,
            failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
    };

    if (!activePso_) {
        return rejectOrMock("missing-compute-pso", &counters.skippedMockPso);
    }
    if (activePso_->pendingTranslation || !activePso_->pipeline) {
        return rejectOrMock("mock-compute-pso", &counters.skippedMockPso);
    }
    if (!activeRootEntry_ || !activeRootEntry_->root) {
        return rejectOrMock("missing-or-unregistered-compute-root", &counters.skippedMissingRootOrMismatch);
    }
    if (!activePso_->root || activePso_->root.Get() != activeRootEntry_->root.Get()) {
        return rejectOrMock("compute-root-mismatch", &counters.skippedMissingRootOrMismatch);
    }
    // Translated programs are recorded exclusively by the shared translated recorder.
    if (activePso_->translatedPlan || activePso_->translatedRoot) {
        return rejectOrMock("translated-pso-requires-shared-recorder", &counters.skippedMockPso);
    }
    if (activeRootEntry_->params.size() > kMaxRootTables) {
        return rejectOrMock("too-many-root-params", &counters.skippedMissingRootOrMismatch);
    }
    if (!activeRootEntry_->AllParamsSupportedForCompute()) {
        return rejectOrMock("unsupported-root-param-type", &counters.skippedExtendedDisabled);
    }

    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, kMaxRootTables> resolvedHandles{};
    std::array<Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>, kMaxRootTables>
        pendingTableLeases{};
    std::array<bool, kMaxRootTables> tableUsedDynamicLease{};
    bool anyUnleasedDirectViewTable = false;
    std::array<const UINT32*, kMaxRootTables> resolvedConstantPtrs{};
    std::array<ResolvedRootGpuVa, kMaxRootTables> resolvedRootVas{};
    const UINT paramCount = static_cast<UINT>(activeRootEntry_->params.size());
    for (UINT i = 0u; i < paramCount; ++i) {
        const auto& param = activeRootEntry_->params[i];
        switch (param.type) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
            if (!stagedTables_[i].bound) {
                return rejectOrMock("unbound-descriptor-table", &counters.skippedUnboundParam, i, param.type, 0ull);
            }
            if (!descriptors) {
                return rejectOrMock("missing-descriptor-bridge", &counters.skippedUnresolvedTable);
            }
            const bool boundedTable =
                !param.tableHasUnboundedRange && param.tableDescriptorCount != 0u;
            const bool rootHasCbv = activeRootEntry_->TableHasCbvRange(i);
            const UINT tableCount = boundedTable ? param.tableDescriptorCount :
                activeRootEntry_->EstimateTableDescriptorCount(i, 512u, 8192u);
            ID3D12DescriptorHeap* visibleHeap = nullptr;
            UINT heapIdx = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            UINT resolvedCount = 0u;
            const HRESULT resolveHr = d3d12_internal::binding_detail::ResolveTranslatedTable(
                *descriptors, stagedTables_[i].titleHandle, tableCount, boundedTable ? tableCount : 1u,
                boundedTable, boundedTable && rootHasCbv, {}, {}, resolvedHandles[i],
                visibleHeap, heapIdx, heapType, pendingTableLeases[i], resolvedCount);
            if (FAILED(resolveHr) || !visibleHeap) {
                return rejectOrMock("unresolved-descriptor-table", &counters.skippedUnresolvedTable);
            }
            const bool heapBound = std::find(
                activeDesktopHeaps.begin(), activeDesktopHeaps.end(), visibleHeap) != activeDesktopHeaps.end();
            if (!heapBound) {
                return rejectOrMock("descriptor-heap-not-bound", &counters.skippedUnresolvedTable);
            }
            if (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && refreshTableUmaBuffers) {
                const HRESULT refreshHr = refreshTableUmaBuffers(
                    refreshTableUmaBuffersContext, descriptors, stagedTables_[i].titleHandle, resolvedCount,
                    pendingTableLeases[i] ? pendingTableLeases[i]->ResourceAccessSummary().get() : nullptr,
                    pendingTableLeases[i].Get());
                if (FAILED(refreshHr)) {
                    return {DispatchOutcome::StrictRejected, refreshHr, "table-uma-refresh-failed"};
                }
            }
            tableUsedDynamicLease[i] = (pendingTableLeases[i] != nullptr);
            if (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !tableUsedDynamicLease[i]) {
                anyUnleasedDirectViewTable = true;
            }
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
            if (param.num32BitValues == 0u || param.num32BitValues > StagedRootConstants::kMaxDwordsPerParam) {
                return rejectOrMock("root-constants-size-unsupported", &counters.skippedUnboundParam, i, param.type, 0ull);
            }
            UINT stagedCount = 0u;
            if (!stagedConstants_.TryGetPadded(i, resolvedConstantPtrs[i], stagedCount) || !resolvedConstantPtrs[i]) {
                return rejectOrMock("unbound-root-constants", &counters.skippedUnboundParam, i, param.type, 0ull);
            }
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
        case D3D12_ROOT_PARAMETER_TYPE_UAV: {
            const auto& staged = stagedRootDescriptors_[i];
            const bool hasExplicitBinding = staged.bound && staged.type == param.type;
            if (!hasExplicitBinding) {
                const char* reason = (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
                    ? "unbound-root-cbv"
                    : (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "unbound-root-srv" : "unbound-root-uav");
                return rejectOrMock(reason, &counters.skippedUnboundParam, i, param.type, 0ull);
            }
            const UINT64 effectiveTitleVa = staged.titleVa;
            if (effectiveTitleVa == 0ull) {
                const char* reason = (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
                    ? "null-root-cbv-va"
                    : (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "null-root-srv-va" : "null-root-uav-va");
                return rejectOrMock(reason, &counters.skippedUnbackedRootVa, i, param.type, 0ull);
            }
            if (!resolveRootVa && !umaFallbackPool) {
                return rejectOrMock("missing-root-va-resolver", &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
            }
            ResolvedRootGpuVa resolved{};
            bool resolvedOk = false;
            if (resolveRootVa) {
                resolvedOk = resolveRootVa(resolveRootVaContext, effectiveTitleVa, param.type, resolved);
            }
            const auto isCompatibleForParam = [](const ResolvedRootGpuVa& r,
                                                 D3D12_ROOT_PARAMETER_TYPE ptype) noexcept -> bool {
                if (!r.resource ||
                    r.gpuVirtualAddress == 0ull ||
                    r.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                    r.remainingBytes == 0ull) {
                    return false;
                }
                if (ptype == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                    return (r.gpuVirtualAddress & 255ull) == 0ull;
                }
                if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                    return (r.gpuVirtualAddress & 3ull) == 0ull &&
                           (r.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
                           r.remainingBytes >= 4ull;
                }
                return (r.gpuVirtualAddress & 3ull) == 0ull &&
                       (r.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                       r.remainingBytes >= 4ull;
            };
            if ((!resolvedOk || !isCompatibleForParam(resolved, param.type)) &&
                !resolved.hasProjectedBinding &&
                umaFallbackPool &&
                (param.type == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                 param.type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                 param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
                Microsoft::WRL::ComPtr<ID3D12Device> device;
                ResolvedRootGpuVa umaResolved{};
                if (SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) && device &&
                    umaFallbackPool->Resolve(device.Get(), effectiveTitleVa, param.type, umaResolved)) {
                    resolved = std::move(umaResolved);
                    resolvedOk = true;
                }
            }
            if (!resolvedOk ||
                !resolved.resource ||
                resolved.gpuVirtualAddress == 0ull ||
                resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                resolved.remainingBytes == 0ull) {
                const char* reason = (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
                    ? "unbacked-root-cbv-va"
                    : (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "unbacked-root-srv-va" : "unbacked-root-uav-va");
                return rejectOrMock(reason, &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
            }
            if (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                if ((resolved.gpuVirtualAddress & 255ull) != 0ull) {
                    return rejectOrMock("unaligned-root-cbv-va", &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
                }
            } else if (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                if ((resolved.gpuVirtualAddress & 3ull) != 0ull ||
                    (resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
                    resolved.remainingBytes < 4ull) {
                    return rejectOrMock("incompatible-root-srv-va", &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
                }
            } else {
                if ((resolved.gpuVirtualAddress & 3ull) != 0ull ||
                    (resolved.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 ||
                    resolved.remainingBytes < 4ull) {
                    return rejectOrMock("incompatible-root-uav-va", &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
                }
            }
            resolvedRootVas[i] = std::move(resolved);
            break;
        }
        default:
            return rejectOrMock("unsupported-root-param-type", &counters.skippedExtendedDisabled);
        }
    }

    // Convert DispatchX thread dimensions to thread-group counts when the shader's
    // PSV0 thread-group dimensions are known.
    UINT groupsX = threadGroupCountX;
    UINT groupsY = threadGroupCountY;
    UINT groupsZ = threadGroupCountZ;
    bool convertedThreadDims = false;
    if ((dispatchFlags & kScarlettDispatchFlagThreadDimensions) != 0u &&
        DispatchThreadDimensionsEnabled()) {
        const auto& dims = activePso_->psv0.threadGroupDimensions;
        if (dims[0] > 0u && dims[1] > 0u && dims[2] > 0u) {
            groupsX = DivideRoundUpU32(threadGroupCountX, dims[0]);
            groupsY = DivideRoundUpU32(threadGroupCountY, dims[1]);
            groupsZ = DivideRoundUpU32(threadGroupCountZ, dims[2]);
            convertedThreadDims = true;
        }
    }

    // Validate thread-group counts before recording any GPU commands.
    if (groupsX == 0u || groupsY == 0u || groupsZ == 0u) {
        return rejectOrMock("zero-thread-groups", &counters.skippedUnbackedRootVa);
    }
    const UINT64 totalGroups =
        static_cast<UINT64>(groupsX) *
        static_cast<UINT64>(groupsY) *
        static_cast<UINT64>(groupsZ);
    if (totalGroups > 0x01000000ull) {
        return rejectOrMock("excessive-thread-groups", &counters.skippedUnbackedRootVa);
    }
    // The native recorder cannot segment wide axes (that is the translated
    // path's contract); a single axis above the desktop limit must reject
    // the whole dispatch instead of truncating into an illegal native call.
    if (groupsX > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
        groupsY > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
        groupsZ > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION) {
        return rejectOrMock("axis-thread-groups-exceeded", &counters.skippedUnbackedRootVa);
    }
    if (!RetainObject(activePso_->pipeline.Get()) || !RetainObject(activeRootEntry_->root.Get())) {
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
    }
    // Retain EVERY resolved resource BEFORE recording any barriers/copies/dispatch
    // so a mid-path allocation failure or pool eviction can never destroy an in-flight buffer.
    for (UINT i = 0u; i < paramCount; ++i) {
        if (resolvedRootVas[i].resource && !RetainObject(resolvedRootVas[i].resource.Get())) {
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        }
    }

    // Reconcile D3D12 resource states for UMA-pool-backed buffers (each starts and
    // ends every command list in D3D12_RESOURCE_STATE_COMMON, via implicit promotion
    // decay on single-state lists or explicit restore-to-COMMON on mixed-state lists).
    struct UmaResourceUse {
        ID3D12Resource* resource = nullptr;
        bool wantsUav = false;
        bool wantsSrv = false;
        bool wantsCbv = false;
        UINT64 minSrvOffset = UINT64_MAX;
        UINT64 copyBytes = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> shadow;
        D3D12_GPU_VIRTUAL_ADDRESS origBaseGpuVa = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS shadowBaseGpuVa = 0ull;
    };
    std::array<UmaResourceUse, kMaxRootTables> umaUses{};
    UINT umaUseCount = 0u;
    for (UINT i = 0u; i < paramCount; ++i) {
        if (!resolvedRootVas[i].isUmaPoolBacked || !resolvedRootVas[i].resource) {
            continue;
        }
        const auto ptype = activeRootEntry_->params[i].type;
        if (ptype != D3D12_ROOT_PARAMETER_TYPE_UAV &&
            ptype != D3D12_ROOT_PARAMETER_TYPE_SRV &&
            ptype != D3D12_ROOT_PARAMETER_TYPE_CBV) {
            continue;
        }
        ID3D12Resource* res = resolvedRootVas[i].resource.Get();
        UINT idx = umaUseCount;
        for (UINT u = 0u; u < umaUseCount; ++u) {
            if (umaUses[u].resource == res) {
                idx = u;
                break;
            }
        }
        if (idx == umaUseCount) {
            umaUses[umaUseCount++] = UmaResourceUse{res, false, false, false, UINT64_MAX, 0ull, nullptr, 0ull, 0ull};
        }
        if (ptype == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            umaUses[idx].wantsUav = true;
        } else {
            if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                umaUses[idx].wantsSrv = true;
            } else {
                umaUses[idx].wantsCbv = true;
            }
            const D3D12_GPU_VIRTUAL_ADDRESS baseVa = res->GetGPUVirtualAddress();
            if (baseVa != 0ull && resolvedRootVas[i].gpuVirtualAddress >= baseVa) {
                const UINT64 off = resolvedRootVas[i].gpuVirtualAddress - baseVa;
                if (off < umaUses[idx].minSrvOffset) {
                    umaUses[idx].minSrvOffset = off;
                }
            }
        }
    }

    // Pre-allocate and retain all shadow buffers needed for simultaneous SRV+UAV aliasing
    // BEFORE recording any commands onto desktop. Reuse the per-recording shadow buffer for
    // the common single-aliased-resource case to avoid per-dispatch 4 MiB VRAM churn.
    bool usedReusableShadow = false;
    for (UINT u = 0u; u < umaUseCount; ++u) {
        auto& use = umaUses[u];
        if (!(use.wantsUav && (use.wantsSrv || use.wantsCbv))) {
            continue;
        }
        const D3D12_RESOURCE_DESC resDesc = use.resource->GetDesc();
        const D3D12_GPU_VIRTUAL_ADDRESS origBaseGpuVa = use.resource->GetGPUVirtualAddress();
        if (origBaseGpuVa == 0ull || resDesc.Width == 0ull) {
            return rejectOrMock("uma-shadow-alloc-failed", &counters.skippedUnbackedRootVa);
        }
        const UINT64 copyStart = (use.minSrvOffset < resDesc.Width) ? (use.minSrvOffset & ~255ull) : 0ull;
        const UINT64 copyBytes = resDesc.Width - copyStart;
        if (copyBytes == 0ull) {
            return rejectOrMock("uma-shadow-alloc-failed", &counters.skippedUnbackedRootVa);
        }
        Microsoft::WRL::ComPtr<ID3D12Resource> shadow;
        if (!usedReusableShadow) {
            shadow = EnsureReusableReadShadowBuffer(desktop, copyBytes);
            usedReusableShadow = true;
        } else {
            shadow = CreateTransientReadShadowBuffer(desktop, copyBytes);
        }
        if (!shadow || !RetainObject(shadow.Get())) {
            return rejectOrMock("uma-shadow-alloc-failed", &counters.skippedUnbackedRootVa);
        }
        const D3D12_GPU_VIRTUAL_ADDRESS shadowBaseGpuVa = shadow->GetGPUVirtualAddress();
        if (shadowBaseGpuVa == 0ull) {
            return rejectOrMock("uma-shadow-alloc-failed", &counters.skippedUnbackedRootVa);
        }
        use.minSrvOffset = copyStart;
        use.copyBytes = copyBytes;
        use.shadow = std::move(shadow);
        use.origBaseGpuVa = origBaseGpuVa;
        use.shadowBaseGpuVa = shadowBaseGpuVa;
    }

    size_t pendingTableLeaseCount = 0u;
    for (UINT i = 0u; i < paramCount; ++i) {
        if (pendingTableLeases[i]) {
            ++pendingTableLeaseCount;
        }
    }
    if (pendingTableLeaseCount > 0u) {
        try {
            ReserveForAppend(outBoundLeases, pendingTableLeaseCount);
        } catch (const std::bad_alloc&) {
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        }
    }

    std::array<ID3D12Resource*, kMaxRootTables * 2u> postDispatchRestoreCommon{};
    UINT postDispatchRestoreCount = 0u;
    if (umaUseCount > 0u) {
        std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables * 2u> preBarriers{};
        UINT preBarrierCount = 0u;
        auto pushTransition = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
            if (before != after && preBarrierCount < preBarriers.size()) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
                preBarriers[preBarrierCount++] = b;
            }
        };
        auto pushUavBarrier = [&](ID3D12Resource* res) noexcept {
            if (preBarrierCount < preBarriers.size()) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                b.UAV.pResource = res;
                preBarriers[preBarrierCount++] = b;
            }
        };
        auto flushPreBarriers = [&]() noexcept {
            if (preBarrierCount > 0u) {
                desktop->ResourceBarrier(preBarrierCount, preBarriers.data());
                preBarrierCount = 0u;
            }
        };
        auto findOrAddTrackedIdx = [&](ID3D12Resource* res, bool& outFound) noexcept -> size_t {
            for (size_t idx = 0u; idx < trackedUmaPoolStates_.size(); ++idx) {
                if (trackedUmaPoolStates_[idx].resource == res) {
                    outFound = true;
                    return idx;
                }
            }
            outFound = false;
            try {
                trackedUmaPoolStates_.push_back(TrackedUmaPoolState{res, D3D12_RESOURCE_STATE_COMMON});
                return trackedUmaPoolStates_.size() - 1u;
            } catch (const std::bad_alloc&) {
                return SIZE_MAX;
            }
        };

        for (UINT u = 0u; u < umaUseCount; ++u) {
            auto& use = umaUses[u];
            bool found = false;
            const size_t trackedIdx = findOrAddTrackedIdx(use.resource, found);
            if (trackedIdx == SIZE_MAX) {
                counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            }
            if (use.wantsUav && (use.wantsSrv || use.wantsCbv)) {
                // Same UMA backing buffer bound as both SRV and UAV in a single dispatch:
                // snapshot the needed slice into a read-only shadow buffer for the SRV binding so
                // D3D12 Debug Layer never sees simultaneous SRV+UAV state conflict.
                bool shadowFound = false;
                const size_t shadowIdx = findOrAddTrackedIdx(use.shadow.Get(), shadowFound);
                if (shadowIdx == SIZE_MAX) {
                    counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                    return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
                }
                const D3D12_RESOURCE_STATES shadowReadState =
                    (use.wantsSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON) |
                    (use.wantsCbv ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_COMMON);
                pushTransition(use.shadow.Get(), trackedUmaPoolStates_[shadowIdx].state, D3D12_RESOURCE_STATE_COPY_DEST);
                pushTransition(use.resource, trackedUmaPoolStates_[trackedIdx].state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                flushPreBarriers();
                desktop->CopyBufferRegion(use.shadow.Get(), 0ull, use.resource, use.minSrvOffset, use.copyBytes);
                pushTransition(use.shadow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, shadowReadState);
                pushTransition(use.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                trackedUmaPoolStates_[trackedIdx].state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                trackedUmaPoolStates_[shadowIdx].state = shadowReadState;
                if (postDispatchRestoreCount < postDispatchRestoreCommon.size()) {
                    postDispatchRestoreCommon[postDispatchRestoreCount++] = use.resource;
                }
                if (postDispatchRestoreCount < postDispatchRestoreCommon.size()) {
                    postDispatchRestoreCommon[postDispatchRestoreCount++] = use.shadow.Get();
                }
                for (UINT i = 0u; i < paramCount; ++i) {
                    if ((activeRootEntry_->params[i].type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                         activeRootEntry_->params[i].type == D3D12_ROOT_PARAMETER_TYPE_CBV) &&
                        resolvedRootVas[i].resource.Get() == use.resource) {
                        const UINT64 offsetFromCopyStart =
                            (resolvedRootVas[i].gpuVirtualAddress - use.origBaseGpuVa) - use.minSrvOffset;
                        resolvedRootVas[i].resource = use.shadow;
                        resolvedRootVas[i].gpuVirtualAddress = use.shadowBaseGpuVa + offsetFromCopyStart;
                        resolvedRootVas[i].desc = use.shadow->GetDesc();
                        resolvedRootVas[i].isUmaPoolBacked = false;
                    }
                }
            } else {
                const D3D12_RESOURCE_STATES needed = use.wantsUav
                    ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                    : ((use.wantsSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON) |
                       (use.wantsCbv ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_COMMON));
                auto& tracked = trackedUmaPoolStates_[trackedIdx];
                if (!found) {
                    // First access in this CL: rely on implicit promotion from COMMON so
                    // single-state buffer lists decay back to COMMON at ExecuteCommandLists.
                    tracked.state = needed;
                } else if (tracked.state == needed) {
                    if (needed == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                        pushUavBarrier(use.resource);
                    }
                } else {
                    pushTransition(use.resource, tracked.state, needed);
                    tracked.state = needed;
                    if (postDispatchRestoreCount < postDispatchRestoreCommon.size()) {
                        postDispatchRestoreCommon[postDispatchRestoreCount++] = use.resource;
                    }
                }
            }
        }
        flushPreBarriers();
    }

    // Only leases bound by the dispatch recorded below reach the caller.
    for (UINT i = 0u; i < paramCount; ++i) {
        if (pendingTableLeases[i]) {
            outBoundLeases.push_back(std::move(pendingTableLeases[i]));
        }
    }

    if (lastDesktopPso_ != activePso_->pipeline.Get()) {
        desktop->SetPipelineState(activePso_->pipeline.Get());
        lastDesktopPso_ = activePso_->pipeline.Get();
        ++desktopStateEpoch_;
    }
    const bool rebindRoot = rootNeedsRebind_ || lastDesktopRoot_ != activeRootEntry_->root.Get();
    if (rebindRoot) {
        desktop->SetComputeRootSignature(activeRootEntry_->root.Get());
        lastDesktopRoot_ = activeRootEntry_->root.Get();
        rootNeedsRebind_ = false;
        lastDesktopRootGpuVas_ = {};
        ++desktopStateEpoch_;
    }
    for (UINT i = 0u; i < paramCount; ++i) {
        const auto& param = activeRootEntry_->params[i];
        switch (param.type) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
            if (rebindRoot || stagedTables_[i].dirty || tableUsedDynamicLease[i]) {
                desktop->SetComputeRootDescriptorTable(i, resolvedHandles[i]);
                stagedTables_[i].dirty = false;
            }
            break;
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            if (rebindRoot || stagedConstantsDirty_[i]) {
                desktop->SetComputeRoot32BitConstants(i, param.num32BitValues, resolvedConstantPtrs[i], 0u);
                stagedConstantsDirty_[i] = false;
            }
            break;
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
            if (rebindRoot || stagedRootDescriptors_[i].dirty ||
                lastDesktopRootGpuVas_[i] != resolvedRootVas[i].gpuVirtualAddress) {
                desktop->SetComputeRootConstantBufferView(i, resolvedRootVas[i].gpuVirtualAddress);
                stagedRootDescriptors_[i].dirty = false;
                lastDesktopRootGpuVas_[i] = resolvedRootVas[i].gpuVirtualAddress;
            }
            break;
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
            if (rebindRoot || stagedRootDescriptors_[i].dirty ||
                lastDesktopRootGpuVas_[i] != resolvedRootVas[i].gpuVirtualAddress) {
                desktop->SetComputeRootShaderResourceView(i, resolvedRootVas[i].gpuVirtualAddress);
                stagedRootDescriptors_[i].dirty = false;
                lastDesktopRootGpuVas_[i] = resolvedRootVas[i].gpuVirtualAddress;
            }
            break;
        case D3D12_ROOT_PARAMETER_TYPE_UAV:
            if (rebindRoot || stagedRootDescriptors_[i].dirty ||
                lastDesktopRootGpuVas_[i] != resolvedRootVas[i].gpuVirtualAddress) {
                desktop->SetComputeRootUnorderedAccessView(i, resolvedRootVas[i].gpuVirtualAddress);
                stagedRootDescriptors_[i].dirty = false;
                lastDesktopRootGpuVas_[i] = resolvedRootVas[i].gpuVirtualAddress;
            }
            break;
        default:
            break;
        }
    }
    desktop->Dispatch(groupsX, groupsY, groupsZ);
    if (postDispatchRestoreCount > 0u) {
        std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables * 2u> restoreBarriers{};
        UINT restoreCount = 0u;
        for (UINT r = 0u; r < postDispatchRestoreCount; ++r) {
            ID3D12Resource* res = postDispatchRestoreCommon[r];
            for (auto& t : trackedUmaPoolStates_) {
                if (t.resource == res && t.state != D3D12_RESOURCE_STATE_COMMON) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition = {
                        res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        t.state, D3D12_RESOURCE_STATE_COMMON};
                    restoreBarriers[restoreCount++] = b;
                    t.state = D3D12_RESOURCE_STATE_COMMON;
                    break;
                }
            }
        }
        if (restoreCount > 0u) {
            desktop->ResourceBarrier(restoreCount, restoreBarriers.data());
        }
    }
    counters.nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
    DispatchReport okReport{DispatchOutcome::RecordedNative, S_OK, "native-dispatch"};
    okReport.effectiveGroupsX = groupsX;
    okReport.effectiveGroupsY = groupsY;
    okReport.effectiveGroupsZ = groupsZ;
    okReport.convertedThreadDimensions = convertedThreadDims;
    okReport.boundUnleasedDirectViewTable = anyUnleasedDirectViewTable;
    return okReport;
}

void ComputeCommandRecording::AppendSubmissionObjects(std::vector<IUnknown*>& keepAlive) const
{
    for (const auto& obj : retainedObjects_) {
        if (obj) {
            keepAlive.push_back(obj.Get());
        }
    }
}

void ComputeCommandRecording::MoveSegmentReferencesTo(ComputeCommandRecording& sealed) noexcept
{
    sealed.retainedObjects_.swap(retainedObjects_);
    retainedIndex_.Clear();
}

void ComputeCommandRecording::DetachRetainedObjects(
    std::vector<Microsoft::WRL::ComPtr<IUnknown>>& outObjects) noexcept
{
    outObjects.swap(retainedObjects_);
    retainedIndex_.Clear();
    graphicsReads_.clear();
    trackedUmaPoolStates_.clear();
}

void ComputeCommandRecording::ClearBindings() noexcept
{
    activePso_.reset();
    activeTitlePso_ = nullptr;
    activeRootEntry_.reset();
    activeTitleRoot_ = nullptr;
    stagedTables_ = {};
    stagedConstants_.Reset();
    stagedConstantsDirty_ = {};
    stagedRootDescriptors_ = {};
    lastDesktopRootGpuVas_ = {};
    lastDesktopPso_ = nullptr;
    lastDesktopRoot_ = nullptr;
    rootNeedsRebind_ = false;
    ++desktopStateEpoch_;
    graphicsReads_.clear();
    trackedUmaPoolStates_.clear();
}

void ComputeCommandRecording::Reset() noexcept
{
    ClearBindings();
    retainedIndex_.Clear();
    retainedObjects_.clear();
}

Microsoft::WRL::ComPtr<ID3D12Resource> ComputeCommandRecording::CreateTransientReadShadowBuffer(
    ID3D12GraphicsCommandList* desktop,
    UINT64 widthBytes) noexcept
{
    if (!desktop || widthBytes == 0ull) {
        return nullptr;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
        return nullptr;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = widthBytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1u, 0u};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    Microsoft::WRL::ComPtr<ID3D12Resource> shadow;
    if (FAILED(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(shadow.GetAddressOf())))) {
        return nullptr;
    }
    return shadow;
}

Microsoft::WRL::ComPtr<ID3D12Resource> ComputeCommandRecording::EnsureReusableReadShadowBuffer(
    ID3D12GraphicsCommandList* desktop,
    UINT64 requiredBytes) noexcept
{
    if (!desktop || requiredBytes == 0ull) {
        return nullptr;
    }
    if (transientReadShadowBuffer_ && transientReadShadowBytes_ >= requiredBytes) {
        return transientReadShadowBuffer_;
    }
    const UINT64 allocBytes = (requiredBytes + 65535ull) & ~65535ull;
    Microsoft::WRL::ComPtr<ID3D12Resource> grown =
        CreateTransientReadShadowBuffer(desktop, allocBytes >= requiredBytes ? allocBytes : requiredBytes);
    if (!grown) {
        return nullptr;
    }
    transientReadShadowBuffer_ = grown;
    transientReadShadowBytes_ = grown->GetDesc().Width;
    return transientReadShadowBuffer_;
}

bool ComputeCommandRecording::RetainObject(IUnknown* obj) noexcept
{
    if (!obj) {
        return true;
    }
    if (retainedIndex_.Contains(obj)) {
        return true;
    }
    const size_t before = retainedObjects_.size();
    try {
        retainedObjects_.emplace_back(obj);
        (void)retainedIndex_.Insert(obj);
        return true;
    } catch (...) {
        // Index growth is transactional; don't retain an unindexed object.
        if (retainedObjects_.size() > before) {
            retainedObjects_.pop_back();
        }
        return false;
    }
}

} // namespace pc_compat::scarlett_compute
