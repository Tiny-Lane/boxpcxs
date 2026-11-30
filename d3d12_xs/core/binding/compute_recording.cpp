#include "../../scarlett_compute_binding.h"
#include "../../translated/compute_resource_access.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../srv_backing/srv_backing_formats.h"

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

namespace pc_compat::d3d12_internal::binding_detail {
bool IsBvhEmptyForActiveComputeList(ID3D12GraphicsCommandList* desktop) noexcept;
}

namespace pc_compat {
namespace {

constexpr std::array<unsigned char, 16> kHashPtConstructBvh4 = {
    0xA7, 0xC7, 0xC9, 0xF8, 0xFD, 0xD4, 0x7D, 0x2B, 0x05, 0x21, 0x08, 0xF0, 0x8F, 0x19, 0xA9, 0xD0};
constexpr std::array<unsigned char, 16> kHashConstructBvh4 = {
    0x91, 0xCC, 0xA6, 0x4E, 0x97, 0x2B, 0xA7, 0xB9, 0xEB, 0x12, 0x6E, 0x12, 0xF3, 0x80, 0x66, 0xDC};

} // namespace

ScarlettTranslatedPageDirectory::BvhBuildOutput FindSlotMemoryBvhBuildOutput(
    const scarlett_compute::ComputeCommandRecording& recording) noexcept
{
    const auto& pso = recording.ActivePso();
    if (!pso || !pso->hasHash || !pso->translatedPlan ||
        (pso->shaderHash != kHashConstructBvh4 && pso->shaderHash != kHashPtConstructBvh4)) {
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
    return {output.titleVa, pso->shaderHash == kHashPtConstructBvh4 ? 128u : 64u};
}

} // namespace pc_compat

namespace pc_compat::scarlett_compute {

bool ResolveComputeUavTokenResource(
    const ScarlettDescriptorBridge* descriptors,
    const ScarlettDescriptorBridge::CpuMirrorToken& token,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource,
    bool& outIsNull) noexcept
{
    using Bridge = ScarlettDescriptorBridge;
    outResource.Reset();
    uint64_t words[4]{};
    std::memcpy(words, &token, sizeof(words));
    outIsNull = (words[0] | words[1] | words[2] | words[3]) == 0ull;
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
        outIsNull = result.isNull;
        if (outIsNull || result.resource) {
            outResource = std::move(result.resource);
            return true;
        }
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    descriptors->InspectCpuMirrorUav(effective, view, outResource);
    if (outResource && kind == Bridge::kCpuMirrorKindLazyUav &&
        (outResource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u) {
        // The lazy record can still name the source of a writable shadow.
        outResource.Reset();
    }
    return outResource.Get() != nullptr;
}

bool IsSameComputeShadowCopy(
    const ScarlettDescriptorBridge::UavShadowEntry& lhs,
    const ScarlettDescriptorBridge::UavShadowEntry& rhs) noexcept
{
    return lhs.shadowResource.Get() == rhs.shadowResource.Get() &&
           lhs.sourceNativeResource.Get() == rhs.sourceNativeResource.Get() &&
           lhs.subresource == rhs.subresource &&
           lhs.shadowSubresource == rhs.shadowSubresource &&
           lhs.srcByteOffset == rhs.srcByteOffset &&
           lhs.copyByteSize == rhs.copyByteSize &&
           lhs.readOnly == rhs.readOnly;
}

bool RecordComputeShadowCopy(
    const ScarlettDescriptorBridge& descriptors,
    ID3D12GraphicsCommandList* desktop,
    const ScarlettDescriptorBridge::UavShadowEntry& entry,
    D3D12_RESOURCE_STATES sourceState,
    bool preDispatch,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& keepAlive,
    bool* clobberedGraphics) noexcept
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
                desktop, entry, sourceState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive);
        }
        const bool copied = descriptors.RecordUavShadowPostSync(
            desktop, entry, sourceState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            &keepAlive, clobberedGraphics);
        if (copied) {
            GpuWrittenResourceTracker::Instance().MarkWritten(source);
        }
        return copied;
    }

    const auto sourceDesc = source->GetDesc();
    if (sourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        entry.srcByteOffset >= sourceDesc.Width) {
        return false;
    }
    const UINT64 maxBytes = (std::min)(sourceDesc.Width - entry.srcByteOffset, shadowDesc.Width);
    const UINT64 bytes = entry.copyByteSize ? (std::min)(entry.copyByteSize, maxBytes) : maxBytes;
    D3D12_HEAP_PROPERTIES heap{};
    const bool haveHeap = SUCCEEDED(source->GetHeapProperties(&heap, nullptr));
    const bool upload = haveHeap &&
        (heap.Type == D3D12_HEAP_TYPE_UPLOAD || heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
    if (bytes == 0u || (haveHeap && heap.Type == D3D12_HEAP_TYPE_READBACK) ||
        (upload && !entry.readOnly)) {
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

    // Submit one barrier batch at each copy boundary. A writable shadow goes
    // directly from COPY_DEST to UAV before the dispatch and back to COMMON after it.
    const auto shadowCopyState = preDispatch ? D3D12_RESOURCE_STATE_COPY_DEST
                                            : D3D12_RESOURCE_STATE_COPY_SOURCE;
    const auto sourceCopyState = preDispatch ? D3D12_RESOURCE_STATE_COPY_SOURCE
                                            : D3D12_RESOURCE_STATE_COPY_DEST;
    const auto shadowDispatchState = entry.readOnly ? D3D12_RESOURCE_STATE_COMMON
                                                    : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    auto transition = [](ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                         D3D12_RESOURCE_STATES after) noexcept {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        return barrier;
    };
    const UINT count = (!upload && sourceState != sourceCopyState) ? 2u : 1u;
    const D3D12_RESOURCE_BARRIER before[] = {
        transition(shadow, preDispatch ? D3D12_RESOURCE_STATE_COMMON : shadowDispatchState, shadowCopyState),
        transition(source, sourceState, sourceCopyState),
    };
    desktop->ResourceBarrier(count, before);
    if (preDispatch) {
        desktop->CopyBufferRegion(shadow, 0u, source, entry.srcByteOffset, bytes);
    } else {
        desktop->CopyBufferRegion(source, entry.srcByteOffset, shadow, 0u, bytes);
        GpuWrittenResourceTracker::Instance().MarkWritten(source, entry.srcByteOffset, entry.srcByteOffset + bytes);
    }
    const D3D12_RESOURCE_BARRIER after[] = {
        transition(shadow, shadowCopyState, preDispatch ? shadowDispatchState : D3D12_RESOURCE_STATE_COMMON),
        transition(source, sourceCopyState, sourceState),
    };
    desktop->ResourceBarrier(count, after);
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
    cachedHeapCount_ = 0;
    cachedHeapKey0_ = nullptr;
    cachedHeapKey1_ = nullptr;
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
        trackedUmaPoolStates_.reserve(trackedUmaPoolStates_.size() + umaUseCount);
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
    for (const auto& tracked : trackedUmaPoolStates_) {
        if (tracked.resource == resource) {
            return tracked.state;
        }
    }
    return D3D12_RESOURCE_STATE_COMMON;
}

bool ComputeCommandRecording::PrepareNativeVertexRead(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) noexcept
{
    constexpr auto readState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
    auto tracked = std::find_if(trackedUmaPoolStates_.begin(), trackedUmaPoolStates_.end(),
        [resource](const TrackedUmaPoolState& state) { return state.resource == resource; });
    if (tracked == trackedUmaPoolStates_.end()) {
        D3D12_HEAP_PROPERTIES heap{};
        if (FAILED(resource->GetHeapProperties(&heap, nullptr)) || heap.Type != D3D12_HEAP_TYPE_DEFAULT) {
            return true;
        }
        try {
            trackedUmaPoolStates_.push_back({resource, D3D12_RESOURCE_STATE_COMMON});
            tracked = std::prev(trackedUmaPoolStates_.end());
        } catch (const std::bad_alloc&) {
            return false;
        }
    }
    if ((tracked->state & readState) == 0) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, tracked->state, readState};
        list->ResourceBarrier(1u, &barrier);
        tracked->state = readState;
    }
    return true;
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
    desktopSlotBoundDummy_ = {};
    lastDesktopRootGpuVas_ = {};
    rootNeedsRebind_ = true;
    ++stageNonConstEpoch_;
    ++stageConstEpoch_;
}

void ComputeCommandRecording::StageDescriptorTable(UINT rootParamIndex, UINT64 baseDescriptor) noexcept
{
    if (rootParamIndex < stagedTables_.size()) {
        const auto& prev = stagedTables_[rootParamIndex];
        if (!prev.bound || prev.titleHandle != baseDescriptor) {
            ++stageNonConstEpoch_;
        }
        stagedTables_[rootParamIndex] = {true, true, baseDescriptor};
    }
}

void ComputeCommandRecording::StageRoot32BitConstant(UINT rootParamIndex, UINT srcData, UINT destOffset) noexcept
{
    const UINT32 value = srcData;
    StageRoot32BitConstants(rootParamIndex, std::span<const UINT32>(&value, 1u), destOffset);
}

void ComputeCommandRecording::StageRoot32BitConstants(UINT rootParamIndex, std::span<const UINT32> src, UINT destOffset) noexcept
{
    if (rootParamIndex < kMaxRootTables) {
        stagedConstants_.Stage(rootParamIndex, src, destOffset);
        stagedConstantsDirty_[rootParamIndex] = true;
        ++stageConstEpoch_;
    }
}

void ComputeCommandRecording::StageRootCbv(UINT rootParamIndex, UINT64 titleVa) noexcept
{
    if (rootParamIndex < stagedRootDescriptors_.size()) {
        const auto& prev = stagedRootDescriptors_[rootParamIndex];
        if (!prev.bound || prev.type != D3D12_ROOT_PARAMETER_TYPE_CBV || prev.titleVa != titleVa) {
            ++stageNonConstEpoch_;
        }
        stagedRootDescriptors_[rootParamIndex] = {true, true, D3D12_ROOT_PARAMETER_TYPE_CBV, titleVa};
    }
}

void ComputeCommandRecording::StageRootSrv(UINT rootParamIndex, UINT64 titleVa) noexcept
{
    if (rootParamIndex < stagedRootDescriptors_.size()) {
        const auto& prev = stagedRootDescriptors_[rootParamIndex];
        if (!prev.bound || prev.type != D3D12_ROOT_PARAMETER_TYPE_SRV || prev.titleVa != titleVa) {
            ++stageNonConstEpoch_;
        }
        stagedRootDescriptors_[rootParamIndex] = {true, true, D3D12_ROOT_PARAMETER_TYPE_SRV, titleVa};
    }
}

void ComputeCommandRecording::StageRootUav(UINT rootParamIndex, UINT64 titleVa) noexcept
{
    if (rootParamIndex < stagedRootDescriptors_.size()) {
        const auto& prev = stagedRootDescriptors_[rootParamIndex];
        if (!prev.bound || prev.type != D3D12_ROOT_PARAMETER_TYPE_UAV || prev.titleVa != titleVa) {
            ++stageNonConstEpoch_;
        }
        stagedRootDescriptors_[rootParamIndex] = {true, true, D3D12_ROOT_PARAMETER_TYPE_UAV, titleVa};
    }
}

ComputeCommandRecording::DispatchReport ComputeCommandRecording::TryRecordTranslatedIndirectDispatch(
    ID3D12GraphicsCommandList* desktop,
    const ScarlettDescriptorBridge* descriptors,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
    ID3D12CommandSignature* cmdSig,
    UINT maxCount,
    ID3D12Resource* clampedArgs,
    UINT64 clampedArgOffset,
    ID3D12Resource* countBuf,
    UINT64 countOffset,
    bool mockEnabled,
    ResolveRootGpuVaFn resolveRootVa,
    void* resolveRootVaContext,
    UmaRootBufferPool* umaFallbackPool,
    RefreshTableUmaBuffersFn refreshTableUmaBuffers,
    void* refreshTableUmaBuffersContext,
    ResolveTableViewTitleVaFn resolveTableViewTitleVa,
    void* resolveTableViewTitleVaContext) noexcept
{
    if (!desktop || !cmdSig || !clampedArgs || maxCount == 0u) {
        return {DispatchOutcome::StrictRejected, DXGI_ERROR_INVALID_CALL, "invalid-indirect-compute"};
    }
    auto& counters = GetComputeDispatchCounters();
    auto rejectOrMock = [mockEnabled, &counters](
        const char* reason,
        std::atomic<UINT64>* skipCounter = nullptr) noexcept -> DispatchReport {
        if (mockEnabled) {
            if (skipCounter) {
                skipCounter->fetch_add(1ull, std::memory_order_relaxed);
            }
            return DispatchReport{DispatchOutcome::DiagnosticMock, S_OK, reason};
        }
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        return DispatchReport{DispatchOutcome::StrictRejected, E_NOTIMPL, reason};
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
    if (!activePso_->translatedPlan || !activePso_->translatedRoot) {
        return rejectOrMock("non-translated-indirect-compute", &counters.skippedMockPso);
    }
    TranslatedDispatchExec exec{};
    exec.isIndirect = true;
    exec.cmdSig = cmdSig;
    exec.maxCount = maxCount;
    exec.argBuffer = clampedArgs;
    exec.argOffset = clampedArgOffset;
    exec.countBuffer = countBuf;
    exec.countOffset = countOffset;
    return TryRecordTranslatedCacheDispatchImpl(
        desktop, descriptors, activeDesktopHeaps, exec,
        mockEnabled, resolveRootVa, resolveRootVaContext, umaFallbackPool,
        refreshTableUmaBuffers, refreshTableUmaBuffersContext,
        resolveTableViewTitleVa, resolveTableViewTitleVaContext);
}

ComputeCommandRecording::DispatchReport ComputeCommandRecording::TryRecordDispatch(
    ID3D12GraphicsCommandList* desktop,
    const ScarlettDescriptorBridge* descriptors,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
    UINT threadGroupCountX,
    UINT threadGroupCountY,
    UINT threadGroupCountZ,
    bool mockEnabled,
    ResolveRootGpuVaFn resolveRootVa,
    void* resolveRootVaContext,
    UmaRootBufferPool* umaFallbackPool,
    UINT dispatchFlags,
    RefreshTableUmaBuffersFn refreshTableUmaBuffers,
    void* refreshTableUmaBuffersContext,
    ResolveTableViewTitleVaFn resolveTableViewTitleVa,
    void* resolveTableViewTitleVaContext) noexcept
{
    if (!desktop ||
        (desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT &&
         desktop->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
        return {DispatchOutcome::StrictRejected, DXGI_ERROR_INVALID_CALL, "invalid-list"};
    }
    auto& counters = GetComputeDispatchCounters();
    auto rejectOrMock = [mockEnabled, &counters](
        const char* reason,
        std::atomic<UINT64>* skipCounter = nullptr,
        UINT failedParamIndex = UINT_MAX,
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
        UINT64 failedTitleVa = 0ull) noexcept -> DispatchReport {
        const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
        const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
        if (mockEnabled) {
            if (skipCounter) {
                skipCounter->fetch_add(1ull, std::memory_order_relaxed);
            }
            return DispatchReport{
                DispatchOutcome::DiagnosticMock, S_OK, reason,
                failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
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
    if (activePso_->translatedPlan && activePso_->translatedRoot) {
        TranslatedDispatchExec exec{};
        exec.isIndirect = false;
        exec.groupsX = threadGroupCountX;
        exec.groupsY = threadGroupCountY;
        exec.groupsZ = threadGroupCountZ;
        if ((dispatchFlags & kScarlettDispatchFlagThreadDimensions) != 0u &&
            DispatchThreadDimensionsEnabled()) {
            const auto threadGroupDims =
                ResolveTranslatedComputeThreadGroupDimensions(*activePso_->translatedPlan);
            if (threadGroupDims[0] > 0u && threadGroupDims[1] > 0u && threadGroupDims[2] > 0u) {
                exec.groupsX = DivideRoundUpU32(threadGroupCountX, threadGroupDims[0]);
                exec.groupsY = DivideRoundUpU32(threadGroupCountY, threadGroupDims[1]);
                exec.groupsZ = DivideRoundUpU32(threadGroupCountZ, threadGroupDims[2]);
                exec.rawThreadsX = threadGroupCountX;
                exec.convertedThreadDimensions = true;
                GetTranslatedComputeDispatchCounters().threadDimensionsConverted.fetch_add(
                    1ull, std::memory_order_relaxed);
            } else {
                GetTranslatedComputeDispatchCounters().threadDimensionsMissing.fetch_add(
                    1ull, std::memory_order_relaxed);
            }
        }
        return TryRecordTranslatedCacheDispatchImpl(
            desktop, descriptors, activeDesktopHeaps,
            exec,
            mockEnabled, resolveRootVa, resolveRootVaContext, umaFallbackPool,
            refreshTableUmaBuffers, refreshTableUmaBuffersContext,
            resolveTableViewTitleVa, resolveTableViewTitleVaContext);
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
    std::array<const UINT32*, kMaxRootTables> resolvedConstantPtrs{};
    std::array<ResolvedRootGpuVa, kMaxRootTables> resolvedRootVas{};
    std::array<ParamUsagePolicy, kMaxRootTables> paramPolicies{};
    std::array<bool, kMaxRootTables> useDummyForParam{};
    bool needDummyUavScratch = false;
    bool needDummyReadScratch = false;
    const UINT paramCount = static_cast<UINT>(activeRootEntry_->params.size());
    for (UINT i = 0u; i < paramCount; ++i) {
        const auto& param = activeRootEntry_->params[i];
        UINT64 fallbackTitleVa = 0ull;
        paramPolicies[i] = ClassifyParamUsagePolicy(i, param, fallbackTitleVa);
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
            const UINT tableCount = activeRootEntry_->EstimateTableDescriptorCount(i, 512u, 8192u);
            ID3D12DescriptorHeap* visibleHeap = nullptr;
            UINT heapIdx = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            const HRESULT resolveHr = descriptors->ResolveGpuTableForTranslated(
                stagedTables_[i].titleHandle, tableCount, resolvedHandles[i],
                &visibleHeap, &heapIdx, &heapType, &pendingTableLeases[i],
                boundedTable, boundedTable && rootHasCbv);
            if (FAILED(resolveHr) || !visibleHeap) {
                return rejectOrMock("unresolved-descriptor-table", &counters.skippedUnresolvedTable);
            }
            const bool heapBound = std::find(
                activeDesktopHeaps.begin(), activeDesktopHeaps.end(), visibleHeap) != activeDesktopHeaps.end();
            if (!heapBound) {
                return rejectOrMock("descriptor-heap-not-bound", &counters.skippedUnresolvedTable);
            }
            if (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && refreshTableUmaBuffers) {
                refreshTableUmaBuffers(
                    refreshTableUmaBuffersContext, descriptors, stagedTables_[i].titleHandle, tableCount);
            }
            tableUsedDynamicLease[i] = (pendingTableLeases[i] != nullptr);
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
            if (paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced) {
                // Shader bytecode does not declare or access this root parameter at all.
                // Skip validation and binding cleanly even if unbound, null, or stale.
                break;
            }
            if (paramPolicies[i] == ParamUsagePolicy::OptionalInactive) {
                // Shader guard guarantees this optional slot is neither read nor written;
                // bind a per-slot scratch slice directly so stale/lazy title VAs are never
                // materialized or promoted for an inactive slot.
                useDummyForParam[i] = true;
                if (param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                    needDummyUavScratch = true;
                } else {
                    needDummyReadScratch = true;
                }
                break;
            }
            const auto& staged = stagedRootDescriptors_[i];
            const bool hasExplicitBinding = staged.bound && staged.type == param.type;
            UINT64 effectiveTitleVa = 0ull;
            if (hasExplicitBinding) {
                effectiveTitleVa = staged.titleVa;
            } else if (fallbackTitleVa != 0ull) {
                effectiveTitleVa = fallbackTitleVa;
            } else {
                const char* reason = (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
                    ? "unbound-root-cbv"
                    : (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "unbound-root-srv" : "unbound-root-uav");
                return rejectOrMock(reason, &counters.skippedUnboundParam, i, param.type, 0ull);
            }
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

    // Validate thread-group counts and per-kernel Root UAV/SRV byte bounds BEFORE
    // recording any GPU commands (Root UAV/SRV have zero hardware bounds checking on PC!).
    if (threadGroupCountX == 0u || threadGroupCountY == 0u || threadGroupCountZ == 0u) {
        return rejectOrMock("zero-thread-groups", &counters.skippedUnbackedRootVa);
    }
    const UINT64 totalGroups =
        static_cast<UINT64>(threadGroupCountX) *
        static_cast<UINT64>(threadGroupCountY) *
        static_cast<UINT64>(threadGroupCountZ);
    if (totalGroups > 0x01000000ull) {
        return rejectOrMock("excessive-thread-groups", &counters.skippedUnbackedRootVa);
    }
    {
        UINT boundsFailedParam = UINT_MAX;
        if (!ValidateKnownKernelRootBufferBounds(
                paramCount,
                resolvedRootVas,
                paramPolicies,
                useDummyForParam,
                threadGroupCountX,
                boundsFailedParam)) {
            const D3D12_ROOT_PARAMETER_TYPE failType =
                (boundsFailedParam < paramCount)
                    ? activeRootEntry_->params[boundsFailedParam].type
                    : D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            const UINT64 failVa =
                (boundsFailedParam < paramCount)
                    ? stagedRootDescriptors_[boundsFailedParam].titleVa
                    : 0ull;
            return rejectOrMock(
                "root-va-insufficient-bounds",
                &counters.skippedUnbackedRootVa,
                boundsFailedParam,
                failType,
                failVa);
        }
    }

    D3D12_GPU_VIRTUAL_ADDRESS dummyScratchGpuVa = 0ull;
    if (needDummyUavScratch) {
        dummyScratchGpuVa = EnsureDummyScratchBuffer(desktop);
        if (dummyScratchGpuVa == 0ull || !dummyScratchBuffer_) {
            return rejectOrMock("dummy-scratch-alloc-failed", &counters.skippedUnbackedRootVa);
        }
        if (!RetainObject(dummyScratchBuffer_.Get())) {
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        }
    }
    D3D12_GPU_VIRTUAL_ADDRESS dummyReadScratchGpuVa = 0ull;
    if (needDummyReadScratch) {
        dummyReadScratchGpuVa = EnsureDummyReadScratchBuffer(desktop);
        if (dummyReadScratchGpuVa == 0ull || !dummyReadScratchBuffer_) {
            return rejectOrMock("dummy-scratch-alloc-failed", &counters.skippedUnbackedRootVa);
        }
        if (!RetainObject(dummyReadScratchBuffer_.Get())) {
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        }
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
        if (useDummyForParam[i] || paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced ||
            !resolvedRootVas[i].isUmaPoolBacked || !resolvedRootVas[i].resource) {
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
            dynamicTableLeases_.reserve(dynamicTableLeases_.size() + pendingTableLeaseCount);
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
                    if (!useDummyForParam[i] &&
                        (activeRootEntry_->params[i].type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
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

    for (UINT i = 0u; i < paramCount; ++i) {
        if (pendingTableLeases[i]) {
            dynamicTableLeases_.push_back(std::move(pendingTableLeases[i]));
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
        desktopSlotBoundDummy_ = {};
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
            if (paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced) {
                if (rebindRoot) {
                    stagedRootDescriptors_[i].dirty = true;
                }
                break;
            }
            if (useDummyForParam[i]) {
                const D3D12_GPU_VIRTUAL_ADDRESS dummyVa =
                    dummyReadScratchGpuVa + static_cast<UINT64>(i) * kDummySlotStrideBytes;
                if (rebindRoot || !desktopSlotBoundDummy_[i] || stagedRootDescriptors_[i].dirty ||
                    lastDesktopRootGpuVas_[i] != dummyVa) {
                    desktop->SetComputeRootConstantBufferView(i, dummyVa);
                    desktopSlotBoundDummy_[i] = true;
                    stagedRootDescriptors_[i].dirty = false;
                    lastDesktopRootGpuVas_[i] = dummyVa;
                }
            } else if (rebindRoot || stagedRootDescriptors_[i].dirty || desktopSlotBoundDummy_[i] ||
                       lastDesktopRootGpuVas_[i] != resolvedRootVas[i].gpuVirtualAddress) {
                desktop->SetComputeRootConstantBufferView(i, resolvedRootVas[i].gpuVirtualAddress);
                desktopSlotBoundDummy_[i] = false;
                stagedRootDescriptors_[i].dirty = false;
                lastDesktopRootGpuVas_[i] = resolvedRootVas[i].gpuVirtualAddress;
            }
            break;
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
            if (paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced) {
                if (rebindRoot) {
                    stagedRootDescriptors_[i].dirty = true;
                }
                break;
            }
            if (useDummyForParam[i]) {
                const D3D12_GPU_VIRTUAL_ADDRESS dummyVa =
                    dummyReadScratchGpuVa + static_cast<UINT64>(i) * kDummySlotStrideBytes;
                if (rebindRoot || !desktopSlotBoundDummy_[i] || stagedRootDescriptors_[i].dirty ||
                    lastDesktopRootGpuVas_[i] != dummyVa) {
                    desktop->SetComputeRootShaderResourceView(i, dummyVa);
                    desktopSlotBoundDummy_[i] = true;
                    stagedRootDescriptors_[i].dirty = false;
                    lastDesktopRootGpuVas_[i] = dummyVa;
                }
            } else if (rebindRoot || stagedRootDescriptors_[i].dirty || desktopSlotBoundDummy_[i] ||
                       lastDesktopRootGpuVas_[i] != resolvedRootVas[i].gpuVirtualAddress) {
                desktop->SetComputeRootShaderResourceView(i, resolvedRootVas[i].gpuVirtualAddress);
                desktopSlotBoundDummy_[i] = false;
                stagedRootDescriptors_[i].dirty = false;
                lastDesktopRootGpuVas_[i] = resolvedRootVas[i].gpuVirtualAddress;
            }
            break;
        case D3D12_ROOT_PARAMETER_TYPE_UAV:
            if (paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced) {
                if (rebindRoot) {
                    stagedRootDescriptors_[i].dirty = true;
                }
                break;
            }
            if (useDummyForParam[i]) {
                const D3D12_GPU_VIRTUAL_ADDRESS dummyVa =
                    dummyScratchGpuVa + static_cast<UINT64>(i) * kDummySlotStrideBytes;
                if (rebindRoot || !desktopSlotBoundDummy_[i] || stagedRootDescriptors_[i].dirty ||
                    lastDesktopRootGpuVas_[i] != dummyVa) {
                    desktop->SetComputeRootUnorderedAccessView(i, dummyVa);
                    desktopSlotBoundDummy_[i] = true;
                    stagedRootDescriptors_[i].dirty = false;
                    lastDesktopRootGpuVas_[i] = dummyVa;
                }
            } else if (rebindRoot || stagedRootDescriptors_[i].dirty || desktopSlotBoundDummy_[i] ||
                       lastDesktopRootGpuVas_[i] != resolvedRootVas[i].gpuVirtualAddress ||
                       (!stagedRootDescriptors_[i].bound && resolvedRootVas[i].gpuVirtualAddress != 0ull)) {
                desktop->SetComputeRootUnorderedAccessView(i, resolvedRootVas[i].gpuVirtualAddress);
                desktopSlotBoundDummy_[i] = false;
                stagedRootDescriptors_[i].dirty = false;
                lastDesktopRootGpuVas_[i] = resolvedRootVas[i].gpuVirtualAddress;
            }
            break;
        default:
            break;
        }
    }
    desktop->Dispatch(threadGroupCountX, threadGroupCountY, threadGroupCountZ);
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
    return {DispatchOutcome::RecordedNative, S_OK, "native-dispatch"};
}

void ComputeCommandRecording::AppendSubmissionObjects(std::vector<IUnknown*>& keepAlive) const
{
    for (const auto& obj : retainedObjects_) {
        if (obj) {
            keepAlive.push_back(obj.Get());
        }
    }
    for (const auto& lease : dynamicTableLeases_) {
        if (lease) {
            keepAlive.push_back(lease.Get());
        }
    }
}

void ComputeCommandRecording::ReleaseSubmittedLeases() noexcept
{
    dynamicTableLeases_.clear();
}

void ComputeCommandRecording::Reset() noexcept
{
    activePso_.reset();
    activeTitlePso_ = nullptr;
    activeRootEntry_.reset();
    activeTitleRoot_ = nullptr;
    stagedTables_ = {};
    stagedConstants_.Reset();
    stagedConstantsDirty_ = {};
    stagedRootDescriptors_ = {};
    desktopSlotBoundDummy_ = {};
    lastDesktopRootGpuVas_ = {};
    lastDesktopPso_ = nullptr;
    lastDesktopRoot_ = nullptr;
    rootNeedsRebind_ = false;
    ++desktopStateEpoch_;
    ++stageNonConstEpoch_;
    ++stageConstEpoch_;
    cachedHeapCount_ = 0u;
    cachedHeapKey0_ = nullptr;
    cachedHeapKey1_ = nullptr;
    cachedViewHeap_ = nullptr;
    cachedViewHeapNumDescriptors_ = 0u;
    cachedSamplerHeap_ = nullptr;
    cachedStrideBridge_ = nullptr;
    cachedLiveStride_ = nullptr;
    retainedQuickSet_.fill(nullptr);
    retainedObjects_.clear();
    dynamicTableLeases_.clear();
    trackedUmaPoolStates_.clear();
}

ComputeCommandRecording::DispatchReport ComputeCommandRecording::TryRecordTranslatedCacheDispatchImpl(
    ID3D12GraphicsCommandList* desktop,
    const ScarlettDescriptorBridge* descriptors,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
    const TranslatedDispatchExec& exec,
    bool mockEnabled,
    ResolveRootGpuVaFn resolveRootVa,
    void* resolveRootVaContext,
    UmaRootBufferPool* umaFallbackPool,
    RefreshTableUmaBuffersFn refreshTableUmaBuffers,
    void* refreshTableUmaBuffersContext,
    ResolveTableViewTitleVaFn resolveTableViewTitleVa,
    void* resolveTableViewTitleVaContext) noexcept
{
    auto& counters = GetComputeDispatchCounters();
    const auto& plan = *activePso_->translatedPlan;
    const auto trace = [&plan](bool recorded, const char* reason) noexcept {
        auto& translated = GetTranslatedComputeDispatchCounters();
        auto& count = recorded ? translated.recorded : translated.skipped;
        const auto n = count.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        if ((n <= 16ull || std::has_single_bit(n)) && pc_compat::TraceEnabled()) {
            const auto& hash = plan.sourceSha256;
            pc_compat::Trace(
                "[pc_compat][translated-compute] %s reason=%s sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                recorded ? "exec" : "skip", reason,
                unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
        }
    };
    auto rejectOrMock = [mockEnabled, &counters, &trace](
        const char* reason,
        std::atomic<UINT64>* skipCounter = nullptr,
        UINT failedParamIndex = UINT_MAX,
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
        UINT64 failedTitleVa = 0ull) noexcept -> DispatchReport {
        trace(false, reason);
        const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
        const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
        if (mockEnabled) {
            if (skipCounter) {
                skipCounter->fetch_add(1ull, std::memory_order_relaxed);
            }
            return DispatchReport{
                DispatchOutcome::DiagnosticMock, S_OK, reason,
                failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
        }
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        return DispatchReport{
            DispatchOutcome::StrictRejected, E_NOTIMPL, reason,
            failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
    };

    UINT dispatchGroupsX = exec.groupsX;
    const UINT dispatchGroupsY = exec.groupsY;
    const UINT dispatchGroupsZ = exec.groupsZ;
    if (exec.isIndirect) {
        if (!exec.cmdSig || !exec.argBuffer || exec.maxCount == 0u) {
            return rejectOrMock("translated-invalid-indirect-args", &counters.skippedUnbackedRootVa);
        }
    } else {
        if (dispatchGroupsX == 0u || dispatchGroupsY == 0u || dispatchGroupsZ == 0u) {
            return rejectOrMock("translated-zero-thread-groups", &counters.skippedUnbackedRootVa);
        }
        if (dispatchGroupsX > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION &&
            dispatchGroupsY == 1u && dispatchGroupsZ == 1u) {
            static std::atomic<bool> s_loggedOversized1d{false};
            if (!s_loggedOversized1d.exchange(true, std::memory_order_relaxed) &&
                pc_compat::TraceEnabled()) {
                const auto& hash = plan.sourceSha256;
                pc_compat::Trace(
                    "[pc_compat][translated-compute] clamped oversized 1D dispatch groupsX=%u -> %u "
                    "sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                    dispatchGroupsX, D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION,
                    unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                    unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
            }
            dispatchGroupsX = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
        }
        if (dispatchGroupsX > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
            dispatchGroupsY > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
            dispatchGroupsZ > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION) {
            return rejectOrMock("translated-group-dimension-limit", &counters.skippedUnbackedRootVa);
        }
        const UINT64 totalGroups =
            static_cast<UINT64>(dispatchGroupsX) *
            static_cast<UINT64>(dispatchGroupsY) *
            static_cast<UINT64>(dispatchGroupsZ);
        if (totalGroups > 0x01000000ull) {
            return rejectOrMock("translated-excessive-thread-groups", &counters.skippedUnbackedRootVa);
        }
    }

    ID3D12DescriptorHeap* boundViewHeap = nullptr;
    UINT boundViewHeapNumDescriptors = 0u;
    ID3D12DescriptorHeap* boundSamplerHeap = nullptr;
    const UINT activeHeapCount = static_cast<UINT>(activeDesktopHeaps.size());
    ID3D12DescriptorHeap* const hk0 = (activeHeapCount > 0u) ? activeDesktopHeaps[0] : nullptr;
    ID3D12DescriptorHeap* const hk1 = (activeHeapCount > 1u) ? activeDesktopHeaps[1] : nullptr;
    if (activeHeapCount <= 2u && activeHeapCount == cachedHeapCount_ &&
        hk0 == cachedHeapKey0_ && hk1 == cachedHeapKey1_) {
        boundViewHeap = cachedViewHeap_;
        boundViewHeapNumDescriptors = cachedViewHeapNumDescriptors_;
        boundSamplerHeap = cachedSamplerHeap_;
    } else {
        for (auto* heap : activeDesktopHeaps) {
            if (!heap) {
                continue;
            }
            const auto desc = heap->GetDesc();
            if ((desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0) {
                if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                    boundViewHeap = heap;
                    boundViewHeapNumDescriptors = desc.NumDescriptors;
                } else if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                    boundSamplerHeap = heap;
                }
            }
        }
        if (activeHeapCount <= 2u) {
            cachedHeapCount_ = activeHeapCount;
            cachedHeapKey0_ = hk0;
            cachedHeapKey1_ = hk1;
            if (cachedViewHeap_ != boundViewHeap) {
                cachedStrideBridge_ = nullptr;
                cachedLiveStride_ = nullptr;
            }
            cachedViewHeap_ = boundViewHeap;
            cachedViewHeapNumDescriptors_ = boundViewHeapNumDescriptors;
            cachedSamplerHeap_ = boundSamplerHeap;
        }
    }
    if (!boundViewHeap) {
        GetTranslatedComputeDispatchCounters().skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectOrMock("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
    }
    if ((plan.viewHeapLimit != 0u && plan.viewHeapLimit >= boundViewHeapNumDescriptors) ||
        (plan.rawViewsBase != 0u &&
         (plan.rawViewsBase <= (plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)) ||
          UINT64{plan.rawViewsBase} + UINT64{plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)} >=
              UINT64{boundViewHeapNumDescriptors}))) {
        GetTranslatedComputeDispatchCounters().skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectOrMock("translated-incompatible-view-heap", &counters.skippedUnresolvedTable);
    }
    std::shared_ptr<const Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>> fallbackSamplerHold;
    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (!boundSamplerHeap) {
        Microsoft::WRL::ComPtr<ID3D12Device> dev;
        if (SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
            fallbackSamplerHold = AcquireComputeFallbackSamplerHeap(dev.Get());
            if (fallbackSamplerHold && *fallbackSamplerHold) {
                fallbackSamplerHeap = fallbackSamplerHold->Get();
            }
        }
        if (!fallbackSamplerHeap) {
            GetTranslatedComputeDispatchCounters().skipHeap.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
        }
    }

    const bool anyRootBindingStaged = HasAnyStagedRootBinding();

    enum class UdFailSubcase : UINT8 {
        None = 0u,
        Const,
        TableUnbound,
        TableResolve,
        TableHeapBound,
        TableLimit,
    };
    UdFailSubcase udFailSubcase = UdFailSubcase::None;

    std::array<uint32_t, translated_shader_cache::kMaxUserDataDwords> udDwords{};
    uint32_t udCount = 0u;
    uint8_t failedUdSlot = 0u;
    const char* udFailReason = "translated-userdata-failed";
    HRESULT udTableResolveHr = S_OK;
    struct CachedTranslatedTable {
        UINT64 titleHandle = 0ull;
        UINT tableCount = 0u;
        UINT heapIndex = 0u;
        bool isSampler = false;
        uint64_t halfViewSig = 0ull;
        UINT resolvedCount = 0u;
        bool usesLease = false;
    };
    std::array<CachedTranslatedTable, 16u> cachedTables{};
    UINT cachedTableCount = 0u;
    std::array<Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>, 16u> pendingLeases{};
    UINT pendingLeaseCount = 0u;

    struct SpecialUdHelper {
        ComputeCommandRecording* self = nullptr;
        ID3D12GraphicsCommandList* desktop = nullptr;
        const ScarlettDescriptorBridge* descriptors = nullptr;
        ResolveRootGpuVaFn resolveRootVa = nullptr;
        void* resolveRootVaContext = nullptr;
        UmaRootBufferPool* umaFallbackPool = nullptr;
        ResolveTableViewTitleVaFn resolveTableViewTitleVa = nullptr;
        void* resolveTableViewTitleVaContext = nullptr;

        static bool ResolveViewAddress(
            void* raw, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept
        {
            outTitleVa = 0ull;
            auto* h = static_cast<SpecialUdHelper*>(raw);
            if (!h || !h->self || tableSlot >= h->self->stagedTables_.size() ||
                !h->self->stagedTables_[tableSlot].bound) {
                return false;
            }
            const UINT64 titleHandle = h->self->stagedTables_[tableSlot].titleHandle;
            if (titleHandle < 0x10000ull) {
                return false;
            }
            if (h->resolveTableViewTitleVa) {
                UINT64 resolvedVa = 0ull;
                if (h->resolveTableViewTitleVa(
                        h->resolveTableViewTitleVaContext, titleHandle, dwordOffset, resolvedVa)) {
                    outTitleVa = resolvedVa;
                    return true;
                }
            }
            const UINT64 descIdx = static_cast<UINT64>(dwordOffset / 8u);
            ScarlettDescriptorBridge::CpuMirrorToken tok{};
            if (!uma_root_detail::CopyUmaBytesGuarded(
                    &tok, reinterpret_cast<const void*>(titleHandle + descIdx * sizeof(tok)), sizeof(tok))) {
                return false;
            }
            uint64_t rawWords[4]{};
            std::memcpy(rawWords, &tok, sizeof(rawWords));
            if ((rawWords[0] | rawWords[1] | rawWords[2] | rawWords[3]) == 0ull) {
                outTitleVa = 0ull;
                return true;
            }
            if (tok.magic == ScarlettDescriptorBridge::kCpuMirrorTokenMagic) {
                const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                if (kind == ScarlettDescriptorBridge::kCpuMirrorKindCbv) {
                    outTitleVa = tok.cbv.titleAddr;
                    return true;
                }
                if (ScarlettDescriptorBridge::IsPendingRawToken(tok) && h->descriptors) {
                    ScarlettDescriptorBridge::CpuMirrorToken resolvedTok{};
                    ScarlettDescriptorBridge::PendingRawMaterializeResult matRes{};
                    if (h->descriptors->ResolvePendingRawTokenForExternal(tok, resolvedTok, &matRes) &&
                        matRes.ok) {
                        if (matRes.isNull) {
                            outTitleVa = 0ull;
                            return true;
                        }
                        if (matRes.isDeferredUmaTex && matRes.deferredUmaTex.titleAddr != 0ull) {
                            outTitleVa = matRes.deferredUmaTex.titleAddr;
                            return true;
                        }
                    }
                }
            }
            // Table slot is readable but does not resolve to a backed buffer view
            // (e.g. optional/null slot): return 0 so shader null guards run cleanly.
            outTitleVa = 0ull;
            return true;
        }

        static bool ResolveViewBias(
            void* raw, uint8_t rootSlot, uint32_t& outBiasBytes) noexcept
        {
            // Desktop root SRV/UAV descriptors are bound at the exact unfloored
            // gpuVirtualAddress (not 16-byte floored down), so the byte bias added
            // by translated shaders must be 0 to avoid double-offsetting.
            outBiasBytes = 0u;
            static_cast<void>(raw);
            static_cast<void>(rootSlot);
            return true;
        }

        static bool ResolveRootAddress(
            void* raw, uint8_t rootSlot, uint64_t& outTitleVa) noexcept
        {
            outTitleVa = 0ull;
            auto* h = static_cast<SpecialUdHelper*>(raw);
            if (!h || !h->self || rootSlot >= h->self->stagedRootDescriptors_.size() ||
                !h->self->stagedRootDescriptors_[rootSlot].bound) {
                return false;
            }
            outTitleVa = h->self->stagedRootDescriptors_[rootSlot].titleVa;
            return true;
        }
    };
    SpecialUdHelper specialHelper{
        this, desktop, descriptors, resolveRootVa, resolveRootVaContext,
        umaFallbackPool, resolveTableViewTitleVa, resolveTableViewTitleVaContext};
    translated_shader_cache::SpecialUserDataContext specialCtx{};
    specialCtx.context = &specialHelper;
    specialCtx.resolveViewAddress = &SpecialUdHelper::ResolveViewAddress;
    specialCtx.resolveViewBias = &SpecialUdHelper::ResolveViewBias;
    specialCtx.resolveRootAddress = &SpecialUdHelper::ResolveRootAddress;
    specialCtx.dispatchThreadsX =
        (exec.isIndirect || !exec.convertedThreadDimensions) ? 0u : exec.rawThreadsX;
    specialCtx.bvhEmpty = d3d12_internal::binding_detail::IsBvhEmptyForActiveComputeList(desktop);

    const bool planHasHalfViews =
        (((plan.featureMask | plan.cs.featureMask) & translated_shader_cache::kFeatHalfViews) != 0u) ||
        plan.cs.HasHalfViews();
    bool halfViewsPreValid = true;
    if (planHasHalfViews) {
        if (!plan.cs.HasHalfViews()) {
            halfViewsPreValid = false;
            udFailSubcase = UdFailSubcase::TableResolve;
            udTableResolveHr = E_INVALIDARG;
            udFailReason = "translated-half-views-missing-metadata";
        } else {
            constexpr UINT kMaxHalfViewSpan = 4096u;
            for (const auto& place : plan.cs.halfViews) {
                if (!place.IsDescriptorSlotAligned()) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unaligned-place";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                bool inUserDataTable = false;
                for (const auto& u : plan.cs.userData) {
                    if (u.rootKind == translated_shader_cache::kRootKindTable &&
                        u.slot == place.rootSlot) {
                        inUserDataTable = true;
                        break;
                    }
                }
                bool isRootDesc = false;
                for (const auto& rd : plan.rootDescriptors) {
                    if (rd.titleSlot == place.rootSlot) {
                        isRootDesc = true;
                        break;
                    }
                }
                const uint32_t relIdx = place.DescriptorIndex();
                if (place.rootSlot >= translated_shader_cache::kMinSyntheticRootSlot ||
                    place.rootSlot >= stagedTables_.size() ||
                    !inUserDataTable || isRootDesc ||
                    (activeRootEntry_ && !activeRootEntry_->AcceptsDescriptorTable(place.rootSlot))) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unsupported-slot";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                if (relIdx == UINT32_MAX || relIdx + 1u > kMaxHalfViewSpan ||
                    (plan.viewHeapLimit != 0u && relIdx >= plan.viewHeapLimit)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableLimit;
                    udFailReason = "translated-half-views-slot-oob";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                if (!stagedTables_[place.rootSlot].bound ||
                    stagedTables_[place.rootSlot].titleHandle == 0ull) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableUnbound;
                    udFailReason = "translated-half-views-table-unbound";
                    failedUdSlot = place.rootSlot;
                    break;
                }
            }
        }
    }

    const bool udOk = halfViewsPreValid && translated_shader_cache::FillTranslatedUserDataDwords(
        plan.cs,
        [&](uint8_t titleSlot, uint32_t dwordIdx, uint32_t& outVal) noexcept -> bool {
            if (dwordIdx >= StagedRootConstants::kMaxDwordsPerParam) {
                udFailSubcase = UdFailSubcase::Const;
                return false;
            }
            const UINT32* ptr = nullptr;
            UINT stagedCount = 0u;
            if (stagedConstants_.TryGetPadded(titleSlot, ptr, stagedCount) && ptr) {
                outVal = (dwordIdx < stagedCount) ? ptr[dwordIdx] : 0u;
                return true;
            }
            if (anyRootBindingStaged &&
                activeRootEntry_ &&
                titleSlot < activeRootEntry_->params.size() &&
                activeRootEntry_->params[titleSlot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                dwordIdx < activeRootEntry_->params[titleSlot].num32BitValues) {
                outVal = 0u;
                return true;
            }
            udFailSubcase = UdFailSubcase::Const;
            return false;
        },
        [&](uint8_t titleSlot, uint32_t& outHeapIndex, bool& outIsSampler) noexcept -> bool {
            if (titleSlot >= stagedTables_.size() || !stagedTables_[titleSlot].bound || !descriptors) {
                udFailSubcase = UdFailSubcase::TableUnbound;
                return false;
            }
            const UINT64 titleHandle = stagedTables_[titleSlot].titleHandle;
            const bool boundedTable = activeRootEntry_ &&
                activeRootEntry_->AcceptsDescriptorTable(titleSlot) &&
                !activeRootEntry_->params[titleSlot].tableHasUnboundedRange &&
                activeRootEntry_->params[titleSlot].tableDescriptorCount != 0u;
            const bool rootHasCbv = activeRootEntry_ &&
                activeRootEntry_->TableHasCbvRange(titleSlot);
            const auto shaderSpan = plan.cs.TableSpan(titleSlot);
            constexpr UINT kMaxBoundedFullSpan = 4096u;
            const UINT rawBoundedCount = boundedTable
                ? activeRootEntry_->params[titleSlot].tableDescriptorCount
                : 0u;
            std::array<uint32_t, 64u> halfViewSlots{};
            uint32_t halfViewCount = 0u;
            uint32_t halfRequiredSpan = 0u;
            uint32_t halfUnalignedCount = 0u;
            if (planHasHalfViews) {
                if (!pc_compat::CollectHalfViewRelativeSlotsForTable(
                        plan.cs.halfViews, titleSlot, 0u,
                        halfViewSlots.data(), static_cast<uint32_t>(halfViewSlots.size()),
                        halfViewCount, &halfRequiredSpan, &halfUnalignedCount) ||
                    halfUnalignedCount != 0u) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    return false;
                }
            }
            const std::span<const uint32_t> halfViewRelSlots(halfViewSlots.data(), halfViewCount);
            const bool slotHasHalfViews = !halfViewRelSlots.empty();
            if (slotHasHalfViews && (halfRequiredSpan == 0u || halfRequiredSpan > kMaxBoundedFullSpan)) {
                udFailSubcase = UdFailSubcase::TableResolve;
                udTableResolveHr = E_INVALIDARG;
                return false;
            }
            const uint64_t halfViewSig = pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots);
            UINT tableCount = 0u;
            if (shaderSpan.descriptors != 0u) {
                tableCount = (std::min)(shaderSpan.descriptors, kMaxBoundedFullSpan);
            } else if (boundedTable) {
                tableCount = (std::min)(rawBoundedCount, kMaxBoundedFullSpan);
            } else {
                tableCount = activeRootEntry_
                    ? activeRootEntry_->EstimateTableDescriptorCount(titleSlot, 64u, kMaxBoundedFullSpan)
                    : 64u;
            }
            if (slotHasHalfViews) {
                tableCount = (std::max)(tableCount, halfRequiredSpan);
            }
            for (UINT c = 0u; c < cachedTableCount; ++c) {
                if (cachedTables[c].titleHandle == titleHandle &&
                    cachedTables[c].tableCount == tableCount &&
                    cachedTables[c].halfViewSig == halfViewSig) {
                    outHeapIndex = cachedTables[c].heapIndex;
                    outIsSampler = cachedTables[c].isSampler;
                    return true;
                }
            }
            D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{};
            ID3D12DescriptorHeap* visibleHeap = nullptr;
            UINT heapIdx = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease> lease;
            const bool requireCbvSnapshot = shaderSpan.descriptors != 0u
                ? shaderSpan.hasCbv : rootHasCbv;
            const bool reqFullSpan =
                slotHasHalfViews ||
                (shaderSpan.descriptors != 0u && shaderSpan.descriptors <= kMaxBoundedFullSpan) ||
                (boundedTable && rawBoundedCount <= kMaxBoundedFullSpan);
            UINT resolvedCount = tableCount;
            udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                titleHandle, resolvedCount, gpuHandle,
                &visibleHeap, &heapIdx, &heapType, &lease,
                reqFullSpan, requireCbvSnapshot, halfViewRelSlots);
            if (udTableResolveHr == E_OUTOFMEMORY) {
                NotifyBridgeLeaseOom(descriptors);
                udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                    titleHandle, resolvedCount, gpuHandle,
                    &visibleHeap, &heapIdx, &heapType, &lease,
                    reqFullSpan, requireCbvSnapshot, halfViewRelSlots);
            }
            if (udTableResolveHr == E_OUTOFMEMORY && !reqFullSpan) {
                static constexpr UINT kStepDownCounts[] = {256u, 64u};
                for (const UINT stepCount : kStepDownCounts) {
                    if (stepCount >= resolvedCount) {
                        continue;
                    }
                    const HRESULT retryHr = descriptors->ResolveGpuTableForTranslated(
                        titleHandle, stepCount, gpuHandle,
                        &visibleHeap, &heapIdx, &heapType, &lease,
                        false, requireCbvSnapshot, halfViewRelSlots);
                    if (SUCCEEDED(retryHr) && visibleHeap) {
                        udTableResolveHr = retryHr;
                        resolvedCount = stepCount;
                        break;
                    }
                    udTableResolveHr = retryHr;
                    if (retryHr != E_OUTOFMEMORY) {
                        break;
                    }
                }
            }
            if (FAILED(udTableResolveHr) || !visibleHeap) {
                udFailSubcase = UdFailSubcase::TableResolve;
                return false;
            }
            const bool bound = std::find(
                activeDesktopHeaps.begin(), activeDesktopHeaps.end(), visibleHeap) != activeDesktopHeaps.end();
            if (!bound) {
                udFailSubcase = UdFailSubcase::TableHeapBound;
                return false;
            }
            if ((heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                 heapType != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ||
                (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                 plan.viewHeapLimit != 0u && heapIdx >= plan.viewHeapLimit)) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            if (slotHasHalfViews) {
                if (heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
                D3D12_CPU_DESCRIPTOR_HANDLE staging{};
                const bool coversHalfViews = lease ? lease->Count() >= halfRequiredSpan :
                    descriptors->TryResolveGpuToStagingCpu(titleHandle, halfRequiredSpan, staging);
                if (resolvedCount < halfRequiredSpan || !coversHalfViews) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    return false;
                }
                if (plan.viewHeapLimit != 0u &&
                    UINT64{heapIdx} + UINT64{halfRequiredSpan} > UINT64{plan.viewHeapLimit}) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
            }
            if (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && refreshTableUmaBuffers) {
                refreshTableUmaBuffers(
                    refreshTableUmaBuffersContext, descriptors, titleHandle, resolvedCount);
            }
            const bool usesLease = lease != nullptr;
            if (lease) {
                if (pendingLeaseCount >= pendingLeases.size()) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_OUTOFMEMORY;
                    return false;
                }
                pendingLeases[pendingLeaseCount++] = std::move(lease);
            }
            outHeapIndex = heapIdx;
            outIsSampler = (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            if (cachedTableCount < cachedTables.size()) {
                cachedTables[cachedTableCount++] =
                    CachedTranslatedTable{titleHandle, tableCount, heapIdx, outIsSampler,
                                          halfViewSig, resolvedCount, usesLease};
            }
            return true;
        },
        udDwords, udCount, &failedUdSlot, &udFailReason, &specialCtx);
    if (!udOk) {
        auto& translated = GetTranslatedComputeDispatchCounters();
        translated.skipUserData.fetch_add(1ull, std::memory_order_relaxed);
        switch (udFailSubcase) {
        case UdFailSubcase::Const:
            translated.skipUdConst.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableUnbound:
            translated.skipUdTableUnbound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableResolve: {
            const auto sample = translated.skipUdTableResolve.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if ((sample <= 16ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                pc_compat::Trace(
                    "[pc_compat][translated-compute] table-resolve sample=%llu slot=%u handle=0x%llX hr=0x%08lX",
                    static_cast<unsigned long long>(sample), static_cast<UINT>(failedUdSlot),
                    static_cast<unsigned long long>(stagedTables_[failedUdSlot].titleHandle),
                    static_cast<DWORD>(udTableResolveHr));
                for (auto* heap : activeDesktopHeaps) {
                    if (!heap) {
                        continue;
                    }
                    const auto desc = heap->GetDesc();
                    if ((desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0) {
                        continue;
                    }
                    pc_compat::Trace(
                        "[pc_compat][translated-compute] table-heap sample=%llu type=%u count=%u cpu=0x%llX gpu=0x%llX",
                        static_cast<unsigned long long>(sample), static_cast<UINT>(desc.Type), desc.NumDescriptors,
                        static_cast<unsigned long long>(heap->GetCPUDescriptorHandleForHeapStart().ptr),
                        static_cast<unsigned long long>(heap->GetGPUDescriptorHandleForHeapStart().ptr));
                }
            }
            break;
        }
        case UdFailSubcase::TableHeapBound:
            translated.skipUdTableHeapBound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableLimit:
            translated.skipUdTableLimit.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::None:
            break;
        }
        return rejectOrMock(udFailReason, &counters.skippedUnresolvedTable, failedUdSlot);
    }

    if (plan.rootDescriptors.size() > kMaxRootTables) {
        return rejectOrMock("translated-too-many-root-descs", &counters.skippedMissingRootOrMismatch);
    }
    std::array<ResolvedRootGpuVa, kMaxRootTables> resolvedVas{};
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.titleSlot >= translated_shader_cache::kMinSyntheticRootSlot ||
            rd.titleSlot >= stagedRootDescriptors_.size()) {
            GetTranslatedComputeDispatchCounters().skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-unsupported-root-slot", &counters.skippedExtendedDisabled,
                                rd.titleSlot, rd.paramType, 0ull);
        }
        const auto& staged = stagedRootDescriptors_[rd.titleSlot];
        if (!staged.bound || staged.type != rd.paramType) {
            GetTranslatedComputeDispatchCounters().skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-unbound-root-desc", &counters.skippedUnboundParam,
                                rd.titleSlot, rd.paramType, 0ull);
        }
        if (staged.titleVa == 0ull) {
            GetTranslatedComputeDispatchCounters().skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-null-root-va", &counters.skippedUnbackedRootVa,
                                rd.titleSlot, rd.paramType, 0ull);
        }
        if (!resolveRootVa && !umaFallbackPool) {
            return rejectOrMock("translated-missing-root-resolver", &counters.skippedUnbackedRootVa,
                                rd.titleSlot, rd.paramType, staged.titleVa);
        }
        ResolvedRootGpuVa resolved{};
        bool resolvedOk = false;
        if (resolveRootVa) {
            resolvedOk = resolveRootVa(resolveRootVaContext, staged.titleVa, rd.paramType, resolved);
        }
        const auto isCompat = [](const ResolvedRootGpuVa& r, D3D12_ROOT_PARAMETER_TYPE ptype) noexcept -> bool {
            if (!r.resource || r.gpuVirtualAddress == 0ull ||
                r.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || r.remainingBytes == 0ull) {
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
        if ((!resolvedOk || !isCompat(resolved, rd.paramType)) &&
            umaFallbackPool &&
            (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            ResolvedRootGpuVa umaRes{};
            if (SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) && device &&
                umaFallbackPool->Resolve(device.Get(), staged.titleVa, rd.paramType, umaRes)) {
                resolved = std::move(umaRes);
                resolvedOk = true;
            }
        }
        if (!resolvedOk || !isCompat(resolved, rd.paramType)) {
            GetTranslatedComputeDispatchCounters().skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-unbacked-root-va", &counters.skippedUnbackedRootVa,
                                rd.titleSlot, rd.paramType, staged.titleVa);
        }
        resolvedVas[i] = std::move(resolved);
    }

    if (descriptors && boundViewHeap &&
        (plan.cs.featureMask & translated_shader_cache::kFeatDirectHeap) != 0u &&
        descriptors->HasAnyShaderVisiblePendingRawDirty()) {
        // Only bindless compute shaders (kFeatDirectHeap) dynamically index
        // ResourceDescriptorHeap[computed_idx] outside bound descriptor tables.
        (void)descriptors->MaterializeDirtyForVisibleHeap(boundViewHeap);
    }

    D3D12_GPU_VIRTUAL_ADDRESS strideVa = 0ull;
    if (plan.strides.Required()) {
        ID3D12Resource* liveStride = nullptr;
        if (descriptors && boundViewHeap) {
            if (cachedStrideBridge_ == descriptors && cachedLiveStride_ != nullptr) {
                liveStride = cachedLiveStride_;
            } else {
                liveStride = descriptors->AcquireLiveStrideBufferForNativeHeap(boundViewHeap);
                if (liveStride) {
                    cachedStrideBridge_ = descriptors;
                    cachedLiveStride_ = liveStride;
                }
            }
        }
        ID3D12Resource* chosenStride = liveStride
            ? liveStride
            : (plan.zeroStrideBuffer ? plan.zeroStrideBuffer->Get() : nullptr);
        if (!chosenStride) {
            GetTranslatedComputeDispatchCounters().skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        strideVa = chosenStride->GetGPUVirtualAddress();
        if (!strideVa || !RetainObject(chosenStride)) {
            GetTranslatedComputeDispatchCounters().skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
    }
    for (auto* heap : activeDesktopHeaps) {
        if (!RetainObject(heap)) {
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain-heap"};
        }
    }
    if (fallbackSamplerHeap && !RetainObject(fallbackSamplerHeap)) {
        return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain-heap"};
    }
    if (!RetainObject(activePso_->pipeline.Get()) || !RetainObject(activePso_->translatedRoot.Get())) {
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
    }
    if (exec.isIndirect) {
        if (!RetainObject(exec.cmdSig) ||
            !RetainObject(exec.argBuffer) ||
            (exec.countBuffer && !RetainObject(exec.countBuffer))) {
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        }
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        if (resolvedVas[i].resource && !RetainObject(resolvedVas[i].resource.Get())) {
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        }
    }

    // Fail closed on simultaneous UMA read(SRV/CBV)+UAV aliasing in the translated path to
    // avoid state hazard; otherwise issue clean UMA transitions and restore to COMMON.
    std::array<ID3D12Resource*, kMaxRootTables> restoreResources{};
    UINT restoreCount = 0u;
    const size_t leasesBefore = dynamicTableLeases_.size();
    if (pendingLeaseCount > 0u) {
        try {
            dynamicTableLeases_.reserve(leasesBefore + pendingLeaseCount);
            for (UINT i = 0u; i < pendingLeaseCount; ++i) {
                dynamicTableLeases_.push_back(std::move(pendingLeases[i]));
            }
        } catch (const std::bad_alloc&) {
            dynamicTableLeases_.resize(leasesBefore);
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        }
    }
    bool aliasConflict = false;
    if (!PrepareTranslatedUmaPoolBarriers(
            desktop, plan.rootDescriptors,
            std::span<const ResolvedRootGpuVa>(resolvedVas.data(), plan.rootDescriptors.size()),
            restoreResources, restoreCount, aliasConflict)) {
        dynamicTableLeases_.resize(leasesBefore);
        if (aliasConflict) {
            GetTranslatedComputeDispatchCounters().skipAlias.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-uma-srv-uav-alias", &counters.skippedUnbackedRootVa);
        }
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
    }

    std::array<ScarlettDescriptorBridge::UavShadowEntry, 32u> syncedLeaseShadows{};
    UINT syncedLeaseShadowCount = 0u;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> uavShadowKeepAlive;
    if (descriptors && (pendingLeaseCount > 0u || cachedTableCount > 0u)) {
        const bool isComputeQueueList = (desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
        auto preSyncOne = [&](const ScarlettDescriptorBridge::UavShadowEntry& entry) noexcept {
            ID3D12Resource* const shadowRes = entry.shadowResource.Get();
            ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
            if (!shadowRes || !srcRes || shadowRes == srcRes ||
                syncedLeaseShadowCount >= syncedLeaseShadows.size()) {
                return;
            }
            if (isComputeQueueList) {
                const D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
                if (entry.isDepthStencil ||
                    (srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                    srcDesc.SampleDesc.Count > 1u) {
                    return;
                }
            }
            for (UINT k = 0u; k < syncedLeaseShadowCount; ++k) {
                if (IsSameComputeShadowCopy(syncedLeaseShadows[k], entry)) {
                    return;
                }
            }
            if (RecordComputeShadowCopy(
                    *descriptors, desktop, entry, UmaPoolStateBeforeCopy(srcRes), true, uavShadowKeepAlive)) {
                syncedLeaseShadows[syncedLeaseShadowCount++] = entry;
            }
        };
        for (UINT li = 0u; li < pendingLeaseCount; ++li) {
            const auto& leaseRef = dynamicTableLeases_[leasesBefore + li];
            if (!leaseRef) {
                continue;
            }
            for (const auto& entry : leaseRef->UavShadows()) {
                preSyncOne(entry);
            }
        }
        thread_local std::vector<ScarlettDescriptorBridge::UavShadowEntry> s_compDirectShadows;
        for (UINT ci = 0u; ci < cachedTableCount; ++ci) {
            const auto& table = cachedTables[ci];
            if (table.isSampler || table.usesLease || table.titleHandle == 0ull ||
                table.resolvedCount == 0u) {
                continue;
            }
            if (descriptors->CollectUavShadowsForGpuRange(
                    D3D12_GPU_DESCRIPTOR_HANDLE{table.titleHandle},
                    table.resolvedCount, s_compDirectShadows) > 0u) {
                for (const auto& entry : s_compDirectShadows) {
                    preSyncOne(entry);
                }
            }
            s_compDirectShadows.clear();
        }
    }

    if (fallbackSamplerHeap) {
        ID3D12DescriptorHeap* const bindHeaps[2] = {boundViewHeap, fallbackSamplerHeap};
        desktop->SetDescriptorHeaps(2u, bindHeaps);
    }
    desktop->SetComputeRootSignature(activePso_->translatedRoot.Get());
    desktop->SetPipelineState(activePso_->pipeline.Get());
    desktop->SetComputeRoot32BitConstants(plan.cs.desktopUserDataParamIndex, udCount, udDwords.data(), 0u);
    if (plan.strides.slotStridesParamIndex != UINT_MAX) {
        desktop->SetComputeRootShaderResourceView(plan.strides.slotStridesParamIndex, strideVa);
    }
    if (plan.strides.slotTableStridesParamIndex != UINT_MAX) {
        desktop->SetComputeRootShaderResourceView(plan.strides.slotTableStridesParamIndex, strideVa);
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
            desktop->SetComputeRootConstantBufferView(rd.desktopParamIndex, resolvedVas[i].gpuVirtualAddress);
        } else if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            desktop->SetComputeRootShaderResourceView(rd.desktopParamIndex, resolvedVas[i].gpuVirtualAddress);
        } else if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            desktop->SetComputeRootUnorderedAccessView(rd.desktopParamIndex, resolvedVas[i].gpuVirtualAddress);
        }
    }
    if (exec.isIndirect) {
        desktop->ExecuteIndirect(
            exec.cmdSig, exec.maxCount,
            exec.argBuffer, exec.argOffset,
            exec.countBuffer, exec.countOffset);
    } else {
        desktop->Dispatch(dispatchGroupsX, dispatchGroupsY, dispatchGroupsZ);
    }

    const auto access = ClassifyComputeResourceAccess(plan, activePso_->psv0);
    bool hasUnscannedViewTable = false;
    for (UINT c = 0u; c < cachedTableCount; ++c) {
        if (!cachedTables[c].isSampler) {
            hasUnscannedViewTable = true;
            break;
        }
    }
    const bool needsGlobalUavBarrier =
        access.NeedsGlobalBarrier(exec.isIndirect, hasUnscannedViewTable, false);
    if (needsGlobalUavBarrier) {
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = nullptr;
        desktop->ResourceBarrier(1u, &uavBarrier);
    } else {
        std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables> postUavBarriers{};
        UINT postUavCount = 0u;
        for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
            if (plan.rootDescriptors[i].paramType != D3D12_ROOT_PARAMETER_TYPE_UAV) {
                continue;
            }
            ID3D12Resource* const uavRes = resolvedVas[i].resource.Get();
            if (!uavRes) {
                continue;
            }
            bool dup = false;
            for (UINT j = 0u; j < postUavCount; ++j) {
                if (postUavBarriers[j].UAV.pResource == uavRes) {
                    dup = true;
                    break;
                }
            }
            if (!dup && postUavCount < postUavBarriers.size()) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                b.UAV.pResource = uavRes;
                postUavBarriers[postUavCount++] = b;
            }
        }
        if (postUavCount > 0u) {
            desktop->ResourceBarrier(postUavCount, postUavBarriers.data());
        }
    }
    if (syncedLeaseShadowCount > 0u && descriptors) {
        for (UINT k = 0u; k < syncedLeaseShadowCount; ++k) {
            const auto& entry = syncedLeaseShadows[k];
            if (!entry.readOnly && RecordComputeShadowCopy(
                    *descriptors, desktop, entry, UmaPoolStateBeforeCopy(entry.sourceNativeResource.Get()),
                    false, uavShadowKeepAlive)) {
                srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(
                    entry.sourceNativeResource.Get());
            }
        }
    }
    for (const auto& res : uavShadowKeepAlive) {
        (void)RetainObject(res.Get());
    }

    RestoreTranslatedUmaPoolBarriers(desktop, restoreResources, restoreCount);

    lastDesktopPso_ = activePso_->pipeline.Get();
    lastDesktopRoot_ = activePso_->translatedRoot.Get();
    rootNeedsRebind_ = true;
    ++desktopStateEpoch_;
    desktopSlotBoundDummy_ = {};
    lastDesktopRootGpuVas_ = {};
    counters.nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
    const char* const okReason = exec.isIndirect
        ? "translated-indirect-dispatch"
        : (plan.strides.Required() ? "zero-stride-fallback" : "translated-cache-dispatch");
    trace(true, okReason);
    return {DispatchOutcome::RecordedNative, S_OK, okReason,
            UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull, false, false,
            dispatchGroupsX, dispatchGroupsY, dispatchGroupsZ, exec.convertedThreadDimensions};
}

bool ComputeCommandRecording::MatchesShaderHash(
    const ComputePipelineRegistry::Entry& pso,
    const std::array<unsigned char, 16>& expected) noexcept
{
    return pso.hasHash && std::memcmp(pso.shaderHash.data(), expected.data(), 16u) == 0;
}

ComputeCommandRecording::ParamUsagePolicy ComputeCommandRecording::ClassifyParamUsagePolicy(
    UINT paramIndex,
    const RootSignatureCatalog::ParamInfo& param,
    UINT64& outFallbackTitleVa) const noexcept
{
    outFallbackTitleVa = 0ull;
    if (!activePso_) {
        return ParamUsagePolicy::Required;
    }
    const auto& pso = *activePso_;

    // 1. BvhDecompressHeader (hash 8d094a0c...): RTS0 is [0]C32 [1]UAV(u0) [2]UAV(u1) [3]SRV(t0).
    //    Shader only reads/writes u0, u1, b0; param[3] (SRV t0) is unused.
    static constexpr std::array<unsigned char, 16> kHashBvhDecompressHeader = {
        0x8D, 0x09, 0x4A, 0x0C, 0x69, 0x88, 0xEB, 0x70, 0x94, 0x4D, 0x24, 0x09, 0x03, 0xA2, 0x01, 0x59};
    if (MatchesShaderHash(pso, kHashBvhDecompressHeader)) {
        if (paramIndex == 3u && param.type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            return ParamUsagePolicy::UnusedUnreferenced;
        }
        return ParamUsagePolicy::Required;
    }
    if (!pso.hasHash) {
        return ParamUsagePolicy::Required;
    }

    // 3. 46_ResetCounterValues & 43_ResetToIndexBuffer: RTS0 is [0]SRV(t0) [1]UAV(u0) [2]C32(b0x16).
    //    param[0] (SRV t0) is unused by both kernels.
    static constexpr std::array<unsigned char, 16> kHashResetCounterValues = {
        0x17, 0xC0, 0x2F, 0xF5, 0x78, 0x7F, 0x24, 0x0B, 0xA5, 0x73, 0x2D, 0xA5, 0x59, 0x61, 0x9E, 0x5E};
    static constexpr std::array<unsigned char, 16> kHashResetToIndexBuffer = {
        0x96, 0xB4, 0x67, 0x39, 0xD7, 0x74, 0xB1, 0x74, 0xA2, 0x68, 0xB1, 0xF5, 0x2D, 0x1C, 0xA4, 0x98};
    if (MatchesShaderHash(pso, kHashResetCounterValues) ||
        MatchesShaderHash(pso, kHashResetToIndexBuffer)) {
        if (paramIndex == 0u && param.type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            return ParamUsagePolicy::UnusedUnreferenced;
        }
        return ParamUsagePolicy::Required;
    }

    // 4. 28_RadixReset: RTS0 is [0..5]UAV(u0..u5) [6]C32(b0x3). Only u0 and b0 are used.
    static constexpr std::array<unsigned char, 16> kHashRadixReset = {
        0xCC, 0xAD, 0x53, 0x70, 0x5E, 0x37, 0x2C, 0x25, 0x65, 0x68, 0x15, 0x4E, 0x6F, 0xF1, 0xF2, 0xD9};
    if (MatchesShaderHash(pso, kHashRadixReset)) {
        if (paramIndex >= 1u && paramIndex <= 5u && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            return ParamUsagePolicy::UnusedUnreferenced;
        }
        return ParamUsagePolicy::Required;
    }

    // 5. 29_RadixCount: RTS0 is [0..5]UAV(u0..u5) [6]C32(b0x3). Only u0, u1, and b0 are used.
    static constexpr std::array<unsigned char, 16> kHashRadixCount = {
        0xC3, 0x35, 0xC0, 0x6B, 0xA2, 0x88, 0xF4, 0x7D, 0xE7, 0x8E, 0x97, 0xB9, 0x1F, 0x42, 0xFB, 0x50};
    if (MatchesShaderHash(pso, kHashRadixCount)) {
        if (paramIndex >= 2u && paramIndex <= 5u && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            return ParamUsagePolicy::UnusedUnreferenced;
        }
        return ParamUsagePolicy::Required;
    }

    // 6. 08_ResetKDOP: RTS0 is [0]UAV(u0) [1]UAV(u1) [2]C32(b0x6). Only u0 and b0 are used.
    static constexpr std::array<unsigned char, 16> kHashResetKdop = {
        0x22, 0x2E, 0x9B, 0xAF, 0xAA, 0xA4, 0xCD, 0x58, 0x99, 0x98, 0xA7, 0xCA, 0x36, 0xA0, 0x25, 0xBD};
    if (MatchesShaderHash(pso, kHashResetKdop)) {
        if (paramIndex == 1u && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            return ParamUsagePolicy::UnusedUnreferenced;
        }
        return ParamUsagePolicy::Required;
    }

    // 7. 23_LoadProceduralGeometry: RTS0 is [0..4]UAV(u0..u4) [5..7]SRV(t0..t2) [8]C32(b0x14).
    //    u2..u3 and t1..t2 are unused; u1 (CentroidBox) is written only when vaCentroidBox (b0[4..5]) != 0.
    static constexpr std::array<unsigned char, 16> kHashLoadProceduralGeometry = {
        0x24, 0x97, 0x21, 0xD1, 0xC9, 0xB7, 0x31, 0x1F, 0xAC, 0xE7, 0x12, 0xFD, 0xDD, 0x29, 0x22, 0x22};
    if (MatchesShaderHash(pso, kHashLoadProceduralGeometry)) {
        if (((paramIndex == 2u || paramIndex == 3u) && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) ||
            ((paramIndex == 6u || paramIndex == 7u) && param.type == D3D12_ROOT_PARAMETER_TYPE_SRV)) {
            return ParamUsagePolicy::UnusedUnreferenced;
        }
        if (paramIndex == 1u && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            if (stagedConstants_.TryGetPadded(8u, b0, b0Count) && b0) {
                static_cast<void>(b0Count);
                const UINT64 vaCentroidBox =
                    (static_cast<UINT64>(b0[5]) << 32u) | static_cast<UINT64>(b0[4]);
                if (vaCentroidBox == 0ull) {
                    return ParamUsagePolicy::OptionalInactive;
                }
                outFallbackTitleVa = vaCentroidBox;
            }
        }
        return ParamUsagePolicy::Required;
    }

    return ParamUsagePolicy::Required;
}

bool ComputeCommandRecording::ValidateKnownKernelRootBufferBounds(
    UINT paramCount,
    const std::array<ResolvedRootGpuVa, kMaxRootTables>& resolvedRootVas,
    const std::array<ParamUsagePolicy, kMaxRootTables>& paramPolicies,
    const std::array<bool, kMaxRootTables>& useDummyForParam,
    UINT gx,
    UINT& outFailedParam) const noexcept
{
    outFailedParam = UINT_MAX;
    if (!activePso_ || !activeRootEntry_) {
        return true;
    }
    const auto& pso = *activePso_;
    auto checkParamBytes = [&](UINT paramIndex, UINT64 minBytes) noexcept -> bool {
        if (minBytes == 0ull || paramIndex >= paramCount) {
            return true;
        }
        if (paramPolicies[paramIndex] != ParamUsagePolicy::Required || useDummyForParam[paramIndex]) {
            return true;
        }
        if (resolvedRootVas[paramIndex].remainingBytes < minBytes) {
            outFailedParam = paramIndex;
            return false;
        }
        return true;
    };

    // 1. BvhDecompressHeader: [0]C32(b0x1) [1]UAV(u0) [2]UAV(u1) [3]SRV(unused)
    static constexpr std::array<unsigned char, 16> kHashBvhDecompressHeader = {
        0x8D, 0x09, 0x4A, 0x0C, 0x69, 0x88, 0xEB, 0x70, 0x94, 0x4D, 0x24, 0x09, 0x03, 0xA2, 0x01, 0x59};
    if (MatchesShaderHash(pso, kHashBvhDecompressHeader)) {
        const UINT32* b0 = nullptr;
        UINT b0Count = 0u;
        UINT64 minBytes = 64ull;
        if (stagedConstants_.TryGetPadded(0u, b0, b0Count) && b0 && b0Count >= 1u) {
            const UINT64 copyBytes = static_cast<UINT64>(b0[0]) * 16ull;
            if (copyBytes > minBytes) {
                minBytes = copyBytes;
            }
        }
        return checkParamBytes(1u, minBytes) && checkParamBytes(2u, minBytes);
    }

    if (!pso.hasHash) {
        return true;
    }

    // 3. 46_ResetCounterValues & 43_ResetToIndexBuffer: [0]SRV(unused) [1]UAV(u0) [2]C32(b0x16)
    static constexpr std::array<unsigned char, 16> kHashResetCounterValues = {
        0x17, 0xC0, 0x2F, 0xF5, 0x78, 0x7F, 0x24, 0x0B, 0xA5, 0x73, 0x2D, 0xA5, 0x59, 0x61, 0x9E, 0x5E};
    static constexpr std::array<unsigned char, 16> kHashResetToIndexBuffer = {
        0x96, 0xB4, 0x67, 0x39, 0xD7, 0x74, 0xB1, 0x74, 0xA2, 0x68, 0xB1, 0xF5, 0x2D, 0x1C, 0xA4, 0x98};
    if (MatchesShaderHash(pso, kHashResetCounterValues) ||
        MatchesShaderHash(pso, kHashResetToIndexBuffer)) {
        const UINT32* b0 = nullptr;
        UINT b0Count = 0u;
        if (stagedConstants_.TryGetPadded(2u, b0, b0Count) && b0 && b0Count >= 2u) {
            const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[1]));
            return checkParamBytes(1u, active * 16ull);
        }
        return true;
    }

    // 4. 42_CopyCounters: [0]SRV(t0) [1]UAV(u0) [2]C32(b0x16)
    static constexpr std::array<unsigned char, 16> kHashCopyCounters = {
        0xB2, 0x34, 0xDF, 0x8A, 0x04, 0x94, 0x52, 0x4A, 0xDF, 0x3D, 0x1B, 0xD0, 0x5E, 0x9D, 0x88, 0x77};
    if (MatchesShaderHash(pso, kHashCopyCounters)) {
        const UINT32* b0 = nullptr;
        UINT b0Count = 0u;
        if (stagedConstants_.TryGetPadded(2u, b0, b0Count) && b0 && b0Count >= 2u) {
            const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[1]));
            const UINT64 need = active * 16ull;
            return checkParamBytes(0u, need) && checkParamBytes(1u, need);
        }
        return true;
    }

    // 5. 44_CopyForBVHUpdate ([0]SRV [1]UAV [2]C32) & 01_CopyAndCompactBVH ([0]UAV [1]UAV [2]C32)
    static constexpr std::array<unsigned char, 16> kHashCopyForBvhUpdate = {
        0x12, 0x8F, 0x28, 0x02, 0xE5, 0xEF, 0x65, 0x89, 0x46, 0x50, 0x6E, 0x74, 0xF1, 0x21, 0xD2, 0xAA};
    static constexpr std::array<unsigned char, 16> kHashCopyAndCompactBvh = {
        0xE5, 0x08, 0x6C, 0xC4, 0x3E, 0x9E, 0x0C, 0x82, 0x6A, 0xCA, 0xE2, 0xDD, 0xF4, 0x8C, 0x53, 0x16};
    if (MatchesShaderHash(pso, kHashCopyForBvhUpdate) ||
        MatchesShaderHash(pso, kHashCopyAndCompactBvh)) {
        const UINT32* b0 = nullptr;
        UINT b0Count = 0u;
        if (!stagedConstants_.TryGetPadded(2u, b0, b0Count) || !b0 || b0Count < 1u || b0[0] == 0u) {
            outFailedParam = 2u;
            return false;
        }
        return checkParamBytes(0u, 64ull) && checkParamBytes(1u, 64ull);
    }

    // 6. 28_RadixReset: [0]UAV(u0) [1..5]UAV(unused) [6]C32(b0x3)
    static constexpr std::array<unsigned char, 16> kHashRadixReset = {
        0xCC, 0xAD, 0x53, 0x70, 0x5E, 0x37, 0x2C, 0x25, 0x65, 0x68, 0x15, 0x4E, 0x6F, 0xF1, 0xF2, 0xD9};
    if (MatchesShaderHash(pso, kHashRadixReset)) {
        const UINT32* b0 = nullptr;
        UINT b0Count = 0u;
        if (stagedConstants_.TryGetPadded(6u, b0, b0Count) && b0 && b0Count >= 1u) {
            const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[0]));
            return checkParamBytes(0u, active * 16ull);
        }
        return true;
    }

    // 7. 29_RadixCount: [0]UAV(InSubKeys) [1]UAV(OutPrefix) [2..5]unused [6]C32(b0x3)
    static constexpr std::array<unsigned char, 16> kHashRadixCount = {
        0xC3, 0x35, 0xC0, 0x6B, 0xA2, 0x88, 0xF4, 0x7D, 0xE7, 0x8E, 0x97, 0xB9, 0x1F, 0x42, 0xFB, 0x50};
    if (MatchesShaderHash(pso, kHashRadixCount)) {
        const UINT64 keysBytes = static_cast<UINT64>(gx) * 2048ull * 4ull;
        if (!checkParamBytes(0u, keysBytes)) {
            return false;
        }
        const UINT32* b0 = nullptr;
        UINT b0Count = 0u;
        if (stagedConstants_.TryGetPadded(6u, b0, b0Count) && b0 && b0Count >= 1u) {
            const UINT64 outElems = static_cast<UINT64>(b0[0]) * 255ull + static_cast<UINT64>(gx);
            return checkParamBytes(1u, outElems * 4ull);
        }
        return true;
    }

    // 8. 30_RadixAlloc: [0..5]UAV [6]C32(b0x3)
    static constexpr std::array<unsigned char, 16> kHashRadixAlloc = {
        0x39, 0x58, 0x7B, 0xF6, 0xEC, 0x10, 0x9D, 0x3A, 0xCF, 0xDF, 0x21, 0xF7, 0xC5, 0xAB, 0xC9, 0x85};
    if (MatchesShaderHash(pso, kHashRadixAlloc)) {
        const UINT64 keysBytes = static_cast<UINT64>(gx) * 2048ull * 4ull;
        if (!checkParamBytes(0u, keysBytes) || !checkParamBytes(1u, keysBytes) ||
            !checkParamBytes(4u, keysBytes) || !checkParamBytes(5u, keysBytes)) {
            return false;
        }
        const UINT32* b0 = nullptr;
        UINT b0Count = 0u;
        if (stagedConstants_.TryGetPadded(6u, b0, b0Count) && b0 && b0Count >= 3u) {
            const UINT64 l1Elems = static_cast<UINT64>(b0[0]) * 255ull + static_cast<UINT64>(gx);
            const UINT l2Shift = b0[2] & 31u;
            const UINT64 l2Elems = (l1Elems > 0ull ? ((l1Elems - 1ull) >> l2Shift) + 1ull : 1ull);
            return checkParamBytes(2u, l1Elems * 4ull) && checkParamBytes(3u, l2Elems * 4ull);
        }
        return true;
    }

    // 9. 08_ResetKDOP: [0]UAV(kdopBuffer) [1]unused [2]C32(b0x6)
    static constexpr std::array<unsigned char, 16> kHashResetKdop = {
        0x22, 0x2E, 0x9B, 0xAF, 0xAA, 0xA4, 0xCD, 0x58, 0x99, 0x98, 0xA7, 0xCA, 0x36, 0xA0, 0x25, 0xBD};
    if (MatchesShaderHash(pso, kHashResetKdop)) {
        const UINT32* b0 = nullptr;
        UINT b0Count = 0u;
        if (stagedConstants_.TryGetPadded(2u, b0, b0Count) && b0 && b0Count >= 4u) {
            const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[3]));
            return checkParamBytes(0u, active * 8ull);
        }
        return true;
    }

    // 10. 07_BuildApexPointMap: [0]UAV(kdop) [1]UAV(apexPointMap) [2]C32(b0x6)
    static constexpr std::array<unsigned char, 16> kHashBuildApexPointMap = {
        0x09, 0x5C, 0x79, 0xBD, 0x1B, 0x46, 0x43, 0xC8, 0x4B, 0xE9, 0xD7, 0x09, 0x46, 0xEC, 0x6D, 0xE3};
    if (MatchesShaderHash(pso, kHashBuildApexPointMap)) {
        const UINT32* b0 = nullptr;
        UINT b0Count = 0u;
        if (!stagedConstants_.TryGetPadded(2u, b0, b0Count) || !b0 || b0Count < 4u ||
            b0[2] == 0u || b0[2] > 1024u) {
            outFailedParam = 2u;
            return false;
        }
        const UINT64 t = static_cast<UINT64>(b0[2]);
        const UINT64 tp1 = t + 1ull;
        const UINT64 kdopBytes = 3ull * tp1 * tp1 * 8ull;
        const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[3]));
        const UINT64 apexElems = (active > 0ull) ? (t * t * 6ull + active * 2ull) : 0ull;
        return checkParamBytes(0u, kdopBytes) && checkParamBytes(1u, apexElems * 12ull);
    }

    // 11. 15_PT_ConstructBVH4 & 17_ConstructBVH4: [0..7]UAV [8]C32(b0x3)
    if (MatchesShaderHash(pso, kHashPtConstructBvh4) ||
        MatchesShaderHash(pso, kHashConstructBvh4)) {
        const UINT64 minHeader = MatchesShaderHash(pso, kHashPtConstructBvh4) ? 128ull : 64ull;
        if (!checkParamBytes(0u, minHeader) || !checkParamBytes(1u, 4ull) ||
            !checkParamBytes(2u, 4ull) || !checkParamBytes(3u, 8ull) ||
            !checkParamBytes(4u, 16ull) || !checkParamBytes(5u, 48ull) ||
            !checkParamBytes(6u, 8ull) || !checkParamBytes(7u, 4ull)) {
            return false;
        }
        return true;
    }

    return true;
}

D3D12_GPU_VIRTUAL_ADDRESS ComputeCommandRecording::EnsurePrivateDummyBuffer(
    ID3D12GraphicsCommandList* desktop,
    Microsoft::WRL::ComPtr<ID3D12Resource>& slot,
    D3D12_RESOURCE_FLAGS flags) noexcept
{
    if (slot) {
        return slot->GetGPUVirtualAddress();
    }
    if (!desktop) {
        return 0ull;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    if (FAILED(desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
        return 0ull;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kDummyScratchBytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1u, 0u};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;

    Microsoft::WRL::ComPtr<ID3D12Resource> scratch;
    if (FAILED(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(scratch.GetAddressOf()))) ||
        !scratch) {
        return 0ull;
    }
    const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = scratch->GetGPUVirtualAddress();
    if (gpuVa == 0ull) {
        return 0ull;
    }
    slot = std::move(scratch);
    return gpuVa;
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

D3D12_GPU_VIRTUAL_ADDRESS ComputeCommandRecording::EnsureDummyScratchBuffer(ID3D12GraphicsCommandList* desktop) noexcept
{
    return EnsurePrivateDummyBuffer(
        desktop, dummyScratchBuffer_, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
}

D3D12_GPU_VIRTUAL_ADDRESS ComputeCommandRecording::EnsureDummyReadScratchBuffer(ID3D12GraphicsCommandList* desktop) noexcept
{
    return EnsurePrivateDummyBuffer(
        desktop, dummyReadScratchBuffer_, D3D12_RESOURCE_FLAG_NONE);
}

bool ComputeCommandRecording::RetainObject(IUnknown* obj) noexcept
{
    if (!obj) {
        return true;
    }
    const size_t quickSlot =
        (static_cast<size_t>(reinterpret_cast<uintptr_t>(obj)) >> 4u) & (retainedQuickSet_.size() - 1u);
    if (retainedQuickSet_[quickSlot] == obj) {
        return true;
    }
    for (const auto& existing : retainedObjects_) {
        if (existing.Get() == obj) {
            retainedQuickSet_[quickSlot] = obj;
            return true;
        }
    }
    try {
        retainedObjects_.emplace_back(obj);
        retainedQuickSet_[quickSlot] = obj;
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::length_error&) {
        return false;
    }
}

} // namespace pc_compat::scarlett_compute
