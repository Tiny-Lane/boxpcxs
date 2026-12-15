// Translated-compute state, descriptor scanning,
// cross-format alias twin scanning/sync, special
// user-data helper, direct UAV shadow sync,
// and heap/pipeline/root-VA state application helpers.

#include "cmdlist_binding_internal.h"
#include "../cmdlist_telemetry.h"
#include "../../translated/compute_resource_access.h"
#include "binding_internal.h"
#include "pre_resolved_binding.h"
#include "../cmdlist/cmdlist_barriers_state.h"
#include "../cmdlist/cmdlist_core_internal.h"
#include "../uma/uma_buffer_refresh.h"
#include "uav_shadow_copy.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../scarlett_gpu_written_tracker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {

namespace binding_detail {

void SetActiveComputeRefreshList(ScarlettCommandList* list, UINT64 listGeneration) noexcept;

} // namespace binding_detail

namespace cmdlist_binding_detail {

using namespace binding_detail;

namespace {

thread_local ScopedFallbackComputeUavShadowSync* g_currentFallbackUavShadowSync = nullptr;
thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>
    g_fallbackUavShadowScratch{};

bool PreSyncComputeShadow(
    ScarlettCommandList& list, ID3D12GraphicsCommandList* desktop, const ScarlettDescriptorBridge& bridge,
    const ScarlettDescriptorBridge::UavShadowEntry& entry, bool buffer, bool& clobbered) noexcept
{
    auto* const source = entry.sourceNativeResource.Get();
    CommandListTextureStates::StateView states{};
    if (buffer) {
        states.uniform = list.computeRecording.UmaPoolStateBeforeCopy(source);
    } else {
        // A direct dispatch may follow a draw that kept only its bound depth/RT
        // subresources active. The buffer pool does not track these transitions.
        cmdlist_core_detail::FlushPendingBarriersIfAny(&list);
        states = list.textureStates.LookupStates(source);
    }
    return scarlett_compute::RecordComputeShadowCopy(
        bridge, desktop, entry, states.uniform, true,
        list.transferResources, &clobbered, states.subresources, false,
        cmdlist_core_detail::DepthTwinPipelineStatisticsConflict(list, entry.isDepthStencil));
}

void RetainExternalObjectForComputeTrampoline(void* ctx, IUnknown* obj) noexcept
{
    if (ctx && obj) {
        (void)static_cast<ScarlettCommandList*>(ctx)->computeRecording.RetainExternalObject(obj);
    }
}

} // namespace

ScopedActiveComputeRefreshList::ScopedActiveComputeRefreshList(
    ScarlettCommandList* list, UINT64 gen) noexcept
{
    SetActiveComputeRefreshList(list, gen);
}

ScopedActiveComputeRefreshList::~ScopedActiveComputeRefreshList() noexcept
{
    SetActiveComputeRefreshList(nullptr, 0ull);
}

ScopedFallbackComputeUavShadowSync::ScopedFallbackComputeUavShadowSync(
    ScarlettCommandList* inList,
    const pc_compat::ScarlettDescriptorBridge* inDescriptors) noexcept
    : list(inList)
    , descriptors(inDescriptors)
    , prev(g_currentFallbackUavShadowSync)
{
    g_currentFallbackUavShadowSync = this;
}

ScopedFallbackComputeUavShadowSync::~ScopedFallbackComputeUavShadowSync() noexcept
{
    if (!finished && !synced.empty()) {
        Finish(false);
    }
    g_currentFallbackUavShadowSync = prev;
}

void ScopedFallbackComputeUavShadowSync::CollectAndPreSync(
    const pc_compat::ScarlettDescriptorBridge* bridge,
    UINT64 titleHandle,
    UINT tableCount) noexcept
{
    if (!list || !list->desktop || !bridge || titleHandle == 0ull || tableCount == 0u) {
        return;
    }
    const UINT found = bridge->CollectUavShadowsForGpuRange(
        D3D12_GPU_DESCRIPTOR_HANDLE{titleHandle}, tableCount, g_fallbackUavShadowScratch);
    if (found == 0u) {
        return;
    }
    for (const auto& entry : g_fallbackUavShadowScratch) {
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            continue;
        }
        bool dup = false;
        for (const auto& item : synced) {
            const auto& p = item.entry;
            if (binding_common::IsSameShadowCopy(p, entry)) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        const bool isBufShadow =
            (shadowRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        const bool transitionBufToUav = isBufShadow && !entry.readOnly;
        try {
            synced.push_back(SyncedEntry{entry, transitionBufToUav});
        } catch (...) {
            list->recordingStatus = E_OUTOFMEMORY;
            break;
        }
        bool clobbered = false;
        if (!PreSyncComputeShadow(*list, list->desktop.Get(), *bridge, entry, isBufShadow, clobbered)) {
            synced.pop_back();
            if (entry.isDepthStencil) list->recordingStatus = DXGI_ERROR_UNSUPPORTED;
        }
        if (clobbered) list->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
    }
    g_fallbackUavShadowScratch.clear();
}

void ScopedFallbackComputeUavShadowSync::Finish(bool recordedNative) noexcept
{
    finished = true;
    if (synced.empty() || !list || !list->desktop || !descriptors) {
        synced.clear();
        return;
    }
    ID3D12GraphicsCommandList* const desktop = list->desktop.Get();
    ScopedDeferredGpuWriteList deferredWriteScope(
        list->cachedDesktopDevice.Get(), list, list->bindingIdentity, list->recordingGeneration);
    bool anyClobbered = false;
    std::array<D3D12_RESOURCE_BARRIER, 32u> restores{};
    UINT restoreCount = 0u;
    for (const auto& item : synced) {
        if (recordedNative && !item.entry.readOnly) {
            if (item.entry.isDepthStencil && desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                list->RestoreTextureStates();
            }
            auto* const source = item.entry.sourceNativeResource.Get();
            if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                    *descriptors, desktop, item.entry, list->computeRecording.UmaPoolStateBeforeCopy(source),
                    false, list->transferResources, &anyClobbered, {},
                    item.entry.isDepthStencil && cmdlist_core_detail::DepthTwinSyncRequiresCopy(*list),
                    cmdlist_core_detail::DepthTwinPipelineStatisticsConflict(*list, item.entry.isDepthStencil))) {
                pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(source);
                continue;
            }
            if (item.entry.isDepthStencil) {
                list->RecordFailure("FallbackDepthShadowCopyBack", 0u, nullptr, DXGI_ERROR_UNSUPPORTED);
            } else {
                // Telemetry-only increment so texture copy-back failure
                // totals stay comparable with the compute entry, which
                // records every texture failure. Recording status and
                // continuation are unchanged for non-depth entries.
                cmdlist_telemetry::IncRecordingFailures(0u, DXGI_ERROR_UNSUPPORTED);
            }
        }
        if (item.isBufferShadow) {
            auto& b = restores[restoreCount++];
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {
                item.entry.shadowResource.Get(),
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON};
            if (restoreCount == restores.size()) {
                desktop->ResourceBarrier(restoreCount, restores.data());
                restoreCount = 0u;
            }
        }
    }
    if (restoreCount > 0u) {
        desktop->ResourceBarrier(restoreCount, restores.data());
    }
    if (anyClobbered) {
        list->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
    }
    synced.clear();
}

HRESULT RefreshComputeTableUmaBuffersTrampoline(
    void* context,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const TableResourceAccessSummary* accessSummary,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* accessLease) noexcept
{
    const auto* refreshCtx = static_cast<const UmaBufferRefreshContext*>(context);
    if (!refreshCtx) {
        return S_OK;
    }
    if (refreshCtx->resourceRegistry) {
        const HRESULT hr = RefreshComputeTableUmaBuffersSmart(
            *refreshCtx, descriptors, titleHandle, tableCount, accessSummary, accessLease);
        if (FAILED(hr)) return hr;
    }
    if (g_currentFallbackUavShadowSync && descriptors) {
        g_currentFallbackUavShadowSync->CollectAndPreSync(
            descriptors, titleHandle, tableCount);
    }
    return S_OK;
}

void OptComputeListState::InvalidateBindFilter() noexcept
{
    lastFallbackViewHeap = nullptr;
    lastFallbackSamplerHeap = nullptr;
    lastDesktopRoot = nullptr;
    lastDesktopPso = nullptr;
    lastUdParam = UINT_MAX;
    lastUdCount = 0u;
    lastRootVaValidMask = 0ull;
}

void OptComputeListState::ResetForGeneration(
    const ScarlettCommandList* inList,
    ID3D12GraphicsCommandList* inDesktop,
    binding_common::BindingCacheVersion version) noexcept
{
    ClearDispatchScratchRefs();
    list = inList;
    desktop = inDesktop;
    recGen = version.recording;
    bindingIdentity = inList->bindingIdentity;
    bindingVersion = version;
    versionBridge = inList->descriptors.get();
    isComputeQueueList = (inDesktop != nullptr && inDesktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
    heapCount = 0u;
    heapKey0 = nullptr;
    heapKey1 = nullptr;
    viewHeap = nullptr;
    viewHeapNumDescriptors = 0u;
    samplerHeap = nullptr;
    strideBridge = nullptr;
    liveStride = nullptr;
    retainedPso = nullptr;
    retainedRoot = nullptr;
    retainedViewHeap = nullptr;
    retainedSamplerHeap = nullptr;
    retainedStride = nullptr;
    dynamicTlasHeap = nullptr;
    dynamicTlasMapVa = 0ull;
    dynamicTlasContainsGeometry = false;
    dynamicTlasGeneration = 0ull;
    dynamicTlasMapping = 0ull;
    dynamicTlasOwnerEpoch = 0ull;
    bindFilterEpoch = UINT64_MAX;
    InvalidateBindFilter();
}

OptComputeListState* AcquireOptComputeListState(
    const ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop) noexcept
{
    static constexpr size_t kSlots = 16u;
    struct Pool {
        std::array<OptComputeListState, kSlots> states{};
        UINT nextVictim = 0u;
    };
    static thread_local std::unique_ptr<Pool> s_pool;
    Pool* pool = s_pool.get();
    if (!pool) {
        try {
            s_pool = std::make_unique<Pool>();
            pool = s_pool.get();
        } catch (...) {
            return nullptr;
        }
    }
    size_t emptyIdx = kSlots;
    const auto version = binding_detail::CaptureBindingCacheVersion(*self);
    for (size_t i = 0u; i < kSlots; ++i) {
        auto& st = pool->states[i];
        if (st.list == self) {
            if (st.bindingIdentity != self->bindingIdentity || st.desktop != desktop ||
                st.recGen != self->recordingGeneration ||
                st.versionBridge != self->descriptors.get() ||
                st.bindingVersion.heap != version.heap) {
                st.ResetForGeneration(self, desktop, version);
            } else {
                st.bindingVersion = version;
            }
            return &st;
        }
        if (emptyIdx == kSlots && st.list == nullptr) {
            emptyIdx = i;
        }
    }
    const size_t idx = (emptyIdx < kSlots)
        ? emptyIdx
        : static_cast<size_t>(pool->nextVictim++ & (kSlots - 1u));
    auto& state = pool->states[idx];
    state.ResetForGeneration(self, desktop, version);
    return &state;
}

void AppendUniqueResource(std::vector<ID3D12Resource*>& resources, ID3D12Resource* resource)
{
    if (resource && std::find(resources.begin(), resources.end(), resource) == resources.end()) {
        resources.push_back(resource);
    }
}

// Graphics can supply the exact checked view without scanning unused table
// ordinals. Compute also passes pre-parsed facts from a published lease.
void AppendTableUavAccess(AliasTableAccess& access, ID3D12Resource* resource,
                          const D3D12_UNORDERED_ACCESS_VIEW_DESC& view, bool collectUavTextures,
                          const UavAccessEntry* storedFacts)
{
    AppendUniqueResource(access.writers, resource);
    const bool defaultView = view.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN;
    bool isBufferView = false;
    bool fetchedDesc = false;
    bool rangeValid = false;
    D3D12_RESOURCE_DESC resDesc{};
    UINT64 elemBytes = 0ull;
    UINT64 beginBytes = 0ull;
    UINT64 rawSpanBytes = 0ull;
    if (storedFacts != nullptr) {
        isBufferView = storedFacts->isBufferView;
        fetchedDesc = storedFacts->fetchedResourceDesc;
        resDesc = storedFacts->resourceDesc;
        elemBytes = storedFacts->elemBytes;
        beginBytes = storedFacts->beginBytes;
        rawSpanBytes = storedFacts->rawSpanBytes;
        rangeValid = storedFacts->rangeValid;
    } else {
        ParseNativeUavViewBasic(resource, view, false, isBufferView, fetchedDesc,
            resDesc, elemBytes, beginBytes, rawSpanBytes, rangeValid);
    }
    if (isBufferView) {
        ComputeBufferAliasWriter writer{resource};
        if (rangeValid) {
            writer.begin = beginBytes;
            writer.end = writer.begin + rawSpanBytes;
        }
        access.writerBounds.push_back(writer);
    }
    if (collectUavTextures) {
        if (defaultView && fetchedDesc && resDesc.Dimension >= D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
            resDesc.Dimension <= D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            access.textures.push_back({ComPtr<ID3D12Resource>{resource}, 0u, 1u, 0u,
                resDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                    ? 1u : resDesc.DepthOrArraySize, 0u, true});
            return;
        }
        switch (view.ViewDimension) {
        case D3D12_UAV_DIMENSION_TEXTURE1D:
            access.textures.push_back({ComPtr<ID3D12Resource>{resource}, view.Texture1D.MipSlice, 1u, 0u, 1u, 0u, true});
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            access.textures.push_back({ComPtr<ID3D12Resource>{resource}, view.Texture1DArray.MipSlice, 1u,
                view.Texture1DArray.FirstArraySlice, view.Texture1DArray.ArraySize, 0u, true});
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            access.textures.push_back({ComPtr<ID3D12Resource>{resource}, view.Texture2D.MipSlice, 1u,
                0u, 1u, view.Texture2D.PlaneSlice, true, view.Format});
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            access.textures.push_back({ComPtr<ID3D12Resource>{resource}, view.Texture2DArray.MipSlice, 1u,
                view.Texture2DArray.FirstArraySlice, view.Texture2DArray.ArraySize,
                view.Texture2DArray.PlaneSlice, true, view.Format});
            break;
        case D3D12_UAV_DIMENSION_TEXTURE3D:
            access.textures.push_back({ComPtr<ID3D12Resource>{resource}, view.Texture3D.MipSlice, 1u, 0u, 1u,
                0u, true, view.Format, view.Texture3D.FirstWSlice});
            break;
        default:
            break;
        }
    }
}

void ScanTableAliasAccessInto(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const DescriptorTableScan* scan,
    bool scanUavs,
    bool collectSrvTextures,
    bool collectUavTextures,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    AliasTableAccess& access,
    AliasTableScanGap* gap,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease)
{
    access.boundTwins.clear();
    access.writers.clear();
    access.writerBounds.clear();
    access.textures.clear();
    access.complete = false;
    access.cacheable = false;
    if (!descriptors || !descriptors->CpuCopyMirrorEnabled() ||
        titleHandle < 0x10000ull || tableCount == 0u) {
        if (gap) gap->Note("mirror-scan-unavailable");
        return;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const bool usePublishedUavs = scanUavs && lease && lease->HasPublishedUavBindings();
    auto* const publishedGap = gap;
    if (usePublishedUavs) {
        // Scan only SRVs in the mutable title table. The lease has already
        // published its UAVs and supplies their writer coverage independently.
        scanUavs = false;
        gap = nullptr;
    }
    const auto* const summary = lease ? lease->ResourceAccessSummary().get() : nullptr;
    // Alias barriers and depth transitions apply to the views actually bound
    // by this lease. Its complete texture summary retains that native identity
    // even after the title rewrites the source table. UMA contents and layout
    // validity are checked independently by their refresh and admission paths.
    const bool usePublishedSrvs = !scanUavs && summary &&
        summary->hasCompleteTextureAccess && summary->coveredSlotCount >= tableCount;
    auto& aliases = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    const bool inspectTwins = aliases.HasActiveTwins();
    access.complete = true;
    access.cacheable = true;
    const auto appendUavWrite = [&](ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC& view,
                                    bool mayHaveCounter, UINT relativeSlot, UINT kindAndGen,
                                    AliasTableScanGap* writerGap, const UavAccessEntry* storedFacts) {
        AppendTableUavAccess(access,resource,view,collectUavTextures,storedFacts);
        // The inspection enumerates the primary buffer only. Keep the
        // write set incomplete when a separate counter could be written.
        if (mayHaveCounter) {
            access.complete = false;
            if (writerGap) writerGap->Note("uav-counter-untracked", relativeSlot, kindAndGen, &view, resource);
        }
    };
    const auto inspect = [&](const Bridge::CpuMirrorToken& token, UINT relativeSlot = UINT_MAX) {
        const auto kind = token.kindAndGen & 0xFu;
        const auto coverage = pc_compat::scarlett_compute::ClassifyTableAliasToken(token);
        access.complete &= coverage.complete;
        access.cacheable &= coverage.cacheable;
        if (!coverage.complete && gap) gap->Note("unknown-token-kind", relativeSlot, token.kindAndGen);
        if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv ||
            kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
            if (inspectTwins || collectSrvTextures) {
                D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                ComPtr<ID3D12Resource> resource;
                descriptors->InspectCpuMirrorSrv(token, view, resource);
                if (!resource) {
                    access.cacheable = false;
                } else {
                    if (inspectTwins && aliases.IsTrackedTwin(resource.Get())) {
                        AppendUniqueResource(access.boundTwins, resource.Get());
                    }
                    if (collectSrvTextures && view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
                        (resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
                        access.textures.push_back({std::move(resource),
                            view.Texture2D.MostDetailedMip, view.Texture2D.MipLevels,
                            0u, 1u, view.Texture2D.PlaneSlice, false});
                    } else if (collectSrvTextures && view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                               (resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
                        access.textures.push_back({std::move(resource),
                            view.Texture2DArray.MostDetailedMip, view.Texture2DArray.MipLevels,
                            view.Texture2DArray.FirstArraySlice, view.Texture2DArray.ArraySize,
                            view.Texture2DArray.PlaneSlice, false});
                    }
                }
            }
        } else if (scanUavs && (kind == Bridge::kCpuMirrorKindUav ||
                               kind == Bridge::kCpuMirrorKindLazyUav)) {
            ComPtr<ID3D12Resource> resource;
            bool isNull = false;
            bool mayHaveCounter = false;
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            if (!pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                    descriptors, token, resource, isNull, &view, &mayHaveCounter)) {
                access.complete = false;
                if (gap) {
                    gap->Note(Bridge::IsPendingRawToken(token) ? "pending-uav-unresolved" : "uav-resource-unresolved",
                        relativeSlot, token.kindAndGen, &view);
                }
            } else if (!isNull) {
                appendUavWrite(resource.Get(), view, mayHaveCounter, relativeSlot, token.kindAndGen, gap, nullptr);
            }
        }
    };
    // The scan also covers a shorter resolved span if only empty tail slots
    // were dropped. Otherwise classify the actual bound span.
    const bool scanCoversTable = scan && scan->valid &&
        (tableCount == scan->scannedCount ||
         (!scan->hasNonTokenNonZero && scan->populatedEnd <= tableCount &&
          tableCount < scan->scannedCount));
    const auto hasTokenBytes = [](const Bridge::CpuMirrorToken& token) noexcept {
        uint64_t words[4];
        std::memcpy(words, &token, sizeof(words));
        return (words[0] | words[1] | words[2] | words[3]) != 0ull;
    };
    const UINT preCount = (std::min)(tableCount, static_cast<UINT>(preScannedTokens.size()));
    if (!usePublishedSrvs && gap && scanCoversTable && scan->hasNonTokenNonZero) {
        // The prefix comes from the same scan that classified the table. Do
        // not read the guest table again to diagnose a streaming-time gap.
        for (UINT slot = 0u; slot < preCount; ++slot) {
            const auto& token = preScannedTokens[slot];
            if (!hasTokenBytes(token) || pc_compat::scarlett_compute::ClassifyTableAliasToken(token).complete) {
                continue;
            }
            gap->Note(token.magic == Bridge::kCpuMirrorTokenMagic ? "unknown-token-kind" : "non-token-slot",
                slot, token.kindAndGen);
            break;
        }
        gap->Note("unrecognized-table-token");
    }
    auto visitTokenSlot = [&](const Bridge::CpuMirrorToken& token, UINT relativeSlot, bool trackUnknown) {
        if (token.magic == Bridge::kCpuMirrorTokenMagic) {
            inspect(token, relativeSlot);
        } else if (trackUnknown && hasTokenBytes(token)) {
            access.complete = false;
            if (gap) gap->Note("non-token-slot", relativeSlot, token.kindAndGen);
        }
    };
    auto scanSlotsRange = [&](UINT limit, bool trackUnknown) {
        const UINT prefixCount = (std::min)(limit, preCount);
        for (UINT i = 0u; i < prefixCount; ++i) {
            visitTokenSlot(preScannedTokens[i], i, trackUnknown);
        }
        // Sparse valid tables may contain arbitrarily long runs of empty slots.
        constexpr UINT kChunkTokens = 64u;
        Bridge::CpuMirrorToken chunk[kChunkTokens];
        for (UINT offset = prefixCount; offset < limit;) {
            const UINT count = (std::min)(kChunkTokens, limit - offset);
            const UINT64 address = titleHandle + UINT64{offset} * sizeof(Bridge::CpuMirrorToken);
            if (address < titleHandle || !CopyTitleTableBytes(
                    chunk, reinterpret_cast<const void*>(static_cast<UINT_PTR>(address)),
                    static_cast<SIZE_T>(count) * sizeof(Bridge::CpuMirrorToken))) {
                access.complete = false;
                if (gap) gap->Note("table-bytes-unreadable");
                break;
            }
            for (UINT i = 0u; i < count; ++i) {
                visitTokenSlot(chunk[i], offset + i, trackUnknown);
            }
            offset += count;
        }
    };
    if (usePublishedSrvs) {
        if (inspectTwins || collectSrvTextures) {
            for (const auto& view : summary->textureEntries) {
                if (view.slot >= tableCount) break;
                if (view.isUav) continue;
                if (inspectTwins && aliases.IsTrackedTwin(view.resource)) {
                    AppendUniqueResource(access.boundTwins, view.resource);
                }
                if (collectSrvTextures &&
                    (view.nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
                    (view.viewDimension == TextureViewDimension::Texture2D ||
                     view.viewDimension == TextureViewDimension::Texture2DArray)) {
                    access.textures.push_back({ComPtr<ID3D12Resource>{view.resource},
                        view.firstMipLevel, view.mipLevelCount, view.firstArraySlice,
                        view.arraySliceCount, view.planeSlice, false});
                }
            }
        }
    } else if (scanCoversTable && scan->viewsCollected) {
        access.complete = !scan->hasNonTokenNonZero;
        access.cacheable = !scan->hasLazyToken && !scan->hasPendingRawToken &&
            !scan->hasDeferredUmaTexToken;
        for (const auto& token : scan->srvTokens) {
            inspect(token);
        }
        if (scanUavs && gap && !gap->reason) {
            UINT nextSlot = 0u;
            for (const auto& token : scan->uavTokens) {
                UINT relativeSlot = UINT_MAX;
                // The compact UAV list preserves slot order. Advance past
                // each match so duplicate descriptors retain distinct slots.
                while (!gap->reason && nextSlot < preCount) {
                    const UINT slot = nextSlot++;
                    if (std::memcmp(&preScannedTokens[slot], &token, sizeof(token)) == 0) {
                        relativeSlot = slot;
                        break;
                    }
                }
                inspect(token, relativeSlot);
            }
        } else if (scanUavs) {
            for (const auto& token : scan->uavTokens) {
                inspect(token);
            }
        }
    } else if (scanCoversTable) {
        access.complete = !scan->hasNonTokenNonZero;
        access.cacheable = !scan->hasLazyToken && !scan->hasPendingRawToken &&
            !scan->hasDeferredUmaTexToken;
        const bool needSrvInspect = (inspectTwins || collectSrvTextures) && scan->lastAnySrvSlot != 0u;
        const bool needUavInspect = scanUavs && scan->lastUavSlot != 0u;
        if (needSrvInspect || needUavInspect) {
            UINT inspectLimit = 0u;
            if (needSrvInspect) {
                inspectLimit = (std::max)(inspectLimit, scan->lastAnySrvSlot);
            }
            if (needUavInspect) {
                inspectLimit = (std::max)(inspectLimit, scan->lastUavSlot);
            }
            inspectLimit = (std::min)(inspectLimit, tableCount);
            if (inspectLimit > 0u) {
                scanSlotsRange(inspectLimit, false);
            }
        }
    } else {
        scanSlotsRange(tableCount, true);
    }
    if (usePublishedUavs) {
        const auto& unresolved = lease->FirstUnresolvedUavPublication();
        const bool uavPublicationComplete = unresolved.slot >= tableCount;
        // Preserve SRV-side incompleteness from the scan above; published UAV
        // resolution certifies only the UAV writer set.
        access.complete &= uavPublicationComplete;
        if (!uavPublicationComplete && publishedGap && !publishedGap->reason) {
            publishedGap->Note("lease-uav-unresolved", unresolved.slot, unresolved.tokenKindAndGen);
            publishedGap->publicationOrigin = unresolved.origin;
            publishedGap->publicationSlotState = unresolved.slotState;
            publishedGap->hasPublicationSlotState = unresolved.hasSlotState;
            publishedGap->hasPublicationToken = unresolved.hasToken;
        }
        // Publication emits both arrays in ascending slot order. Match the
        // immutable entries with one forward cursor, as in the deferred writer.
        size_t storedIdx = 0u;
        for (const auto& binding : lease->PublishedUavBindings()) {
            // Prefix reuse can expose fewer descriptors than the lease owns.
            if (binding.slot >= tableCount) break;
            const UavAccessEntry* storedFacts = nullptr;
            if (summary) {
                const auto& storedEntries = summary->uavEntries;
                while (storedIdx < storedEntries.size() &&
                       storedEntries[storedIdx].relativeSlot < binding.slot) {
                    ++storedIdx;
                }
                if (storedIdx < storedEntries.size() &&
                    storedEntries[storedIdx].relativeSlot == binding.slot &&
                    storedEntries[storedIdx].resource == binding.resource) {
                    storedFacts = &storedEntries[storedIdx];
                }
            }
            appendUavWrite(binding.resource, binding.desc, binding.counter != nullptr,
                binding.slot, 0u, publishedGap, storedFacts);
        }
    }
    access.cacheable = access.cacheable && access.complete;
}

void ScanTableAliasAccessInto(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const DescriptorTableScan* scan,
    bool scanUavs,
    bool collectTextures,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    AliasTableAccess& access,
    AliasTableScanGap* gap,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease)
{
    ScanTableAliasAccessInto(
        descriptors, titleHandle, tableCount, scan, scanUavs, collectTextures, collectTextures,
        preScannedTokens, access, gap, lease);
}

AliasTableAccess ScanTableAliasAccess(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const DescriptorTableScan* scan,
    bool scanUavs,
    bool collectTextures,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens)
{
    AliasTableAccess access;
    ScanTableAliasAccessInto(
        descriptors, titleHandle, tableCount, scan, scanUavs, collectTextures, collectTextures,
        preScannedTokens, access);
    return access;
}

// The SMEM index can come from GPU data. Only the writable image subset
// can be reached by storeImage2D. Keep its publication stable through
// queue admission, and reuse the normal per-mip state and replay paths.
HRESULT CollectDirectTextureWrites(ScarlettCommandList& list, ID3D12DescriptorHeap* heap,
    std::vector<TextureViewAccess>& views, UINT64& epoch) noexcept
try {
    if (!list.descriptors || !heap) return E_INVALIDARG;
    std::vector<ScarlettDescriptorBridge::DirectTextureUav> targets;
    const HRESULT hr=list.descriptors->SnapshotDirectTextureUavs(heap,targets,epoch);
    if (FAILED(hr)) return hr;
    if (!epoch) return E_UNEXPECTED;
    const size_t tables=views.size();
    views.reserve(tables+targets.size());
    for (auto& target:targets) {
        auto* resource=target.resource.Get();
        if (!resource || target.overlapsSrv) return DXGI_ERROR_UNSUPPORTED;
        const auto host=cmdlist_barrier_state::QueryResourceHostState(list,resource,target.mip);
        if (host.splitTransitionInFlight || host.fixedHeapState ||
            (host.trackedStatefulTransition && (host.hasMixedSubresourceStates ||
             (host.state!=D3D12_RESOURCE_STATE_COMMON && host.state!=D3D12_RESOURCE_STATE_UNORDERED_ACCESS))))
            return DXGI_ERROR_UNSUPPORTED;
        const bool owned=host.trackedStatefulTransition && host.state==D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        bool covered=false;
        for (size_t i=0;i<tables;++i) {
            auto& table=views[i];
            if (table.resource.Get()!=resource) continue;
            if (target.mip<table.firstMip || target.mip-table.firstMip>=table.mipCount) {
                if (owned) return DXGI_ERROR_UNSUPPORTED;
                continue;
            }
            // A leased SRV cannot share this writable subresource. The
            // table already accounts for an identical writable mip.
            if (!table.write || table.mipCount!=1) return DXGI_ERROR_UNSUPPORTED;
            table.titleOwnedUav=owned;
            covered=true;
        }
        if (!covered)
            views.push_back({std::move(target.resource),target.mip,1u,0u,1u,0u,true,target.format,0u,owned});
    }
    return S_OK;
} catch (...) {
    return E_OUTOFMEMORY;
}

HRESULT PrepareComputeTextureViews(
    ScarlettCommandList& list, std::span<const TextureViewAccess> views,
    std::span<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry> shadows) noexcept
try {
    if (views.empty()) return S_OK;
    auto* const device = list.cachedDesktopDevice.Get();
    if (!device) return E_POINTER;
    const auto titleOwnsUav = [&](ID3D12Resource* resource, UINT sub) noexcept {
        const auto host = cmdlist_barrier_state::QueryResourceHostState(list, resource, sub);
        return host.trackedStatefulTransition && !host.splitTransitionInFlight &&
            host.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    };
    const auto exactVolumeUav = [](const TextureViewAccess& view, UINT mips) noexcept {
        return view.write && view.plane == 0u && view.firstSlice == 0u && view.sliceCount == 1u &&
            view.mipCount == 1u && view.firstMip < mips;
    };
    size_t volumeRunEnd = 0u;
    UINT explicitVolumeUavMips = 0u;
    for (size_t i = 0u; i < views.size(); ++i) {
        const auto& view = views[i];
        auto* const resource = view.resource.Get();
        if (!resource || std::any_of(shadows.begin(), shadows.end(), [resource](const auto& entry) {
                return entry.shadowResource.Get() == resource;
            })) {
            continue;
        }
        const auto desc = resource->GetDesc();
        const UINT mips = desc.MipLevels;
        const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
        if (view.firstMip >= mips || view.firstSlice >= slices) return E_INVALIDARG;
        if (view.write && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) return E_INVALIDARG;
        const UINT endMip = view.firstMip + (std::min)(view.mipCount, mips - view.firstMip);
        const UINT endSlice = view.firstSlice + (std::min)(view.sliceCount, slices - view.firstSlice);
        const auto state = view.write ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                      : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        // One mip can be a UAV while another mip of this same texture is a
        // shader input. Transition only the subresources selected by the view.
        if (!cmdlist_core_detail::RetainTransferResourceDedup(list, resource)) {
            return E_OUTOFMEMORY;
        }
        if (view.titleOwnedUav) continue;
        if (i >= volumeRunEnd) {
            volumeRunEnd = i;
            explicitVolumeUavMips = 0u;
            if (view.write && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
                mips > 1u && mips <= 32u && exactVolumeUav(view, mips) &&
                i + 1u < views.size() && views[i + 1u].resource.Get() == resource &&
                exactVolumeUav(views[i + 1u], mips) && !list.externalNativeUsedInRecording &&
                !list.textureStates.IsTracked(resource)) {
                // The first temporary mip creates a whole-resource tracker entry.
                // Snapshot title-owned mips before that happens, only for this
                // consecutive exact-UAV run. Earlier or nonconsecutive ownership
                // cannot be inferred from the tracker's resting placeholders.
                UINT queriedMips = 0u;
                for (; volumeRunEnd < views.size(); ++volumeRunEnd) {
                    const auto& candidate = views[volumeRunEnd];
                    if (candidate.resource.Get() != resource || !exactVolumeUav(candidate, mips)) break;
                    const UINT bit = 1u << candidate.firstMip;
                    if ((queriedMips & bit) == 0u && titleOwnsUav(resource, candidate.firstMip)) {
                        explicitVolumeUavMips |= bit;
                    }
                    queriedMips |= bit;
                }
            }
        }
        for (UINT slice = view.firstSlice; slice < endSlice; ++slice) {
            for (UINT mip = view.firstMip; mip < endMip; ++mip) {
                const UINT sub = mip + slice * mips + view.plane * mips * slices;
                if (view.write && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
                    const bool alreadyUav = i < volumeRunEnd
                        ? (explicitVolumeUavMips & (1u << mip)) != 0u
                        : titleOwnsUav(resource, sub);
                    if (alreadyUav) {
                        // A title barrier already put this mip in UAV. Do not give it a COMMON restore.
                        continue;
                    }
                }
                const HRESULT hr = list.textureStates.Ensure(*list.desktop.Get(), *device, *resource, sub, state);
                if (FAILED(hr)) return hr;
            }
        }
    }
    return S_OK;
} catch (...) {
    return E_OUTOFMEMORY;
}

void SyncCrossFormatAliasTwinsBeforeCompute(
    ScarlettCommandList& list,
    ID3D12GraphicsCommandList* desktop,
    std::span<ID3D12Resource* const> boundTwins) noexcept
{
    (void)SyncBoundAliasTwins(list, desktop, boundTwins.data(), static_cast<UINT>(boundTwins.size()), {},
        &RetainExternalObjectForComputeTrampoline);
}

void MarkCrossFormatAliasSourcesAfterCompute(
    std::span<ID3D12Resource* const> writers,
    bool unknownWrites) noexcept
{
    auto& aliases = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (unknownWrites) {
        aliases.MarkAllActiveSourcesWritten();
    } else {
        for (auto* resource : writers) {
            aliases.MarkSourceWritten(resource);
        }
    }
}

// Recording-time candidates, not proof of execution or a particular byte write.
// Opaque writes are explicitly represented by a null resource.
void TraceIndirectProducer(const ScarlettCommandList& list,
    const uint8_t* sha, ID3D12Resource* const* resources, UINT count,
    ID3D12Resource* const* extras, UINT extraCount, bool opaque, bool indirect) noexcept
{
    if (!sync_diag::ActiveRing()) return;
    UINT64 identity = 0;
    if (sha) std::memcpy(&identity, sha, sizeof(identity));
    const auto emit = [&](ID3D12Resource* resource, UINT64 flags) {
        sync_diag::Note(sync_diag::IndirectProducer, sync_diag::Ptr(list.desktop.Get()),
            list.recordingGeneration, sync_diag::Ptr(resource), identity,
            sync_diag::Ptr(list.computeRecording.ActiveTitlePso()), list.recentOpTotal,
            flags | (indirect ? 2ull : 0ull));
    };
    for (UINT i = 0; i < count; ++i) if (resources[i]) emit(resources[i], 0);
    for (UINT i = 0; i < extraCount; ++i) if (extras[i]) emit(extras[i], 4);
    if (opaque) emit(nullptr, 1);
}

bool OptSpecialUdHelper::ResolveViewAddress(
    void* raw, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept
{
    outTitleVa = 0ull;
    auto* h = static_cast<OptSpecialUdHelper*>(raw);
    if (!h || !h->self) {
        return false;
    }
    const auto staged = h->self->computeRecording.GetStagedTable(tableSlot);
    if (!staged.bound) {
        return false;
    }
    if (h->hasCachedViewAddr &&
        h->cachedTableSlot == tableSlot &&
        h->cachedDwordOffset == dwordOffset) {
        outTitleVa = h->cachedViewTitleVa;
        return h->cachedViewOk;
    }
    UINT64 resolvedVa = 0ull;
    UINT64 resolvedSpan = 0ull;
    const bool ok = ResolveTableViewTitleVaFromHandle(
        h->self, staged.titleHandle, dwordOffset, resolvedVa, &h->cachedViewUav, &resolvedSpan);
    h->hasCachedViewAddr = true;
    h->cachedTableSlot = tableSlot;
    h->cachedDwordOffset = dwordOffset;
    h->cachedViewOk = ok;
    h->cachedViewTitleVa = ok ? resolvedVa : 0ull;
    h->cachedViewSpanBytes = ok ? resolvedSpan : 0ull;
    if (!ok) {
        return false;
    }
    outTitleVa = resolvedVa;
    return true;
}

bool OptSpecialUdHelper::ResolveRootAddress(
    void* raw, uint8_t rootSlot, uint64_t& outTitleVa) noexcept
{
    outTitleVa = 0ull;
    auto* h = static_cast<OptSpecialUdHelper*>(raw);
    if (!h || !h->self) {
        return false;
    }
    const auto staged = h->self->computeRecording.GetStagedRootDescriptor(rootSlot);
    if (!staged.bound || staged.titleVa == 0ull) {
        return false;
    }
    outTitleVa = staged.titleVa;
    return true;
}

bool IsOptComputeRootVaCompat(
    const pc_compat::scarlett_compute::ResolvedRootGpuVa& r,
    D3D12_ROOT_PARAMETER_TYPE ptype) noexcept
{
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
}

HRESULT CollectAndSyncOptUavShadows(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    const UmaBufferRefreshContext& tableRefreshCtx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    std::span<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* const> leases,
    std::span<const OptDirectUavShadowTable> directTables,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& synced,
    bool primaryUavsOnly) noexcept
try
{
    if (!descriptors || (leases.empty() && directTables.empty())) {
        return S_OK;
    }
    // Fast-path: skip vector setup when no direct tables exist and no lease carries shadows.
    if (directTables.empty()) {
        bool anyLeaseShadow = false;
        for (const auto* lease : leases) {
            if (lease && !lease->UavShadows().empty()) {
                anyLeaseShadow = true;
                break;
            }
        }
        if (!anyLeaseShadow) {
            return S_OK;
        }
    }
    using Shadow = pc_compat::ScarlettDescriptorBridge::UavShadowEntry;
    constexpr size_t kCleanShadowSlots = 512u;
    constexpr size_t kCleanShadowMask = kCleanShadowSlots - 1u;
    constexpr size_t kCleanProbeLen = 4u;
    struct ShadowScratch {
        std::vector<Shadow> candidates;
        std::vector<Shadow> directScratch;
        struct CleanReadOnlyEntry {
            const ScarlettCommandList* list = nullptr;
            UINT64 recGen = 0ull;
            const ID3D12Resource* shadowRes = nullptr;
            const ID3D12Resource* srcRes = nullptr;
            UINT64 rawSrcOffset = 0ull;
            UINT64 rawCopySize = 0ull;
            uint64_t srcWriteEpoch = 0ull;
            bool isBuffer = false;
            bool umaRefreshed = false;
        };
        std::array<CleanReadOnlyEntry, kCleanShadowSlots> cleanRo{};
    };
    const auto hashCleanRoKey = [](
        const ScarlettCommandList* list, UINT64 recGen,
        const ID3D12Resource* shadowRes, const ID3D12Resource* srcRes,
        UINT64 rawSrcOffset, UINT64 rawCopySize) noexcept -> size_t {
        uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shadowRes));
        h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(srcRes)) * 0x9E3779B97F4A7C15ull;
        h ^= rawSrcOffset * 0xBF58476D1CE4E5B9ull;
        h ^= rawCopySize * 0x94D049BB133111EBull;
        h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list)) >> 4u;
        h ^= recGen;
        h ^= h >> 30u;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 27u;
        return static_cast<size_t>(h) & kCleanShadowMask;
    };
    static thread_local std::unique_ptr<ShadowScratch> s_tlsShadow;
    if (!s_tlsShadow) {
        s_tlsShadow.reset(new (std::nothrow) ShadowScratch());
    }
    if (!s_tlsShadow) {
        return E_OUTOFMEMORY;
    }
    auto& tlsShadow = *s_tlsShadow;
    struct ScratchClearGuard {
        ShadowScratch& s;
        ~ScratchClearGuard() noexcept
        {
            s.candidates.clear();
            s.directScratch.clear();
        }
    } scratchGuard{tlsShadow};
    auto& candidates = tlsShadow.candidates;
    auto& directScratch = tlsShadow.directScratch;
    candidates.clear();
    directScratch.clear();
    for (const auto* lease : leases) {
        const auto shadows = lease->UavShadows();
        candidates.insert(candidates.end(), shadows.begin(), shadows.end());
    }
    for (const auto& table : directTables) {
        (void)descriptors->CollectUavShadowsForGpuRange(
            D3D12_GPU_DESCRIPTOR_HANDLE{table.titleHandle}, table.count, directScratch);
        candidates.insert(candidates.end(), directScratch.begin(), directScratch.end());
    }
    // Reserve the copy-back list before recording any pre-copies.
    synced.reserve(candidates.size());
    bool failedTextureSync = false;
    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    auto preSyncEntry = [&](const pc_compat::ScarlettDescriptorBridge::UavShadowEntry& entry) noexcept {
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            return;
        }
        for (const auto& prev : synced) {
            if (binding_common::IsSameShadowCopy(prev, entry)) {
                return;
            }
        }
        const UINT64 rawSrcOffset = entry.srcByteOffset;
        const UINT64 rawCopySize = entry.copyByteSize;
        uint64_t curSrcWriteEpoch = 0ull;
        bool alreadyUmaRefreshed = false;
        size_t cleanBase = 0u;
        if (entry.readOnly) {
            cleanBase = hashCleanRoKey(
                self, self->recordingGeneration, shadowRes, srcRes, rawSrcOffset, rawCopySize);
            for (size_t probe = 0u; probe < kCleanProbeLen; ++probe) {
                const auto& ce = tlsShadow.cleanRo[(cleanBase + probe) & kCleanShadowMask];
                if (ce.list == self &&
                    ce.recGen == self->recordingGeneration &&
                    ce.shadowRes == shadowRes &&
                    ce.srcRes == srcRes &&
                    ce.rawSrcOffset == rawSrcOffset &&
                    ce.rawCopySize == rawCopySize &&
                    ce.isBuffer) {
                    alreadyUmaRefreshed = ce.umaRefreshed;
                    curSrcWriteEpoch = gpuTracker.QueryAliasWriteEpoch(srcRes);
                    if (ce.srcWriteEpoch == curSrcWriteEpoch && alreadyUmaRefreshed) {
                        return;
                    }
                    break;
                }
            }
        }
        const auto shadowDesc = shadowRes->GetDesc();
        bool isReadOnlyBufShadow = false;
        if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            const auto plan = binding_common::PlanBufferShadowCopy(entry, shadowDesc);
            if (entry.readOnly && plan.bytes > 0ull) {
                isReadOnlyBufShadow = true;
                if (!alreadyUmaRefreshed) {
                    (void)RefreshBufferShadowSource(
                        tableRefreshCtx, entry, plan.bytes, false, false);
                    alreadyUmaRefreshed = true;
                    curSrcWriteEpoch = gpuTracker.QueryAliasWriteEpoch(srcRes);
                }
            } else {
                (void)RefreshBufferShadowSource(
                    tableRefreshCtx, entry, plan.bytes, false, false);
            }
        }
        bool clobbered = false;
        if (PreSyncComputeShadow(*self, desktop, *descriptors, entry,
                shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER, clobbered)) {
            if (!entry.readOnly) {
                self->NotifyIndirectClampBarrierOrWrite(shadowRes);
            }
            synced.push_back(entry);
            if (isReadOnlyBufShadow) {
                size_t reclaimIdx = cleanBase;
                bool foundReclaim = false;
                bool updated = false;
                for (size_t probe = 0u; probe < kCleanProbeLen; ++probe) {
                    const size_t idx = (cleanBase + probe) & kCleanShadowMask;
                    auto& ce = tlsShadow.cleanRo[idx];
                    if (ce.list == self && ce.recGen == self->recordingGeneration &&
                        ce.shadowRes == shadowRes && ce.srcRes == srcRes &&
                        ce.rawSrcOffset == rawSrcOffset && ce.rawCopySize == rawCopySize) {
                        ce.srcWriteEpoch = curSrcWriteEpoch;
                        ce.isBuffer = true;
                        ce.umaRefreshed = true;
                        updated = true;
                        break;
                    }
                    if (!foundReclaim &&
                        (ce.shadowRes == nullptr || ce.list != self || ce.recGen != self->recordingGeneration)) {
                        reclaimIdx = idx;
                        foundReclaim = true;
                    }
                }
                if (!updated) {
                    tlsShadow.cleanRo[reclaimIdx] = ShadowScratch::CleanReadOnlyEntry{
                        self, self->recordingGeneration, shadowRes, srcRes,
                        rawSrcOffset, rawCopySize, curSrcWriteEpoch, true, true};
                }
            }
        } else if (entry.isDepthStencil ||
                   (!entry.readOnly && shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)) {
            failedTextureSync = true;
        }
        if (clobbered) self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
    };
    for (const auto& entry : candidates) {
        // A typed view may also own an unaligned RAW twin. Copying its
        // untouched contents back would overwrite the actual typed store.
        // Keep primary shadows, SRV twins and all unknown writer paths.
        if (primaryUavsOnly && entry.rawTwin && !entry.readOnly) continue;
        preSyncEntry(entry);
        if (failedTextureSync) return DXGI_ERROR_UNSUPPORTED;
    }
    return S_OK;
}
catch (...) {
    return E_OUTOFMEMORY;
}

// Descriptor heap identity changes invalidate the dependent table and stride caches.
void RefreshOptComputeHeapState(
    OptComputeListState& state,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps) noexcept
{
    const UINT heapCount = static_cast<UINT>(activeDesktopHeaps.size());
    ID3D12DescriptorHeap* const hk0 = (heapCount > 0u) ? activeDesktopHeaps[0] : nullptr;
    ID3D12DescriptorHeap* const hk1 = (heapCount > 1u) ? activeDesktopHeaps[1] : nullptr;
    if (heapCount != state.heapCount || hk0 != state.heapKey0 || hk1 != state.heapKey1) {
        const auto heaps = ResolveBoundDescriptorHeaps(activeDesktopHeaps);
        state.heapCount = heapCount;
        state.heapKey0 = hk0;
        state.heapKey1 = hk1;
        if (state.viewHeap != heaps.view) {
            state.strideBridge = nullptr;
            state.liveStride = nullptr;
        }
        state.viewHeap = heaps.view;
        state.viewHeapNumDescriptors = heaps.viewCapacity;
        state.samplerHeap = heaps.sampler;
    }
}

void ApplyOptComputePipelineBindings(
    ID3D12GraphicsCommandList* desktop,
    OptComputeListState& state,
    ID3D12DescriptorHeap* fallbackSamplerHeap,
    ID3D12RootSignature* targetRoot,
    ID3D12PipelineState* targetPso,
    UINT udParam, UINT udCount, const uint32_t* udDwords) noexcept
{
    if (fallbackSamplerHeap && (state.lastFallbackViewHeap != state.viewHeap ||
                                state.lastFallbackSamplerHeap != fallbackSamplerHeap)) {
        ID3D12DescriptorHeap* const bindHeaps[2] = {state.viewHeap, fallbackSamplerHeap};
        desktop->SetDescriptorHeaps(2u, bindHeaps);
        state.InvalidateBindFilter();
        state.lastFallbackViewHeap = state.viewHeap;
        state.lastFallbackSamplerHeap = fallbackSamplerHeap;
    }
    if (state.lastDesktopRoot != targetRoot) {
        desktop->SetComputeRootSignature(targetRoot);
        state.lastDesktopRoot = targetRoot;
        state.lastUdParam = UINT_MAX;
        state.lastUdCount = 0u;
        state.lastRootVaValidMask = 0ull;
    }
    if (state.lastDesktopPso != targetPso) {
        desktop->SetPipelineState(targetPso);
        state.lastDesktopPso = targetPso;
    }
    if (state.lastUdParam != udParam ||
        state.lastUdCount != udCount ||
        (udCount > 0u &&
         std::memcmp(state.lastUdDwords.data(), udDwords,
                     static_cast<size_t>(udCount) * sizeof(uint32_t)) != 0)) {
        desktop->SetComputeRoot32BitConstants(udParam, udCount, udDwords, 0u);
        state.lastUdParam = udParam;
        state.lastUdCount = udCount;
        if (udCount > 0u) {
            std::memcpy(state.lastUdDwords.data(), udDwords,
                        static_cast<size_t>(udCount) * sizeof(uint32_t));
        }
    }
}

void BindOptComputeRootVa(
    ID3D12GraphicsCommandList* desktop,
    OptComputeListState& state,
    UINT paramIdx, D3D12_ROOT_PARAMETER_TYPE ptype,
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa) noexcept
{
    const bool canFilter = (paramIdx < state.lastRootVas.size());
    const uint64_t bit = canFilter ? (1ull << paramIdx) : 0ull;
    if (canFilter && (state.lastRootVaValidMask & bit) != 0ull &&
        state.lastRootVas[paramIdx] == gpuVa) {
        return;
    }
    if (ptype == D3D12_ROOT_PARAMETER_TYPE_CBV) {
        desktop->SetComputeRootConstantBufferView(paramIdx, gpuVa);
    } else if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
        desktop->SetComputeRootShaderResourceView(paramIdx, gpuVa);
    } else if (ptype == D3D12_ROOT_PARAMETER_TYPE_UAV) {
        desktop->SetComputeRootUnorderedAccessView(paramIdx, gpuVa);
    }
    if (canFilter) {
        state.lastRootVas[paramIdx] = gpuVa;
        state.lastRootVaValidMask |= bit;
    }
}

} // namespace cmdlist_binding_detail

namespace binding_detail {

namespace {

size_t HashBindingPair(const void* a, const void* b, size_t setMask) noexcept
{
    uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a)) ^
                 (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b)) * 0x9E3779B185EBCA87ull);
    x ^= x >> 33u;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33u;
    return static_cast<size_t>(x) & setMask;
}

void BuildPreResolvedComputeBinding(
    const pc_compat::translated_shader_cache::TranslatedComputePlan& plan,
    const pc_compat::scarlett_compute::RootSignatureCatalog::Entry& activeRoot,
    PreResolvedComputeBinding& out)
{
    namespace cache = pc_compat::translated_shader_cache;
    out = {};
    out.access = pc_compat::scarlett_compute::ClassifyComputeResourceAccess(plan, plan.cs.psv0);
    out.indexesGlobalHeap = cache::UsesDirectResourceHeap(plan.cs.featureMask);
    out.needsBindlessUmaRefresh = cache::NeedsBindlessHeapUmaRefresh(plan.cs.featureMask);
    out.hasBoundedRoots = std::any_of(
        plan.rootDescriptors.begin(), plan.rootDescriptors.end(),
        [](const auto& root) noexcept { return root.boundedTable; });
    out.effectiveUdCount = (std::max)(plan.cs.userDataDwords, 1u);
    out.canUseFastPack = (out.effectiveUdCount <= cache::kMaxUserDataDwords);

    std::array<uint64_t, (cache::kMaxUserDataDwords + 63u) / 64u> writtenUdMask{};
    uint64_t seenRootAddrSlotMask = 0ull;
    constexpr uint32_t kMaxConstDwords =
        pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam;

    for (const auto& u : plan.cs.userData) {
        if (u.index >= out.effectiveUdCount) {
            out.canUseFastPack = false;
        } else if (u.index < cache::kMaxUserDataDwords) {
            const uint64_t bit = uint64_t{1} << (u.index % 64u);
            auto& word = writtenUdMask[u.index / 64u];
            if ((word & bit) != 0ull) {
                out.canUseFastPack = false;
            } else {
                word |= bit;
            }
        }

        if (u.rootKind == cache::kRootKindConstants) {
            const bool rootAllowsZeroFallback =
                u.slot < activeRoot.params.size() &&
                activeRoot.params[u.slot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            const uint32_t rootNum32 = rootAllowsZeroFallback
                ? activeRoot.params[u.slot].num32BitValues : 0u;
            if (u.dword >= kMaxConstDwords || u.index >= 256u || u.dword >= 256u) {
                out.canUseFastPack = false;
                continue;
            }
            if (!out.constRuns.empty()) {
                auto& back = out.constRuns.back();
                const bool prevInRootRange = back.srcDword < back.rootNum32BitValues;
                const bool curInRootRange = u.dword < rootNum32;
                if (back.titleSlot == u.slot &&
                    UINT32{back.destUdIndex} + UINT32{back.count} == u.index &&
                    UINT32{back.srcDword} + UINT32{back.count} == u.dword &&
                    back.count < 255u &&
                    prevInRootRange == curInRootRange) {
                    ++back.count;
                    continue;
                }
            }
            PreResolvedComputeBinding::ConstRun run{};
            run.titleSlot = u.slot;
            run.destUdIndex = static_cast<uint8_t>(u.index);
            run.srcDword = static_cast<uint8_t>(u.dword);
            run.count = 1u;
            run.rootAllowsZeroFallback = rootAllowsZeroFallback;
            run.rootNum32BitValues = rootNum32;
            out.constRuns.push_back(run);
        } else if (u.rootKind == cache::kRootKindTable) {
            out.hasTableUd = true;
            PreResolvedComputeBinding::TableSlotPlan* target = nullptr;
            for (auto& existing : out.tables) {
                if (existing.titleSlot == u.slot) {
                    target = &existing;
                    break;
                }
            }
            if (!target) {
                PreResolvedComputeBinding::TableSlotPlan t{};
                t.titleSlot = u.slot;
                out.tables.push_back(t);
                target = &out.tables.back();
            }
            if (target->udIndexCount < PreResolvedComputeBinding::TableSlotPlan::kMaxUdTargets &&
                u.index < 256u) {
                target->udIndices[target->udIndexCount++] = static_cast<uint8_t>(u.index);
            } else {
                out.canUseFastPack = false;
            }
        } else if (u.rootKind == cache::kRootKindOther) {
            switch (u.otherCode) {
            case cache::kUserDispatchThreadsX:
                out.hasDispatchThreadsXUd = true;
                break;
            case cache::kUserViewAddressLo:
            case cache::kUserViewAddressHi: {
                out.hasViewAddrSpecialUd = true;
                bool dup = false;
                for (const auto& existing : out.memViewAddrEntries) {
                    if (existing.slot == u.slot && existing.dword == u.dword) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    out.memViewAddrEntries.push_back({u.slot, u.dword});
                }
                break;
            }
            case cache::kUserRootAddressLo:
            case cache::kUserRootAddressHi: {
                out.hasRootAddrUd = true;
                const uint64_t slotBit = (u.slot < 64u) ? (uint64_t{1} << u.slot) : 0ull;
                bool dup = (slotBit != 0ull && (seenRootAddrSlotMask & slotBit) != 0ull);
                if (!dup && slotBit == 0ull) {
                    for (const auto& existing : out.memRootAddrSlots) {
                        if (existing.slot == u.slot) {
                            dup = true;
                            break;
                        }
                    }
                }
                if (!dup) {
                    seenRootAddrSlotMask |= slotBit;
                    const bool isUav =
                        u.slot < activeRoot.params.size() &&
                        activeRoot.params[u.slot].type == D3D12_ROOT_PARAMETER_TYPE_UAV;
                    out.memRootAddrSlots.push_back({u.slot, isUav});
                }
                break;
            }
            case cache::kUserBvhEmpty:
            case cache::kUserMemoryBase:
            case cache::kUserViewBias:
            case cache::kUserNanSlot:
            case cache::kUserRtGeometryHeapBase:
                break;
            default:
                out.canUseFastPack = false;
                break;
            }
            out.specialUds.push_back({u.index, u.slot, u.otherCode, u.dword});
        } else {
            out.canUseFastPack = false;
        }
    }

    // Pre-validate static half-view contract once per (plan, root).
    out.planHasHalfViews =
        (((plan.featureMask | plan.cs.featureMask) & cache::kFeatHalfViews) != 0u) ||
        plan.cs.HasHalfViews();
    if (out.planHasHalfViews) {
        if (!plan.cs.HasHalfViews()) {
            out.halfViewsStaticValid = false;
            out.halfViewsFailIsLimit = false;
            out.halfViewsStaticFailReason = "translated-half-views-missing-metadata";
        } else {
            constexpr UINT kMaxHalfViewSpan = 4096u;
            for (const auto& place : plan.cs.halfViews) {
                if (!place.IsDescriptorSlotAligned()) {
                    out.halfViewsStaticValid = false;
                    out.halfViewsFailIsLimit = false;
                    out.halfViewsStaticFailReason = "translated-half-views-unaligned-place";
                    out.halfViewsStaticFailSlot = place.rootSlot;
                    break;
                }
                bool inUserDataTable = false;
                for (const auto& t : out.tables) {
                    if (t.titleSlot == place.rootSlot) {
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
                if (place.rootSlot >= cache::kMinSyntheticRootSlot ||
                    !inUserDataTable || isRootDesc ||
                    !activeRoot.AcceptsDescriptorTable(place.rootSlot)) {
                    out.halfViewsStaticValid = false;
                    out.halfViewsFailIsLimit = false;
                    out.halfViewsStaticFailReason = "translated-half-views-unsupported-slot";
                    out.halfViewsStaticFailSlot = place.rootSlot;
                    break;
                }
                if (relIdx == UINT32_MAX || relIdx + 1u > kMaxHalfViewSpan ||
                    (plan.viewHeapLimit != 0u && relIdx >= plan.viewHeapLimit)) {
                    out.halfViewsStaticValid = false;
                    out.halfViewsFailIsLimit = true;
                    out.halfViewsStaticFailReason = "translated-half-views-slot-oob";
                    out.halfViewsStaticFailSlot = place.rootSlot;
                    break;
                }
                if (std::find(out.halfViewRequiredSlots.begin(), out.halfViewRequiredSlots.end(),
                              place.rootSlot) == out.halfViewRequiredSlots.end()) {
                    out.halfViewRequiredSlots.push_back(place.rootSlot);
                }
            }
        }
    }

    // Pre-resolve descriptor table metadata, half-view slices, and root table estimates.
    constexpr UINT kMaxHalfViewSpan = 4096u;
    for (auto& t : out.tables) {
        const uint8_t titleSlot = t.titleSlot;
        const bool acceptsTable = activeRoot.AcceptsDescriptorTable(titleSlot);
        t.boundedTable = acceptsTable &&
            !activeRoot.params[titleSlot].tableHasUnboundedRange &&
            activeRoot.params[titleSlot].tableDescriptorCount != 0u;
        const bool rootHasCbv = activeRoot.TableHasCbvRange(titleSlot);
        const auto shaderSpan = plan.cs.TableSpan(titleSlot);
        t.shaderSpanDescriptors = shaderSpan.descriptors;
        const UINT rawBoundedCount = t.boundedTable
            ? activeRoot.params[titleSlot].tableDescriptorCount : 0u;
        t.samplerTable = acceptsTable &&
            !activeRoot.params[titleSlot].ranges.empty() &&
            activeRoot.params[titleSlot].ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;

        if (out.planHasHalfViews) {
            std::array<uint32_t, 64u> halfViewSlots{};
            uint32_t halfViewCount = 0u;
            uint32_t halfRequiredSpan = 0u;
            uint32_t halfUnalignedCount = 0u;
            if (!pc_compat::CollectHalfViewRelativeSlotsForTable(
                    plan.cs.halfViews, titleSlot, 0u,
                    halfViewSlots.data(), static_cast<uint32_t>(halfViewSlots.size()),
                    halfViewCount, &halfRequiredSpan, &halfUnalignedCount) ||
                halfUnalignedCount != 0u) {
                t.halfViewStaticError = true;
                t.halfViewStaticFailReason = "half-view-invalid-places";
            } else if (halfViewCount > 0u) {
                if (halfRequiredSpan == 0u || halfRequiredSpan > kMaxHalfViewSpan) {
                    t.halfViewStaticError = true;
                    t.halfViewStaticFailReason = "half-view-invalid-span";
                } else {
                    t.slotHasHalfViews = true;
                    t.halfRequiredSpan = halfRequiredSpan;
                    t.halfViewOffset = static_cast<uint32_t>(out.flatHalfViewSlots.size());
                    t.halfViewCount = halfViewCount;
                    out.flatHalfViewSlots.insert(
                        out.flatHalfViewSlots.end(),
                        halfViewSlots.data(), halfViewSlots.data() + halfViewCount);
                    t.halfViewSig = pc_compat::ComputeHalfViewOverrideSignature(
                        std::span<const uint32_t>(halfViewSlots.data(), halfViewCount));
                }
            }
        }

        if (shaderSpan.descriptors != 0u) {
            t.baseTableCount = shaderSpan.descriptors;
        } else if (t.boundedTable) {
            t.baseTableCount = rawBoundedCount;
        } else {
            t.baseTableCount = activeRoot.EstimateTableDescriptorCount(titleSlot, 64u, UINT_MAX);
        }
        if (t.slotHasHalfViews) {
            t.baseTableCount = (std::max)(t.baseTableCount, t.halfRequiredSpan);
        }
        t.hasExactAccessFlags = shaderSpan.HasExactAccessFlags();
        t.shaderMayReadCbv = t.hasExactAccessFlags
            ? shaderSpan.MayAccessCbv()
            : ((shaderSpan.descriptors != 0u) ? shaderSpan.hasCbv : rootHasCbv);
        t.mayAccessBufferSrv = shaderSpan.MayAccessBufferSrv();
        t.mayAccessTextureSrv = shaderSpan.MayAccessTextureSrv();
        t.mayAccessUav = shaderSpan.MayAccessAnyUav();
        t.reqFullSpan = t.slotHasHalfViews || shaderSpan.descriptors != 0u || t.boundedTable;
    }

    if (plan.memory.Required()) {
        const UINT paramLimit = static_cast<UINT>((std::min)(
            activeRoot.params.size(),
            static_cast<size_t>(pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams)));
        for (UINT slot = 0u; slot < paramLimit; ++slot) {
            if (activeRoot.params[slot].type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                out.memBuilderUavRootSlots.push_back(static_cast<uint8_t>(slot));
            }
        }
    }

    if (out.hasBoundedRoots) {
        out.rootDescViewBias.resize(plan.rootDescriptors.size());
        for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
            const auto& rd = plan.rootDescriptors[i];
            if (!rd.boundedTable) {
                continue;
            }
            auto& dst = out.rootDescViewBias[i];
            for (const auto& su : out.specialUds) {
                if (su.otherCode == cache::kUserViewBias &&
                    su.slot == rd.titleSlot &&
                    su.udIndex < cache::kMaxUserDataDwords) {
                    if (dst.count < PreResolvedComputeBinding::RootDescViewBias::kMaxTargets &&
                        su.udIndex < 256u) {
                        dst.udIndices[dst.count++] = static_cast<uint8_t>(su.udIndex);
                    } else {
                        dst.overflowed = true;
                    }
                }
            }
        }
    }
}

void BuildPreResolvedGraphicsTablePlan(
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
    PreResolvedGraphicsTablePlan& out)
{
    namespace cache = pc_compat::translated_shader_cache;
    out.slots.clear();
    constexpr size_t kMaxGfxTableSlots = pc_compat::scarlett_compute::StagedRootConstants::kMaxParams;

    const auto includeStage = [&](const cache::TranslatedStagePlan& stage) {
        uint64_t seenStageMask = 0ull;
        for (const auto& entry : stage.userData) {
            if (entry.rootKind != cache::kRootKindTable || entry.slot >= kMaxGfxTableSlots) {
                continue;
            }
            const uint64_t bit = uint64_t{1} << entry.slot;
            if ((seenStageMask & bit) != 0ull) {
                continue;
            }
            seenStageMask |= bit;
            PreResolvedGraphicsTablePlan::SlotSpec* spec = nullptr;
            for (auto& existing : out.slots) {
                if (existing.slot == entry.slot) {
                    spec = &existing;
                    break;
                }
            }
            if (!spec) {
                PreResolvedGraphicsTablePlan::SlotSpec s{};
                s.slot = entry.slot;
                out.slots.push_back(s);
                spec = &out.slots.back();
            }
            const auto span = stage.TableSpan(entry.slot);
            if (span.HasExactAccessFlags()) {
                spec->unionAccessFlags |= span.accessFlags;
            } else {
                spec->allStagesExactAccess = false;
            }
            if (span.descriptors != 0u) {
                spec->shaderDescriptors = (std::max)(spec->shaderDescriptors, span.descriptors);
                spec->shaderHasCbv |= span.hasCbv;
            } else {
                spec->needsRootFallback = true;
            }
        }
    };

    includeStage(plan.hasMs ? plan.ms : plan.vs);
    if (plan.hasPs) {
        includeStage(plan.ps);
    }
}

} // namespace

const PreResolvedComputeBinding* AcquirePreResolvedComputeBinding(
    const std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedComputePlan>& planSp,
    const std::shared_ptr<const pc_compat::scarlett_compute::RootSignatureCatalog::Entry>& rootSp) noexcept
try
{
    if (!planSp || !rootSp) {
        return nullptr;
    }
    static constexpr size_t kSetCount = 32u;
    static constexpr size_t kWays = 2u;
    struct Way {
        bool valid = false;
        const pc_compat::translated_shader_cache::TranslatedComputePlan* planPtr = nullptr;
        const pc_compat::scarlett_compute::RootSignatureCatalog::Entry* rootPtr = nullptr;
        std::weak_ptr<const pc_compat::translated_shader_cache::TranslatedComputePlan> planWeak;
        std::weak_ptr<const pc_compat::scarlett_compute::RootSignatureCatalog::Entry> rootWeak;
        PreResolvedComputeBinding binding{};
    };
    struct Set {
        std::array<Way, kWays> ways{};
        uint8_t nextVictim = 0u;
    };
    struct Cache {
        std::array<Set, kSetCount> sets{};
    };
    static thread_local std::unique_ptr<Cache> s_cache;
    Cache* cache = s_cache.get();
    if (!cache) {
        s_cache = std::make_unique<Cache>();
        cache = s_cache.get();
    }
    const auto* const planPtr = planSp.get();
    const auto* const rootPtr = rootSp.get();
    auto& set = cache->sets[HashBindingPair(planPtr, rootPtr, kSetCount - 1u)];
    for (size_t w = 0u; w < kWays; ++w) {
        auto& way = set.ways[w];
        if (way.valid && way.planPtr == planPtr && way.rootPtr == rootPtr &&
            !way.planWeak.expired() && !way.rootWeak.expired()) {
            set.nextVictim = static_cast<uint8_t>(w ^ 1u);
            return &way.binding;
        }
    }
    const size_t victim = static_cast<size_t>(set.nextVictim & 1u);
    set.nextVictim = static_cast<uint8_t>(victim ^ 1u);
    auto& dst = set.ways[victim];
    dst.valid = false;
    BuildPreResolvedComputeBinding(*planPtr, *rootPtr, dst.binding);
    dst.planPtr = planPtr;
    dst.rootPtr = rootPtr;
    dst.planWeak = planSp;
    dst.rootWeak = rootSp;
    dst.valid = true;
    return &dst.binding;
}
catch (...) {
    return nullptr;
}

const PreResolvedGraphicsTablePlan* AcquirePreResolvedGraphicsTablePlan(
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept
try
{
    static constexpr size_t kSetCount = 32u;
    static constexpr size_t kWays = 2u;
    struct Way {
        bool valid = false;
        const pc_compat::translated_shader_cache::TranslatedGraphicsPlan* planPtr = nullptr;
        std::array<uint8_t, 32> hostIdentity{};
        std::array<uint8_t, 32> primarySha256{};
        std::array<uint8_t, 32> psSha256{};
        bool hasMs = false;
        bool hasPs = false;
        size_t primaryUdSize = 0u;
        size_t psUdSize = 0u;
        PreResolvedGraphicsTablePlan tablePlan{};
    };
    struct Set {
        std::array<Way, kWays> ways{};
        uint8_t nextVictim = 0u;
    };
    struct Cache {
        std::array<Set, kSetCount> sets{};
    };
    static thread_local std::unique_ptr<Cache> s_cache;
    Cache* cache = s_cache.get();
    if (!cache) {
        s_cache = std::make_unique<Cache>();
        cache = s_cache.get();
    }
    auto hasAnyNonZero = [](const std::array<uint8_t, 32>& a) noexcept -> bool {
        for (uint8_t b : a) {
            if (b != 0u) return true;
        }
        return false;
    };
    const bool hasStableIdentity =
        hasAnyNonZero(plan.hostPipelineIdentity) ||
        hasAnyNonZero(plan.primarySha256) ||
        hasAnyNonZero(plan.psSha256);
    const auto* const planPtr = &plan;
    const size_t primaryUdSize = (plan.hasMs ? plan.ms : plan.vs).userData.size();
    const size_t psUdSize = plan.hasPs ? plan.ps.userData.size() : 0u;
    auto& set = cache->sets[HashBindingPair(planPtr, nullptr, kSetCount - 1u)];
    if (hasStableIdentity) {
        for (size_t w = 0u; w < kWays; ++w) {
            auto& way = set.ways[w];
            if (way.valid && way.planPtr == planPtr &&
                way.hasMs == plan.hasMs && way.hasPs == plan.hasPs &&
                way.primaryUdSize == primaryUdSize && way.psUdSize == psUdSize &&
                way.hostIdentity == plan.hostPipelineIdentity &&
                way.primarySha256 == plan.primarySha256 &&
                way.psSha256 == plan.psSha256) {
                set.nextVictim = static_cast<uint8_t>(w ^ 1u);
                return &way.tablePlan;
            }
        }
    }
    const size_t victim = static_cast<size_t>(set.nextVictim & 1u);
    set.nextVictim = static_cast<uint8_t>(victim ^ 1u);
    auto& dst = set.ways[victim];
    dst.valid = false;
    BuildPreResolvedGraphicsTablePlan(plan, dst.tablePlan);
    dst.planPtr = planPtr;
    dst.hostIdentity = plan.hostPipelineIdentity;
    dst.primarySha256 = plan.primarySha256;
    dst.psSha256 = plan.psSha256;
    dst.hasMs = plan.hasMs;
    dst.hasPs = plan.hasPs;
    dst.primaryUdSize = primaryUdSize;
    dst.psUdSize = psUdSize;
    dst.valid = hasStableIdentity;
    return &dst.tablePlan;
}
catch (...) {
    return nullptr;
}

} // namespace binding_detail

} // namespace pc_compat::d3d12_internal
