#include "d3d12_xs_internal.h"
#include "cmdlist_telemetry.h"
#include "gpu_pass_profiler.h"
#include "../scarlett_present_capture.h"
#include "translated_gfx/direct_bindless_shadow_sync.h"
#include "translated_gfx/translated_gfx_internal.h"
#include "binding/binding_internal.h"
#include "binding/pre_resolved_binding.h"
#include "binding/uav_shadow_copy.h"
#include "binding/root_buffer_range.h"
#include "binding/translated_ia.h"
#include "cmdlist/cmdlist_barriers_state.h"
#include "cmdlist/cmdlist_core_internal.h"
#include "uma/uma_buffer_refresh.h"
#include "uma/uma_native_root_cbv.h"
#include "../memory/scarlett_texture_readback.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_sync_diagnostics.h"
#include "../hwrt/scarlett_hwrt.h"
#include "../srv_backing/srv_backing_layout.h"
#include "../translated/graphics_resource_access.h"
#include "../translated/translated_pipeline_library.h"
#include "../translated/translated_runtime_helpers.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <climits>
#include <cstdio>
#include <memory>
#include <new>

namespace pc_compat::d3d12_internal {
namespace {

namespace gfx = pc_compat::translated_gfx;
namespace cache = pc_compat::translated_shader_cache;

void CaptureExposureRtvImpl(ScarlettCommandList& list, const std::array<uint8_t, 32u>& shader,
                            ID3D12PipelineState* pso) noexcept
try {
    using Probe = ScarlettPassProbeCapture;
    if (!list.activePassShared) return;
    const auto frame = list.activePassShared->NextCaptureFrame();
    if (!Probe::IsTarget3dFrame(frame.scene)) return;
    const auto& view = list.clearAttachments.color[0];
    auto* const resource = view.resource.Get();
    const bool exposureDigest = Probe::IsExposureShader(shader);
    if (!list.cachedDesktopDevice || list.desktopGfxCache.boundRtvCount == 0u || !resource ||
        resource != list.desktopGfxCache.boundRtvResources[0]) {
        if (exposureDigest) {
            Probe::WriteExposureRejected(frame, "no-matching-native-rtv", {}, view.format, view.mipSlice);
        }
        return;
    }
    const auto desc = resource->GetDesc();
    if (!exposureDigest) {
        // Only an exposure-shaped target (single-texel FP32x4 mip) with a
        // different digest is diagnostic; ordinary fullscreen draws stay silent.
        const bool exposureShaped = Probe::IsExposureMip(desc, view.mipSlice) &&
            (desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
             desc.Format == DXGI_FORMAT_R32G32B32A32_TYPELESS ||
             view.format == DXGI_FORMAT_R32G32B32A32_FLOAT);
        if (exposureShaped && view.planeSlice == 0u) {
            UINT64 shaderLo = 0ull;
            std::memcpy(&shaderLo, shader.data(), sizeof(shaderLo));
            Probe::WriteExposureMismatch(frame, desc, view.format, view.mipSlice, shaderLo);
        }
        return;
    }
    if (view.planeSlice != 0u || view.firstArraySlice != 0u || (view.arraySize != 1u && view.arraySize != UINT_MAX) ||
        !Probe::IsExposureMip(desc, view.mipSlice)) {
        Probe::WriteExposureRejected(frame, "non-single-texel-rtv", desc, view.format, view.mipSlice);
        return;
    }
    if (!list.textureStates.IsTracked(resource)) {
        Probe::WriteExposureRejected(frame, "untracked-rtv", desc, view.format, view.mipSlice);
        return;
    }
    const auto state = list.textureStates.Lookup(resource, view.mipSlice);
    if (state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        Probe::WriteExposureRejected(frame, "rtv-state", desc, view.format, view.mipSlice, state);
        return;
    }
    ScarlettResourceAddressRegistry::SpanMetadata meta{};
    if (list.resourceRegistry) (void)list.resourceRegistry->TryPeekByNativeMetadata(resource, meta);
    // Allocate the submission lease slot before emitting commands that use it.
    if (list.gbufferDrawBeforeLeases.size() == list.gbufferDrawBeforeLeases.capacity()) {
        list.gbufferDrawBeforeLeases.reserve(list.gbufferDrawBeforeLeases.size() + 1u);
    }
    if (auto lease = Probe::TryRecordExposureTarget(*list.cachedDesktopDevice.Get(), *list.desktop.Get(),
            frame, *resource, view.format, view.mipSlice, meta.token, shader, list.recentOpTotal - 1u, pso)) {
        list.gbufferDrawBeforeLeases.push_back(std::move(lease));
    }
} catch (...) {
    // Optional diagnostics must not change the result of the title draw.
}

} // namespace

namespace translated_gfx_detail {
namespace {

HRESULT WaitForDemandedGraphicsOverlay(
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding,
    bool indirectDemand) noexcept
{
    const auto& slot = binding.translatedOverlay.Slot();
    if (!slot) return E_FAIL;
    if (slot->LoadRaw()) return S_OK;
    if (!slot->HasPendingCompilation()) return slot->DemandStatus();
    constexpr uint32_t waitMs = cache::kCriticalPsoDemandTimeoutMs;
    const auto start = std::chrono::steady_clock::now();
    sync_diag::Note(sync_diag::GfxWaitBegin, sync_diag::Ptr(slot.get()), waitMs,
        slot->IsScreenPassPriority(), indirectDemand);
    const HRESULT hr = slot->ResolveDemandedOverlay(waitMs, cache::kPsoDemandPollMs);
    sync_diag::Note(sync_diag::GfxWaitEnd, sync_diag::Ptr(slot.get()),
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count()),
        slot->LoadRaw() != nullptr, static_cast<uint32_t>(hr));
    return hr;
}

UINT ComputeExactTableDescriptorSpan(
    const scarlett_compute::RootSignatureCatalog::Entry& entry, UINT slot, bool* outUnboundedOrDefault = nullptr) noexcept
{
    constexpr UINT kDefaultTableCount = 64u;
    constexpr UINT kUnboundedMinCount = 256u;
    constexpr UINT kUnboundedMaxCount = 4096u;
    if (outUnboundedOrDefault) {
        *outUnboundedOrDefault = false;
    }
    if (slot >= entry.params.size()) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        return kDefaultTableCount;
    }
    const auto& p = entry.params[slot];
    if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        return kDefaultTableCount;
    }
    // The Scarlett b27/space1 indirect layout declares a single CBV even
    // when its address names a packed table. Translated shaders index the
    // actual descriptors relative to that address (including slots 5 and 6).
    if (p.ranges.size() == 1u) {
        const auto& range = p.ranges.front();
        if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV &&
            range.baseShaderRegister == 27u && range.registerSpace == 1u &&
            range.numDescriptors == 1u &&
            (range.offsetInDescriptorsFromTableStart == 0u ||
             range.offsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)) {
            constexpr UINT kPackedIndirectGraphicsSpan = 8u;
            return kPackedIndirectGraphicsSpan;
        }
    }
    UINT cursor = 0u;
    UINT maxBoundedEnd = 0u;
    bool hasUnbounded = p.tableHasUnboundedRange;
    for (const auto& range : p.ranges) {
        const UINT start = (range.offsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
            ? (cursor == UINT_MAX ? maxBoundedEnd : cursor)
            : range.offsetInDescriptorsFromTableStart;
        if (range.numDescriptors == UINT_MAX) {
            hasUnbounded = true;
            if (start > maxBoundedEnd) {
                maxBoundedEnd = start;
            }
            cursor = UINT_MAX;
        } else {
            const UINT64 end64 = static_cast<UINT64>(start) + static_cast<UINT64>(range.numDescriptors);
            const UINT end = static_cast<UINT>((std::min)(end64, UINT64{UINT_MAX}));
            if (end > maxBoundedEnd) {
                maxBoundedEnd = end;
            }
            cursor = end;
        }
    }
    if (p.tableDescriptorCount > maxBoundedEnd) {
        maxBoundedEnd = p.tableDescriptorCount;
    }
    if (hasUnbounded) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        const UINT bounded = (std::max)(maxBoundedEnd, kUnboundedMinCount);
        return (std::min)(bounded, kUnboundedMaxCount);
    }
    if (maxBoundedEnd == 0u) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        return kDefaultTableCount;
    }
    if (maxBoundedEnd > kUnboundedMaxCount) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        return kUnboundedMaxCount;
    }
    return maxBoundedEnd;
}

void BindTranslatedOutputAndRasterStateImpl(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    bool countForGbufferCapture) noexcept;

bool RecordTextureUavShadowSync(
    ScarlettCommandList& list,
    const pc_compat::ScarlettDescriptorBridge& descriptors,
    const pc_compat::ScarlettDescriptorBridge::UavShadowEntry& entry,
    bool preSync,
    bool* clobbered) noexcept
{
    cmdlist_core_detail::FlushPendingBarriersIfAny(&list);
    // OM setup can change tracked attachment states between pre- and post-sync.
    const auto states = list.textureStates.LookupStates(entry.sourceNativeResource.Get());
    constexpr auto shadowState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (preSync) {
        return descriptors.RecordUavShadowPreSync(
            list.desktop.Get(), entry, states.uniform, shadowState, &list.transferResources,
            clobbered, states.subresources,
            cmdlist_core_detail::DepthTwinPipelineStatisticsConflict(list, entry.isDepthStencil));
    }
    return descriptors.RecordUavShadowPostSync(
        list.desktop.Get(), entry, states.uniform, shadowState, &list.transferResources,
        clobbered, states.subresources, entry.isDepthStencil && cmdlist_core_detail::DepthTwinSyncRequiresCopy(list),
        cmdlist_core_detail::DepthTwinPipelineStatisticsConflict(list, entry.isDepthStencil));
}

bool RecordUavShadowPreSyncEntries(
    TranslatedResolvers& state,
    const pc_compat::ScarlettDescriptorBridge::UavShadowEntry* shadows,
    size_t shadowCount) noexcept
try
{
    if (!shadows || shadowCount == 0u || !state.list.desktop || !state.list.descriptors) {
        return true;
    }
    ID3D12GraphicsCommandList* const desktop = state.list.desktop.Get();
    struct ClobberRestoreGuard {
        TranslatedResolvers& resolvers;
        bool anyClobbered = false;
        explicit ClobberRestoreGuard(TranslatedResolvers& r) noexcept : resolvers(r) {}
        ~ClobberRestoreGuard() noexcept
        {
            if (anyClobbered) {
                resolvers.list.RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
                resolvers.list.desktopGfxCache.InvalidateAll();
            }
        }
    } restoreGuard(state);
    // The indirect path resets the live count between chunks.
    state.uavShadowSynced.resize(state.uavShadowSyncCount);
    state.uavShadowSynced.reserve(state.uavShadowSynced.size() + shadowCount);
    for (size_t idx = 0u; idx < shadowCount; ++idx) {
        const auto& entry = shadows[idx];
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            state.lastTableResolveHr = E_INVALIDARG;
            return false;
        }
        bool dup = false;
        for (UINT k = 0u; k < state.uavShadowSyncCount; ++k) {
            const auto& prevItem = state.uavShadowSynced[k];
            const auto& prev = prevItem.entry;
            if (binding_common::IsSameShadowCopy(prev, entry)) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_COMMON;
        const auto shadowDesc = shadowRes->GetDesc();
        const bool isBufShadow = shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        UINT64 bufferCopyBytes = 0ull;
        if (isBufShadow) {
            const auto plan = binding_common::PlanBufferShadowCopy(entry, shadowDesc);
            bufferCopyBytes = plan.bytes;
            // Never expose an uninitialized shadow after a missing or
            // truncated copy, or record a copy without both lifetime pins.
            if (!bufferCopyBytes || (entry.copyByteSize && bufferCopyBytes != entry.copyByteSize)) {
                state.lastTableResolveHr = E_INVALIDARG;
                return false;
            }
            if (!RetainResource(state.list, srcRes) || !RetainResource(state.list, shadowRes)) {
                state.lastTableResolveHr = E_OUTOFMEMORY;
                return false;
            }
            ComPtr<ID3D12Device> devHold;
            binding_detail::RefreshBufferShadowSource(
                MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
                entry, bufferCopyBytes, state.list.slotMemoryUsedInList, true);
            srcState = plan.uploadSource ? D3D12_RESOURCE_STATE_GENERIC_READ
                                  : state.list.computeRecording.UmaPoolStateBeforeCopy(srcRes);
        }
        constexpr auto graphicsSrvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const D3D12_RESOURCE_STATES bufferUseState = entry.readOnly
            ? graphicsSrvState
            : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (isBufShadow) {
            // Ensure any deferred UAV barriers on this command list are visible
            // before copying from the source buffer into the shadow buffer.
            cmdlist_core_detail::FlushPendingBarriersIfAny(&state.list);
            // Transition directly from COPY_DEST to shader use after the copy.
            binding_common::RecordBufferShadowCopy(desktop, entry, srcState, bufferUseState, bufferCopyBytes, false);
        }
        bool clobbered = false;
        const bool synced = isBufShadow || RecordTextureUavShadowSync(
            state.list, *state.list.descriptors, entry, true, &clobbered);
        if (clobbered) {
            restoreGuard.anyClobbered = true;
        }
        if (!synced && entry.isDepthStencil) {
            state.lastTableResolveHr = DXGI_ERROR_UNSUPPORTED;
            return false;
        }
        if (synced) {
            if (!entry.readOnly) {
                state.list.NotifyIndirectClampBarrierOrWrite(shadowRes);
            }
            state.uavShadowSynced.push_back({entry, bufferUseState, bufferCopyBytes});
            ++state.uavShadowSyncCount;
        }
    }
    if (restoreGuard.anyClobbered) {
        restoreGuard.anyClobbered = false;
        state.list.RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
        state.list.desktopGfxCache.InvalidateAll();
        if (FAILED(state.list.recordingStatus)) {
            state.lastTableResolveHr = state.list.recordingStatus;
            return false;
        }
        // RestoreDesktopGraphicsAndHeapsAfterInternalBlit binds raw title
        // attachments and unclamped scissors and omits stencil ref, blend
        // factor, and depth bounds. Re-apply the draw's translated output and
        // raster state so mid-draw depth-twin pre-syncs never clobber it.
        BindTranslatedOutputAndRasterStateImpl(state.list, state.plan, false);
        if (FAILED(state.list.recordingStatus)) {
            state.lastTableResolveHr = state.list.recordingStatus;
            return false;
        }
    }
    return true;
}
catch (...) {
    state.lastTableResolveHr = E_OUTOFMEMORY;
    return false;
}

bool RecordUavShadowPreSyncForLease(
    TranslatedResolvers& state,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease) noexcept
{
    if (!lease || lease->UavShadows().empty()) {
        return true;
    }
    return RecordUavShadowPreSyncEntries(state, lease->UavShadows().data(), lease->UavShadows().size());
}

bool RecordUavShadowPreSyncForDirectTable(
    TranslatedResolvers& state,
    UINT64 titleHandle,
    UINT tableCount) noexcept
{
    if (!state.list.descriptors || titleHandle == 0ull || tableCount == 0u) {
        return true;
    }
    thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_directShadows;
    struct ClearOnExit {
        std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& vec;
        ~ClearOnExit() noexcept { vec.clear(); }
    } clearGuard{s_directShadows};
    if (state.list.descriptors->CollectUavShadowsForGpuRange(
            D3D12_GPU_DESCRIPTOR_HANDLE{titleHandle}, tableCount, s_directShadows) > 0u) {
        return RecordUavShadowPreSyncEntries(state, s_directShadows.data(), s_directShadows.size());
    }
    return true;
}

thread_local bool g_lastRootVaRecordedGpuCopy = false;

// Stable native-resource resolution for registered buffer root VAs, keyed by
// registry instance, buffer mutation epoch, binding token and the peeked
// SpanMetadata fields. A hit is only used after the current registration has
// been re-peeked and every key field still matches, and the type/range proof
// (CanBindRootBuffer) is recomputed from the cached descriptor. Per-type
// content work (CBV staging/refresh, SRV/UAV UMA refresh, UAV GPU-written
// marking) still runs on every call; only registry ResolveAny, lazy-buffer
// materialization choice, GetDesc and repeated GetGPUVirtualAddress are
// avoided. Entries are stored only for registrations that already had a
// native resource at peek time, so lazy/proxy materialization always takes
// the slow path.
//
// Lifetime boundary: each entry holds a strong ComPtr reference. Entries
// are released only when their direct-mapped forward slot is overwritten
// by a different key, when ClearCurrentThreadGraphicsRootVaStableCache()
// runs (the command-list Reset path), or when the cache generation moves
// (device final release, checked at next lookup/store on this thread).
// They are intentionally not released
// by the thread_local destructor: recording threads are long-lived, so
// overwrite and the explicit clear are the release points that bound how
// long retired native resources stay resident. An idle thread therefore
// retains at most kSlots strong references until its next lookup, store,
// or Reset; budget trimming cannot reclaim those references remotely.
struct GraphicsRootVaStableCache {
    static constexpr size_t kSlots = 64u;
    struct Entry {
        bool valid = false;
        UINT64 registryId = 0ull;
        UINT64 bufferEpoch = 0ull;
        UINT64 lookupVa = 0ull;
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_CBV;
        UINT64 token = 0ull;
        UINT64 nativeIdentity = 0ull;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 offset = 0ull;
        UINT64 nativeBaseOffset = 0ull;
        bool isProjectedBuffer = false;
        D3D12_RESOURCE_DESC metaDesc{};
        D3D12_RESOURCE_DESC resolvedDesc{};
        D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        ComPtr<ID3D12Resource> native;
    };
    // Bounded reverse index (resource + gpuVa + type -> forward slot) so
    // LookupGraphicsRootVaStableBase is O(1) instead of a 64-entry scan.
    // A reverse hit is only trusted after every identity field of the
    // forward entry has been revalidated, so an overwritten forward slot
    // or a colliding reverse slot degrades to a miss, never a stale base.
    static constexpr size_t kReverseSlots = 128u;
    struct ReverseEntry {
        bool valid = false;
        uint32_t forwardIndex = 0u;
    };
    std::array<Entry, kSlots> entries{};
    std::array<ReverseEntry, kReverseSlots> reverse{};
    // Cache generation observed at last sync; a mismatch against the global
    // generation clears every entry (releasing strong references) before
    // further lookup or store on this thread.
    UINT64 generation = 0ull;

    void SyncGeneration(std::atomic<UINT64>& globalGeneration) noexcept
    {
        const UINT64 cur = globalGeneration.load(std::memory_order_relaxed);
        if (generation != cur) {
            Clear();
            generation = cur;
        }
    }

    static size_t SlotFor(UINT64 registryId, UINT64 lookupVa,
                          D3D12_ROOT_PARAMETER_TYPE type) noexcept
    {
        UINT64 h = lookupVa ^ (registryId * 0x9E3779B97F4A7C15ull);
        h ^= static_cast<UINT64>(type) * 0xBF58476D1CE4E5B9ull;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return static_cast<size_t>(h) & (kSlots - 1u);
    }

    static size_t ReverseSlotFor(ID3D12Resource* resource, D3D12_GPU_VIRTUAL_ADDRESS gpuVa,
                                 D3D12_ROOT_PARAMETER_TYPE type) noexcept
    {
        UINT64 h = gpuVa ^
            (static_cast<UINT64>(reinterpret_cast<uintptr_t>(resource)) * 0x9E3779B97F4A7C15ull);
        h ^= static_cast<UINT64>(type) * 0xBF58476D1CE4E5B9ull;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return static_cast<size_t>(h) & (kReverseSlots - 1u);
    }

    void Clear() noexcept
    {
        for (auto& entry : entries) {
            entry = Entry{};
        }
        for (auto& slot : reverse) {
            slot = ReverseEntry{};
        }
    }
};
std::atomic<UINT64> g_graphicsRootVaStableCacheGeneration{1ull};
thread_local GraphicsRootVaStableCache g_graphicsRootVaStableCache{};

bool LookupGraphicsRootVaStableBase(
    ID3D12Resource* resource, D3D12_GPU_VIRTUAL_ADDRESS gpuVa,
    D3D12_ROOT_PARAMETER_TYPE type, UINT64 registryId, UINT64 bufferEpoch,
    D3D12_GPU_VIRTUAL_ADDRESS& outBaseGpuVa) noexcept
{
    outBaseGpuVa = 0ull;
    if (!resource || !gpuVa) {
        return false;
    }
    auto& cache = g_graphicsRootVaStableCache;
    cache.SyncGeneration(g_graphicsRootVaStableCacheGeneration);
    const auto& rev = cache.reverse[GraphicsRootVaStableCache::ReverseSlotFor(resource, gpuVa, type)];
    if (!rev.valid || rev.forwardIndex >= g_graphicsRootVaStableCache.kSlots) {
        return false;
    }
    const auto& e = cache.entries[rev.forwardIndex];
    if (!e.valid || e.native.Get() != resource || e.type != type || e.gpuVa != gpuVa) {
        return false;
    }
    // Real registry ids are never zero (NextRegistryId starts at 1), so a
    // zero registryId means the caller has no registry to validate against.
    // With a registry, both its id and the current buffer epoch must match
    // the stored entry, so a remap cannot resurrect a stale base VA.
    if (registryId != 0ull && (e.registryId != registryId || e.bufferEpoch != bufferEpoch)) {
        return false;
    }
    outBaseGpuVa = e.baseGpuVa;
    return e.baseGpuVa != 0ull;
}

// Dynamic HLSL loads check an exclusive UINT byte limit. Never round a
// partial DWORD up, nor wrap a buffer larger than the shader address space.
constexpr UINT64 NativeRootSrvLimit(UINT64 bytes) noexcept
{
    return (std::min)(bytes, UINT64{UINT_MAX}) & ~UINT64{3};
}
static_assert(NativeRootSrvLimit(3ull) == 0ull);
static_assert(NativeRootSrvLimit(0x100000001ull) == 0xfffffffcull);

bool NativeRootSrvStorage(ID3D12Resource& native, const D3D12_RESOURCE_DESC& logical,
                          UINT64 offset, UINT64& remaining) noexcept
{
    // A reserved VA alone is not proof of storage. Check both the guest's
    // logical extent and the backing heap (including mapped tile families).
    D3D12_HEAP_PROPERTIES heap{};
    if (logical.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset >= logical.Width ||
        (logical.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
        FAILED(GetBufferBackingHeapProperties(native, &heap, nullptr)) ||
        heap.Type == D3D12_HEAP_TYPE_READBACK) return false;
    remaining = NativeRootSrvLimit((std::min)(remaining, logical.Width - offset));
    return remaining != 0ull;
}

bool DefaultResolveGraphicsRootVa(
    void* context, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type, const cache::NativeRootSrv* nativeSrv,
    scarlett_compute::ResolvedRootGpuVa& out) noexcept
try
{
    out = {};
    auto* list = static_cast<ScarlettCommandList*>(context);
    const UINT64 requiredSrvBytes = nativeSrv ? (std::max)(4u, nativeSrv->bytes) : 0u;
    if (!list || titleVa < 0x10000ull || requiredSrvBytes > UINT64_MAX - titleVa ||
        (requiredSrvBytes && type != D3D12_ROOT_PARAMETER_TYPE_SRV)) {
        return false;
    }
    const UINT64 alignBytes = (type == D3D12_ROOT_PARAMETER_TYPE_CBV)
        ? static_cast<UINT64>(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
        : nativeSrv ? D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT : sizeof(UINT);
    if (nativeSrv && list->guestDevice) {
        // Upload buffers expose desktop GPU VAs directly. They have no
        // readable guest address and must never enter CPU UMA refresh.
        const auto* device = reinterpret_cast<const ScarlettDevice*>(list->guestDevice.Get());
        NativeBufferGpuVaIndex::Entry entry;
        UINT64 remaining = 0ull;
        if (device->lifecycleState &&
            device->lifecycleState->nativeBufferGpuVas.TryResolve(titleVa, remaining, &entry)) {
            if (!entry.owner || titleVa % alignBytes || remaining < requiredSrvBytes) return false;
            auto owner = entry.owner->AcquireStrong();
            if (!owner) return false;
            auto binding = owner->SnapshotNativeBufferBinding();
            if (!binding.native || binding.native.Get() != entry.resource || binding.origin ||
                binding.native->GetGPUVirtualAddress() != entry.begin ||
                !NativeRootSrvStorage(*binding.native.Get(), owner->ScarlettDesc(),
                                      titleVa - entry.begin, remaining) ||
                remaining < requiredSrvBytes ||
                !list->computeRecording.RetainExternalObject(owner.Get())) return false;
            out.resource = std::move(binding.native);
            out.desc = out.resource->GetDesc();
            out.gpuVirtualAddress = titleVa;
            out.remainingBytes = remaining;
            return true;
        }
    }
    // Allow short-tail (<256B) registered CBV lookups so
    // TryStageNativeRootCbv can stage and zero-pad
    // them to 256B; direct native CBV binding still enforces remaining >= 256B.
    const UINT64 minLookupBytes = (type == D3D12_ROOT_PARAMETER_TYPE_CBV)
        ? 1ull : sizeof(UINT);
    const UINT64 registryEpoch = list->resourceRegistry
        ? list->resourceRegistry->MutationEpoch() : 0ull;
    bool registryHadEntry = false;
    bool hasProjectedBinding = false;
    if (list->resourceRegistry) {
        const auto tryResolveRegistered = [&](UINT64 lookupVa) noexcept -> bool {
            // Zero-lock TLS metadata pre-filter avoids acquiring registry locks and
            // AddRef/Release churn for UMA scratch addresses and non-buffer spans.
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
            const bool hadEntry = list->resourceRegistry->TryPeekAnyMetadata(
                lookupVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER);
            registryHadEntry |= hadEntry;
            hasProjectedBinding |= hadEntry && meta.isProjectedBuffer;
            const bool canTryResolve = hadEntry &&
                meta.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                (!meta.hasNative || meta.desc.Width == 0ull ||
                 binding_common::CanBindRootBuffer(
                     type, meta.desc, meta.offset, meta.backingBytes, minLookupBytes, meta.nativeBaseOffset));
            const UINT64 bufferEpoch = list->resourceRegistry->BufferMutationEpoch();
            const UINT64 registryId = list->resourceRegistry->RegistryId();
            D3D12_RESOURCE_DESC resolvedDesc{};
            UINT64 remaining = 0ull;
            UINT64 nativeOffset = 0ull;
            D3D12_GPU_VIRTUAL_ADDRESS baseGpu = 0ull;
            bool resolvedFromStable = false;
            ComPtr<ID3D12Resource> resolvedNative;
            // A cached native resource alone does not retain the title
            // registration used by a deferred refresh. Acquire its owner too.
            if (canTryResolve && meta.hasNative && !(nativeSrv && meta.hasProxy) &&
                (bufferEpoch & 1ull) == 0ull) {
                const auto& stable = g_graphicsRootVaStableCache.entries[
                    GraphicsRootVaStableCache::SlotFor(registryId, lookupVa, type)];
                if (stable.valid && stable.registryId == registryId &&
                    stable.lookupVa == lookupVa &&
                    stable.type == type && stable.token == meta.token &&
                    stable.nativeIdentity == meta.nativeIdentity &&
                    stable.baseAddress == meta.baseAddress &&
                    stable.backingBytes == meta.backingBytes && stable.offset == meta.offset &&
                    stable.nativeBaseOffset == meta.nativeBaseOffset &&
                    stable.isProjectedBuffer == meta.isProjectedBuffer &&
                    stable.metaDesc.Dimension == meta.desc.Dimension &&
                    stable.metaDesc.Width == meta.desc.Width &&
                    stable.metaDesc.Height == meta.desc.Height &&
                    stable.metaDesc.DepthOrArraySize == meta.desc.DepthOrArraySize &&
                    stable.metaDesc.MipLevels == meta.desc.MipLevels &&
                    stable.metaDesc.Format == meta.desc.Format &&
                    stable.metaDesc.Flags == meta.desc.Flags && stable.native) {
                    const UINT64 stableRemaining = binding_common::RootBufferRemaining(
                        stable.resolvedDesc, stable.offset, stable.backingBytes,
                        stable.nativeBaseOffset);
                    const UINT64 stableNativeOffset = stable.nativeBaseOffset + stable.offset;
                    const D3D12_GPU_VIRTUAL_ADDRESS stableGpuVa =
                        stable.baseGpuVa + stableNativeOffset;
                    if (stable.baseGpuVa && stableGpuVa >= stable.baseGpuVa &&
                        (stableGpuVa % alignBytes) == 0ull && stableRemaining != 0ull &&
                        binding_common::CanBindRootBuffer(
                            type, stable.resolvedDesc, stable.offset, stable.backingBytes,
                            minLookupBytes, stable.nativeBaseOffset)) {
                        resolvedDesc = stable.resolvedDesc;
                        remaining = stableRemaining;
                        nativeOffset = stableNativeOffset;
                        baseGpu = stable.baseGpuVa;
                        resolvedFromStable = true;
                        resolvedNative = stable.native;
                        if (stable.bufferEpoch != bufferEpoch) {
                            g_gfxStableCrossEpochHits.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    }
                }
            }
            if (!resolvedFromStable) {
                pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
                if (canTryResolve) {
                    pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
                    opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    opts.includeProxy = !meta.hasNative || (nativeSrv && meta.hasProxy);
                    opts.includeNative = true;
                    if (list->resourceRegistry->ResolveAny(lookupVa, entry, opts)) {
                        pc_compat::ScarlettResource::MaterializeRegisteredBuffer(*list->resourceRegistry, lookupVa, entry);
                        hasProjectedBinding |= entry.isProjectedBuffer;
                    }
                }
                if (!entry.native || entry.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                    return false;
                }
                if (nativeSrv && (entry.token != meta.token ||
                    (meta.hasProxy && (!entry.proxy ||
                     !list->computeRecording.RetainExternalObject(entry.proxy.Get()))))) return false;
                resolvedDesc = entry.desc;
                if (resolvedDesc.Width == 0ull) {
                    resolvedDesc = entry.native->GetDesc();
                }
                if (!binding_common::CanBindRootBuffer(
                        type, resolvedDesc, entry.offset, entry.backingBytes, minLookupBytes, entry.nativeBaseOffset)) {
                    return false;
                }
                remaining = binding_common::RootBufferRemaining(
                    resolvedDesc, entry.offset, entry.backingBytes, entry.nativeBaseOffset);
                nativeOffset = entry.nativeBaseOffset + entry.offset;
                baseGpu = entry.native->GetGPUVirtualAddress();
                resolvedNative = entry.native;
                const D3D12_GPU_VIRTUAL_ADDRESS slowGpuVa = baseGpu + nativeOffset;
                if (baseGpu && slowGpuVa >= baseGpu && (slowGpuVa % alignBytes) == 0ull &&
                    meta.hasNative && (bufferEpoch & 1ull) == 0ull &&
                    list->resourceRegistry->BufferMutationEpoch() == bufferEpoch &&
                    static_cast<UINT64>(reinterpret_cast<uintptr_t>(entry.native.Get())) == meta.nativeIdentity &&
                    entry.token == meta.token && entry.baseAddress == meta.baseAddress &&
                    entry.offset == meta.offset &&
                    entry.backingBytes == meta.backingBytes &&
                    entry.nativeBaseOffset == meta.nativeBaseOffset &&
                    entry.isProjectedBuffer == meta.isProjectedBuffer) {
                    g_graphicsRootVaStableCache.SyncGeneration(g_graphicsRootVaStableCacheGeneration);
                    const size_t stableSlot =
                        GraphicsRootVaStableCache::SlotFor(registryId, lookupVa, type);
                    auto& stable = g_graphicsRootVaStableCache.entries[stableSlot];
                    stable.valid = true;
                    stable.registryId = registryId;
                    stable.bufferEpoch = bufferEpoch;
                    stable.lookupVa = lookupVa;
                    stable.type = type;
                    stable.token = entry.token;
                    stable.nativeIdentity = meta.nativeIdentity;
                    stable.baseAddress = entry.baseAddress;
                    stable.backingBytes = entry.backingBytes;
                    stable.offset = entry.offset;
                    stable.nativeBaseOffset = entry.nativeBaseOffset;
                    stable.isProjectedBuffer = entry.isProjectedBuffer;
                    stable.metaDesc = meta.desc;
                    stable.resolvedDesc = resolvedDesc;
                    stable.baseGpuVa = baseGpu;
                    stable.gpuVa = slowGpuVa;
                    stable.native = resolvedNative;
                    g_graphicsRootVaStableCache.reverse[
                        GraphicsRootVaStableCache::ReverseSlotFor(resolvedNative.Get(), slowGpuVa, type)] =
                        GraphicsRootVaStableCache::ReverseEntry{
                            true, static_cast<uint32_t>(stableSlot)};
                }
                // A proxy may have been materialized or the winning
                // registration changed since the metadata pre-filter.
                meta.baseAddress = entry.baseAddress;
                meta.backingBytes = entry.backingBytes;
                meta.scarlettDesc = entry.scarlettDesc;
                meta.offset = entry.offset;
                meta.token = entry.token;
                meta.nativeBaseOffset = entry.nativeBaseOffset;
                meta.isProjectedBuffer = entry.isProjectedBuffer;
            }
            const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = baseGpu + nativeOffset;
            if (nativeSrv) {
                if (!meta.backingBytes ||
                    !NativeRootSrvStorage(*resolvedNative.Get(), meta.scarlettDesc, meta.offset, remaining))
                    return false;
                if (remaining > UINT64_MAX - gpuVa || remaining > UINT64_MAX - lookupVa) return false;
            }
            if (!baseGpu || gpuVa < baseGpu || (gpuVa % alignBytes) != 0ull ||
                requiredSrvBytes > remaining || requiredSrvBytes > UINT64_MAX - gpuVa) {
                return false;
            }
            out.resource = resolvedNative;
            out.gpuVirtualAddress = gpuVa;
            out.remainingBytes = remaining;
            out.desc = resolvedDesc;
            out.isUmaPoolBacked = false;
            if (type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                ComPtr<ID3D12Device> devHold;
                if (TryStageNativeRootCbv(
                        ResolveDesktopDevice(*list, devHold), lookupVa, type, out)) {
                    // TryStageNativeRootCbv zero-pads short tails to 256B in its
                    // append-only upload block; expose the padded span so
                    // ValidRootVa accepts staged <256B constant buffers.
                    const UINT64 stagedBase = out.resource ? out.resource->GetGPUVirtualAddress() : 0ull;
                    if (stagedBase && out.gpuVirtualAddress >= stagedBase) {
                        const UINT64 stagedDelta = out.gpuVirtualAddress - stagedBase;
                        if (stagedDelta <= out.desc.Width) {
                            const UINT64 alignedBytes =
                                (out.remainingBytes + alignBytes - 1ull) & ~(alignBytes - 1ull);
                            out.remainingBytes = (std::min)(alignedBytes, out.desc.Width - stagedDelta);
                        }
                    }
                    return true;
                }
                if (remaining < alignBytes) {
                    out = {};
                    return false;
                }
                constexpr UINT64 kMaxCbvBytes =
                    UINT64{D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT} * 4ull * sizeof(UINT32);
                const UINT64 refreshBytes = (std::min)(out.remainingBytes, kMaxCbvBytes);
                (void)RefreshUnwrappedUmaBufferRange(
                    MakeTranslatedBufRefreshCtx(*list, devHold, &g_lastRootVaRecordedGpuCopy),
                    out.resource.Get(), meta.baseAddress, meta.backingBytes, meta.offset, refreshBytes,
                    meta.token, meta.nativeBaseOffset, meta.isProjectedBuffer);
                return true;
            }
            if (type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                ComPtr<ID3D12Device> devHold;
                // The original descriptor contains only an address. Refresh
                // precisely the verified prefix without extending its window.
                const auto refresh = RefreshUnwrappedUmaBufferRange(
                    MakeTranslatedBufRefreshCtx(*list, devHold, &g_lastRootVaRecordedGpuCopy),
                    out.resource.Get(), meta.baseAddress, meta.backingBytes, meta.offset,
                    nativeSrv && !nativeSrv->variableAddress ? requiredSrvBytes : out.remainingBytes,
                    meta.token, meta.nativeBaseOffset, meta.isProjectedBuffer);
                if (requiredSrvBytes && (refresh.status == UmaBufferRefreshStatus::Error ||
                    refresh.status == UmaBufferRefreshStatus::SkippedInvalid ||
                    refresh.status == UmaBufferRefreshStatus::SkippedReadbackHeap ||
                    refresh.status == UmaBufferRefreshStatus::Disabled)) return false;
                return true;
            }
            if (type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                ComPtr<ID3D12Device> devHold;
                (void)RefreshUnwrappedUmaBufferRange(
                    MakeTranslatedBufRefreshCtx(*list, devHold, &g_lastRootVaRecordedGpuCopy),
                    out.resource.Get(), meta.baseAddress, meta.backingBytes, meta.offset, out.remainingBytes,
                    meta.token, meta.nativeBaseOffset, meta.isProjectedBuffer);
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                    out.resource.Get(), nativeOffset, nativeOffset + remaining);
                return true;
            }
            return true;
        };

        if (tryResolveRegistered(titleVa)) {
            return true;
        }
        // A short or incompatible registered SRV is authoritative. Never
        // replace it with a larger CPU alias or a separate UMA allocation.
        if (hasProjectedBinding || (requiredSrvBytes && registryHadEntry)) return false;
        const UINT64 aliasVa = pc_compat::TranslateScarlettUmaAlias(titleVa);
        if (aliasVa >= 0x10000ull && aliasVa != titleVa && tryResolveRegistered(aliasVa)) {
            return true;
        }
        if (hasProjectedBinding || (requiredSrvBytes && registryHadEntry)) return false;
    }
    if (list->computeRegistry) {
        ComPtr<ID3D12Device> devHold;
        if (ID3D12Device* dev = ResolveDesktopDevice(*list, devHold)) {
            // Only tag the UMA TLS cache with (registry, registryEpoch) when the
            // address is absent from resourceRegistry so stricter graphics CBV
            // sizing cannot shadow registered buffers for compute lookups.
            if (!registryHadEntry && (list->resourceRegistry || requiredSrvBytes)) {
                // Bounds recovery can allocate scratch past a committed UMA
                // tail. Recheck native pages even on a cached region hit:
                // Win32 protection changes need not advance the XMem epoch.
                if (requiredSrvBytes && !srv_backing::QueryUmaRangeStateFastCached(
                        titleVa, static_cast<size_t>(requiredSrvBytes)).readable) return false;
                if (!list->computeRegistry->UmaRootBuffers().ResolveWithBounds(
                    list->resourceRegistry.get(), registryEpoch, dev, titleVa, type,
                    requiredSrvBytes ? requiredSrvBytes : 4ull, out)) return false;
                if (nativeSrv) {
                    out.remainingBytes = NativeRootSrvLimit(out.remainingBytes);
                    // A pooled allocation can span disjoint mappings. Only
                    // expose a dynamic interval proven contiguous in full.
                    if (nativeSrv->variableAddress && !srv_backing::QueryUmaRangeStateFastCached(
                            titleVa, static_cast<size_t>(out.remainingBytes)).readable) return false;
                }
                return true;
            } else if (list->computeRegistry->UmaRootBuffers().Resolve(dev, titleVa, type, out)) {
                return true;
            }
        }
    }
    return false;
}
catch (...) {
    out = {};
    return false;
}

UINT EffectivePlanRtvCount(const cache::TranslatedGraphicsPlan& plan) noexcept
{
    UINT count = (std::min)(plan.numRenderTargets,
        static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    while (count > 0u && plan.rtvFormats[count - 1u] == DXGI_FORMAT_UNKNOWN) {
        --count;
    }
    return count;
}

// Identifies offscreen color-RT bake passes (decoration/character/material/
// decal/atlas/cubemap/LUT bakes, including frame-0 initialization bakes) while
// excluding main 3D GBuffer, depth-only shadow, and standard 16:9 screen/post
// passes so small-table bakes flush referenced deferred textures synchronously.
bool IsOffscreenTextureBakeDraw(
    const ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan) noexcept
{
    const UINT effectiveRtvCount = EffectivePlanRtvCount(plan);
    const UINT bindRtvCount = (std::min)(list.clearAttachments.count, effectiveRtvCount);
    if (bindRtvCount == 0u) {
        return false;
    }
    const bool hasDsv = (plan.dsvFormat != DXGI_FORMAT_UNKNOWN &&
                         list.clearAttachments.depth.resource != nullptr);
    // Main 3D scene GBuffer passes bind depth alongside >= 3 color targets.
    if (hasDsv && bindRtvCount >= 3u) {
        return false;
    }
    ID3D12Resource* rt0 = nullptr;
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN && list.clearAttachments.color[i].resource) {
            rt0 = list.clearAttachments.color[i].resource.Get();
            break;
        }
    }
    if (!rt0) {
        return false;
    }
    const auto& meta = QueryAttachmentMetaCached(list, rt0);
    const auto& d = meta.desc;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || d.SampleDesc.Count > 1u) {
        return false;
    }
    const UINT64 w = d.Width;
    const UINT h = d.Height;
    if (w == 0ull || h == 0u || w > 4096ull || h > 4096u) {
        return false;
    }
    const bool isPow2 = ((w & (w - 1ull)) == 0ull) && ((h & (h - 1u)) == 0u);
    const bool isSquare = (w == static_cast<UINT64>(h));
    if (isPow2 || isSquare) {
        return true;
    }
    if (!hasDsv && w <= 512ull && h <= 512u) {
        const UINT64 w9 = w * 9ull;
        const UINT64 h16 = static_cast<UINT64>(h) * 16ull;
        const bool is16by9 = (w9 <= h16 + 16ull) && (h16 <= w9 + 16ull);
        if (!is16by9) {
            return true;
        }
    }
    return false;
}

bool IsCompositeBakeRtvFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
        return true;
    default:
        return false;
    }
}

// Structural predicate for true rare large one-shot depthless composite texture
// bakes (e.g. PS_BakeDecorations_* / PS_DecorationBlend_* writing into square
// power-of-two 512..4096 2D non-array UNORM/SRGB targets while reading bindless
// textures). Excludes routine 64..256 passes, non-square targets, cubemaps and
// texture arrays, and HDR float/integer bloom/GI/lighting passes.
// Returns the bound RT0 resource on match so callers can deduplicate bake
// flushes per (recordingGeneration, boundViewHeap, bakeRtv).
ID3D12Resource* FindDepthlessOffscreenBakeRtv(
    const ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan) noexcept
{
    if (!cache::UsesDirectResourceHeapTextureRead(plan.featureMask)) {
        return nullptr;
    }
    if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN && list.clearAttachments.depth.resource != nullptr) {
        return nullptr;
    }
    const UINT bindRtvCount = (std::min)(list.clearAttachments.count, EffectivePlanRtvCount(plan));
    if (bindRtvCount == 0u) {
        return nullptr;
    }
    ID3D12Resource* rt0 = nullptr;
    DXGI_FORMAT rt0Format = DXGI_FORMAT_UNKNOWN;
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN && list.clearAttachments.color[i].resource) {
            rt0 = list.clearAttachments.color[i].resource.Get();
            rt0Format = plan.rtvFormats[i];
            break;
        }
    }
    if (!rt0 || !IsCompositeBakeRtvFormat(rt0Format)) {
        return nullptr;
    }
    const auto& d = QueryAttachmentMetaCached(list, rt0).desc;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        d.SampleDesc.Count > 1u ||
        d.DepthOrArraySize > 1u) {
        return nullptr;
    }
    const UINT64 w = d.Width;
    const UINT h = d.Height;
    if (w < 512ull || h < 512u || w > 4096ull || h > 4096u) {
        return nullptr;
    }
    if (w != static_cast<UINT64>(h)) {
        return nullptr;
    }
    return ((w & (w - 1ull)) == 0ull) ? rt0 : nullptr;
}

D3D12_CPU_DESCRIPTOR_HANDLE ResolveBoundRtvHandle(const ScarlettCommandList& list, UINT slot) noexcept
{
    if (slot >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        return {};
    }
    const auto& att = list.clearAttachments.color[slot];
    if (att.handle.ptr != 0u) {
        return att.handle;
    }
    if (!att.resource || !list.attachmentScratch.rtvHeap) {
        return {};
    }
    ComPtr<ID3D12Device> devHold;
    ID3D12Device* dev = ResolveDesktopDevice(list, devHold);
    if (!dev) {
        return {};
    }
    const auto start = list.attachmentScratch.rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (!start) {
        return {};
    }
    const SIZE_T stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return D3D12_CPU_DESCRIPTOR_HANDLE{start + static_cast<SIZE_T>(slot) * stride};
}

D3D12_CPU_DESCRIPTOR_HANDLE ResolveBoundDsvHandle(const ScarlettCommandList& list) noexcept
{
    const auto& dsv = list.clearAttachments.depth;
    if (dsv.handle.ptr != 0u) {
        return dsv.handle;
    }
    if (!dsv.resource || !list.attachmentScratch.dsvHeap) {
        return {};
    }
    return list.attachmentScratch.dsvHeap->GetCPUDescriptorHandleForHeapStart();
}

D3D12_CPU_DESCRIPTOR_HANDLE AcquireDeviceNullRtvHandle(
    const ScarlettCommandList& list, ID3D12Device* dev) noexcept
{
    if (!dev) {
        return {};
    }
    if (GetBuiltinProviderScratch().nullRtvList == &list &&
        GetBuiltinProviderScratch().nullRtvGen == list.recordingGeneration &&
        GetBuiltinProviderScratch().nullRtvDev == dev &&
        GetBuiltinProviderScratch().nullRtvHandle.ptr != 0u) {
        return GetBuiltinProviderScratch().nullRtvHandle;
    }
    // {B3B7F1E4-8B92-45E1-9D37-4A2E7C61D809}
    static constexpr GUID kNullRtvHeapGuid = {
        0xb3b7f1e4u, 0x8b92u, 0x45e1u,
        {0x9du, 0x37u, 0x4au, 0x2eu, 0x7cu, 0x61u, 0xd8u, 0x09u}
    };
    static std::mutex mutex;
    const std::lock_guard lock(mutex);
    IUnknown* existingUnk = nullptr;
    UINT dataSize = sizeof(existingUnk);
    if (SUCCEEDED(dev->GetPrivateData(kNullRtvHeapGuid, &dataSize, &existingUnk)) && existingUnk) {
        ComPtr<IUnknown> unkHold;
        unkHold.Attach(existingUnk);
        ComPtr<ID3D12DescriptorHeap> heap;
        if (SUCCEEDED(unkHold.As(&heap)) && heap) {
            const auto handle = heap->GetCPUDescriptorHandleForHeapStart();
            if (handle.ptr != 0u) {
                GetBuiltinProviderScratch().nullRtvList = &list;
                GetBuiltinProviderScratch().nullRtvGen = list.recordingGeneration;
                GetBuiltinProviderScratch().nullRtvDev = dev;
                GetBuiltinProviderScratch().nullRtvHandle = handle;
            }
            return handle;
        }
    }
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    ComPtr<ID3D12DescriptorHeap> heap;
    if (FAILED(dev->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf()))) || !heap) {
        return {};
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
    if (handle.ptr == 0u) {
        return {};
    }
    D3D12_RENDER_TARGET_VIEW_DESC nullDesc{};
    nullDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nullDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(nullptr, &nullDesc, handle);
    (void)dev->SetPrivateDataInterface(kNullRtvHeapGuid, heap.Get());
    GetBuiltinProviderScratch().nullRtvList = &list;
    GetBuiltinProviderScratch().nullRtvGen = list.recordingGeneration;
    GetBuiltinProviderScratch().nullRtvDev = dev;
    GetBuiltinProviderScratch().nullRtvHandle = handle;
    return handle;
}

bool StageCanSampleDepthSrv(
    const cache::TranslatedStagePlan& stage,
    const cache::TranslatedGraphicsPlan& plan) noexcept
{
    if (cache::UsesDirectResourceHeapTextureRead(stage.featureMask) ||
        (stage.featureMask & (
                              cache::kFeatRootIndexedViews |
                              cache::kFeatRootDescriptors |
                              cache::kFeatSlotMemory)) != 0u) {
        return true;
    }
    for (const auto& span : stage.tableSpans) {
        if (span.MayAccessTextureSrv()) {
            return true;
        }
    }
    for (const auto& entry : stage.userData) {
        if (entry.rootKind == cache::kRootKindDescriptor) {
            return true;
        }
        if (entry.rootKind == cache::kRootKindTable) {
            const auto span = stage.TableSpan(entry.slot);
            if (!span.HasExactAccessFlags() || span.MayAccessTextureSrv()) {
                return true;
            }
        }
    }
    for (const auto& rd : plan.rootDescriptors) {
        if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            return true;
        }
    }
    return false;
}

std::shared_ptr<const pipeline_binding::GraphicsPipelineRegistry::TranslatedOverlay> SelectTranslatedOverlay(
    const ScarlettCommandList& list,
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding,
    HRESULT& outFailure) noexcept
{
    using Registry = pipeline_binding::GraphicsPipelineRegistry;
    const auto& slot = binding.translatedOverlay.Slot();
    const uint64_t nowMs = cache::CurrentPsoLruClockMs();
    uint64_t curFrame3d = pipeline_binding::CurrentPsoLruFrame3d();
    if (list.activePassShared) {
        const uint64_t f3d = list.activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed);
        if (f3d > curFrame3d) {
            pipeline_binding::ObservePsoLruFrame3d(f3d);
            curFrame3d = f3d;
        }
    }
    std::shared_ptr<const Registry::TranslatedOverlay> overlay = slot ? slot->LoadShared(nowMs, curFrame3d) : nullptr;
    if (!overlay || !overlay->plan || !slot) {
        return overlay;
    }
    const auto& plan = *overlay->plan;
    const bool wantRectList = !plan.hasMs && gfx::IsXboxRectListTopology(list.topology);
    const UINT boundRtvCount = (std::min)(
        list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    Registry::GraphicsTargetSignature sig{};
    sig.numRtvs = (std::min)(boundRtvCount, plan.numRenderTargets);
    bool mismatch = false;
    UINT sampleCount = 0u;
    for (UINT i = 0u; i < sig.numRtvs; ++i) {
        if (plan.rtvFormats[i] == DXGI_FORMAT_UNKNOWN) {
            sig.rtvFormats[i] = DXGI_FORMAT_UNKNOWN;
            continue;
        }
        const auto& att = list.clearAttachments.color[i];
        if (att.format != DXGI_FORMAT_UNKNOWN && ResolveBoundRtvHandle(list, i).ptr != 0u) {
            sig.rtvFormats[i] = att.format;
            if (att.format != plan.rtvFormats[i]) {
                mismatch = true;
            }
            if (sampleCount == 0u && att.resource) {
                const UINT sc = QueryAttachmentMetaCached(list, att.resource.Get()).desc.SampleDesc.Count;
                if (sc > 0u) {
                    sampleCount = sc;
                }
            }
        } else {
            sig.rtvFormats[i] = plan.rtvFormats[i];
        }
    }
    if (plan.dsvFormat == DXGI_FORMAT_UNKNOWN) {
        sig.dsvFormat = DXGI_FORMAT_UNKNOWN;
    } else if (list.clearAttachments.depth.resource &&
               list.clearAttachments.depth.format != DXGI_FORMAT_UNKNOWN &&
               ResolveBoundDsvHandle(list).ptr != 0u) {
        sig.dsvFormat = list.clearAttachments.depth.format;
        if (sig.dsvFormat != plan.dsvFormat) {
            mismatch = true;
        }
        if (sampleCount == 0u) {
            const UINT sc =
                QueryAttachmentMetaCached(list, list.clearAttachments.depth.resource.Get()).desc.SampleDesc.Count;
            if (sc > 0u) {
                sampleCount = sc;
            }
        }
    } else {
        sig.dsvFormat = DXGI_FORMAT_UNKNOWN;
        mismatch = true;
    }
    sig.sampleCount = (sampleCount > 0u) ? sampleCount : 1u;
    if (plan.sampleCount > 0u && sig.sampleCount != plan.sampleCount) {
        mismatch = true;
    }
    std::shared_ptr<const Registry::TranslatedOverlay> target = overlay;
    if (wantRectList && (!overlay->isRectListVariant || mismatch)) {
        target = slot->ResolveRectListVariant(overlay, mismatch ? &sig : nullptr, nowMs, curFrame3d);
    } else if (!wantRectList && mismatch) {
        if (auto variant = slot->ResolveTargetVariant(overlay, sig, nowMs, curFrame3d)) {
            target = std::move(variant);
        }
    }

    if (!target || !target->plan || !list.quadSampleMask) {
        return target;
    }
    // Fold against the selected raster PSO's sample count. Target format
    // sanitization can change it from the attachment's requested count.
    const auto& targetPlan = *target->plan;
    const UINT samples = (std::min)(targetPlan.sampleCount, 16u);
    const UINT sampleBits = (1u << samples) - 1u;
    const UINT64 quadMask = *list.quadSampleMask;
    const UINT uniformMask = static_cast<UINT>(quadMask) & sampleBits;
    for (const UINT shift : {16u, 32u, 48u}) {
        if ((static_cast<UINT>(quadMask >> shift) & sampleBits) != uniformMask) {
            // Native D3D12 cannot apply different sample masks to pixels of
            // the same quad. Keep the baked mask for this draw.
            if (pc_compat::TraceEnabled()) {
                static std::atomic<uint64_t> s_quadMaskTrace{0};
                if (pc_compat::ShouldSampleHotTrace(s_quadMaskTrace)) {
                    pc_compat::Trace("[pc_compat] Scarlett quad-mask-unapplied list=%p pso=%p "
                                     "mask=0x%016llX samples=%u",
                                     &list, list.graphicsPipelineIdentity,
                                     static_cast<unsigned long long>(quadMask), targetPlan.sampleCount);
                }
            }
            return target;
        }
    }
    if (uniformMask == (targetPlan.sampleMask & sampleBits)) {
        return target;
    }

    // Keep the selected formats and topology, changing only native coverage.
    sig.numRtvs = targetPlan.numRenderTargets;
    std::copy(targetPlan.rtvFormats.begin(), targetPlan.rtvFormats.end(), sig.rtvFormats);
    sig.dsvFormat = targetPlan.dsvFormat;
    sig.sampleCount = targetPlan.sampleCount;
    sig.sampleMaskOverride = uniformMask;
    auto masked = target->isRectListVariant
        ? slot->ResolveRectListVariant(overlay, &sig, nowMs, curFrame3d)
        : slot->ResolveTargetVariant(overlay, sig, nowMs, curFrame3d);
    if (!masked || !masked->plan || masked->plan->sampleCount != sig.sampleCount ||
        masked->plan->sampleMask != uniformMask) {
        // Falling back here would execute with a different, representable mask.
        outFailure = E_FAIL;
        return {};
    }
    return masked;
}

void SyncBoundCrossFormatAliasTwinsForGfxDraw(
    TranslatedResolvers& state,
    ID3D12Resource* const* boundTwins,
    UINT boundTwinCount) noexcept
{
    auto& list = state.list;
    const auto& plan = state.plan;
    std::array<ID3D12Resource*, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u> excluded{};
    UINT excludedCount = 0u;
    const UINT bindRtvCount = (std::min)(list.clearAttachments.count, EffectivePlanRtvCount(plan));
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN && list.clearAttachments.color[i].resource) {
            excluded[excludedCount++] = list.clearAttachments.color[i].resource.Get();
        }
    }
    if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN && list.clearAttachments.depth.resource) {
        excluded[excludedCount++] = list.clearAttachments.depth.resource.Get();
    }
    const UINT copied = binding_detail::SyncBoundAliasTwins(
        list, list.desktop.Get(), boundTwins, boundTwinCount, {excluded.data(), excludedCount});
    if (copied > 0u) {
        state.recordedUmaUploads = true;
    }
}

void AppendUniqueBufferUavWriter(
    std::vector<ComputeBufferAliasWriter>& dst,
    const ComputeBufferAliasWriter& writer)
{
    if (!writer.resource || writer.begin >= writer.end) {
        return;
    }
    for (const auto& existing : dst) {
        if (existing.resource == writer.resource &&
            existing.begin == writer.begin &&
            existing.end == writer.end &&
            existing.shadow == writer.shadow) {
            return;
        }
    }
    dst.push_back(writer);
}

void ApplyTableAliasAccess(
    TranslatedResolvers& state,
    const cmdlist_binding_detail::AliasTableAccess& access,
    bool snapshotBounds,
    bool tableMayAccessUav)
{
    state.incompleteTableAccess |= !access.complete;
    SyncBoundCrossFormatAliasTwinsForGfxDraw(
        state, access.boundTwins.data(), static_cast<UINT>(access.boundTwins.size()));
    state.aliasTwinWrittenSources.resize(state.aliasTwinWrittenSourceCount);
    for (auto* writer : access.writers) {
        cmdlist_binding_detail::AppendUniqueResource(state.aliasTwinWrittenSources, writer);
    }
    state.aliasTwinWrittenSourceCount = static_cast<UINT>(state.aliasTwinWrittenSources.size());
    if (tableMayAccessUav && gfx::MayWriteGraphicsBufferUav(state.plan) && !access.writerBounds.empty()) {
        std::array<ComputeBufferAliasWriter, 16u> stackWriters{};
        std::array<ID3D12Resource*, 16u> stackUnbounded{};
        std::vector<ComputeBufferAliasWriter> heapWriters;
        std::vector<ID3D12Resource*> heapUnbounded;
        UINT writerCount = 0u;
        UINT unboundedCount = 0u;
        for (const auto& rawWriter : access.writerBounds) {
            if (!rawWriter.resource) {
                continue;
            }
            const ComputeBufferAliasWriter writer = snapshotBounds
                ? rawWriter
                : ComputeBufferAliasWriter{rawWriter.resource};
            if (writer.begin >= writer.end) {
                continue;
            }
            AppendUniqueBufferUavWriter(state.bufferUavWriters, writer);
            if (writerCount < stackWriters.size()) {
                stackWriters[writerCount++] = writer;
            } else {
                if (heapWriters.empty()) {
                    heapWriters.assign(stackWriters.begin(), stackWriters.end());
                }
                heapWriters.push_back(writer);
            }
            if (writer.end == UINT64_MAX) {
                if (unboundedCount < stackUnbounded.size()) {
                    stackUnbounded[unboundedCount++] = writer.resource;
                } else {
                    if (heapUnbounded.empty()) {
                        heapUnbounded.assign(stackUnbounded.begin(), stackUnbounded.end());
                    }
                    heapUnbounded.push_back(writer.resource);
                }
            }
        }
        const auto writerSpan = heapWriters.empty()
            ? std::span<const ComputeBufferAliasWriter>{stackWriters.data(), writerCount}
            : std::span<const ComputeBufferAliasWriter>{heapWriters.data(), heapWriters.size()};
        const auto unboundedSpan = heapUnbounded.empty()
            ? std::span<ID3D12Resource* const>{stackUnbounded.data(), unboundedCount}
            : std::span<ID3D12Resource* const>{heapUnbounded.data(), heapUnbounded.size()};
        if (!writerSpan.empty() || !unboundedSpan.empty()) {
            PrepareSelectiveComputeUavReadbacks(&state.list, writerSpan, unboundedSpan);
            state.recordedUmaUploads = true;
        }
    }
}

} // namespace

bool FinishUavShadowPostSyncForDraw(
    ID3D12GraphicsCommandList* desktop,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    bool recorded,
    TranslatedResolvers& resolvers) noexcept
{
    // Also runs when a later binding fails. End every IA/root/table read
    // once before any writable shadow copies back to the same backing.
    resolvers.list.computeRecording.RestoreNativeGraphicsReads(desktop);
    if (resolvers.uavShadowSyncCount == 0u) {
        return false;
    }
    bool copiedBack = false;
    bool anyDepthBlitClobbered = false;
    if (desktop && descriptors) {
        std::array<D3D12_RESOURCE_BARRIER, 32u> bufferRestores{};
        UINT restoreCount = 0u;
        for (UINT k = 0u; k < resolvers.uavShadowSyncCount; ++k) {
            const auto& item = resolvers.uavShadowSynced[k];
            const auto& entry = item.entry;
            ID3D12Resource* const source = entry.sourceNativeResource.Get();
            if (item.bufferCopyBytes != 0ull) {
                if (recorded && !entry.readOnly) {
                    const auto sourceState = resolvers.list.computeRecording.UmaPoolStateBeforeCopy(source);
                    binding_common::RecordBufferShadowCopy(
                        desktop, entry, sourceState, item.bufferShadowUseState, item.bufferCopyBytes, true);
                    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                        source, entry.srcByteOffset, entry.srcByteOffset + item.bufferCopyBytes);
                    resolvers.list.NotifyIndirectClampBarrierOrWrite(source);
                    pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(source);
                    copiedBack = true;
                } else {
                    bufferRestores[restoreCount++] = translated_detail::MakeTransitionBarrier(
                        entry.shadowResource.Get(), item.bufferShadowUseState, D3D12_RESOURCE_STATE_COMMON);
                    if (restoreCount == bufferRestores.size()) {
                        desktop->ResourceBarrier(restoreCount, bufferRestores.data());
                        restoreCount = 0u;
                    }
                }
            } else if (recorded && !entry.readOnly) {
                if (RecordTextureUavShadowSync(
                        resolvers.list, *descriptors, entry, false, &anyDepthBlitClobbered)) {
                    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(source);
                    resolvers.list.NotifyIndirectClampBarrierOrWrite(source);
                    pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(source);
                    copiedBack = true;
                } else if (entry.isDepthStencil) {
                    resolvers.list.RecordFailure("GraphicsDepthShadowCopyBack", 0u, nullptr, DXGI_ERROR_UNSUPPORTED);
                } else {
                    // Telemetry-only increment so texture copy-back failure
                    // totals stay comparable with the compute entry, which
                    // records every texture failure. Recording status and
                    // continuation are unchanged for non-depth entries.
                    cmdlist_telemetry::IncRecordingFailures(0u, DXGI_ERROR_UNSUPPORTED);
                }
            }
        }
        if (restoreCount != 0u) {
            desktop->ResourceBarrier(restoreCount, bufferRestores.data());
        }
        if (anyDepthBlitClobbered) {
            resolvers.list.RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            resolvers.list.desktopGfxCache.InvalidateAll();
            // The restore uses title state, which can differ from the translated
            // attachment subset and sanitized raster state cached for this draw.
        }
    }
    resolvers.uavShadowSynced.clear();
    resolvers.uavShadowSyncCount = 0u;
    return copiedBack;
}

struct GfxResolveTableTlsScratch {
    bool inUse = false;
    cmdlist_binding_detail::DescriptorTableScan scan;
    std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken,
               kTableScanBatchSlots> scanPrefix;
    cmdlist_binding_detail::AliasTableAccess aliasAccess;
    std::vector<binding_detail::NativeUavBinding> nativeUavs;
    std::vector<binding_detail::NativeBufferSrvBinding> nativeBufferSrvs;
};

GfxResolveTableTlsScratch* GetGfxResolveTableTlsScratch() noexcept
{
    thread_local std::unique_ptr<GfxResolveTableTlsScratch> s_scratch;
    if (!s_scratch) {
        s_scratch.reset(new (std::nothrow) GfxResolveTableTlsScratch());
    }
    return s_scratch.get();
}

gfx::TranslatedGraphicsStateCache::AttachmentViewRange AttachmentViewRange(
    const pc_compat::ScarlettClearView& view) noexcept
{
    return {view.mipSlice, view.planeSlice, view.firstArraySlice, view.arraySize};
}

bool ClearAttachmentsMatchOmCache(
    const ScarlettCommandList& list,
    const gfx::TranslatedGraphicsStateCache& cache) noexcept
{
    if (!cache.omValid) {
        return false;
    }
    const UINT count = (std::min)(
        list.clearAttachments.count,
        static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    if (cache.boundRtvCount != count) {
        return false;
    }
    for (UINT i = 0u; i < count; ++i) {
        const auto& att = list.clearAttachments.color[i];
        if (att.resource.Get() != cache.boundRtvResources[i] ||
            att.format != cache.boundRtvFormats[i] ||
            AttachmentViewRange(att) != cache.boundRtvRanges[i]) {
            return false;
        }
        const SIZE_T handlePtr = (att.handle.ptr != 0u)
            ? att.handle.ptr
            : ResolveBoundRtvHandle(list, i).ptr;
        if (handlePtr != cache.boundRtvHandles[i].ptr) {
            return false;
        }
    }
    const auto& dsv = list.clearAttachments.depth;
    const bool hasDsv = (dsv.resource != nullptr);
    if (cache.boundHasDsv != hasDsv) {
        return false;
    }
    if (hasDsv) {
        if (dsv.resource.Get() != cache.boundDsvResource ||
            dsv.format != cache.boundDsvFormat ||
            AttachmentViewRange(dsv) != cache.boundDsvRange ||
            dsv.dsvFlags != cache.boundDsvFlags) {
            return false;
        }
        const SIZE_T dsvPtr = (dsv.handle.ptr != 0u)
            ? dsv.handle.ptr
            : ResolveBoundDsvHandle(list).ptr;
        if (dsvPtr != cache.boundDsvHandle.ptr) {
            return false;
        }
    }
    return true;
}

namespace {

UINT GeometryCaptureTarget(const TranslatedResolvers& state) noexcept
{
    if (!sync_diag::GeometryBindingsRequested() || !state.plan.hasMs ||
        state.plan.numRenderTargets < 3u || !state.list.activePassShared ||
        !state.list.clearAttachments.color[0].resource || !sync_diag::IsActive()) {
        return capture_frames::kMaxTargets;
    }
    return capture_frames::Index(state.list.activePassShared->NextCaptureFrame().scene);
}

UINT BeginGeometryBindings(TranslatedResolvers& state) noexcept
{
    const UINT target = GeometryCaptureTarget(state);
    if (target >= capture_frames::kMaxTargets) return target;
    // Indirect emits its op trace before the binding callbacks, direct after.
    const UINT op = state.list.recentOpTotal - (state.isIndirect ? 1u : 0u);
    if (state.geometryTraceOp != op) {
        state.geometryTraceOp = op;
        state.geometryTraceReads = 0u;
        state.geometryTraceUnknown = false;
        state.geometryTraceLimited = false;
    }
    return target;
}

enum class GeometryReadKind : UINT8 { LeasedTable = 0u, IndexedLease = 1u, BoundedRoot = 2u };

void TraceGeometryRead(TranslatedResolvers& state, UINT target, GeometryReadKind kind,
                       UINT rootSlot, UINT relativeSlot, ID3D12Resource& buffer,
                       UINT64 begin, UINT64 bytes) noexcept
{
    constexpr UINT kMaxBindingsPerDraw = 24u;
    constexpr UINT kMaxBindingsPerFrame = 32768u;
    const UINT64 baseVa = buffer.GetGPUVirtualAddress();
    if (!baseVa || !bytes || begin > UINT64_MAX - bytes || begin > UINT64_MAX - baseVa) {
        state.geometryTraceUnknown = true;
        return;
    }
    if (state.geometryTraceReads >= kMaxBindingsPerDraw ||
        sync_diag::GeometryBudget(target).reads.fetch_add(1u, std::memory_order_relaxed) >=
            kMaxBindingsPerFrame) {
        state.geometryTraceLimited = true;
        return;
    }
    ++state.geometryTraceReads;
    const UINT64 binding = UINT64(state.geometryTraceOp) | (UINT64(relativeSlot) << 32) |
        (UINT64(rootSlot) << 48) | (UINT64(kind) << 56);
    sync_diag::Note(sync_diag::CaptureGeometryReadBinding, sync_diag::Ptr(state.list.desktop.Get()),
        state.list.recordingGeneration, binding, sync_diag::Ptr(&buffer), begin, begin + bytes, baseVa + begin);
}

void TraceProbeGraphicsTable(TranslatedResolvers& state,
    const ScarlettDescriptorBridge::DynamicTableLease* lease, UINT rootSlot, UINT span,
    std::span<const uint32_t> indices = {}) noexcept
{
    if (!state.plan.hasPs || !state.list.activePassShared) return;
    const auto frame = state.list.activePassShared->NextCaptureFrame();
    const bool ui = sync_diag::IsUiTraceFrame(frame.scene, frame.present);
    const bool selected = ScarlettPassProbeCapture::IsSelectedGraphicsShader(state.plan.psSha256) &&
        ScarlettPassProbeCapture::IsTarget3dFrame(frame.scene) && sync_diag::IsActive();
    if (!ui && !selected) return;
    const auto note = ui ? &sync_diag::NoteUi : &sync_diag::Note;
    const UINT op = state.list.recentOpTotal - (state.isIndirect ? 1u : 0u);
    const UINT64 list = sync_diag::Ptr(state.list.desktop.Get());
    const UINT64 gen = state.list.recordingGeneration;
    const auto* summary = lease ? lease->ResourceAccessSummary().get() : nullptr;
    const auto inScope = [&](UINT slot) noexcept {
        return slot < span && (indices.empty() ||
            std::find(indices.begin(), indices.end(), slot) != indices.end());
    };
    const auto packedSlot = [&](UINT slot) noexcept {
        return UINT64(op) | (UINT64(rootSlot & 0xffu) << 32u) | (UINT64(slot) << 40u);
    };
    UINT count = 0u;
    bool truncated = false;
    if (summary) {
        for (const auto& e : summary->textureEntries) {
            if (!inScope(e.slot)) continue;
            if (count++ >= 64u) { truncated = true; break; }
            note(sync_diag::ProbeGraphicsTexture, list, gen, packedSlot(e.slot),
                sync_diag::Ptr(e.resource), e.titleAddr,
                UINT64(e.firstMipLevel) | (UINT64(e.firstArraySlice) << 32u),
                UINT64(e.viewFormat) | (UINT64(e.viewDimension) << 32u) |
                    (UINT64(e.isUav) << 40u) | (UINT64(e.viewKnown) << 41u) |
                    (UINT64(e.planeSlice) << 48u));
        }
        for (const auto& e : summary->bufferEntries) {
            if (!inScope(e.relativeSlot)) continue;
            if (count++ >= 64u) { truncated = true; break; }
            note(sync_diag::ProbeGraphicsBuffer, list, gen, packedSlot(e.relativeSlot),
                sync_diag::Ptr(e.nativeBuffer), e.titleBaseAddr,
                e.nativeBaseOffset + e.byteOffset, e.byteLength);
        }
    }
    note(sync_diag::ProbeGraphicsCoverage, list, gen, packedSlot(0u), frame.present, span, count,
        UINT64(summary != nullptr) |
        (UINT64(summary && summary->hasCompleteTextureAccess) << 1u) |
        (UINT64(summary && summary->HasUnresolvedBufferSrvs()) << 2u) |
        (UINT64(truncated) << 3u));
}

void TraceGeometryTable(TranslatedResolvers& state,
                        const ScarlettDescriptorBridge::DynamicTableLease* lease,
                        UINT rootSlot, UINT span, std::span<const uint32_t> indices = {}) noexcept
{
    const UINT target = BeginGeometryBindings(state);
    if (target >= capture_frames::kMaxTargets) return;
    // Only the lease's immutable publication summary names actual native views.
    // A guest descriptor token or a GPU-computed direct index cannot do that.
    const auto* const summary = lease ? lease->ResourceAccessSummary().get() : nullptr;
    if (!summary) {
        state.geometryTraceUnknown = true;
        return;
    }
    state.geometryTraceUnknown |= summary->HasUnresolvedBufferSrvs();
    for (const auto& entry : summary->bufferEntries) {
        if (!HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ReadSrv) ||
            entry.relativeSlot >= span ||
            (!indices.empty() && std::find(indices.begin(), indices.end(), entry.relativeSlot) == indices.end())) {
            continue;
        }
        const bool unresolvedProjection =
            HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ProjectedBuffer) &&
            !HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ResolvedBacking);
        if (!entry.nativeBuffer || !entry.byteLength || unresolvedProjection ||
            HasResourceAccessFlag(entry.flags, ResourceAccessFlags::UnboundedSpan) ||
            entry.nativeBaseOffset > UINT64_MAX - entry.byteOffset) {
            state.geometryTraceUnknown = true;
            continue;
        }
        TraceGeometryRead(state, target,
            indices.empty() ? GeometryReadKind::LeasedTable : GeometryReadKind::IndexedLease,
            rootSlot, entry.relativeSlot, *entry.nativeBuffer,
            entry.nativeBaseOffset + entry.byteOffset, entry.byteLength);
        if (state.geometryTraceLimited) break;
    }
}

} // namespace

void TraceGeometryDrawCoverage(const TranslatedResolvers& state) noexcept
{
    const UINT target = GeometryCaptureTarget(state);
    if (target >= capture_frames::kMaxTargets || state.list.recentOpTotal == 0u) return;
    constexpr UINT kMaxDrawsPerFrame = 16384u;
    if (sync_diag::GeometryBudget(target).draws.fetch_add(1u, std::memory_order_relaxed) >= kMaxDrawsPerFrame) {
        return;
    }
    const UINT op = state.list.recentOpTotal - 1u;
    const bool bindingsSeen = state.geometryTraceOp == op;
    const bool directReads = cache::UsesDirectResourceHeapBufferRead(state.plan.featureMask) ||
        (state.plan.featureMask & cache::kFeatSlotMemory) != 0u;
    const UINT64 flags = UINT64(state.isIndirect) | (UINT64(directReads) << 1) |
        (UINT64(bindingsSeen && state.geometryTraceUnknown) << 2) |
        (UINT64(bindingsSeen && state.geometryTraceLimited) << 3);
    sync_diag::Note(sync_diag::CaptureGeometryCoverage, sync_diag::Ptr(state.list.desktop.Get()),
        state.list.recordingGeneration, op, flags, bindingsSeen ? state.geometryTraceReads : 0u);
}

// Summary-aware overload defined in translated_gfx_caches.cpp: when the
// lease summary is complete, mirror-current and proves no texture SRV/UAV,
// texture token reading and digest are skipped entirely.
void SyncTranslatedTableUmaTextures(
    ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    bool& outRecordedUpload,
    const cmdlist_binding_detail::DescriptorTableScan* scan,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const TableResourceAccessSummary* accessSummary,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT relativeSlotStart) noexcept;

bool ResolveTableEx(
    void* context,
    const gfx::GraphicsTableResolveRequest& request,
    gfx::ResolvedGraphicsTable& out) noexcept
try
{
    auto& state = *static_cast<TranslatedResolvers*>(context);
    const UINT64 titleHandle = request.titleHandle;
    state.lastTitleHandle = titleHandle;
    if (!state.list.descriptors) {
        return false;
    }
    const std::span<const uint32_t> halfViewRelSlots = request.halfViewRelSlots;
    const bool hasHalfViews = !halfViewRelSlots.empty();
    UINT halfMinSpan = request.halfViewRequiredSpan;
    if (hasHalfViews) {
        for (size_t i = 0u; i < halfViewRelSlots.size(); ++i) {
            const uint32_t relIdx = halfViewRelSlots[i];
            if (relIdx == UINT32_MAX || (i > 0u && halfViewRelSlots[i - 1u] >= relIdx)) {
                state.lastTableResolveHr = E_INVALIDARG;
                return false;
            }
            halfMinSpan = (std::max)(halfMinSpan, relIdx + 1u);
        }
        if (halfMinSpan == 0u || halfMinSpan > 4096u) {
            state.lastTableResolveHr = E_INVALIDARG;
            return false;
        }
    }
    const uint64_t halfViewSig = hasHalfViews
        ? pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots)
        : 0ull;
    UINT tableCount = 0u;
    bool isUnboundedOrDefault = false;
    UINT shaderCount = 0u;
    bool hasShaderCbv = false;
    bool allMatchedExactAccess = true;
    bool anyMatchedTableSpec = false;
    uint8_t unionTableAccessFlags = 0u;
    // The slot is explicit on the original root. Equal handles on other
    // slots do not change the descriptor count or the resource classes.
    // For synthesized roots the lookup returns an evictable TLS entry.
    // Never keep that pointer on a command list across calls or threads.
    if (state.plan.nativeLayout) {
        const auto include=[&](const cache::TranslatedStagePlan& stage) {
            const auto span=stage.TableSpan(request.tableSlot);
            if (!span.descriptors) return;
            anyMatchedTableSpec=true;
            allMatchedExactAccess&=span.HasExactAccessFlags();
            unionTableAccessFlags|=span.accessFlags;
            shaderCount=(std::max)(shaderCount,span.descriptors);
            hasShaderCbv|=span.hasCbv;
        };
        include(state.plan.hasMs ? state.plan.ms : state.plan.vs);
        if (state.plan.hasPs) include(state.plan.ps);
        if (!anyMatchedTableSpec || !allMatchedExactAccess) return false;
    } else if (const auto* preTablePlan=binding_detail::AcquirePreResolvedGraphicsTablePlan(state.plan)) {
        for (const auto& spec : preTablePlan->slots) {
            if (spec.slot >= state.list.translatedGraphicsTables.size()) {
                continue;
            }
            const auto& staged = state.list.translatedGraphicsTables[spec.slot];
            if (!staged.bound || staged.titleHandle != titleHandle) {
                continue;
            }
            anyMatchedTableSpec = true;
            if (spec.allStagesExactAccess &&
                (spec.unionAccessFlags & pc_compat::kShaderTableAccessClassified) != 0u) {
                unionTableAccessFlags |= spec.unionAccessFlags;
            } else {
                allMatchedExactAccess = false;
            }
            if (spec.shaderDescriptors != 0u) {
                shaderCount = (std::max)(shaderCount, spec.shaderDescriptors);
                hasShaderCbv |= spec.shaderHasCbv;
            }
            if (spec.needsRootFallback) {
                bool estimatedUnbounded = true;
                constexpr UINT kDefaultTableCount = 64u;
                const auto* titleRootEntry = ResolveTitleRootEntryLazy(state);
                if (titleRootEntry &&
                    !(spec.allStagesExactAccess &&
                      (spec.unionAccessFlags & pc_compat::kShaderTableAccessClassified) != 0u)) {
                    hasShaderCbv |= titleRootEntry->TableHasCbvRange(spec.slot);
                } else if (spec.allStagesExactAccess &&
                           (spec.unionAccessFlags & pc_compat::kShaderTableAccessCbv) != 0u) {
                    hasShaderCbv = true;
                }
                const UINT estimate = titleRootEntry
                    ? ComputeExactTableDescriptorSpan(*titleRootEntry, spec.slot, &estimatedUnbounded)
                    : kDefaultTableCount;
                if (estimate > tableCount) {
                    tableCount = estimate;
                    isUnboundedOrDefault = estimatedUnbounded;
                } else if (estimate == tableCount) {
                    isUnboundedOrDefault |= estimatedUnbounded;
                }
            }
        }
    } else {
        const auto includeStage = [&](const cache::TranslatedStagePlan& stage) noexcept {
            std::array<uint64_t, 4> seenSlots{};
            for (const auto& entry : stage.userData) {
                if (entry.rootKind != cache::kRootKindTable ||
                    entry.slot >= state.list.translatedGraphicsTables.size()) {
                    continue;
                }
                const auto& staged = state.list.translatedGraphicsTables[entry.slot];
                if (!staged.bound || staged.titleHandle != titleHandle) {
                    continue;
                }
                const uint64_t bit = uint64_t{1} << (entry.slot % 64u);
                auto& seen = seenSlots[entry.slot / 64u];
                if ((seen & bit) != 0u) {
                    continue;
                }
                seen |= bit;
                const auto span = stage.TableSpan(entry.slot);
                anyMatchedTableSpec = true;
                if (span.HasExactAccessFlags()) {
                    unionTableAccessFlags |= span.accessFlags;
                } else {
                    allMatchedExactAccess = false;
                }
                if (span.descriptors != 0u) {
                    shaderCount = (std::max)(shaderCount, span.descriptors);
                    hasShaderCbv |= span.hasCbv;
                    continue;
                }
                bool estimatedUnbounded = true;
                constexpr UINT kDefaultTableCount = 64u;
                const auto* titleRootEntry = ResolveTitleRootEntryLazy(state);
                if (titleRootEntry && !span.HasExactAccessFlags()) {
                    hasShaderCbv |= titleRootEntry->TableHasCbvRange(entry.slot);
                } else if (span.HasExactAccessFlags() && span.MayAccessCbv()) {
                    hasShaderCbv = true;
                }
                const UINT estimate = titleRootEntry
                    ? ComputeExactTableDescriptorSpan(*titleRootEntry, entry.slot, &estimatedUnbounded)
                    : kDefaultTableCount;
                if (estimate > tableCount) {
                    tableCount = estimate;
                    isUnboundedOrDefault = estimatedUnbounded;
                } else if (estimate == tableCount) {
                    isUnboundedOrDefault |= estimatedUnbounded;
                }
            }
        };
        includeStage(state.plan.hasMs ? state.plan.ms : state.plan.vs);
        if (state.plan.hasPs) {
            includeStage(state.plan.ps);
        }
    }
    if (tableCount == 0u && shaderCount == 0u) {
        tableCount = 64u;
        isUnboundedOrDefault = true;
    }
    const bool hasExactTableAccess = anyMatchedTableSpec && allMatchedExactAccess &&
        (unionTableAccessFlags & pc_compat::kShaderTableAccessClassified) != 0u;
    const bool tableMayAccessBufferSrv = !hasExactTableAccess ||
        ((unionTableAccessFlags & pc_compat::kShaderTableAccessBufferSrv) != 0u);
    const bool tableMayAccessTextureSrv = !hasExactTableAccess ||
        ((unionTableAccessFlags & pc_compat::kShaderTableAccessTextureSrv) != 0u);
    const bool tableMayAccessUav = !hasExactTableAccess ||
        ((unionTableAccessFlags & (pc_compat::kShaderTableAccessBufferUav | pc_compat::kShaderTableAccessTextureUav)) != 0u);
    if (hasHalfViews) {
        shaderCount = (std::max)(shaderCount, halfMinSpan);
    }
    tableCount = (std::max)(tableCount, shaderCount);
    // Equal handles at different slots can have different physical
    // requirements. Revalidate the lease against each native table.
    for (UINT i = 0u; !state.plan.nativeLayout && i < state.cachedTableCount; ++i) {
        if (state.cachedTables[i].titleHandle == titleHandle &&
            state.cachedTables[i].tableCount == tableCount &&
            state.cachedTables[i].resolved.resolvedSpan >= shaderCount &&
            state.cachedTables[i].halfViewSig == halfViewSig) {
            out = state.cachedTables[i].resolved;
            return true;
        }
    }
    // A token digest does not prove texture contents or GPU ownership are current.
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    GfxResolveTableTlsScratch* const tlsScratch = GetGfxResolveTableTlsScratch();
    std::unique_ptr<GfxResolveTableTlsScratch> fallbackScratch;
    GfxResolveTableTlsScratch* activeScratch = nullptr;
    if (tlsScratch && !tlsScratch->inUse) {
        tlsScratch->inUse = true;
        activeScratch = tlsScratch;
    } else {
        fallbackScratch.reset(new (std::nothrow) GfxResolveTableTlsScratch());
        if (!fallbackScratch) {
            state.lastTableResolveHr = E_OUTOFMEMORY;
            return false;
        }
        activeScratch = fallbackScratch.get();
    }
    struct ResolveScratchGuard {
        GfxResolveTableTlsScratch* tls = nullptr;
        GfxResolveTableTlsScratch* active = nullptr;
        ~ResolveScratchGuard() noexcept
        {
            if (active) {
                active->aliasAccess.boundTwins.clear();
                active->aliasAccess.writers.clear();
                active->aliasAccess.writerBounds.clear();
                active->aliasAccess.textures.clear();
                active->nativeUavs.clear();
                active->nativeBufferSrvs.clear();
            }
            if (tls) {
                tls->inUse = false;
            }
        }
    } scratchGuard{fallbackScratch ? nullptr : tlsScratch, activeScratch};
    auto& scan = activeScratch->scan;
    scan.ResetPreservingCapacity();
    auto& scanPrefix = activeScratch->scanPrefix;
    std::span<const Bridge::CpuMirrorToken> preScannedTokens{};
    bool completeTokenScan = false;
    UINT populatedEnd = 0u;
    bool scanCompletedNoCbv = false;
    bool scanFoundCbvToken = false;
    Bridge::MirrorMetadataVersion resolveScanVersion{};
    bool resolveScanVersionCaptured = false;
    Bridge::TableMutationStamp resolveScanStamp{};
    bool resolveScanStampCaptured = false;
    const Bridge::DynamicTableLease* refreshAccessLease = nullptr;
    auto refreshTableUmaBuffers = [&](UINT span,
                                      const cmdlist_binding_detail::DescriptorTableScan* optScan,
                                      std::span<const Bridge::CpuMirrorToken> preTokens) noexcept -> HRESULT {
        const UINT refreshCount =
            cmdlist_binding_detail::ComputeTableUmaBufferRefreshCount(optScan, span);
        if (refreshCount == 0u) {
            return S_OK;
        }
        ComPtr<ID3D12Device> devHold;
        const auto* const accessSummary =
            refreshAccessLease ? refreshAccessLease->ResourceAccessSummary().get() : nullptr;
        return cmdlist_binding_detail::RefreshScannedTableUmaBuffers(
            MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
            state.list.descriptors.get(), titleHandle, refreshCount, optScan, preTokens,
            accessSummary, refreshAccessLease);
    };
    const auto scanTokens = [&](UINT span) noexcept {
        cmdlist_binding_detail::ScanDescriptorTableTokensInto(
            titleHandle, span, false, scanPrefix, scan);
        preScannedTokens = std::span<const Bridge::CpuMirrorToken>(scanPrefix.data(), scan.prefixTokenCount);
    };
    const auto scanForResolve = [&]() noexcept {
        resolveScanVersion = state.list.descriptors->ReadMirrorMetadataVersion();
        resolveScanVersionCaptured = true;
        // Sampled before the scan so bridge-side trust can reject tokens
        // written between the scan and resolve.
        resolveScanStampCaptured = state.list.descriptors->TrySnapshotTableMutationStamp(
            titleHandle, tableCount, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, resolveScanStamp);
        scanTokens(tableCount);
        const bool scanned = scan.valid && !scan.hasNonTokenNonZero;
        completeTokenScan = scanned && scan.scannedCount == tableCount;
        populatedEnd = scanned ? scan.populatedEnd : 0u;
        scanCompletedNoCbv = scanned && !scan.hasCbvToken;
        scanFoundCbvToken = scan.hasCbvToken;
    };
    const bool cpuMirrorOn = state.list.descriptors->CpuCopyMirrorEnabled();
    const bool reqFullSpan = hasHalfViews || shaderCount != 0u || !isUnboundedOrDefault;
    D3D12_GPU_DESCRIPTOR_HANDLE native{};
    D3D12_DESCRIPTOR_HEAP_TYPE type{};
    ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
    UINT resolvedCount = 0u;
    // R116 continuation (graphics side): try reuse-only resolve before
    // scanning under the same conditions as the compute binding fast path:
    // a full-span, non-sampler, non-dynamic table with exact shader access
    // flags, no UAV/texture access, no half views, no raw-UAV dwords, no
    // direct global-heap indexing, a mirrored table of at most 384 slots,
    // and a bound view heap. reuseOnly performs no materialization,
    // staging, or allocation; only DXGI_ERROR_NOT_FOUND falls through to
    // the scan + full resolve below, and every other outcome propagates
    // without being downgraded to a miss.
    constexpr UINT kFastResolveMaxTableCount = 384u;
    bool canTryFastResolve = false;
    bool fastRequireCbvSnapshot = false;
    if (cpuMirrorOn && state.boundViewHeap && !hasHalfViews && halfViewRelSlots.empty() &&
        reqFullSpan && tableCount != 0u && tableCount <= kFastResolveMaxTableCount &&
        hasExactTableAccess && !tableMayAccessUav && !tableMayAccessTextureSrv &&
        !cache::UsesDirectResourceHeap(state.plan.featureMask)) {
        bool samplerTable = false;
        bool tableIsDynamicSpan = false;
        uint8_t rawUavDwordMask = 0u;
        if (const auto* const titleRootEntry = ResolveTitleRootEntryLazy(state)) {
            const uint8_t tableSlot = request.tableSlot;
            samplerTable = tableSlot < titleRootEntry->params.size() &&
                titleRootEntry->AcceptsDescriptorTable(tableSlot) &&
                !titleRootEntry->params[tableSlot].ranges.empty() &&
                titleRootEntry->params[tableSlot].ranges.front().rangeType ==
                    D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        }
        const auto accumulateSpan = [&](const cache::TranslatedStagePlan& stage) noexcept {
            const auto span = stage.TableSpan(request.tableSlot);
            tableIsDynamicSpan |= span.IsDynamicSpan();
            rawUavDwordMask = static_cast<uint8_t>(rawUavDwordMask | span.rawUavDwordMask);
        };
        accumulateSpan(state.plan.hasMs ? state.plan.ms : state.plan.vs);
        if (state.plan.hasPs) {
            accumulateSpan(state.plan.ps);
        }
        canTryFastResolve = !samplerTable && !tableIsDynamicSpan && rawUavDwordMask == 0u;
        fastRequireCbvSnapshot = hasShaderCbv ||
            ((unionTableAccessFlags & pc_compat::kShaderTableAccessCbv) != 0u);
    }
    bool fastResolved = false;
    bool fastFailurePropagates = false;
    HRESULT fastHr = S_OK;
    if (canTryFastResolve) {
        fastHr = binding_detail::ResolveTranslatedTable(
            *state.list.descriptors, titleHandle, tableCount,
            (std::max)(1u, shaderCount), true, fastRequireCbvSnapshot,
            {}, std::span<const UINT>{}, native, out.heap, out.heapIndex,
            type, lease, resolvedCount, 0u, {}, true);
        if (SUCCEEDED(fastHr) && out.heap && resolvedCount == tableCount &&
            type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            out.heap == state.boundViewHeap &&
            (state.plan.viewHeapLimit == 0u || out.heapIndex < state.plan.viewHeapLimit)) {
            fastResolved = true;
        } else {
            // Miss or a reuse not satisfying this binding falls through to
            // scan + full resolve; real failures propagate.
            if (FAILED(fastHr) && fastHr != DXGI_ERROR_NOT_FOUND) {
                fastFailurePropagates = true;
            }
            native = {};
            out.heap = nullptr;
            out.heapIndex = 0u;
            type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            lease.Reset();
            resolvedCount = 0u;
        }
    }
    HRESULT resolveHr = S_OK;
    if (fastResolved) {
        state.lastTableResolveHr = S_OK;
    } else if (fastFailurePropagates) {
        resolveHr = fastHr;
        state.lastTableResolveHr = resolveHr;
    } else {
        if (cpuMirrorOn) {
            scanForResolve();
        }
        if (tableMayAccessTextureSrv &&
            tableCount <= 64u &&
            (!scan.valid || scan.hasDeferredUmaTexToken || scan.hasPendingRawToken) &&
            IsOffscreenTextureBakeDraw(state.list, state.plan) &&
            state.list.descriptors->FlushDeferredTextureRangeForBake(titleHandle, tableCount) > 0u &&
            cpuMirrorOn) {
            scanForResolve();
        }
        const bool effectiveRequireCbvSnapshot =
            (hasShaderCbv || scanFoundCbvToken) && !scanCompletedNoCbv;
        state.lastTableResolveHr = S_OK;
        const UINT minimumCount = (std::max)({1u, shaderCount, populatedEnd});
        std::span<const Bridge::CpuMirrorToken> resolveScanTokens{};
        if (completeTokenScan && !hasHalfViews && preScannedTokens.size() >= tableCount &&
            resolveScanVersionCaptured &&
            state.list.descriptors->ReadMirrorMetadataVersion() == resolveScanVersion) {
            resolveScanTokens = preScannedTokens.first(tableCount);
        }
        resolveHr = binding_detail::ResolveTranslatedTable(
            *state.list.descriptors, titleHandle, tableCount, minimumCount,
            reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots,
            std::span<const UINT>{&populatedEnd, 1u}, native, out.heap, out.heapIndex,
            type, lease, resolvedCount, 0u, resolveScanTokens, false,
            resolveScanStampCaptured ? &resolveScanStamp : nullptr);
        if (SUCCEEDED(resolveHr) && hasHalfViews &&
            type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            resolveHr = E_INVALIDARG;
        }
    }
    if (FAILED(resolveHr)) {
        state.lastTableResolveHr = resolveHr;
        if (!state.isIndirect) {
            if (resolveHr == E_OUTOFMEMORY) {
                g_gfxTableResolveOom.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_gfxTableResolveInv.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_tableResolveFail{0ull};
            UINT64 sample = 0ull;
            if (ShouldSampleTrace(s_tableResolveFail, sample)) {
                pc_compat::Trace(
                    "[pc_compat][translated-gfx] table-resolve-failed hr=0x%08lX handle=0x%llX count=%u unb=%u sample=%llu",
                    static_cast<DWORD>(resolveHr),
                    static_cast<unsigned long long>(titleHandle),
                    tableCount,
                    isUnboundedOrDefault ? 1u : 0u,
                    static_cast<unsigned long long>(sample));
            }
        }
        return false;
    }
    if (lease) {
        resolvedCount = (std::min)(resolvedCount, lease->Count());
        refreshAccessLease = lease.Get();
    }
    auto* const nativeUavs = state.plan.nativeLayout && tableMayAccessUav ? &activeScratch->nativeUavs : nullptr;
    if (const auto& layout=state.plan.nativeLayout) {
        // Validate before scheduling writes or barriers. A sparse table can
        // contain unrelated UAVs between two ordinals used by this shader.
        if (type!=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !native.ptr || out.heap!=state.boundViewHeap ||
            !binding_detail::MatchesNativeViews(layout->views,request.tableSlot,resolvedCount,
                *state.list.descriptors,lease.Get(),titleHandle,out.heap,{},nativeUavs,&activeScratch->nativeBufferSrvs) ||
            (nativeUavs && nativeUavs->empty())) return false;
        out.gpu=native;
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        TraceProbeGraphicsTable(state, lease.Get(), request.tableSlot, resolvedCount);
        if (tableMayAccessBufferSrv) {
            TraceGeometryTable(state, lease.Get(), request.tableSlot, resolvedCount);
        }
    }
    // For a materialized bounded table, take one fresh snapshot for texture,
    // buffer and alias consumers. Larger or unreadable spans use their existing scans.
    bool postResolveScanFresh = scan.valid && !scan.NeedsPostResolveScan();
    bool rescannedAfterResolve = false;
    Bridge::MirrorMetadataVersion postResolveVersion{};
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (tableMayAccessTextureSrv || tableMayAccessBufferSrv || tableMayAccessUav) &&
        scan.valid && !postResolveScanFresh && resolvedCount <= scanPrefix.size()) {
        postResolveVersion = state.list.descriptors->ReadMirrorMetadataVersion();
        scanTokens(resolvedCount);
        postResolveScanFresh = scan.valid &&
            state.list.descriptors->ReadMirrorMetadataVersion() == postResolveVersion;
        rescannedAfterResolve = postResolveScanFresh;
    }
    const cmdlist_binding_detail::DescriptorTableScan* postScan =
        postResolveScanFresh ? &scan : nullptr;
    std::span<const Bridge::CpuMirrorToken> postPreScanned =
        postResolveScanFresh ? preScannedTokens : std::span<const Bridge::CpuMirrorToken>{};
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        if (tableMayAccessUav) {
            state.incompleteTableAccess |= (isUnboundedOrDefault && shaderCount == 0u) ||
                (resolvedCount < tableCount && (!completeTokenScan || populatedEnd > resolvedCount));
        }
        if (tableMayAccessTextureSrv) {
            SyncTranslatedTableUmaTextures(
                state.list, titleHandle, resolvedCount, state.recordedUmaUploads,
                postScan, postPreScanned,
                lease ? lease->ResourceAccessSummary().get() : nullptr, lease.Get());
            if (rescannedAfterResolve &&
                state.list.descriptors->ReadMirrorMetadataVersion() != postResolveVersion) {
                postScan = nullptr;
                postPreScanned = {};
            }
        }
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && tableMayAccessBufferSrv) {
        const HRESULT hr = refreshTableUmaBuffers(resolvedCount, postScan, postPreScanned);
        if (FAILED(hr)) {
            state.lastTableResolveHr = hr;
            state.list.RecordFailure("GraphicsTableUmaRefresh", 0u, nullptr, hr, titleHandle, resolvedCount);
            return false;
        }
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && (tableMayAccessTextureSrv || tableMayAccessUav)) {
        const UINT aliasSpan = lease ? (std::min)(resolvedCount, lease->Count()) : resolvedCount;
        const bool snapshotBounds = lease && lease->HasPublishedUavBindings();
        const bool hasPublishedUavs = snapshotBounds && !lease->PublishedUavBindings().empty();
        const bool aliasFreeFast =
            !hasPublishedUavs &&
            !pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().HasActiveTwins() &&
            postScan && postScan->valid &&
            !postScan->hasNonTokenNonZero && !postScan->hasLazyToken &&
            !postScan->hasPendingRawToken && !postScan->hasDeferredUmaTexToken &&
            postScan->lastUavSlot == 0u;
        if (!aliasFreeFast || nativeUavs) {
            auto& access=activeScratch->aliasAccess;
            if (nativeUavs && !tableMayAccessTextureSrv) {
                access.complete=true;
            } else {
                cmdlist_binding_detail::ScanTableAliasAccessInto(
                    state.list.descriptors.get(), titleHandle, aliasSpan,
                    postScan, !nativeUavs, false, postPreScanned, access,
                    nullptr, lease.Get());
            }
            if (nativeUavs) {
                for (const auto& binding:*nativeUavs) {
                    auto* const resource=binding.resource.Get();
                    if (!lease && !RetainResource(state.list,resource)) return false;
                    cmdlist_binding_detail::AppendTableUavAccess(access,resource,binding.desc,true);
                }
            }
            ApplyTableAliasAccess(state,access,snapshotBounds,tableMayAccessUav);
        }
    }
    if (tableCount == 8u && TraceTranslatedGfxDrawsEnabled()) {
        static std::array<std::atomic<bool>, 256u> traced{};
        const auto& sha = state.plan.primarySha256;
        if (!traced[sha[0]].exchange(true, std::memory_order_relaxed)) {
            using Bridge = pc_compat::ScarlettDescriptorBridge;
            std::array<Bridge::CpuMirrorToken, 8u> words{};
            if (FastSehCopyCurrentProcessMemory(
                    words.data(), reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleHandle)),
                    sizeof(words))) {
                std::array<UINT, 8u> tags{};
                for (size_t i = 0; i < words.size(); ++i) {
                    tags[i] = words[i].magic == Bridge::kCpuMirrorTokenMagic
                        ? words[i].kindAndGen & 0xFu : words[i].magic;
                }
                pc_compat::Trace(
                    "[pc_compat][translated-packed-table] vs=%02X%02X%02X%02X ps=%02X%02X%02X%02X "
                    "rt=%p slot=%u lease=%u tags=%X,%X,%X,%X,%X,%X,%X,%X",
                    UINT{sha[0]}, UINT{sha[1]}, UINT{sha[2]}, UINT{sha[3]},
                    UINT{state.plan.psSha256[0]}, UINT{state.plan.psSha256[1]},
                    UINT{state.plan.psSha256[2]}, UINT{state.plan.psSha256[3]},
                    static_cast<const void*>(state.list.clearAttachments.color[0].resource.Get()),
                    out.heapIndex, lease ? 1u : 0u,
                    tags[0], tags[1], tags[2], tags[3], tags[4], tags[5], tags[6], tags[7]);
                for (UINT i = 0; i < static_cast<UINT>(words.size()); ++i) {
                    const auto& token = words[i];
                    if (token.magic != Bridge::kCpuMirrorTokenMagic) {
                        continue;
                    }
                    if (tags[i] == Bridge::kCpuMirrorKindCbv) {
                        std::array<uint32_t, 20u> block{};
                        const bool read = token.cbv.titleSize >= 26u * 16u && FastSehCopyCurrentProcessMemory(
                            block.data(), reinterpret_cast<const void*>(token.cbv.titleAddr + 21u * 16u),
                            sizeof(block));
                        pc_compat::Trace(
                            "[pc_compat][translated-table-cbv] i=%u bytes=%u regs21_25=%u "
                            "%08X,%08X,%08X,%08X diag=%08X,%08X,%08X,%08X",
                            i, token.cbv.titleSize, read ? 1u : 0u,
                            block[0], block[1], block[2], block[3],
                            block[4], block[9], block[14], block[19]);
                        continue;
                    }
                    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                    ComPtr<ID3D12Resource> res;
                    state.list.descriptors->InspectCpuMirrorSrv(token, desc, res);
                    if (!res) {
                        continue;
                    }
                    const auto d = res->GetDesc();
                    std::array<uint32_t, 4u> data{};
                    if (desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
                        (desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0 &&
                        desc.Buffer.NumElements >= data.size()) {
                        D3D12_HEAP_PROPERTIES props{};
                        const UINT64 off = desc.Buffer.FirstElement * sizeof(DWORD);
                        if (off <= d.Width && sizeof(data) <= d.Width - off &&
                            SUCCEEDED(res->GetHeapProperties(&props, nullptr)) &&
                            props.Type == D3D12_HEAP_TYPE_UPLOAD) {
                            void* mapped = nullptr;
                            const D3D12_RANGE readRange{static_cast<SIZE_T>(off), static_cast<SIZE_T>(off + sizeof(data))};
                            if (SUCCEEDED(res->Map(0, &readRange, &mapped)) && mapped) {
                                std::memcpy(data.data(), static_cast<const std::byte*>(mapped) + off, sizeof(data));
                                const D3D12_RANGE noWrite{0, 0};
                                res->Unmap(0, &noWrite);
                            }
                        }
                        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
                        std::array<uint32_t, 4u> titleData{};
                        if (state.list.resourceRegistry &&
                            state.list.resourceRegistry->ResolveByNative(res.Get(), entry) &&
                            entry.baseAddress && off <= entry.backingBytes &&
                            sizeof(titleData) <= entry.backingBytes - off &&
                            entry.baseAddress <= UINT64_MAX - off &&
                            FastSehCopyCurrentProcessMemory(
                                titleData.data(), reinterpret_cast<const void*>(entry.baseAddress + off),
                                sizeof(titleData))) {
                            pc_compat::Trace(
                                "[pc_compat][translated-table-uma] i=%u bytes=%u va=%llX data=%08X,%08X,%08X,%08X",
                                i, desc.Buffer.NumElements * 4u,
                                static_cast<unsigned long long>(entry.baseAddress + off),
                                titleData[0], titleData[1], titleData[2], titleData[3]);
                        }
                    }
                    pc_compat::Trace(
                        "[pc_compat][translated-table-srv] i=%u res=%p dim=%u fmt=%u size=%llux%u "
                        "first=%llX data=%08X,%08X,%08X,%08X",
                        i, static_cast<const void*>(res.Get()), static_cast<UINT>(desc.ViewDimension),
                        static_cast<UINT>(desc.Format), static_cast<unsigned long long>(d.Width), d.Height,
                        static_cast<unsigned long long>(desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER
                            ? desc.Buffer.FirstElement : 0ull),
                        data[0], data[1], data[2], data[3]);
                }
            }
        }
    }
    out.isSampler = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !out.isSampler) {
        return false;
    }
    out.resolvedSpan = resolvedCount;
    if (lease) {
        const auto* const leaseRaw = lease.Get();
        if (state.list.AppendDynamicTableLeaseUnique(std::move(lease)) == UINT_MAX) {
            return false;
        }
        // Native graphics publishes the exact buffer writer ranges after a
        // successful draw. A lease-wide pass would also mark unused holes.
        if (leaseRaw && !nativeUavs) {
            RecordListDeferredLeaseUavWrites(
                state.list.cachedDesktopDevice.Get(),
                &state.list,
                state.list.bindingIdentity,
                state.list.recordingGeneration,
                leaseRaw);
        }
        if (leaseRaw && !leaseRaw->UavShadows().empty()) {
            if (!RecordUavShadowPreSyncForLease(state, leaseRaw)) {
                return false;
            }
        }
    } else if (!out.isSampler) {
        state.list.hasUnleasedDirectViewTable = true;
        // Pure CBV / empty direct tables cannot contain UAV shadows.
        const bool mayHaveShadow = !postScan ||
            postScan->lastAnySrvSlot != 0u || postScan->lastUavSlot != 0u ||
            postScan->hasNonTokenNonZero;
        if (mayHaveShadow && !RecordUavShadowPreSyncForDirectTable(state, titleHandle, resolvedCount)) {
            return false;
        }
    }
    // Register only validated physical SRV slots after refresh and shadow
    // pre-sync. Sparse table holes do not describe shader accesses.
    for (const auto& srv : activeScratch->nativeBufferSrvs) {
        if (srv.shadow) {
            // Pre-sync owns the shadow's transitions and retains both
            // resources. Reject a changed or missing direct publication.
            const auto synced = std::any_of(state.uavShadowSynced.begin(), state.uavShadowSynced.end(),
                [&](const auto& item) {
                    const auto& entry = item.entry;
                    return entry.readOnly && !entry.rawTwin && entry.shadowResource.Get() == srv.shadow.Get() &&
                        entry.sourceNativeResource.Get() == srv.resource.Get() && entry.srcByteOffset == srv.offset &&
                        item.bufferCopyBytes == srv.bytes;
                });
            if (!synced) return false;
            continue;
        }
        if (!RetainResource(state.list, srv.resource.Get()) ||
            !state.list.computeRecording.PrepareNativeGraphicsRead(
                state.list.desktop.Get(), srv.resource.Get(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE)) return false;
    }
    if (nativeUavs && !activeScratch->aliasAccess.textures.empty()) {
        // Shadow pre-sync already put those physical destinations in UAV.
        // Use compute's subresource tracker for the remaining exact views.
        auto& textures=activeScratch->aliasAccess.textures;
        std::erase_if(textures,[&](const auto& texture) {
            return std::any_of(state.uavShadowSynced.begin(),state.uavShadowSynced.end(),
                [&](const auto& item){ return item.entry.shadowResource.Get()==texture.resource.Get(); });
        });
        for (auto& view:textures) {
            auto* const resource=view.resource.Get();
            const auto desc=resource->GetDesc();
            const UINT slices=desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
            if (!view.write || view.mipCount!=1 || view.firstMip>=desc.MipLevels ||
                view.firstSlice>=slices || !view.sliceCount || view.sliceCount>slices-view.firstSlice ||
                !(desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
            // A guest-owned UAV transition must survive the draw. Never
            // steal a bound RTV/DSV or take over a split transition.
            bool explicitUav=false;
            for (UINT i=0;i<view.sliceCount;++i) {
                const UINT sub=view.firstMip+(view.firstSlice+i+view.plane*slices)*desc.MipLevels;
                const auto host=cmdlist_barrier_state::QueryResourceHostState(state.list,resource,sub);
                if (host.splitTransitionInFlight || host.fixedHeapState ||
                    (host.state!=D3D12_RESOURCE_STATE_COMMON && host.state!=D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
                    return false;
                const bool owned=host.trackedStatefulTransition && host.state==D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                if (i && owned!=explicitUav) return false;
                explicitUav=owned;
            }
            if (explicitUav) view.resource.Reset();
        }
        state.lastTableResolveHr=cmdlist_binding_detail::PrepareComputeTextureViews(state.list,textures,{});
        if (FAILED(state.lastTableResolveHr)) return false;
        state.nativeTextureUavsPrepared|=!textures.empty();
    }
    if (state.cachedTableCount < state.cachedTables.size()) {
        state.cachedTables[state.cachedTableCount++] =
            TranslatedResolvers::CachedTable{titleHandle, tableCount, out, halfViewSig};
    }
    return true;
}
catch (...) {
    return false;
}

bool ResolveRootIndexedTable(
    void* context,
    const gfx::RootIndexedTableRequest& req,
    gfx::ResolvedRootIndexedTable& out) noexcept
try
{
    out = {};
    if (!context) {
        return false;
    }
    auto& state = *static_cast<TranslatedResolvers*>(context);
    state.lastTitleHandle = req.titleHandle;
    if (!state.list.descriptors || !state.boundViewHeap ||
        req.titleHandle == 0ull || req.requiredSpan == 0u || req.relativeIndices.empty()) {
        return false;
    }

    const D3D12_DESCRIPTOR_HEAP_DESC viewHeapDesc = state.boundViewHeap->GetDesc();
    if (viewHeapDesc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
        (viewHeapDesc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0 ||
        viewHeapDesc.NumDescriptors == 0u) {
        return false;
    }
    const UINT viewHeapCount = viewHeapDesc.NumDescriptors;
    const UINT viewHeapLimit = state.plan.viewHeapLimit;

    std::array<uint32_t, gfx::kMaxHalfViewSlotsPerTable> halfSlots{};
    uint32_t halfSlotCount = 0u;
    uint32_t halfRequiredSpan = 0u;
    {
        const auto appendStageHalfViews = [&](const cache::TranslatedStagePlan& stage) noexcept -> bool {
            for (const auto& place : stage.halfViews) {
                if (place.rootSlot != req.tableSlot) {
                    continue;
                }
                if (!place.IsDescriptorSlotAligned()) {
                    return false;
                }
                const uint32_t relIdx = place.DescriptorIndex();
                if (relIdx == UINT32_MAX || relIdx + 1u > 4096u) {
                    return false;
                }
                bool dup = false;
                for (uint32_t k = 0u; k < halfSlotCount; ++k) {
                    if (halfSlots[k] == relIdx) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    if (halfSlotCount >= halfSlots.size()) {
                        return false;
                    }
                    halfSlots[halfSlotCount++] = relIdx;
                }
                halfRequiredSpan = (std::max)(halfRequiredSpan, relIdx + 1u);
            }
            return true;
        };
        if (!appendStageHalfViews(state.plan.hasMs ? state.plan.ms : state.plan.vs)) {
            state.lastTableResolveHr = E_INVALIDARG;
            return false;
        }
        if (state.plan.hasPs && !appendStageHalfViews(state.plan.ps)) {
            state.lastTableResolveHr = E_INVALIDARG;
            return false;
        }
        if (halfSlotCount > 1u) {
            std::sort(halfSlots.data(), halfSlots.data() + halfSlotCount);
        }
    }
    const std::span<const uint32_t> halfViewRelSlots(halfSlots.data(), halfSlotCount);

    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const bool cpuMirrorOn = state.list.descriptors->CpuCopyMirrorEnabled();
    bool needCbvSnapshot = req.hasCbv;
    if (!needCbvSnapshot) {
        if (const auto* titleRootEntry = ResolveTitleRootEntryLazy(state)) {
            needCbvSnapshot = titleRootEntry->TableHasCbvRange(req.tableSlot);
        }
    }
    if (!needCbvSnapshot && cpuMirrorOn) {
        for (const uint32_t relIndex : req.relativeIndices) {
            UINT64 sourceHandle = 0ull;
            if (!gfx::ComputeRootIndexedSourceHandle(req.titleHandle, relIndex, sourceHandle) ||
                sourceHandle < 0x10000ull) {
                continue;
            }
            Bridge::CpuMirrorToken tok{};
            if (FastSehCopyCurrentProcessMemory(
                    &tok, reinterpret_cast<const void*>(static_cast<UINT_PTR>(sourceHandle)),
                    sizeof(tok)) &&
                tok.magic == Bridge::kCpuMirrorTokenMagic &&
                static_cast<uint8_t>(tok.kindAndGen & 0xFu) == Bridge::kCpuMirrorKindCbv) {
                needCbvSnapshot = true;
                break;
            }
        }
    }

    state.list.PrepareDynamicTableLeases();
    const size_t retainedBefore = state.list.CheckpointTransferResources();
    const size_t heapsBefore = state.list.boundDescriptorHeaps.size();
    const size_t leasesBefore = state.list.dynamicTableLeases.size();
    const bool hadUnleasedDirectViewBefore = state.list.hasUnleasedDirectViewTable;
    bool preparingSourceViews = false;

    ComPtr<Bridge::DynamicTableLease> pendingLease;
    const Bridge::DynamicTableLease* retainedLease = nullptr;
    HRESULT lastResolveHr = S_OK;

    const auto syncAliasRange = [&](UINT64 rangeHandle,
                                    UINT rangeCount,
                                    const cmdlist_binding_detail::DescriptorTableScan* rangeScan = nullptr,
                                    std::span<const Bridge::CpuMirrorToken> rangePreScanned = {}) {
        try {
            ApplyTableAliasAccess(state, cmdlist_binding_detail::ScanTableAliasAccess(
                state.list.descriptors.get(), rangeHandle, rangeCount,
                rangeScan, true, false, rangePreScanned),
                /*snapshotBounds=*/false, /*tableMayAccessUav=*/true);
            return true;
        } catch (...) {
            state.lastTableResolveHr = E_OUTOFMEMORY;
            return false;
        }
    };

    const auto resolveSpan = [&](const gfx::RootIndexedTableRequest& r,
                                 gfx::ResolvedRootIndexedTable& cand) noexcept -> bool {
        D3D12_GPU_DESCRIPTOR_HANDLE native{};
        D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        ID3D12DescriptorHeap* resolvedHeap = nullptr;
        UINT resolvedHeapIndex = 0u;
        const UINT effectiveSpan = (std::max)(r.requiredSpan, halfRequiredSpan);
        if (halfSlotCount > 0u && effectiveSpan > 4096u) {
            lastResolveHr = E_INVALIDARG;
            state.lastTableResolveHr = E_INVALIDARG;
            return false;
        }
        pendingLease.Reset();
        state.lastTableResolveHr = S_OK;
        UINT resolvedSpan = 0u;
        const HRESULT hr = binding_detail::ResolveTranslatedTable(
            *state.list.descriptors, r.titleHandle, effectiveSpan, effectiveSpan,
            true, needCbvSnapshot, halfViewRelSlots, {}, native, resolvedHeap,
            resolvedHeapIndex, type, pendingLease, resolvedSpan);
        if (FAILED(hr)) {
            lastResolveHr = hr;
            state.lastTableResolveHr = hr;
            if (!state.isIndirect) {
                if (hr == E_OUTOFMEMORY) {
                    g_gfxTableResolveOom.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    g_gfxTableResolveInv.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
            return false;
        }
        if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            cand.isSampler = (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            return false;
        }
        cand.heap = resolvedHeap;
        cand.heapIndex = resolvedHeapIndex;
        cand.resolvedSpan = resolvedSpan;
        cand.isSampler = false;
        cand.lifetimeRetained = false;
        return true;
    };

    const auto retainTable = [&](const gfx::ResolvedRootIndexedTable& cand) noexcept -> bool {
        try {
            const auto same = [h = cand.heap](const auto& entry) noexcept {
                return entry.native == h;
            };
            if (std::none_of(state.list.boundDescriptorHeaps.begin(),
                             state.list.boundDescriptorHeaps.end(), same)) {
                state.list.boundDescriptorHeaps.emplace_back(cand.heap);
            }
            if (pendingLease) {
                const auto* const rawLease = pendingLease.Get();
                if (state.list.AppendDynamicTableLeaseUnique(std::move(pendingLease)) == UINT_MAX) {
                    return false;
                }
                if (rawLease) {
                    RecordListDeferredLeaseUavWrites(
                        state.list.cachedDesktopDevice.Get(),
                        &state.list,
                        state.list.bindingIdentity,
                        state.list.recordingGeneration,
                        rawLease);
                }
                retainedLease = rawLease;
            } else if (!cand.isSampler) {
                state.list.hasUnleasedDirectViewTable = true;
            }
            // Retention above may already have queued deferred lease writes.
            // Keep the retained containers alive on rollback even when every
            // selected index is base-covered and prepareSourceView never runs.
            preparingSourceViews = true;
            return true;
        } catch (...) {
            return false;
        }
    };

    const auto prepareSourceView = [&](uint8_t /*tableSlot*/, UINT64 sourceHandle,
                                       uint32_t relIndex, UINT /*absHeapIndex*/) noexcept -> bool {
        preparingSourceViews = true;
        if (cpuMirrorOn && sourceHandle >= 0x10000ull) {
            Bridge::CpuMirrorToken tok{};
            if (FastSehCopyCurrentProcessMemory(
                    &tok, reinterpret_cast<const void*>(static_cast<UINT_PTR>(sourceHandle)),
                    sizeof(tok))) {
                if (tok.magic == Bridge::kCpuMirrorTokenMagic) {
                    const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                    if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav) {
                        Bridge::CpuMirrorToken effectiveTok = tok;
                        ComPtr<ID3D12Resource> uavRes;
                        if (Bridge::IsPendingRawToken(tok)) {
                            Bridge::PendingRawMaterializeResult matRes{};
                            if (state.list.descriptors->ResolvePendingRawTokenForExternal(
                                    tok, effectiveTok, &matRes) &&
                                matRes.ok && !matRes.isNull && matRes.resource) {
                                uavRes = std::move(matRes.resource);
                            }
                        }
                        if (uavRes && !RetainResource(state.list, uavRes.Get())) {
                            return false;
                        }
                    } else if (kind != Bridge::kCpuMirrorKindNone && kind != Bridge::kCpuMirrorKindCbv) {
                        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                        ComPtr<ID3D12Resource> res;
                        state.list.descriptors->InspectCpuMirrorSrv(tok, srvDesc, res);
                        if (res && !RetainResource(state.list, res.Get())) {
                            return false;
                        }
                    }
                }
                const std::span<const Bridge::CpuMirrorToken> singleToken(&tok, 1u);
                // Both summary consumers take the actual relative slot:
                // a wide lease summary is read at relIndex, never as
                // slot 0. An empty lease or an incomplete summary keeps
                // the existing token paths below unchanged. The Inspect
                // result above is retained for registration only; the
                // dynamic dirty checks, uploads and alias sync here and
                // below still run.
                SyncTranslatedTableUmaTextures(
                    state.list, sourceHandle, 1u, state.recordedUmaUploads, nullptr, singleToken,
                    retainedLease ? retainedLease->ResourceAccessSummary().get() : nullptr,
                    retainedLease, static_cast<UINT>(relIndex));
                ComPtr<ID3D12Device> devHold;
                auto bufRefreshCtx =
                    MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads);
                HRESULT bufferResult = S_FALSE;
                if (retainedLease) {
                    if (const auto* const bufSummary =
                            retainedLease->ResourceAccessSummary().get()) {
                        bufferResult = TryRefreshTableUmaBuffersFromSummary(
                            bufRefreshCtx, state.list.descriptors.get(), bufSummary, 1u,
                            nullptr, retainedLease, static_cast<UINT>(relIndex), req.titleHandle);
                    }
                }
                if (FAILED(bufferResult)) {
                    state.lastTableResolveHr = bufferResult;
                    state.list.RecordFailure("GraphicsTableUmaRefresh", 0u, nullptr, bufferResult, sourceHandle, 1u);
                    return false;
                }
                if (bufferResult == S_FALSE) {
                    (void)RefreshTranslatedTableUmaBuffers(
                        bufRefreshCtx, state.list.descriptors.get(), sourceHandle, 1u, singleToken);
                }
                if (!syncAliasRange(sourceHandle, 1u, nullptr, singleToken)) {
                    return false;
                }
            }
        }
        if (!retainedLease) {
            if (state.list.descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                (void)state.list.descriptors->EnsureGpuRangeMaterialized(sourceHandle, 1u);
            }
            if (!RecordUavShadowPreSyncForDirectTable(state, sourceHandle, 1u)) {
                return false;
            }
        }
        return true;
    };

    const auto rollback = [&]() noexcept {
        pendingLease.Reset();
        retainedLease = nullptr;
        // A previous view may already have queued texture or shadow copies.
        // Keep anything they reference alive until the command list retires.
        if (!preparingSourceViews) {
            state.list.boundDescriptorHeaps.resize(heapsBefore);
            state.list.RollbackDynamicTableLeases(leasesBefore);
            state.list.RollbackTransferResources(retainedBefore);
            state.list.hasUnleasedDirectViewTable = hadUnleasedDirectViewBefore;
        }
    };

    if (IsOffscreenTextureBakeDraw(state.list, state.plan)) {
        const UINT bakeSpan = (std::max)(req.requiredSpan, halfRequiredSpan);
        if (bakeSpan > 0u && bakeSpan <= 64u) {
            (void)state.list.descriptors->FlushDeferredTextureRangeForBake(req.titleHandle, bakeSpan);
        }
    }

    // Plan the base-range preparation before resolving the table. Its
    // actual coverage is certified by the post-materialization scan below.
    gfx::RootIndexedTableRequest scopedReq = req;
    const bool anyBaseIndex = std::any_of(
        req.relativeIndices.begin(), req.relativeIndices.end(),
        [&](uint32_t relIndex) noexcept { return relIndex < req.baseTableSpan; });
    UINT plannedBaseSkipSpan = 0u;
    if (anyBaseIndex && cpuMirrorOn && req.baseTableSpan > 0u &&
        !state.list.descriptors->HasAnyShaderVisiblePendingRawDirty()) {
        plannedBaseSkipSpan = req.baseTableSpan;
        scopedReq.basePrepareSkipSpan = plannedBaseSkipSpan;
    }

    const char* rivErr = nullptr;
    if (!gfx::PrepareRootIndexedTableScoped(
            scopedReq, resolveSpan, retainTable, prepareSourceView, rollback,
            state.boundViewHeap, viewHeapCount, viewHeapLimit, out, &rivErr)) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_rivResolveFail{0ull};
            UINT64 sample = 0ull;
            if (ShouldSampleTrace(s_rivResolveFail, sample)) {
                pc_compat::Trace(
                    "[pc_compat][translated-gfx] root-indexed-table-failed reason=%s hr=0x%08lX "
                    "slot=%u handle=0x%llX base=%u req=%u views=%zu sample=%llu",
                    rivErr ? rivErr : "unknown",
                    static_cast<DWORD>(lastResolveHr),
                    static_cast<UINT>(req.tableSlot),
                    static_cast<unsigned long long>(req.titleHandle),
                    req.baseTableSpan,
                    req.requiredSpan,
                    req.relativeIndices.size(),
                    static_cast<unsigned long long>(sample));
            }
        }
        return false;
    }

    const UINT resolvedBaseSpan = (std::min)(req.baseTableSpan, out.resolvedSpan);
    if (resolvedBaseSpan > 0u) {
        std::array<Bridge::CpuMirrorToken, kTableScanBatchSlots> basePrefix;
        cmdlist_binding_detail::DescriptorTableScan baseScan{};
        std::span<const Bridge::CpuMirrorToken> basePreScanned{};
        if (cpuMirrorOn) {
            baseScan = cmdlist_binding_detail::ScanDescriptorTableTokens(
                req.titleHandle, resolvedBaseSpan, false, basePrefix);
            if (baseScan.valid && baseScan.prefixTokenCount > 0u) {
                basePreScanned = std::span<const Bridge::CpuMirrorToken>(
                    basePrefix.data(), baseScan.prefixTokenCount);
            }
        }
        const cmdlist_binding_detail::DescriptorTableScan* const baseScanPtr =
            baseScan.valid ? &baseScan : nullptr;
        const UINT baseUmaCount =
            cmdlist_binding_detail::ComputeTableUmaBufferRefreshCount(baseScanPtr, resolvedBaseSpan);
        // Prepare any selected slots that the base-range passes did not
        // establish coverage for. The scoped resolver checked their indices.
        if (plannedBaseSkipSpan > 0u) {
            // Direct bindings still need the per-view retention performed
            // by prepareSourceView. A materialized lease already retains them.
            const UINT certifiedSkipSpan =
                retainedLease && baseScanPtr && !baseScanPtr->hasPendingRawToken && !baseScanPtr->hasNonTokenNonZero
                    ? baseUmaCount : 0u;
            const UINT recertifyEnd = (std::min)(plannedBaseSkipSpan, resolvedBaseSpan);
            if (certifiedSkipSpan < recertifyEnd) {
                for (const uint32_t relIndex : req.relativeIndices) {
                    if (relIndex < certifiedSkipSpan || relIndex >= recertifyEnd) {
                        continue;
                    }
                    UINT64 sourceHandle = 0ull;
                    if (!gfx::ComputeRootIndexedSourceHandle(
                            req.titleHandle, relIndex, sourceHandle)) {
                        return false;
                    }
                    const UINT64 absIndex = UINT64{out.heapIndex} + UINT64{relIndex};
                    if (!prepareSourceView(req.tableSlot, sourceHandle, relIndex,
                            static_cast<UINT>(absIndex))) {
                        return false;
                    }
                }
            }
        }
        SyncTranslatedTableUmaTextures(
            state.list, req.titleHandle, resolvedBaseSpan, state.recordedUmaUploads,
            baseScanPtr, basePreScanned,
            retainedLease ? retainedLease->ResourceAccessSummary().get() : nullptr,
            retainedLease);
        if (baseUmaCount > 0u) {
            ComPtr<ID3D12Device> devHold;
            const auto* const baseAccessSummary =
                retainedLease ? retainedLease->ResourceAccessSummary().get() : nullptr;
            const HRESULT hr = cmdlist_binding_detail::RefreshScannedTableUmaBuffers(
                MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
                state.list.descriptors.get(), req.titleHandle, baseUmaCount, baseScanPtr, basePreScanned,
                baseAccessSummary, retainedLease);
            if (FAILED(hr)) {
                state.lastTableResolveHr = hr;
                state.list.RecordFailure("GraphicsTableUmaRefresh", 0u, nullptr, hr, req.titleHandle, baseUmaCount);
                return false;
            }
        }
        if (!syncAliasRange(req.titleHandle, resolvedBaseSpan, baseScanPtr, basePreScanned)) {
            return false;
        }
    }
    if (retainedLease) {
        if (!retainedLease->UavShadows().empty()) {
            if (!RecordUavShadowPreSyncForLease(state, retainedLease)) {
                return false;
            }
        }
    } else if (resolvedBaseSpan > 0u) {
        if (!RecordUavShadowPreSyncForDirectTable(state, req.titleHandle, resolvedBaseSpan)) {
            return false;
        }
    }
    TraceProbeGraphicsTable(state, retainedLease, req.tableSlot, out.resolvedSpan, req.relativeIndices);
    TraceGeometryTable(state, retainedLease, req.tableSlot, out.resolvedSpan, req.relativeIndices);
    return true;
}
catch (...) {
    out = {};
    return false;
}

translated_shader_cache::TranslatedPageDirectoryBinding PrepareGraphicsPageDirectory(
    ScarlettCommandList& list, ID3D12DescriptorHeap* heap,
    const cache::TranslatedGraphicsPlan& plan) noexcept
try
{
    auto* directory = list.translatedPageDirectory.get();
    if (!directory || !heap || !list.descriptors ||
        !EnsureHeapRegisteredWithPageDirectory(directory, list.descriptors.get(), heap)) {
        return {};
    }
    ScarlettTranslatedPageDirectory::DispatchPrepareRequest req{};
    req.cmdList = list.desktop.Get();
    req.visibleHeap = heap;
    req.frameIndex = CurrentTranslatedFrameIndex(list);
    req.recordingReferences = std::addressof(list.slotMemoryReferences);
    // Graphics SLOT_MEMORY must name the pages its translated user data
    // references, just as compute does. Inspect active stages only and do
    // not treat arbitrary descriptor table bases as title memory addresses.
    binding_detail::SlotMemoryAddressSet addressSet{};
    std::array<std::pair<uint8_t, uint32_t>, 2u * cache::kMaxUserDataDwords> seenViews{};
    size_t seenViewCount = 0u;
    std::array<bool, pc_compat::scarlett_compute::StagedRootConstants::kMaxParams> seenRootSlots{};
    const auto append = [&](uint64_t va, bool uav, uint64_t viewSpanBytes = 0ull) {
        if (!va) return;
        addressSet.Append(va, uav, uav
            ? binding_detail::ResolveWrittenAddressWindowBytes(&list, va, viewSpanBytes)
            : 0ull);
    };
    const auto collect = [&](const cache::TranslatedStagePlan& stage) {
        for (const auto& u : stage.userData) {
            if (u.rootKind != cache::kRootKindOther) continue;
            if (u.otherCode == cache::kUserRootAddressLo || u.otherCode == cache::kUserRootAddressHi) {
                if (u.slot >= list.translatedGraphicsRootDescriptors.size()) continue;
                if (u.slot >= seenRootSlots.size() || seenRootSlots[u.slot]) continue;
                seenRootSlots[u.slot] = true;
                const auto& root = list.translatedGraphicsRootDescriptors[u.slot];
                if (root.bound) append(root.titleVa, root.type == D3D12_ROOT_PARAMETER_TYPE_UAV);
            } else if (u.otherCode == cache::kUserViewAddressLo || u.otherCode == cache::kUserViewAddressHi) {
                if (u.slot >= list.translatedGraphicsTables.size()) continue;
                const auto key = std::pair{u.slot, u.dword};
                bool seen = false;
                for (size_t i = 0u; i < seenViewCount; ++i) {
                    if (seenViews[i] == key) {
                        seen = true;
                        break;
                    }
                }
                if (seen) continue;
                if (seenViewCount < seenViews.size()) {
                    seenViews[seenViewCount++] = key;
                }
                const auto& table = list.translatedGraphicsTables[u.slot];
                uint64_t va = 0;
                bool uav = false;
                uint64_t spanBytes = 0;
                if (table.bound && binding_detail::ResolveTableViewTitleVaFromHandle(
                        &list, table.titleHandle, u.dword, va, &uav, &spanBytes)) append(va, uav, spanBytes);
            }
        }
    };
    collect(plan.hasMs ? plan.ms : plan.vs);
    if (plan.hasPs) collect(plan.ps);
    // Root constant slots are distinct parameters. Insert a zero separator
    // so adjacent slots cannot be mistaken for a single 64-bit address.
    std::vector<uint32_t> constants;
    if (addressSet.overflow || !binding_detail::CollectSeparatedRootConstants(
        [&](UINT slot, const UINT32*& ptr, UINT& count) noexcept {
            return list.stagedGraphicsRootConstants.TryGetPadded(slot, ptr, count);
        }, constants)) {
        return {};
    }
    req.rootAddresses = addressSet.addresses.data();
    req.rootAddressCount = addressSet.count;
    req.writtenAddresses = addressSet.written.data();
    req.writtenAddressCount = addressSet.writtenCount;
    req.writtenAddressWindowBytes = addressSet.writtenWindows.data();
    req.rootConstants = constants.data();
    req.rootConstantCount = constants.size();
    req.dispatchKind = (addressSet.writtenCount > 0u)
        ? SlotMemoryDispatchKind::OrdinaryUavWriter
        : SlotMemoryDispatchKind::ReadOnlyTraversal;
    auto binding = directory->PrepareForDispatch(req);
    if (binding.ready) {
        if (!RetainResource(list, directory->DirectoryGpuResource()) ||
            !RetainResource(list, directory->FaultResource())) {
            return {};
        }
        list.slotMemoryUsedInList = true;
    }
    return binding;
}
catch (...) {
    return {};
}

bool ResolveRootVa(void* context, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type, const cache::NativeRootSrv* nativeSrv,
                   scarlett_compute::ResolvedRootGpuVa& out) noexcept
{
    auto& state = *static_cast<TranslatedResolvers*>(context);
    state.lastTitleVa = titleVa;
    const size_t transfersBefore = state.list.transferResources.size();
    g_lastRootVaRecordedGpuCopy = false;
    const bool resolved = DefaultResolveGraphicsRootVa(&state.list, titleVa, type, nativeSrv, out);
    if (g_lastRootVaRecordedGpuCopy || state.list.transferResources.size() > transfersBefore) {
        state.recordedUmaUploads = true;
    }
    // SetGraphicsRootShaderResourceView takes a bare VA. Hold its backing
    // through retirement for both direct and indirect graphics commands.
    if (!resolved || (nativeSrv && out.remainingBytes < (std::max)(4u, nativeSrv->bytes)) ||
        !RetainResource(state.list, out.resource.Get())) {
        return false;
    }
    // The legacy root and bounded-view paths also pass through here,
    // including stable address-cache hits. A staged CBV uses its actual
    // upload resource, which keeps its fixed GENERIC_READ state.
    if (type == D3D12_ROOT_PARAMETER_TYPE_SRV || type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
        const auto read = type == D3D12_ROOT_PARAMETER_TYPE_SRV
            ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        if (!state.list.computeRecording.PrepareNativeGraphicsRead(
                state.list.desktop.Get(), out.resource.Get(), read)) return false;
    }
    if (type == D3D12_ROOT_PARAMETER_TYPE_UAV && out.resource) {
        try {
            state.umaUavResources.resize(state.umaUavCount);
            cmdlist_binding_detail::AppendUniqueResource(state.umaUavResources, out.resource.Get());
            state.umaUavCount = static_cast<UINT>(state.umaUavResources.size());
            if (gfx::MayWriteGraphicsBufferUav(state.plan)) {
                ComputeBufferAliasWriter rootWriter{out.resource.Get()};
                D3D12_GPU_VIRTUAL_ADDRESS stableBaseVa = 0ull;
                const UINT64 registryId = state.list.resourceRegistry
                    ? state.list.resourceRegistry->RegistryId() : 0ull;
                const UINT64 bufferEpoch = state.list.resourceRegistry
                    ? state.list.resourceRegistry->BufferMutationEpoch() : 0ull;
                const UINT64 baseVa = LookupGraphicsRootVaStableBase(
                    out.resource.Get(), out.gpuVirtualAddress, type, registryId, bufferEpoch,
                    stableBaseVa)
                    ? stableBaseVa
                    : out.resource->GetGPUVirtualAddress();
                if (baseVa != 0ull && out.gpuVirtualAddress >= baseVa && out.remainingBytes != 0ull) {
                    const UINT64 offset = out.gpuVirtualAddress - baseVa;
                    const UINT64 bytes = out.remainingBytes & ~3ull;
                    if (bytes != 0ull && offset <= UINT64_MAX - bytes) {
                        rootWriter.begin = offset;
                        rootWriter.end = offset + bytes;
                    }
                }
                AppendUniqueBufferUavWriter(state.bufferUavWriters, rootWriter);
                ID3D12Resource* const rawRes = out.resource.Get();
                PrepareSelectiveComputeUavReadbacks(
                    &state.list,
                    std::span<const ComputeBufferAliasWriter>{&rootWriter, 1u},
                    rootWriter.end == UINT64_MAX
                        ? std::span<ID3D12Resource* const>{&rawRes, 1u}
                        : std::span<ID3D12Resource* const>{});
                state.recordedUmaUploads = true;
            }
        } catch (...) {
            return false;
        }
    } else if (type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
        state.incompleteTableAccess = true;
    }
    return true;
}

bool MakeBoundedRootView(void* context, ID3D12DescriptorHeap* heap,
                         D3D12_ROOT_PARAMETER_TYPE type,
                         const scarlett_compute::ResolvedRootGpuVa& root,
                         bool allowUnalignedBias,
                         D3D12_GPU_DESCRIPTOR_HANDLE& out) noexcept
try
{
    auto& state = *static_cast<TranslatedResolvers*>(context);
    auto& list = state.list;
    bool cacheHit = false;
    UINT byteBias = 0u;
    D3D12_GPU_VIRTUAL_ADDRESS cachedBaseGpuVa = 0ull;
    const UINT64 registryId = list.resourceRegistry
        ? list.resourceRegistry->RegistryId() : 0ull;
    const UINT64 bufferEpoch = list.resourceRegistry
        ? list.resourceRegistry->BufferMutationEpoch() : 0ull;
    (void)LookupGraphicsRootVaStableBase(
        root.resource.Get(), root.gpuVirtualAddress, type, registryId, bufferEpoch,
        cachedBaseGpuVa);
    const bool ok = AcquireBoundedRootView(list, heap, root.resource.Get(), root.gpuVirtualAddress,
        root.remainingBytes, type == D3D12_ROOT_PARAMETER_TYPE_UAV, allowUnalignedBias,
        out, byteBias, &cacheHit, cachedBaseGpuVa);
    (cacheHit ? g_translated3DDiag.rootSrvCacheHit : g_translated3DDiag.rootSrvCacheMiss)
        .fetch_add(1ull, std::memory_order_relaxed);
    if (!ok) {
        return false;
    }
    if (type == D3D12_ROOT_PARAMETER_TYPE_SRV && root.resource) {
        const UINT target = BeginGeometryBindings(state);
        if (target < capture_frames::kMaxTargets) {
            const UINT64 base = cachedBaseGpuVa != 0ull
                ? cachedBaseGpuVa
                : root.resource->GetGPUVirtualAddress();
            const UINT64 begin = root.gpuVirtualAddress - base;
            const UINT64 width = root.desc.Width;
            // An unaligned source can publish a separate shadow. Its resource
            // identity is unavailable here, so report the gap rather than the source.
            if (base && root.gpuVirtualAddress >= base && (begin & 15u) == 0u &&
                begin < width && root.remainingBytes <= UINT64_MAX - 3u) {
                const UINT64 bytes = (std::min)((root.remainingBytes + 3u) & ~3ull, (width - begin) & ~3ull);
                TraceGeometryRead(state, target, GeometryReadKind::BoundedRoot, 0xffu, 0xffffu,
                    *root.resource.Get(), begin, bytes);
            } else {
                state.geometryTraceUnknown = true;
            }
        }
    }
    if (cacheHit) {
        return true;
    }
    if (byteBias != 0u) {
        g_translated3DDiag.rootSrvBiased.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (byteBias != 0u && pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> s_biasedRootViews{0ull};
        UINT64 sample = 0ull;
        if (ShouldSampleTrace(s_biasedRootViews, sample)) {
            pc_compat::Trace(
                "[pc_compat][translated-gfx] bounded-root-view-bias sample=%llu type=%u offset=0x%llX bias=%u",
                static_cast<unsigned long long>(sample),
                static_cast<UINT>(type),
                static_cast<unsigned long long>(
                    root.resource
                        ? (root.gpuVirtualAddress -
                           (cachedBaseGpuVa != 0ull
                                ? cachedBaseGpuVa
                                : root.resource->GetGPUVirtualAddress()))
                        : 0ull),
                byteBias);
        }
    }
    return true;
}
catch (...) {
    return false;
}

void RefreshGraphicsBindlessHeapBuffers(void* context, ID3D12DescriptorHeap* viewHeap) noexcept
{
    auto& state = *static_cast<TranslatedResolvers*>(context);
    ComPtr<ID3D12Device> device;
    (void)RefreshBindlessHeapUmaBuffers(
        MakeTranslatedBufRefreshCtx(state.list, device, &state.recordedUmaUploads),
        state.list.descriptors.get(), viewHeap, CurrentTranslatedFrameIndex(state.list));
}

bool ResolveGraphicsTableViewTitleVa(
    void* context, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept
{
    const auto& list = *static_cast<const ScarlettCommandList*>(context);
    outTitleVa = 0ull;
    if (tableSlot >= list.translatedGraphicsTables.size()) {
        return false;
    }
    const auto& table = list.translatedGraphicsTables[tableSlot];
    return table.bound && binding_detail::ResolveTableViewTitleVaFromHandle(
        &list, table.titleHandle, dwordOffset, outTitleVa);
}

bool ResolveGraphicsTlas(
    void* context, uint8_t tableSlot, uint32_t tableDword,
    ID3D12DescriptorHeap* viewHeap, bool needsTriangles, pc_compat::hwrt::NativeTlasBinding& out) noexcept
{
    out = {};
    auto& list = *static_cast<ScarlettCommandList*>(context);
    uint64_t consoleTlasVa = 0ull;
    if (tableSlot >= list.translatedGraphicsTables.size()) return false;
    const auto& table = list.translatedGraphicsTables[tableSlot];
    if (!table.bound || !binding_detail::ResolveTableTlasTitleVaFromHandle(
            &list, table.titleHandle, tableDword, consoleTlasVa)) return false;
    ComPtr<ID3D12Device> devHold;
    ID3D12Device* const dev = ResolveDesktopDevice(list, devHold);
    if (!dev) {
        return false;
    }
    if (needsTriangles) {
        return list.descriptors && pc_compat::hwrt::ResolveTlasForTriangleBind(
            dev, consoleTlasVa, *list.descriptors, viewHeap, list.computeRecording, out);
    }
    return pc_compat::hwrt::ResolveTlasForShaderBind(dev, consoleTlasVa, list.computeRecording, out.gpuVa);
}

// Both fresh IA bindings and cached indices must successfully register
// their UMA range. GPU-owned bytes and deferred uploads remain valid.
static bool AcceptGraphicsInputRefresh(ScarlettCommandList& list, ID3D12Resource* resource,
                                       const UmaBufferRefreshResult& refresh) noexcept
{
    if (refresh.status == UmaBufferRefreshStatus::Error ||
        refresh.status == UmaBufferRefreshStatus::SkippedInvalid ||
        refresh.status == UmaBufferRefreshStatus::SkippedReadbackHeap ||
        refresh.status == UmaBufferRefreshStatus::Disabled) return false;
    if (refresh.recordedGpuCopy) list.NotifyIndirectClampBarrierOrWrite(resource);
    return true;
}

bool StageTranslatedIndexBuffer(
    ScarlettCommandList& list,
    D3D12_INDEX_BUFFER_VIEW& outIbView,
    ID3D12Resource** outNativeIbResource) noexcept
try
{
    outIbView = {};
    if (outNativeIbResource) {
        *outNativeIbResource = nullptr;
    }
    // ClearState and IA unbind invalidate the binding even when the old
    // native view remains cached for an earlier command in the same list.
    if (!list.vertexBufferStaging.hasPendingIb) return false;
    const auto& titleIb = list.vertexBufferStaging.pendingTitleIbView;
    if (!titleIb.BufferLocation || !titleIb.SizeInBytes) {
        return false;
    }
    const UINT indexBytes = titleIb.Format == DXGI_FORMAT_R16_UINT ? 2u :
        (titleIb.Format == DXGI_FORMAT_R32_UINT ? 4u : 0u);
    if (indexBytes == 0u || titleIb.SizeInBytes % indexBytes != 0u) {
        return false;
    }
    if (list.resourceRegistry) {
        const UINT64 regEpoch = list.resourceRegistry->MutationEpoch();
        if (!list.vertexBufferStaging.pendingIbDirty &&
            list.lastStagedIbResource != nullptr &&
            list.lastStagedIbGen == list.recordingGeneration &&
            list.lastStagedIbRegistryEpoch == regEpoch &&
            list.lastStagedIbVa == titleIb.BufferLocation &&
            list.lastStagedIbBytes == titleIb.SizeInBytes &&
            list.lastStagedIbFormat == titleIb.Format &&
            list.lastStagedIbClampedBytes >= indexBytes &&
            list.lastNativeIbView.BufferLocation != 0ull) {
            ComPtr<ID3D12Device> devHold;
            const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
                MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                list.lastStagedIbResource, titleIb.BufferLocation, list.lastStagedIbClampedBytes);
            if (!AcceptGraphicsInputRefresh(list, list.lastStagedIbResource, refreshRes)) return false;
            outIbView = list.lastNativeIbView;
            if (outNativeIbResource) {
                *outNativeIbResource = list.lastStagedIbResource;
            }
            return true;
        }
        pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
        opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        opts.includeProxy = true;
        opts.includeNative = true;
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
        if (list.resourceRegistry->ResolveAny(titleIb.BufferLocation, entry, opts)) {
            pc_compat::ScarlettResource::MaterializeRegisteredBuffer(
                *list.resourceRegistry, titleIb.BufferLocation, entry);
        }
        if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (entry.desc.Width == 0ull) {
                entry.desc = entry.native->GetDesc();
            }
            const UINT64 availBytes = binding_common::RootBufferRemaining(
                entry.desc, entry.offset, entry.backingBytes, entry.nativeBaseOffset);
            if (availBytes >= indexBytes) {
                const UINT64 nativeOffset = entry.nativeBaseOffset + entry.offset;
                const UINT64 clampedIbBytes64 =
                    ((std::min)(static_cast<UINT64>(titleIb.SizeInBytes), availBytes) / indexBytes) * indexBytes;
                const UINT clampedIbBytes = static_cast<UINT>(clampedIbBytes64);
                const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = entry.native->GetGPUVirtualAddress();
                if (clampedIbBytes >= indexBytes && baseGpu && nativeOffset <= UINT64_MAX - baseGpu &&
                    (baseGpu + nativeOffset) % indexBytes == 0u) {
                    if (!RetainResource(list, entry.native.Get())) return false;
                    ComPtr<ID3D12Device> devHold;
                    const auto refreshRes = RefreshUnwrappedUmaBufferRange(
                        MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                        entry.native.Get(), entry.baseAddress, entry.backingBytes, entry.offset, clampedIbBytes,
                        entry.token, entry.nativeBaseOffset, entry.isProjectedBuffer);
                    if (!AcceptGraphicsInputRefresh(list, entry.native.Get(), refreshRes)) return false;
                    outIbView.BufferLocation = baseGpu + nativeOffset;
                    outIbView.SizeInBytes = clampedIbBytes;
                    outIbView.Format = titleIb.Format;
                    list.lastStagedIbVa = titleIb.BufferLocation;
                    list.lastStagedIbBytes = titleIb.SizeInBytes;
                    list.lastNativeIbView = outIbView;
                    list.lastStagedIbResource = entry.native.Get();
                    list.lastStagedIbGen = list.recordingGeneration;
                    list.lastStagedIbRegistryEpoch = regEpoch;
                    list.lastStagedIbFormat = titleIb.Format;
                    list.lastStagedIbClampedBytes = clampedIbBytes;
                    list.vertexBufferStaging.pendingIbDirty = false;
                    if (outNativeIbResource) {
                        *outNativeIbResource = entry.native.Get();
                    }
                    return true;
                }
            }
        }
        // The shared backing owns these bytes, including possible GPU writes.
        // An invalid projection cannot be satisfied by a fresh CPU snapshot.
        if (entry.isProjectedBuffer) return false;
    }
    D3D12_VERTEX_BUFFER_VIEW asVb{};
    asVb.BufferLocation = titleIb.BufferLocation;
    asVb.SizeInBytes = titleIb.SizeInBytes;
    asVb.StrideInBytes = indexBytes;
    D3D12_VERTEX_BUFFER_VIEW nativeAsVb{};
    bool reused = false;
    if (FAILED(list.vertexBufferStaging.StageSingleView(list.desktop.Get(), asVb, nativeAsVb, reused)) ||
        !nativeAsVb.BufferLocation) {
        return false;
    }
    outIbView.BufferLocation = nativeAsVb.BufferLocation;
    outIbView.SizeInBytes = titleIb.SizeInBytes;
    outIbView.Format = titleIb.Format;
    list.lastStagedIbVa = titleIb.BufferLocation;
    list.lastStagedIbBytes = titleIb.SizeInBytes;
    list.lastNativeIbView = outIbView;
    list.ClearStagedIbFastCache();
    list.vertexBufferStaging.pendingIbDirty = false;
    return true;
}
catch (...) {
    outIbView = {};
    return false;
}

bool StageTranslatedVertexBuffers(
    NativeGraphicsInputs& inputs,
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT>& outViews,
    UINT& outFirstSlot,
    UINT& outCount) noexcept
try
{
    inputs.count = 0u;
    outFirstSlot = 0u;
    outCount = 0u;
    // Only stage IA vertex buffer slots actually referenced by the active PSO's InputLayout.
    // Prevents stale/freed VB bindings from earlier draws from failing SV_VertexID or
    // buffer-pulling draws that consume zero IA slots (fixes [ind-skip] gSt-vbStage).
    if (plan.inputElements.empty()) {
        return true;
    }
    uint32_t referencedSlotMask = 0u;
    for (const auto& elem : plan.inputElements) {
        if (elem.inputSlot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
            referencedSlotMask |= (1u << elem.inputSlot);
        }
    }
    if (referencedSlotMask == 0u) {
        return true;
    }
    // Publish null views for unbound inputs in the active layout. Omitting an
    // input from IASetVertexBuffers leaves its previous native view bound.
    const UINT firstSlot = static_cast<UINT>(std::countr_zero(referencedSlotMask));
    const UINT slotCount = static_cast<UINT>(std::bit_width(referencedSlotMask)) - firstSlot;
    std::fill_n(outViews.begin() + firstSlot, slotCount, D3D12_VERTEX_BUFFER_VIEW{});
    for (uint32_t activeMask = list.vertexBufferStaging.pendingVbValidMask & referencedSlotMask;
         activeMask != 0u; activeMask &= activeMask - 1u) {
        const UINT slot = static_cast<UINT>(std::countr_zero(activeMask));
        const auto& titleView = list.vertexBufferStaging.pendingTitleVbViews[slot];
        if (!titleView.BufferLocation || !titleView.SizeInBytes) {
            continue;
        }
        D3D12_VERTEX_BUFFER_VIEW nativeView{};
        bool resolvedNative = false;
        // Resolve registered native/GPU-written buffers FIRST (matching StageTranslatedIndexBuffer)
        // so compute-written vertex buffers (skinning, particles, procedural geometry) are never
        // clobbered by copying stale CPU memory through StageSingleView.
        if (list.resourceRegistry) {
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
            opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            opts.includeProxy = true;
            opts.includeNative = true;
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
            if (list.resourceRegistry->ResolveAny(titleView.BufferLocation, entry, opts)) {
                pc_compat::ScarlettResource::MaterializeRegisteredBuffer(
                    *list.resourceRegistry, titleView.BufferLocation, entry);
            }
            if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (entry.desc.Width == 0ull) {
                    entry.desc = entry.native->GetDesc();
                }
                const UINT64 availBytes = binding_common::RootBufferRemaining(
                    entry.desc, entry.offset, entry.backingBytes, entry.nativeBaseOffset);
                if (availBytes != 0ull) {
                    const UINT64 nativeOffset = entry.nativeBaseOffset + entry.offset;
                    const UINT clampedVbBytes = static_cast<UINT>(
                        (std::min)(static_cast<UINT64>(titleView.SizeInBytes), availBytes));
                    const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = entry.native->GetGPUVirtualAddress();
                    if (clampedVbBytes > 0u && baseGpu && nativeOffset <= UINT64_MAX - baseGpu) {
                        if (!RetainResource(list, entry.native.Get())) return false;
                        ComPtr<ID3D12Device> devHold;
                        const auto refreshRes = RefreshUnwrappedUmaBufferRange(
                            MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                            entry.native.Get(), entry.baseAddress, entry.backingBytes, entry.offset, clampedVbBytes,
                            entry.token, entry.nativeBaseOffset, entry.isProjectedBuffer);
                        if (!AcceptGraphicsInputRefresh(list, entry.native.Get(), refreshRes)) return false;
                        // Retained above. Delay transitions until after the
                        // indirect clamp, and repeat them for every chunk.
                        inputs.vertices[inputs.count++] = entry.native.Get();
                        nativeView.BufferLocation = baseGpu + nativeOffset;
                        nativeView.SizeInBytes = clampedVbBytes;
                        nativeView.StrideInBytes = titleView.StrideInBytes;
                        resolvedNative = true;
                    }
                }
            }
            if (!resolvedNative && entry.isProjectedBuffer) return false;
        }
        if (!resolvedNative) {
            bool reused = false;
            if (FAILED(list.vertexBufferStaging.StageSingleView(list.desktop.Get(), titleView, nativeView, reused)) ||
                !nativeView.BufferLocation) {
                return false;
            }
        }
        outViews[slot] = nativeView;
    }
    outFirstSlot = firstSlot;
    outCount = slotCount;
    return true;
}
catch (...) {
    outFirstSlot = 0u;
    outCount = 0u;
    return false;
}

bool NativeGraphicsInputs::Prepare(ScarlettCommandList& list) const noexcept
{
    auto* const desktop = list.desktop.Get();
    auto& recording = list.computeRecording;
    if (index) {
        const auto& meta = QueryAttachmentMetaCached(list, index);
        if (!meta.isUploadOrReadback && (meta.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
            // Preserve the existing post-clamp ordering for UAV-written indices.
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = index;
            desktop->ResourceBarrier(1u, &barrier);
        }
        if (!recording.PrepareNativeGraphicsRead(desktop, index, D3D12_RESOURCE_STATE_INDEX_BUFFER))
            return false;
    }
    for (UINT i = 0; i < count; ++i) {
        if (!recording.PrepareNativeGraphicsRead(desktop, vertices[i],
                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER)) return false;
    }
    return true;
}

namespace {

void BindTranslatedOutputAndRasterStateImpl(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    bool countForGbufferCapture) noexcept
{
    auto& cache = list.desktopGfxCache;
    if (cache.cmdList != list.desktop.Get() || cache.recordingGeneration != list.recordingGeneration) {
        cache.InvalidateAll();
        cache.cmdList = list.desktop.Get();
        cache.recordingGeneration = list.recordingGeneration;
    }

    UINT64 rtW = 0ull;
    UINT rtH = 0u;
    const bool omFastHit = cache.omValid &&
        cache.omBoundPlan == &plan &&
        cache.omTextureStateEpoch == list.textureStates.Epoch() &&
        ClearAttachmentsMatchOmCache(list, cache);
    if (omFastHit) {
        rtW = cache.omRtW;
        rtH = cache.omRtH;
    } else {
        std::array<CommandListTextureStates::AttachmentRange,
                   D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2u> desired{};
        UINT desiredCount = 0u;
        auto canTransitionMeta = [](const AttachmentMetaCacheEntry& meta, D3D12_RESOURCE_STATES afterState) noexcept -> bool {
            if (meta.isUploadOrReadback) {
                return false;
            }
            if (afterState == D3D12_RESOURCE_STATE_RENDER_TARGET) {
                return (meta.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
            }
            if ((afterState & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ)) != 0) {
                return (meta.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
            }
            return true;
        };
        const auto addAttachment = [&](const pc_compat::ScarlettClearView& view,
                                       const AttachmentMetaCacheEntry& meta, UINT plane,
                                       D3D12_RESOURCE_STATES state) noexcept {
            if (!canTransitionMeta(meta, state)) {
                return true;
            }
            if (FAILED(CommandListTextureStates::AttachmentRange::FromView(
                    view, meta.desc, plane, state, desired[desiredCount]))) {
                return false;
            }
            ++desiredCount;
            return true;
        };

        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvHandles{};
        std::array<ID3D12Resource*, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> activeRtvResources{};
        const auto intersectRasterExtent = [&](const D3D12_RESOURCE_DESC& desc, UINT mip) noexcept {
            const UINT64 width = (std::max)(UINT64{1}, desc.Width >> mip);
            const UINT height = (std::max)(UINT{1}, desc.Height >> mip);
            rtW = rtW == 0ull ? width : (std::min)(rtW, width);
            rtH = rtH == 0u ? height : (std::min)(rtH, height);
        };
        const UINT effectiveRtvCount = EffectivePlanRtvCount(plan);
        const UINT boundRtvCount = (std::min)(
            list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        UINT bindRtvCount = (std::min)(list.clearAttachments.count, effectiveRtvCount);
        bool usedNullRtvPlaceholder = false;
        for (UINT i = 0u; i < bindRtvCount; ++i) {
            if (plan.rtvFormats[i] == DXGI_FORMAT_UNKNOWN) {
                usedNullRtvPlaceholder = true;
                ComPtr<ID3D12Device> devHold;
                if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                    rtvHandles[i] = AcquireDeviceNullRtvHandle(list, dev);
                }
                continue;
            }
            const auto& att = list.clearAttachments.color[i];
            rtvHandles[i] = ResolveBoundRtvHandle(list, i);
            if (rtvHandles[i].ptr == 0u) {
                usedNullRtvPlaceholder = true;
                ComPtr<ID3D12Device> devHold;
                if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                    if (!list.attachmentScratch.rtvHeap) {
                        const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
                            D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
                            D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT,
                            D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                            0u};
                        (void)dev->CreateDescriptorHeap(
                            &heapDesc, IID_PPV_ARGS(list.attachmentScratch.rtvHeap.GetAddressOf()));
                    }
                    if (list.attachmentScratch.rtvHeap) {
                        const auto start =
                            list.attachmentScratch.rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
                        if (start != 0u) {
                            const SIZE_T stride =
                                dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                            const D3D12_CPU_DESCRIPTOR_HANDLE nullHandle{
                                start + static_cast<SIZE_T>(i) * stride};
                            D3D12_RENDER_TARGET_VIEW_DESC nullDesc{};
                            nullDesc.Format = (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN)
                                ? plan.rtvFormats[i]
                                : DXGI_FORMAT_R8G8B8A8_UNORM;
                            nullDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                            dev->CreateRenderTargetView(nullptr, &nullDesc, nullHandle);
                            rtvHandles[i] = nullHandle;
                        }
                    }
                }
            }
            if (att.resource) {
                const auto& meta = QueryAttachmentMetaCached(list, att.resource.Get());
                if (rtvHandles[i].ptr != 0u) {
                    const UINT mip = att.mipSlice < 32u ? att.mipSlice : 0u;
                    intersectRasterExtent(meta.desc, mip);
                }
                activeRtvResources[i] = att.resource.Get();
                if (!addAttachment(att, meta, att.planeSlice, D3D12_RESOURCE_STATE_RENDER_TARGET)) {
                    list.RecordFailure("TranslatedOutput: invalid RTV range", 0u, nullptr, E_INVALIDARG);
                    return;
                }
            }
        }
        while (bindRtvCount > 0u && rtvHandles[bindRtvCount - 1u].ptr == 0u) {
            --bindRtvCount;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE boundDsvHandle{};
        const D3D12_CPU_DESCRIPTOR_HANDLE* dsvPtr = nullptr;
        if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN && list.clearAttachments.depth.resource) {
            ID3D12Resource* const depthRes = list.clearAttachments.depth.resource.Get();
            bool aliasesActiveRtv = false;
            for (UINT i = 0u; i < bindRtvCount; ++i) {
                if (activeRtvResources[i] == depthRes) {
                    aliasesActiveRtv = true;
                    break;
                }
            }
            if (!aliasesActiveRtv) {
                boundDsvHandle = ResolveBoundDsvHandle(list);
                if (boundDsvHandle.ptr != 0u) {
                    const auto& meta = QueryAttachmentMetaCached(list, depthRes);
                    const auto& d = meta.desc;
                    const auto& depth = list.clearAttachments.depth;
                    const bool hasStencil = depth.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
                                            depth.format == DXGI_FORMAT_D24_UNORM_S8_UINT;
                    const bool depthReadOnly =
                        (depth.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0;
                    const bool stencilReadOnly = hasStencil &&
                        (depth.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) != 0;
                    D3D12_RESOURCE_STATES dsvReadState = D3D12_RESOURCE_STATE_DEPTH_READ;
                    if (depthReadOnly || stencilReadOnly) {
                        if ((d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0) {
                            if (plan.hasPs && StageCanSampleDepthSrv(plan.ps, plan)) {
                                dsvReadState |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                            }
                            if (StageCanSampleDepthSrv(plan.hasMs ? plan.ms : plan.vs, plan)) {
                                dsvReadState |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                            }
                        }
                    }
                    if (canTransitionMeta(meta, D3D12_RESOURCE_STATE_DEPTH_WRITE)) {
                        dsvPtr = &boundDsvHandle;
                        const UINT mip = depth.mipSlice < 32u ? depth.mipSlice : 0u;
                        intersectRasterExtent(d, mip);
                        // Depth and stencil have independent DSV read-only flags.
                        if (!addAttachment(depth, meta, 0u,
                                depthReadOnly ? dsvReadState : D3D12_RESOURCE_STATE_DEPTH_WRITE) ||
                            (hasStencil && !addAttachment(depth, meta, 1u,
                                stencilReadOnly ? dsvReadState : D3D12_RESOURCE_STATE_DEPTH_WRITE))) {
                            list.RecordFailure("TranslatedOutput: invalid DSV range", 0u, nullptr, E_INVALIDARG);
                            return;
                        }
                    }
                }
            }
        }
        uint64_t attachTargetHash = 0ull;
        const auto desiredRanges = std::span(desired).first(desiredCount);
        for (const auto& range : desiredRanges) {
            uint64_t p = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(range.resource));
            p ^= uint64_t(range.firstSubresource) << 32u;
            p ^= uint64_t(range.sliceCount) << 16u;
            p ^= static_cast<uint32_t>(range.state);
            p = (p ^ (p >> 30u)) * 0xBF58476D1CE4E5B9ull;
            p ^= (p >> 27u);
            attachTargetHash ^= p;
        }
        list.NoteRestoredAttachmentTargets(attachTargetHash);
        // A draw can sample an old attachment mip while writing another mip
        // of the same texture, so retain exactly the ranges still bound.
        list.textureStates.Restore(*list.desktop.Get(), desiredRanges);
        auto* const device = list.cachedDesktopDevice.Get();
        if (!desiredRanges.empty()) {
            const HRESULT hr = device ? list.textureStates.EnsureAttachments(
                *list.desktop.Get(), *device, desiredRanges) : E_POINTER;
            if (FAILED(hr)) {
                list.RecordFailure("TranslatedOutput", 0u, nullptr, hr);
                return;
            }
        }
        bool allRtvHandlesValid = true;
        for (UINT i = 0u; i < bindRtvCount; ++i) {
            if (rtvHandles[i].ptr == 0u) {
                allRtvHandlesValid = false;
                break;
            }
        }
        if (!allRtvHandlesValid) {
            list.RecordFailure("TranslatedOutput: missing RTV", 0u, nullptr, E_INVALIDARG);
            return;
        }

        // SetRenderTargetsX forwards the title's exact RTV/DSV array directly to
        // list.desktop. When this draw binds that exact same attachment set (no
        // null-RTV placeholder or subset truncation), even a CPU descriptor rewrite
        // followed by SetRenderTargetsX is already live on list.desktop.
        const bool omMatchesTitleSetRt = !usedNullRtvPlaceholder &&
            bindRtvCount == boundRtvCount &&
            ((dsvPtr != nullptr) == (list.clearAttachments.depth.resource != nullptr));
        const bool hasDsv = (dsvPtr != nullptr);
        const auto& depthAtt = list.clearAttachments.depth;
        bool needOmBind = true;
        if (cache.omValid && omMatchesTitleSetRt &&
            cache.boundRtvCount == bindRtvCount &&
            cache.boundHasDsv == hasDsv &&
            (!hasDsv || (cache.boundDsvHandle.ptr == dsvPtr->ptr &&
                         cache.boundDsvResource == depthAtt.resource.Get() &&
                         cache.boundDsvFormat == depthAtt.format &&
                         cache.boundDsvRange == AttachmentViewRange(depthAtt) &&
                         cache.boundDsvFlags == depthAtt.dsvFlags))) {
            needOmBind = false;
            for (UINT i = 0u; i < bindRtvCount; ++i) {
                const auto& att = list.clearAttachments.color[i];
                if (cache.boundRtvHandles[i].ptr != rtvHandles[i].ptr ||
                    cache.boundRtvResources[i] != activeRtvResources[i] ||
                    cache.boundRtvFormats[i] != att.format ||
                    cache.boundRtvRanges[i] != AttachmentViewRange(att)) {
                    needOmBind = true;
                    break;
                }
            }
        }
        if (needOmBind) {
            list.desktop->OMSetRenderTargets(
                bindRtvCount, bindRtvCount ? rtvHandles.data() : nullptr, FALSE, dsvPtr);
            cache.boundRtvCount = bindRtvCount;
            for (UINT i = 0u; i < bindRtvCount; ++i) {
                const auto& att = list.clearAttachments.color[i];
                cache.boundRtvHandles[i] = rtvHandles[i];
                cache.boundRtvResources[i] = activeRtvResources[i];
                pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                    list.mappedTexReadbackWrites, activeRtvResources[i]);
                cache.boundRtvFormats[i] = att.format;
                cache.boundRtvRanges[i] = AttachmentViewRange(att);
            }
            cache.boundHasDsv = hasDsv;
            cache.boundDsvHandle = hasDsv ? *dsvPtr : D3D12_CPU_DESCRIPTOR_HANDLE{};
            cache.boundDsvResource = hasDsv ? depthAtt.resource.Get() : nullptr;
            cache.boundDsvFormat = hasDsv ? depthAtt.format : DXGI_FORMAT_UNKNOWN;
            cache.boundDsvRange = hasDsv ? AttachmentViewRange(depthAtt)
                                         : gfx::TranslatedGraphicsStateCache::AttachmentViewRange{};
            cache.boundDsvFlags = hasDsv ? depthAtt.dsvFlags : D3D12_DSV_FLAG_NONE;
            cache.omValid = omMatchesTitleSetRt;
        }
        if (cache.omValid) {
            cache.omTextureStateEpoch = list.textureStates.Epoch();
            cache.omBoundPlan = &plan;
            cache.omRtW = rtW;
            cache.omRtH = rtH;
        } else {
            cache.omTextureStateEpoch = UINT64_MAX;
            cache.omBoundPlan = nullptr;
        }
    }

    const pc_compat::ScarlettCaptureFrame captureFrame =
        countForGbufferCapture && pc_compat::ScarlettGbufferCapture::IsEnabled() && list.activePassShared
            ? list.activePassShared->NextCaptureFrame() : pc_compat::ScarlettCaptureFrame{};
    const auto isBaseView = [](const pc_compat::ScarlettClearView& view) {
        return view.mipSlice == 0u && view.planeSlice == 0u;
    };
    if (captureFrame.present && pc_compat::ScarlettGbufferCapture::IsTarget3dFrame(captureFrame.scene) &&
        pc_compat::ScarlettGbufferCapture::AcceptBinding(captureFrame.scene, rtW, rtH, cache.boundRtvCount,
            cache.boundRtvResources[0] && cache.boundRtvResources[1] && cache.boundHasDsv,
            isBaseView(list.clearAttachments.color[0]) && isBaseView(list.clearAttachments.color[1]) &&
            isBaseView(list.clearAttachments.depth))) {
        pc_compat::ScarlettGbufferCapture::BeginTraceArchive(captureFrame);
        // The cache stores attachment identities. Retain and copy the actual
        // resource interfaces owned by the clear attachment views.
        ID3D12Resource* const rt0 = list.clearAttachments.color[0].resource.Get();
        ID3D12Resource* const rt1 = list.clearAttachments.color[1].resource.Get();
        const auto& depth = list.clearAttachments.depth;
        ID3D12Resource* const dsv = depth.resource.Get();
        const pc_compat::ScarlettGbufferCapture::DsvView dsvView{depth.format, depth.mipSlice,
            depth.firstArraySlice, depth.arraySize, depth.dsvFlags, cache.boundDsvHandle.ptr};
        if (list.gbufferCaptureFrame == captureFrame && list.gbufferCaptureRt0.Get() == rt0 &&
            list.gbufferCaptureRt1.Get() == rt1 && list.gbufferCaptureDsv.Get() == dsv &&
            list.gbufferCaptureDsvView == dsvView) {
            ++list.gbufferCaptureDraws;
            if (cache.boundRtvCount > list.gbufferCaptureRtCount) {
                list.gbufferCaptureRtCount = cache.boundRtvCount;
            }
        } else if (list.gbufferCaptureFrame != captureFrame || list.gbufferCaptureDraws < 2u ||
                   cache.boundRtvCount > list.gbufferCaptureRtCount) {
            list.gbufferCaptureFrame = captureFrame;
            list.gbufferCaptureRt0 = rt0;
            list.gbufferCaptureRt1 = rt1;
            list.gbufferCaptureDsv = dsv;
            list.gbufferCaptureRt0Format = list.clearAttachments.color[0].format;
            list.gbufferCaptureRt1Format = list.clearAttachments.color[1].format;
            list.gbufferCaptureDsvView = dsvView;
            list.gbufferCaptureRtCount = cache.boundRtvCount;
            list.gbufferCaptureDraws = 1u;
        }
    }

    D3D12_VIEWPORT defaultViewport{};
    UINT vpCount = 0u;
    const D3D12_VIEWPORT* vpData = nullptr;
    if (list.viewportStateSet) {
        vpCount = (std::min)(list.lastViewportCount, static_cast<UINT>(list.lastViewports.size()));
        vpData = vpCount ? list.lastViewports.data() : nullptr;
    } else if (rtW > 0ull && rtH > 0u) {
        defaultViewport = {0.0f, 0.0f, static_cast<float>(rtW), static_cast<float>(rtH), 0.0f, 1.0f};
        vpCount = 1u;
        vpData = &defaultViewport;
    }
    if (!cache.viewportValid || cache.boundViewportCount != vpCount ||
        (vpCount > 0u && std::memcmp(cache.boundViewports.data(), vpData,
                                     static_cast<size_t>(vpCount) * sizeof(D3D12_VIEWPORT)) != 0)) {
        list.desktop->RSSetViewports(vpCount, vpData);
        cache.boundViewportCount = vpCount;
        if (vpCount > 0u) {
            std::memcpy(cache.boundViewports.data(), vpData,
                        static_cast<size_t>(vpCount) * sizeof(D3D12_VIEWPORT));
        }
        cache.viewportValid = true;
    }

    std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> clampedScissors{};
    UINT scCount = 0u;
    const D3D12_RECT* scData = nullptr;
    if (list.scissorStateSet) {
        scCount = (std::min)(list.lastScissorCount, static_cast<UINT>(list.lastScissors.size()));
        if (scCount > 0u) {
            const bool hasRtBounds = (rtW > 0ull && rtH > 0u);
            const LONG maxW = hasRtBounds
                ? static_cast<LONG>((std::min)(rtW, static_cast<UINT64>(LONG_MAX)))
                : LONG_MAX;
            const LONG maxH = hasRtBounds
                ? static_cast<LONG>((std::min)(static_cast<UINT64>(rtH), static_cast<UINT64>(LONG_MAX)))
                : LONG_MAX;
            for (UINT i = 0u; i < scCount; ++i) {
                const D3D12_RECT& src = list.lastScissors[i];
                const LONG l = (std::clamp)(src.left, LONG{0}, maxW);
                const LONG t = (std::clamp)(src.top, LONG{0}, maxH);
                const LONG r = (std::clamp)(src.right, l, maxW);
                const LONG b = (std::clamp)(src.bottom, t, maxH);
                clampedScissors[i] = {l, t, r, b};
            }
            scData = clampedScissors.data();
        }
    } else if (rtW > 0ull && rtH > 0u) {
        const LONG maxW = static_cast<LONG>((std::min)(rtW, static_cast<UINT64>(LONG_MAX)));
        const LONG maxH = static_cast<LONG>((std::min)(static_cast<UINT64>(rtH), static_cast<UINT64>(LONG_MAX)));
        clampedScissors[0] = {0, 0, maxW, maxH};
        scCount = 1u;
        scData = clampedScissors.data();
    }
    if (!cache.scissorValid || cache.boundScissorCount != scCount ||
        (scCount > 0u && std::memcmp(cache.boundScissors.data(), scData,
                                     static_cast<size_t>(scCount) * sizeof(D3D12_RECT)) != 0)) {
        list.desktop->RSSetScissorRects(scCount, scData);
        cache.boundScissorCount = scCount;
        if (scCount > 0u) {
            std::memcpy(cache.boundScissors.data(), scData,
                        static_cast<size_t>(scCount) * sizeof(D3D12_RECT));
        }
        cache.scissorValid = true;
    }

    if (!cache.stencilValid || cache.boundStencilRef != list.lastStencilRef) {
        list.desktop->OMSetStencilRef(list.lastStencilRef);
        cache.boundStencilRef = list.lastStencilRef;
        cache.stencilValid = true;
    }
    if (!cache.blendFactorValid ||
        std::memcmp(cache.boundBlendFactor.data(), list.lastBlendFactor.data(),
                    sizeof(list.lastBlendFactor)) != 0) {
        list.desktop->OMSetBlendFactor(list.lastBlendFactor.data());
        cache.boundBlendFactor = list.lastBlendFactor;
        cache.blendFactorValid = true;
    }
    if (!list.cachedFeatures.initialized) {
        ComPtr<ID3D12Device> devHold;
        if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
            list.cachedFeatures = CachedDeviceFeatures::Query(dev);
        }
    }
    if (list.cachedFeatures.depthBoundsSupported) {
        const FLOAT dbMin = list.hasLastDepthBounds ? list.lastDepthBoundsMin : 0.0f;
        const FLOAT dbMax = list.hasLastDepthBounds ? list.lastDepthBoundsMax : 1.0f;
        if (!cache.depthBoundsValid ||
            std::memcmp(&cache.boundDepthBoundsMin, &dbMin, sizeof(FLOAT)) != 0 ||
            std::memcmp(&cache.boundDepthBoundsMax, &dbMax, sizeof(FLOAT)) != 0) {
            if (ID3D12GraphicsCommandList1* const list1 = list.AcquireDesktopList1()) {
                list1->OMSetDepthBounds(dbMin, dbMax);
                cache.boundDepthBoundsMin = dbMin;
                cache.boundDepthBoundsMax = dbMax;
                cache.depthBoundsValid = true;
            }
        }
    }
}

} // namespace

void BindTranslatedOutputAndRasterState(
    ScarlettCommandList& list, const cache::TranslatedGraphicsPlan& plan) noexcept
{
    BindTranslatedOutputAndRasterStateImpl(list, plan, true);
}

bool CollectUniquePostDrawUavs(
    const TranslatedResolvers& resolvers,
    std::array<ID3D12Resource*, 16u>& outUnique,
    UINT& outCount) noexcept
{
    outCount = 0u;
    bool overflow = false;
    const auto addUav = [&](ID3D12Resource* res) noexcept {
        if (!res || overflow) {
            return;
        }
        for (UINT i = 0u; i < outCount; ++i) {
            if (outUnique[i] == res) {
                return;
            }
        }
        if (outCount >= outUnique.size()) {
            overflow = true;
            return;
        }
        outUnique[outCount++] = res;
    };
    for (UINT i = 0u; i < resolvers.umaUavCount; ++i) {
        addUav(resolvers.umaUavResources[i]);
    }
    for (UINT i = 0u; i < resolvers.aliasTwinWrittenSourceCount; ++i) {
        addUav(resolvers.aliasTwinWrittenSources[i]);
    }
    return overflow;
}

// Read transitions are restored before shadow copy-back. Order the
// remaining UMA/table writes before returning the texture views.
void EmitMergedPostDrawBarriers(
    ID3D12GraphicsCommandList* desktop,
    bool recorded,
    const TranslatedResolvers& resolvers) noexcept
{
    std::array<ID3D12Resource*, 16u> uniqueUavs{};
    UINT uavCount = 0u;
    const bool overflowUavs = recorded && CollectUniquePostDrawUavs(resolvers, uniqueUavs, uavCount);
    std::array<D3D12_RESOURCE_BARRIER, 16u> merged{};
    UINT total = 0u;
    if (overflowUavs) {
        // A global barrier covers the full writer set when it exceeds the small batch.
        merged[total++].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    } else {
        for (UINT i = 0u; i < uavCount; ++i) {
            merged[total].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            merged[total].UAV.pResource = uniqueUavs[i];
            ++total;
        }
    }
    if (total > 0u) {
        desktop->ResourceBarrier(total, merged.data());
    }
    if (resolvers.nativeTextureUavsPrepared) {
        // Match the compute handoff. Finish UAV ordering before returning
        // these tracked textures to their resting state for copies or SRVs.
        // Leave unrelated render targets and depth attachments in place.
        for (UINT i=0;i<resolvers.aliasTwinWrittenSourceCount;++i)
            resolvers.list.textureStates.RestoreResource(*desktop,resolvers.aliasTwinWrittenSources[i]);
    }
}

DemandedGraphicsPipeline ResolveDemandedGraphicsPipeline(
    const ScarlettCommandList& list,
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding,
    bool indirectDemand) noexcept
{
    const auto select = [&]() noexcept -> DemandedGraphicsPipeline {
        HRESULT overlayFailure = S_OK;
        auto overlay = SelectTranslatedOverlay(list, binding, overlayFailure);
        if (FAILED(overlayFailure)) {
            return {nullptr, nullptr, nullptr, false, overlayFailure, {}};
        }
        if (overlay && overlay->pipeline && overlay->root && overlay->plan) {
            auto* pso = overlay->pipeline.Get();
            auto* root = overlay->root.Get();
            const auto* plan = overlay->plan.get();
            const bool isRect = overlay->isRectListVariant;
            return {pso, root, plan, isRect, S_OK, std::move(overlay)};
        }
        if (binding.pipeline && binding.root && binding.translatedPlan) {
            const auto& layout = binding.translatedPlan->nativeLayout;
            return {binding.pipeline.Get(), binding.root.Get(), binding.translatedPlan.get(),
                    layout && layout->expansion == cache::PrimitiveExpansion::Rectangle, S_OK, {}};
        }
        return {};
    };

    if (auto ready = select(); ready.pipeline || FAILED(ready.failure)) {
        return ready;
    }
    // The demand waiter schedules and promotes the lazy compile. Do not
    // charge a second independent wait before starting its deadline.
    const HRESULT waitHr = WaitForDemandedGraphicsOverlay(binding, indirectDemand);
    auto target = select();
    if (FAILED(target.failure)) {
        return target;
    }
    const auto& slot = binding.translatedOverlay.Slot();
    if (!target.pipeline && slot) {
        const HRESULT demandHr = FAILED(waitHr) ? waitHr : slot->DemandStatus();
        if (demandHr == S_OK) {
            // Publication may have raced the first selection. A missing
            // target variant remains a real recording error.
            target = select();
            if (!target.pipeline) target.failure = E_FAIL;
        } else {
            target.failure = demandHr;
        }
    }
    return target;
}

// Only synthesized roots require both heaps unconditionally.
const char* PrepareTranslatedGraphicsHeaps(
    ScarlettCommandList& list, const cache::TranslatedGraphicsPlan& plan, ID3D12DescriptorHeap*& viewHeap,
    ID3D12DescriptorHeap*& samplerHeap, ID3D12DescriptorHeap*& fallbackSamplerHeap) noexcept
{
    viewHeap = samplerHeap = fallbackSamplerHeap = nullptr;
    if (const auto& layout=plan.nativeLayout) {
        const bool views=!layout->views.empty() || cache::UsesDirectResourceHeap(plan.featureMask);
        const bool samplers=!layout->samplers.empty() || plan.samplerClassesParam!=UINT_MAX;
        if (!views && !samplers) return nullptr;
        if (!list.descriptors) return "skip=descriptor-heaps-required";
        ResolveGraphicsDescriptorHeaps(list, viewHeap, samplerHeap);
        if (views && !viewHeap) return "skip=view-heap-required";
        if (samplers && !samplerHeap) return "skip=sampler-heap-required";
        return nullptr;
    }
    if (!list.descriptors || list.activeDesktopDescriptorHeapCount < 1u) {
        return "skip=descriptor-heaps-required";
    }
    auto& cache = list.desktopGfxCache;
    if (cache.cmdList != list.desktop.Get() || cache.recordingGeneration != list.recordingGeneration) {
        cache.InvalidateAll();
        cache.cmdList = list.desktop.Get();
        cache.recordingGeneration = list.recordingGeneration;
    }
    const UINT inputCount = (std::min)(
        list.activeDesktopDescriptorHeapCount,
        static_cast<UINT>(list.activeDesktopDescriptorHeaps.size()));
    if (cache.resolvedHeapsValid &&
        cache.resolvedHeapInputCount == inputCount &&
        cache.resolvedViewHeap != nullptr &&
        (cache.resolvedSamplerHeap != nullptr || cache.resolvedFallbackSamplerHeap != nullptr)) {
        bool inputsMatch = true;
        for (UINT i = 0u; i < inputCount; ++i) {
            if (cache.resolvedHeapInputs[i] != list.activeDesktopDescriptorHeaps[i]) {
                inputsMatch = false;
                break;
            }
        }
        if (inputsMatch) {
            viewHeap = cache.resolvedViewHeap;
            samplerHeap = cache.resolvedSamplerHeap;
            fallbackSamplerHeap = cache.resolvedFallbackSamplerHeap;
            return nullptr;
        }
    }
    ResolveGraphicsDescriptorHeaps(list, viewHeap, samplerHeap);
    if (!viewHeap) {
        return "skip=view-heap-required";
    }
    if (!samplerHeap) {
        ComPtr<ID3D12Device> devHold;
        if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
            fallbackSamplerHeap = list.computeRecording.AcquireFallbackSamplerHeap(dev);
        }
        if (!fallbackSamplerHeap) {
            return "skip=fallback-sampler-heap-unavailable";
        }
    }
    cache.resolvedHeapInputCount = inputCount;
    for (UINT i = 0u; i < inputCount; ++i) {
        cache.resolvedHeapInputs[i] = list.activeDesktopDescriptorHeaps[i];
    }
    cache.resolvedViewHeap = viewHeap;
    cache.resolvedSamplerHeap = samplerHeap;
    cache.resolvedFallbackSamplerHeap = fallbackSamplerHeap;
    cache.resolvedHeapsValid = true;
    return nullptr;
}

// Direct and indirect draws retain the same resources until recording retirement.
// Callers roll back only these pre-recording references on failure.
bool RetainTranslatedGraphicsBindings(
    ScarlettCommandList& list, const cache::TranslatedGraphicsPlan& plan,
    ID3D12Resource* strideBuffer, ID3D12DescriptorHeap* viewHeap,
    ID3D12DescriptorHeap* samplerHeap, ID3D12DescriptorHeap* fallbackSamplerHeap) noexcept
{
    auto& cache = list.desktopGfxCache;
    if (cache.bindingsRetained &&
        cache.cmdList == list.desktop.Get() &&
        cache.recordingGeneration == list.recordingGeneration &&
        cache.retainedPlan == &plan &&
        cache.retainedStrideBuffer == strideBuffer &&
        cache.retainedViewHeap == viewHeap &&
        cache.retainedSamplerHeap == samplerHeap &&
        cache.retainedFallbackSamplerHeap == fallbackSamplerHeap &&
        list.transferResources.size() >= cache.retainedTransfersMin &&
        list.boundDescriptorHeaps.size() >= cache.retainedHeapsMin &&
        ClearAttachmentsMatchOmCache(list, cache)) {
        return true;
    }
    if (strideBuffer && !RetainResource(list, strideBuffer)) {
        return false;
    }
    const UINT bindRtvCount = (std::min)(list.clearAttachments.count, EffectivePlanRtvCount(plan));
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (list.clearAttachments.color[i].resource &&
            !RetainResource(list, list.clearAttachments.color[i].resource.Get())) {
            return false;
        }
    }
    if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN && list.clearAttachments.depth.resource &&
        !RetainResource(list, list.clearAttachments.depth.resource.Get())) {
        return false;
    }
    try {
        for (auto* heap : {viewHeap, samplerHeap, fallbackSamplerHeap}) {
            if (heap && std::none_of(list.boundDescriptorHeaps.begin(), list.boundDescriptorHeaps.end(),
                    [heap](const auto& h) { return h.native == heap; })) {
                list.boundDescriptorHeaps.emplace_back(heap);
            }
        }
    } catch (...) {
        return false;
    }
    if (cache::UsesDirectResourceHeap(plan.featureMask) && !list.RetainDirectlyIndexedHeap(viewHeap)) {
        return false;
    }
    if (cache.cmdList == list.desktop.Get() &&
        cache.recordingGeneration == list.recordingGeneration &&
        ClearAttachmentsMatchOmCache(list, cache)) {
        cache.retainedPlan = &plan;
        cache.retainedStrideBuffer = strideBuffer;
        cache.retainedViewHeap = viewHeap;
        cache.retainedSamplerHeap = samplerHeap;
        cache.retainedFallbackSamplerHeap = fallbackSamplerHeap;
        cache.retainedTransfersMin = list.transferResources.size();
        cache.retainedHeapsMin = list.boundDescriptorHeaps.size();
        cache.bindingsRetained = true;
    }
    return true;
}

// Shared Draw Context setup, stride validation, and transactional binding retention
// for both Direct Draw and ExecuteIndirect translated graphics paths.
PreparedDrawContextStatus PrepareTranslatedDrawContextAndRetain(
    ScarlettCommandList& list,
    TranslatedResolvers& resolvers,
    const TranslatedGraphicsReadyState& ready,
    const cache::TranslatedGraphicsPlan& plan,
    ID3D12PipelineState* targetPso,
    ID3D12RootSignature* targetRoot,
    ID3D12DescriptorHeap* boundViewHeap,
    ID3D12DescriptorHeap* boundSamplerHeap,
    ID3D12DescriptorHeap* fallbackSamplerHeap,
    bool rectListExpandedByGs,
    gfx::TranslatedDrawContext& outCtx,
    RetainedDrawBindingsMark& outMark,
    ID3D12GraphicsCommandList6** outMeshList6) noexcept
{
    resolvers.boundViewHeap = boundViewHeap;
    outCtx = {};
    outCtx.cmdList = list.desktop.Get();
    outCtx.desktopPso = targetPso;
    outCtx.translatedRoot = targetRoot;
    outCtx.plan = &plan;
    outCtx.constants = &list.stagedGraphicsRootConstants;
    outCtx.tables = list.translatedGraphicsTables;
    outCtx.resolveTableEx = ResolveTableEx;
    outCtx.tableContext = &resolvers;
    outCtx.resolveRootIndexedTable = ResolveRootIndexedTable;
    outCtx.rootIndexedTableContext = &resolvers;
    outCtx.rootDescriptors = list.translatedGraphicsRootDescriptors;
    outCtx.resolveRootVa = ResolveRootVa;
    outCtx.makeBoundedRootViewEx = &MakeBoundedRootView;
    outCtx.rootVaContext = &resolvers;
    outCtx.resolveTableViewTitleVa = &ResolveGraphicsTableViewTitleVa;
    outCtx.tableViewVaContext = &list;
    outCtx.resolveTlas = &ResolveGraphicsTlas;
    outCtx.tlasContext = &list;
    outCtx.refreshBindlessHeapBuffers = &RefreshGraphicsBindlessHeapBuffers;
    outCtx.bindlessHeapContext = &resolvers;
    outCtx.viewHeap = boundViewHeap;
    outCtx.samplerHeap = boundSamplerHeap;
    outCtx.fallbackSamplerHeap = fallbackSamplerHeap;
    // The publisher has certified the complete shader-accessible range.
    outCtx.heapContentsReady = true;
    outCtx.rawViewsBase = ready.rawViewsBase;
    outCtx.topology = ready.topology;
    outCtx.firstVertexBufferSlot = ready.firstVertexBufferSlot;
    outCtx.vertexBuffers = ready.vertexBuffers;
    outCtx.indexBuffer = ready.indexBuffer;
    outCtx.allowZeroDefaultConstants = !plan.nativeLayout;
    if (const auto& layout=plan.nativeLayout) {
        // Resolve root-indexed sampler reads against this draw's staged
        // words. The fallback heap cannot certify a title sampler.
        for (auto use:layout->samplers) {
            UINT index=0;
            if ((use.root!=UINT_MAX &&
                 !list.stagedGraphicsRootConstants.TryGetWrittenDword(use.root,use.dword,index)) ||
                index>UINT_MAX-use.slot || !boundSamplerHeap || !list.descriptors)
                return PreparedDrawContextStatus::RetentionFailed;
            use.slot+=index;
            if (!list.descriptors->PrepareDirectSamplers(boundSamplerHeap,{&use,1}))
                return PreparedDrawContextStatus::RetentionFailed;
        }
        outCtx.nativeSamplersReady=true;
        if (plan.shaderFaultParam!=UINT_MAX) {
            // Mesh export and pixel sampler faults share the fence-owned UAV.
            const auto& shader=plan.samplerClassesParam!=UINT_MAX ? plan.psSha256 : plan.primarySha256;
            outCtx.shaderFaultVa=cmdlist_core_detail::ShaderFaultAddress(list,list.cachedDesktopDevice.Get(),
                gpu_pass_profiler::ShaPrefix64(shader.data()));
            if (!outCtx.shaderFaultVa) return PreparedDrawContextStatus::RetentionFailed;
        }
    }
    outCtx.rectListExpandedByGs = rectListExpandedByGs;
    outCtx.bvhEmpty = cache::BvhEmptyUserData(list.bvhRaytracingActive);
    auto& stateCache = list.desktopGfxCache;
    if (stateCache.cmdList != list.desktop.Get() ||
        stateCache.recordingGeneration != list.recordingGeneration) {
        stateCache.InvalidateAll();
        stateCache.cmdList = list.desktop.Get();
        stateCache.recordingGeneration = list.recordingGeneration;
    }
    if (list.activeDesktopGraphicsRoot != stateCache.boundRootSig ||
        !list.desktopGraphicsRootClobbered ||
        list.recentOpTotal != stateCache.lastRecentOpTotal) {
        stateCache.InvalidateHeapsAndRoot();
        stateCache.InvalidatePso();
    } else if (stateCache.boundTitlePso != list.graphicsPipelineIdentity) {
        stateCache.InvalidatePso();
    }
    outCtx.stateCache = &stateCache;
    if (plan.memory.Required()) {
        outCtx.pageDirectory = PrepareGraphicsPageDirectory(list, boundViewHeap, plan);
    }
    if (ready.strideBuffer) {
        if (stateCache.cachedStrideBuffer == ready.strideBuffer &&
            stateCache.cachedStrideVa != 0ull &&
            stateCache.cachedStrideBytes >= UINT64{gfx::kStrideDwords} * sizeof(UINT)) {
            outCtx.strideBufferVa = stateCache.cachedStrideVa;
            outCtx.strideBufferBytes = stateCache.cachedStrideBytes;
        } else {
            if (!ValidateGraphicsStrideBuffer(ready.strideBuffer, outCtx.strideBufferVa, outCtx.strideBufferBytes)) {
                return PreparedDrawContextStatus::StrideInvalid;
            }
            stateCache.cachedStrideBuffer = ready.strideBuffer;
            stateCache.cachedStrideVa = outCtx.strideBufferVa;
            stateCache.cachedStrideBytes = outCtx.strideBufferBytes;
        }
    }
    if (outMeshList6) {
        *outMeshList6 = nullptr;
        ID3D12GraphicsCommandList6* const list6 = list.AcquireDesktopList6();
        if (!list6) {
            return PreparedDrawContextStatus::MeshListUnavailable;
        }
        list6->AddRef();
        *outMeshList6 = list6;
    }
    list.PrepareDynamicTableLeases();
    const size_t retainedBefore = list.CheckpointTransferResources();
    outMark.heapsBefore = list.boundDescriptorHeaps.size();
    outMark.leasesBefore = list.dynamicTableLeases.size();
    if (plan.samplerClassesParam!=UINT_MAX) {
        outCtx.samplerClassesVa=cmdlist_core_detail::UploadSamplerClasses(list,boundSamplerHeap,false);
        if (!outCtx.samplerClassesVa) {
            list.RollbackTransferResources(retainedBefore);
            return PreparedDrawContextStatus::RetentionFailed;
        }
    }
    if (!RetainTranslatedGraphicsBindings(list, plan, ready.strideBuffer,
                                          boundViewHeap, boundSamplerHeap, fallbackSamplerHeap)) {
        list.RollbackTransferResources(retainedBefore);
        list.boundDescriptorHeaps.resize(outMark.heapsBefore);
        list.RollbackDynamicTableLeases(outMark.leasesBefore);
        return PreparedDrawContextStatus::RetentionFailed;
    }
    return PreparedDrawContextStatus::Ok;
}

void CommitTranslatedGraphicsDrawSuccess(
    ScarlettCommandList& list,
    ID3D12RootSignature* targetRoot,
    bool isMesh) noexcept
{
    // The bridge binds the registered root with translated arguments. Keep
    // legacy title-root updates from writing directly into that layout.
    list.activeDesktopGraphicsRoot = targetRoot;
    list.desktopGraphicsRootClobbered = true;
    list.desktopGfxCache.lastRecentOpTotal = list.recentOpTotal;
    list.desktopGfxCache.boundTitlePso = list.graphicsPipelineIdentity;
    list.computeRecording.InvalidateDesktopPipeline();
    RecordTranslatedFrameDrawCounters(list, isMesh);
}

bool PrepareTranslatedGraphicsState(
    ScarlettCommandList& list,
    const TranslatedGraphicsCommand& command,
    const cache::TranslatedGraphicsPlan& selectedPlan,
    ID3D12DescriptorHeap* boundViewHeap,
    TranslatedGraphicsReadyState& outReady,
    const char** outReason) noexcept
{
    const auto* plan = &selectedPlan;
    // Direct and indirect commands share this gate. A quad PSO already
    // has host TRIANGLE state but still requires IA index expansion.
    if (plan->nativeLayout && plan->nativeLayout->expansion == cache::PrimitiveExpansion::Quad &&
        !translated_ia::IsConsoleQuadListTopology(list.topology)) {
        if (outReason) *outReason = "skip=quadlist-pso-topology-mismatch";
        return false;
    }
    const bool formatsAlreadyValidated =
        list.desktopGfxCache.formatValidated &&
        list.desktopGfxCache.cmdList == list.desktop.Get() &&
        list.desktopGfxCache.recordingGeneration == list.recordingGeneration &&
        list.desktopGfxCache.formatValidatedPlan == plan &&
        ClearAttachmentsMatchOmCache(list, list.desktopGfxCache);
    if (!formatsAlreadyValidated) {
        const UINT effectiveRtvCount = EffectivePlanRtvCount(*plan);
        const UINT boundRtvCount = (std::min)(
            list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        const UINT checkRtvCount = (std::min)(list.clearAttachments.count, effectiveRtvCount);
        const auto traceMismatch = [&](const char* reason, UINT slot, DXGI_FORMAT boundFmt,
                                       DXGI_FORMAT planFmt, bool hasRes, bool hasHandle) noexcept {
            if (outReason) {
                *outReason = reason;
            }
            RecordTranslatedRtvMismatch(
                slot, boundFmt, planFmt, boundRtvCount, effectiveRtvCount,
                hasRes, hasHandle, list.clearAttachments.depth.format,
                plan->dsvFormat, plan->primarySha256);
            if (pc_compat::TraceEnabled()) {
                static std::atomic<UINT64> s_mismatchSamples{0ull};
                if (s_mismatchSamples.load(std::memory_order_relaxed) < 16ull) {
                    const UINT64 sample =
                        s_mismatchSamples.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                    if (sample <= 16ull) {
                        pc_compat::Trace(
                            "[pc_compat][translated-gfx] %s sample=%llu boundCount=%u planCount=%u "
                            "slot=%u boundFmt=%u planFmt=%u hasRes=%u hasHandle=%u "
                            "dsvBoundFmt=%u dsvPlanFmt=%u pso=%02X%02X%02X%02X",
                            reason,
                            static_cast<unsigned long long>(sample),
                            boundRtvCount,
                            effectiveRtvCount,
                            slot,
                            static_cast<UINT>(boundFmt),
                            static_cast<UINT>(planFmt),
                            hasRes ? 1u : 0u,
                            hasHandle ? 1u : 0u,
                            static_cast<UINT>(list.clearAttachments.depth.format),
                            static_cast<UINT>(plan->dsvFormat),
                            static_cast<UINT>(plan->primarySha256[0]),
                            static_cast<UINT>(plan->primarySha256[1]),
                            static_cast<UINT>(plan->primarySha256[2]),
                            static_cast<UINT>(plan->primarySha256[3]));
                    }
                }
            }
        };
        for (UINT i = 0u; i < checkRtvCount; ++i) {
            if (plan->rtvFormats[i] == DXGI_FORMAT_UNKNOWN) {
                continue;
            }
            const auto& att = list.clearAttachments.color[i];
            const auto rtvHandle = ResolveBoundRtvHandle(list, i);
            // The descriptor already has a typed view format. The PSO must match
            // that view exactly even when the resource itself is typeless.
            if (!rtvHandle.ptr || att.format != plan->rtvFormats[i]) {
                traceMismatch("skip=provider-rtv-format-mismatch", i, att.format,
                              plan->rtvFormats[i], att.resource != nullptr, rtvHandle.ptr != 0u);
                return false;
            }
        }
        if (plan->dsvFormat != DXGI_FORMAT_UNKNOWN) {
            const auto& dsv = list.clearAttachments.depth;
            const auto dsvHandle = ResolveBoundDsvHandle(list);
            if (!dsv.resource || !dsvHandle.ptr || dsv.format != plan->dsvFormat) {
                traceMismatch("skip=provider-dsv-format-mismatch", 0u, DXGI_FORMAT_UNKNOWN,
                              DXGI_FORMAT_UNKNOWN, dsv.resource != nullptr, dsvHandle.ptr != 0u);
                return false;
            }
        }
    }
    const bool mesh = (command.operation == TranslatedGraphicsOperation::DispatchMesh);
    outReady = {};
    outReady.rawViewsBase = plan->rawViewsBase;
    outReady.topology = mesh ? D3D_PRIMITIVE_TOPOLOGY_UNDEFINED : list.topology;
    const bool needsStrides = plan->strides.Required() ||
        ((plan->featureMask & (cache::kFeatSlotStrides | cache::kFeatSlotTableStrides)) != 0u);
    const bool needsBindlessMaterialize =
        cache::UsesDirectResourceHeap(plan->featureMask);
    if (needsBindlessMaterialize && list.descriptors) {
        UINT materializedNow = 0u;
        if (boundViewHeap &&
            (list.descriptors->HasAnyShaderVisibleDeferredTexPending() ||
             list.descriptors->HasAnyShaderVisibleDeferredTexNoAccess())) {
            if (ID3D12Resource* const bakeRtv = FindDepthlessOffscreenBakeRtv(list, *plan)) {
                if (list.desktopGfxCache.lastBakeFlushRtv != bakeRtv ||
                    list.desktopGfxCache.lastBakeFlushHeap != boundViewHeap) {
                    materializedNow += list.descriptors->FlushDeferredTexturesForBake(boundViewHeap, 0u);
                    list.desktopGfxCache.lastBakeFlushRtv = bakeRtv;
                    list.desktopGfxCache.lastBakeFlushHeap = boundViewHeap;
                }
            }
        }
        if (boundViewHeap && list.descriptors->HasAnyShaderVisibleDirectWork()) {
            materializedNow += list.descriptors->MaterializeDirtyForVisibleHeap(boundViewHeap);
        }
        if (materializedNow != 0u) {
            NoteDirectBindlessShadowHeapMaterialized();
        }
    }
    // Always flush any deferred post-dispatch compute UAV/transition barriers before
    // translated graphics/mesh draws (including table-only Mesh Shaders) read buffers.
    cmdlist_core_detail::FlushPendingBarriersIfAny(&list);
    if (cache::UsesDirectResourceHeapBufferRead(plan->featureMask) &&
        list.descriptors && list.desktop && boundViewHeap) {
        ComPtr<ID3D12Device> shadowRefreshDevHold;
        auto shadowRefreshCtx = MakeTranslatedBufRefreshCtx(list, shadowRefreshDevHold, nullptr);
        bool emittedGlobalUavBarrier = false;
        const HRESULT directShadowHr = SyncDirectBindlessReadOnlyBufferShadows(
            list.bindingIdentity, list.recordingGeneration, list.desktop.Get(),
            list.descriptors.get(), boundViewHeap,
            [&](const pc_compat::ScarlettDescriptorBridge::UavShadowEntry& shadow, UINT64 copyBytes) noexcept {
                (void)binding_detail::RefreshBufferShadowSource(
                    shadowRefreshCtx, shadow, copyBytes, list.slotMemoryUsedInList, /*protectUntrackedWrites=*/true);
            },
            [&](ID3D12Resource* srcRes) noexcept {
                return list.computeRecording.UmaPoolStateBeforeCopy(srcRes);
            },
            [&](ID3D12Resource* res) noexcept {
                return RetainResource(list, res);
            },
            &emittedGlobalUavBarrier);
        if (FAILED(directShadowHr)) {
            list.RecordFailure("GraphicsDirectBindlessShadow", 0u, nullptr, directShadowHr);
            if (outReason) *outReason = "skip=direct-shadow-sync";
            return false;
        }
        if (emittedGlobalUavBarrier && list.indirectClampScratch) {
            list.indirectClampScratch->NoteGlobalUavBarrierEmittedForGeneration(
                list.recordingGeneration, list.indirectClampBarrierEpoch);
        }
    }
    if (needsStrides) {
        ID3D12Resource* liveStride = nullptr;
        if (list.descriptors && boundViewHeap) {
            if (GetBuiltinProviderScratch().liveStrideList == &list &&
                GetBuiltinProviderScratch().liveStrideGen == list.recordingGeneration &&
                GetBuiltinProviderScratch().liveStrideBridge == list.descriptors.get() &&
                GetBuiltinProviderScratch().liveStrideHeap == boundViewHeap &&
                GetBuiltinProviderScratch().liveStrideRes != nullptr) {
                liveStride = GetBuiltinProviderScratch().liveStrideRes;
            } else {
                liveStride = list.descriptors->AcquireLiveStrideBufferForNativeHeap(boundViewHeap);
                if (liveStride) {
                    GetBuiltinProviderScratch().liveStrideList = &list;
                    GetBuiltinProviderScratch().liveStrideGen = list.recordingGeneration;
                    GetBuiltinProviderScratch().liveStrideBridge = list.descriptors.get();
                    GetBuiltinProviderScratch().liveStrideHeap = boundViewHeap;
                    GetBuiltinProviderScratch().liveStrideRes = liveStride;
                }
            }
        }
        // A synthetic all-zero buffer cannot describe this heap's views.
        outReady.strideBuffer = liveStride;
        if (!outReady.strideBuffer) {
            if (outReason) *outReason = "skip=provider-stride-buffer-unavailable";
            return false;
        }
    }
    return true;
}

void InvalidateIndirectBatchAfterGraphics(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    const TranslatedResolvers& resolvers,
    const gfx::GraphicsUavAccess& uavAccess) noexcept
{
    if (uavAccess.opaque.buffer ||
        (resolvers.incompleteTableAccess && uavAccess.writes.buffer)) {
        list.NotifyIndirectClampBarrierOrWrite(nullptr);
        return;
    }
    auto* const scratch = list.indirectClampScratch.get();
    if (scratch) {
        std::array<ID3D12Resource*, 16u> uniqueUavs{};
        UINT uavCount = 0u;
        if (CollectUniquePostDrawUavs(resolvers, uniqueUavs, uavCount)) {
            scratch->NoteGlobalUavBarrierEmittedForGeneration(
                list.recordingGeneration, list.indirectClampBarrierEpoch);
        } else if (scratch->RecordingGeneration() == list.recordingGeneration) {
            for (UINT i = 0u; i < uavCount; ++i) {
                scratch->NoteResourceUavBarrierEmitted(uniqueUavs[i]);
            }
        }
    }
    if (!scratch || !scratch->HasOpenLiveBatch() || scratch->IsLiveBatchGpuImmutableInputsOnly()) {
        return;
    }
    if (uavAccess.writes.buffer) {
        for (UINT i = 0u; i < resolvers.umaUavCount; ++i) {
            if (auto* resource = resolvers.umaUavResources[i]) {
                list.NotifyIndirectClampBarrierOrWrite(resource, /*marksUnrestoredDefaultWrite=*/false);
                // EmitMergedPostDrawBarriers already synchronized resolvers.umaUavResources on desktop.
                scratch->NoteResourceUavBarrierEmitted(resource);
            }
        }
        for (UINT i = 0u; i < resolvers.aliasTwinWrittenSourceCount; ++i) {
            if (auto* resource = resolvers.aliasTwinWrittenSources[i]) {
                list.NotifyIndirectClampBarrierOrWrite(resource, /*marksUnrestoredDefaultWrite=*/false);
                scratch->NoteResourceUavBarrierEmitted(resource);
            }
        }
        if (!scratch->HasOpenLiveBatch()) {
            return;
        }
    }

    // Color output can also use a buffer-backed RTV (restored to COMMON at Close()).
    const UINT rtvCount = (std::min)(list.clearAttachments.count, EffectivePlanRtvCount(plan));
    for (UINT i = 0u; i < rtvCount; ++i) {
        if (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN) {
            if (auto* resource = list.clearAttachments.color[i].resource.Get()) {
                list.NotifyIndirectClampBarrierOrWrite(resource, /*marksUnrestoredDefaultWrite=*/false);
            }
        }
    }
}

void MarkCrossFormatAliasSourcesAfterGfxDraw(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    const TranslatedResolvers& resolvers,
    const gfx::GraphicsUavAccess& uavAccess) noexcept
{
    // uavAccess derives only from the immutable plan; incompleteTableAccess
    // varies with binding state and is re-read from resolvers at each check.
    const auto hasUnknownBufferWrites = [&]() noexcept {
        return uavAccess.opaque.buffer ||
               (resolvers.incompleteTableAccess && uavAccess.writes.buffer);
    };
    // Indirect producer diagnostics report candidate buffer writers.
    if (uavAccess.writes.buffer) {
        if (!resolvers.bufferUavWriters.empty()) {
            ComPtr<ID3D12Device> devHold;
            ID3D12Device* const dev = ResolveDesktopDevice(list, devHold);
            for (const auto& writer : resolvers.bufferUavWriters) {
                if (writer.resource && writer.begin < writer.end) {
                    RecordListDeferredGpuWriteRange(
                        dev, &list, list.bindingIdentity, list.recordingGeneration,
                        writer.resource, writer.begin, writer.end);
                }
            }
            try {
                std::vector<ComputeBufferAliasCopy> aliasCopies;
                if (SUCCEEDED(PrepareComputeUavCrossAliasCopies(&list, resolvers.bufferUavWriters, aliasCopies)) &&
                    !aliasCopies.empty()) {
                    ScopedDeferredGpuWriteList deferredAliasScope(
                        dev, &list, list.bindingIdentity, list.recordingGeneration);
                    PropagateSelectiveComputeUavCrossAliases(&list, aliasCopies);
                }
            } catch (...) {
            }
        }
        auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
        for (UINT i = 0u; i < resolvers.umaUavCount; ++i) {
            if (resolvers.umaUavResources[i]) {
                gpuTracker.AdvanceWriteEpoch(resolvers.umaUavResources[i]);
            }
        }
        for (UINT i = 0u; i < resolvers.aliasTwinWrittenSourceCount; ++i) {
            if (resolvers.aliasTwinWrittenSources[i]) {
                gpuTracker.AdvanceWriteEpoch(resolvers.aliasTwinWrittenSources[i]);
            }
        }
        if (resolvers.umaUavCount > 0u) {
            NoteDirectBindlessKnownBufWrites(resolvers.umaUavResources.data(), resolvers.umaUavCount);
        }
        if (resolvers.aliasTwinWrittenSourceCount > 0u) {
            NoteDirectBindlessKnownBufWrites(resolvers.aliasTwinWrittenSources.data(),
                resolvers.aliasTwinWrittenSourceCount);
        }
        if (hasUnknownBufferWrites()) {
            NoteDirectBindlessBufUavWrite();
        }
        // Do not call InvalidateUnknownWrites() for direct-bindless graphics
        // buffer UAVs: unknownWriteEpoch_ invalidates unrelated compute cleanRo
        // read-only shadow caches and texture alias twins.
    }
    if (sync_diag::ActiveRing() && uavAccess.writes.buffer) {
        UINT64 sha = 0;
        std::memcpy(&sha, plan.primarySha256.data(), sizeof(sha));
        const auto emit = [&](ID3D12Resource* resource, UINT64 flags) {
            sync_diag::Note(sync_diag::IndirectProducer, sync_diag::Ptr(list.desktop.Get()),
                list.recordingGeneration, sync_diag::Ptr(resource), sha,
                sync_diag::Ptr(list.graphicsPipelineIdentity), list.recentOpTotal, flags | 8ull);
        };
        for (UINT i = 0; i < resolvers.umaUavCount; ++i) emit(resolvers.umaUavResources[i], 0);
        for (UINT i = 0; i < resolvers.aliasTwinWrittenSourceCount; ++i)
            emit(resolvers.aliasTwinWrittenSources[i], 4);
        if (hasUnknownBufferWrites()) emit(nullptr, 1);
    }
    if (uavAccess.writes.texture) {
        const auto noteTexUav = [&](ID3D12Resource* res) noexcept {
            if (!res || res->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                return;
            }
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(res);
            pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                list.mappedTexReadbackWrites, res);
        };
        for (UINT u = 0u; u < resolvers.umaUavCount; ++u) {
            noteTexUav(resolvers.umaUavResources[u]);
        }
        for (UINT u = 0u; u < resolvers.aliasTwinWrittenSourceCount; ++u) {
            noteTexUav(resolvers.aliasTwinWrittenSources[u]);
        }
    }
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (uavAccess.opaque.texture ||
        (resolvers.incompleteTableAccess && uavAccess.writes.texture)) {
        reg.MarkAllActiveSourcesWritten();
        return;
    }
    if (!reg.HasActiveTwins()) {
        return;
    }
    const UINT bindRtvCount = (std::min)(list.clearAttachments.count, EffectivePlanRtvCount(plan));
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN && list.clearAttachments.color[i].resource) {
            reg.MarkSourceWritten(list.clearAttachments.color[i].resource.Get());
        }
    }
    if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN && list.clearAttachments.depth.resource) {
        const bool hasStencil =
            (list.clearAttachments.depth.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
             list.clearAttachments.depth.format == DXGI_FORMAT_D24_UNORM_S8_UINT);
        const bool depthReadOnly =
            ((list.clearAttachments.depth.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0) &&
            (!hasStencil || (list.clearAttachments.depth.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) != 0);
        if (!depthReadOnly) {
            reg.MarkSourceWritten(list.clearAttachments.depth.resource.Get());
        }
    }
    if (uavAccess.writes.texture) {
        for (UINT u = 0u; u < resolvers.umaUavCount; ++u) {
            reg.MarkSourceWritten(resolvers.umaUavResources[u]);
        }
        for (UINT u = 0u; u < resolvers.aliasTwinWrittenSourceCount; ++u) {
            reg.MarkSourceWritten(resolvers.aliasTwinWrittenSources[u]);
        }
    }
}

// A narrowly selected MRT draw can reuse the ordinary two-snapshot lease,
// but only when RTV0 is a registered full HDR view without a known attachment alias.
static bool CanCaptureSelectedGraphicsMrt0(const ScarlettCommandList& list,
    ScarlettResourceAddressRegistry::SpanMetadata& meta) noexcept
{
    const auto& cache = list.desktopGfxCache;
    const auto* side = cmdlist_core_detail::FindSideState(&list);
    if (cache.boundRtvCount != 2u || !side || side->predicationBuffer || side->openNativeQueries ||
        list.externalNativeUnwrapActive || list.externalNativeUsedInRecording ||
        !list.resourceRegistry || !ClearAttachmentsMatchOmCache(list, cache) ||
        !cache.boundRtvHandles[0].ptr || !cache.boundRtvHandles[1].ptr ||
        !cache.boundRtvResources[1] || !cache.viewportValid || !cache.scissorValid ||
        cache.boundViewportCount != 1u || cache.boundScissorCount != 1u) return false;

    const auto& view = list.clearAttachments.color[0];
    auto* resource = view.resource.Get();
    const auto& vp = cache.boundViewports[0];
    const auto& scissor = cache.boundScissors[0];
    if (!resource || view.format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        view.mipSlice != 0u || view.firstArraySlice != 0u || view.planeSlice != 0u ||
        vp.TopLeftX != 0.f || vp.TopLeftY != 0.f || vp.Width != 1280.f || vp.Height != 720.f ||
        vp.MinDepth != 0.f || vp.MaxDepth != 1.f ||
        scissor.left != 0 || scissor.top != 0 || scissor.right != 1280 || scissor.bottom != 720) return false;

    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != 1280u ||
        desc.Height != 720u || desc.DepthOrArraySize != 1u || desc.SampleDesc.Count != 1u ||
        (desc.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS && desc.Format != view.format) ||
        !list.resourceRegistry->TryPeekByNativeMetadata(resource, meta) ||
        !meta.token || !meta.baseAddress || !meta.backingBytes ||
        list.resourceRegistry->HasMultipleNativeBindings(resource)) return false;

    const auto disjoint = [&](const ID3D12Resource* peer) noexcept {
        ScarlettResourceAddressRegistry::SpanMetadata other{};
        if (!peer || peer == resource || !list.resourceRegistry->TryPeekByNativeMetadata(peer, other) ||
            !other.token || !other.baseAddress || !other.backingBytes ||
            list.resourceRegistry->HasMultipleNativeBindings(peer)) return false;
        return meta.baseAddress < other.baseAddress
            ? meta.backingBytes <= other.baseAddress - meta.baseAddress
            : other.backingBytes <= meta.baseAddress - other.baseAddress;
    };
    return disjoint(cache.boundRtvResources[1]) &&
        (!cache.boundHasDsv || disjoint(cache.boundDsvResource));
}

IUnknown* CaptureSelectedGraphicsBefore(ScarlettCommandList& list,
    const std::array<uint8_t, 32u>& shader, ID3D12PipelineState* pso, UINT writerOp,
    bool singleLegacyIndirect) noexcept
try {
    using Probe = ScarlettPassProbeCapture;
    if (!Probe::IsSelectedGraphicsShader(shader) || !list.activePassShared || !list.cachedDesktopDevice)
        return nullptr;
    const UINT rtvCount = list.desktopGfxCache.boundRtvCount;
    const bool mrt0 = rtvCount == 2u && singleLegacyIndirect;
    if (rtvCount != 1u && !mrt0) return nullptr;
    const auto frame = list.activePassShared->NextCaptureFrame();
    if (!Probe::IsTarget3dFrame(frame.scene)) return nullptr;
    ScarlettResourceAddressRegistry::SpanMetadata meta{};
    if (mrt0) {
        static const bool enabled = []() noexcept {
            wchar_t value[2]{};
            return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_GRAPHICS_MRT0", value, 2u) == 1u &&
                   value[0] == L'1';
        }();
        if (!enabled || !CanCaptureSelectedGraphicsMrt0(list, meta)) return nullptr;
    }
    const auto& view = list.clearAttachments.color[0];
    auto* resource = view.resource.Get();
    if (!resource || resource != list.desktopGfxCache.boundRtvResources[0] ||
        !list.textureStates.IsTracked(resource) || view.planeSlice != 0u) return nullptr;
    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        view.mipSlice >= desc.MipLevels || view.firstArraySlice >= desc.DepthOrArraySize ||
        (view.arraySize != 1u && !(view.arraySize == UINT_MAX &&
            view.firstArraySlice + 1u == desc.DepthOrArraySize))) return nullptr;
    const UINT subresource = view.mipSlice + view.firstArraySlice * desc.MipLevels;
    if (list.textureStates.Lookup(resource, subresource) != D3D12_RESOURCE_STATE_RENDER_TARGET) return nullptr;
    if (!mrt0 && list.resourceRegistry) (void)list.resourceRegistry->TryPeekByNativeMetadata(resource, meta);
    if (list.gbufferDrawBeforeLeases.size() == list.gbufferDrawBeforeLeases.capacity()) {
        list.gbufferDrawBeforeLeases.reserve(list.gbufferDrawBeforeLeases.size() + 1u);
    }
    auto lease = Probe::TryRecordSelectedGraphicsBefore(*list.cachedDesktopDevice.Get(), *list.desktop.Get(),
        frame, *resource, view.format, subresource, meta.token, shader, writerOp, pso);
    if (!lease) return nullptr;
    lease->rtCount = rtvCount;
    IUnknown* retained = lease.Get();
    list.gbufferDrawBeforeLeases.push_back(std::move(lease));
    return retained;
} catch (...) {
    return nullptr;
}

void CaptureSelectedGraphicsAfter(ScarlettCommandList& list, IUnknown* lease) noexcept
{
    if (!lease || !list.cachedDesktopDevice) return;
    auto& probe = *static_cast<ScarlettPassProbeCapture::ProbeLease*>(lease);
    const auto& before = probe.targets[0];
    auto* resource = before.retainedExposureSource.Get();
    if (!resource || !list.textureStates.IsTracked(resource) ||
        list.textureStates.Lookup(resource, before.subresource) != D3D12_RESOURCE_STATE_RENDER_TARGET) return;
    if (probe.rtCount == 2u) {
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (before.subresource != 0u || resource != list.clearAttachments.color[0].resource.Get() ||
            !list.desktopGfxCache.psoValid ||
            reinterpret_cast<uintptr_t>(list.desktopGfxCache.boundPso) != before.writerPso ||
            !CanCaptureSelectedGraphicsMrt0(list, meta) || meta.token != before.sourceBindingToken) return;
    }
    (void)ScarlettPassProbeCapture::RecordSelectedGraphicsAfter(
        *list.cachedDesktopDevice.Get(), *list.desktop.Get(), probe);
}

void CaptureExposureRtv(
    ScarlettCommandList& list,
    const std::array<uint8_t, 32u>& shader,
    ID3D12PipelineState* pso) noexcept
{
    CaptureExposureRtvImpl(list, shader, pso);
}

} // namespace translated_gfx_detail

using namespace translated_gfx_detail;
using namespace translated_ia;

// Declared in d3d12_xs_internal.h. Clears the current thread's graphics
// root-VA stable cache, releasing every strong resource reference it holds
// (see the lifetime boundary on GraphicsRootVaStableCache). Called from
// the command-list Reset path so retired resources are not kept resident
// by this cache past the recording that stored them.
void ClearCurrentThreadGraphicsRootVaStableCache() noexcept
{
    translated_gfx_detail::g_graphicsRootVaStableCache.Clear();
    translated_gfx_detail::g_graphicsRootVaStableCache.generation =
        translated_gfx_detail::g_graphicsRootVaStableCacheGeneration.load(std::memory_order_relaxed);
}

void BumpGraphicsRootVaStableCacheGeneration() noexcept
{
    translated_gfx_detail::g_graphicsRootVaStableCacheGeneration.fetch_add(1ull, std::memory_order_relaxed);
}

bool ScarlettCommandList::TryRecordTranslatedGraphics(const TranslatedGraphicsCommand& command) noexcept
{
    GetPhaseProfileCounters().graphicsRecordingAttempts.fetch_add(1ull, std::memory_order_relaxed);
    const auto& binding = graphicsRecording.Active();
    if (!graphicsPipelineIdentity || !binding) {
        return false;
    }
    if (desktopGfxCache.cmdList != desktop.Get() ||
        desktopGfxCache.recordingGeneration != recordingGeneration) {
        desktopGfxCache.InvalidateAll();
        desktopGfxCache.cmdList = desktop.Get();
        desktopGfxCache.recordingGeneration = recordingGeneration;
    }
    const auto* const baseOverlay = binding->translatedOverlay.get();
    DemandedGraphicsPipeline target{};
    if (desktopGfxCache.overlayValid &&
        desktopGfxCache.boundTitlePso == graphicsPipelineIdentity &&
        desktopGfxCache.overlayBindingPtr == binding.get() &&
        desktopGfxCache.overlayBasePtr == baseOverlay &&
        (baseOverlay == nullptr || desktopGfxCache.overlayOwner != nullptr) &&
        desktopGfxCache.overlayTopology == topology &&
        ClearAttachmentsMatchOmCache(*this, desktopGfxCache)) {
        if (const auto& slot = binding->translatedOverlay.Slot()) {
            uint64_t curFrame3d = pipeline_binding::CurrentPsoLruFrame3d();
            if (activePassShared) {
                const uint64_t f3d = activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed);
                if (f3d > curFrame3d) {
                    pipeline_binding::ObservePsoLruFrame3d(f3d);
                    curFrame3d = f3d;
                }
            }
            slot->Touch(cache::CurrentPsoLruClockMs(), curFrame3d);
        }
        target = {desktopGfxCache.overlayPso, desktopGfxCache.overlayRoot,
                  static_cast<const cache::TranslatedGraphicsPlan*>(desktopGfxCache.overlayPlan),
                  desktopGfxCache.overlayIsRectList, S_OK,
                  std::static_pointer_cast<const pipeline_binding::GraphicsPipelineRegistry::TranslatedOverlay>(
                      desktopGfxCache.overlayOwner)};
    } else {
        target = ResolveDemandedGraphicsPipeline(*this, *binding);
        if (target.overlayOwner) {
            (void)graphicsRecording.RetainOverlay(target.overlayOwner);
        }
    }
    auto* targetPso = target.pipeline;
    auto* targetRoot = target.root;
    const auto* targetPlan = target.plan;
    const bool rectListExpandedByGs = target.rectListExpandedByGs;
    if (!targetPso || !targetRoot || !targetPlan) {
        if (FAILED(target.failure)) {
            const UINT slot = command.operation == TranslatedGraphicsOperation::DrawIndexed ? 0x68u :
                (command.operation == TranslatedGraphicsOperation::DispatchMesh ? 0x320u : 0x60u);
            RecordFailure("Graphics: demanded PSO unavailable", slot, _ReturnAddress(),
                          target.failure, command.x, command.y, command.z);
        }
        if (desktop) {
            RestoreTextureStates();
        }
        g_translatedGfxNoOverlay.fetch_add(1ull, std::memory_order_relaxed);
        RecordGfxNoOverlayDiag(*binding, graphicsPipelineIdentity, false, static_cast<UINT>(command.operation));
        // A failed demand is a recording failure, never a handled no-op.
        return false;
    }
    const auto skip = [&](TraceKind kind, SkipBucket bucket, const char* reason,
                          UINT64 a = 0, UINT64 b = 0, bool poisonList = false) {
        if (desktop) {
            RestoreTextureStates();
        }
        RecordPreSkip(bucket);
        TraceResult(*this, command, kind, reason, a, b);
        // Returning true drops only this individual draw without poisoning the
        // entire command list; poisonList=true propagates to the fail-closed wrapper.
        return !poisonList && !targetPlan->nativeLayout;
    };
    const auto& plan = *targetPlan;
    const bool mesh = command.operation == TranslatedGraphicsOperation::DispatchMesh;
    {
        UINT64 mismatchFlags = 0ull;
        bool hardApiError = false;
        if (closed) { mismatchFlags |= (1ull << 0u); hardApiError = true; }
        if (FAILED(recordingStatus)) { mismatchFlags |= (1ull << 1u); hardApiError = true; }
        if (lastPipelineWasCompute) mismatchFlags |= (1ull << 2u);
        if (mesh != plan.hasMs) mismatchFlags |= (1ull << 3u);
        if (!desktop) {
            mismatchFlags |= (1ull << 4u);
            hardApiError = true;
        } else {
            D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_BUNDLE;
            if (desktopGfxCache.desktopListTypeValid) {
                listType = desktopGfxCache.cachedDesktopListType;
            } else {
                listType = desktop->GetType();
                desktopGfxCache.cachedDesktopListType = listType;
                desktopGfxCache.desktopListTypeValid = true;
            }
            if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT) {
                mismatchFlags |= (1ull << 4u);
                hardApiError = true;
            }
        }
        if (FAILED(pipeline_binding::detail::ValidateVtableRecording(stream))) {
            mismatchFlags |= (1ull << 5u);
            hardApiError = true;
        }
        if (!binding->titleRoot || binding->titleRoot != lastBoundTitleRoot) mismatchFlags |= (1ull << 6u);
        if (mismatchFlags != 0ull) {
            return skip(TraceKind::Recording, SkipBucket::Recording, "skip=list-or-pso-root-mismatch",
                        mismatchFlags, static_cast<UINT64>(plan.hasMs ? 1u : 0u), hardApiError);
        }
    }
    ID3D12DescriptorHeap* boundViewHeap = nullptr;
    ID3D12DescriptorHeap* boundSamplerHeap = nullptr;
    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (const char* heapFailure = PrepareTranslatedGraphicsHeaps(
            *this, plan, boundViewHeap, boundSamplerHeap, fallbackSamplerHeap)) {
        return skip(TraceKind::Heaps, SkipBucket::Heaps, heapFailure, activeDesktopDescriptorHeapCount);
    }
    TranslatedGraphicsReadyState ready{};
    const char* reason = nullptr;
    const bool readyForDraw = PrepareTranslatedGraphicsState(*this, command, plan, boundViewHeap, ready, &reason);
    if (!readyForDraw) {
        return skip(TraceKind::Publisher, ClassifyProviderSkipBucket(reason),
                    reason ? reason : "skip=publisher-state-unready",
                    clearAttachments.count,
                    static_cast<UINT64>(clearAttachments.depth.format), FAILED(recordingStatus));
    }
    const bool gpuRectList = !mesh && gfx::IsXboxRectListTopology(topology);
    if (!mesh && gpuRectList != rectListExpandedByGs) {
        return skip(TraceKind::Recording, SkipBucket::Topology, "skip=rectlist-pso-topology-mismatch");
    }
    const bool cpuQuadList = !mesh && IsConsoleQuadListTopology(topology);
    if (!mesh && (ready.topology != topology || topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)) {
        return skip(TraceKind::Recording, SkipBucket::Topology, "skip=title-ia-topology-unsupported",
                    static_cast<UINT>(topology), static_cast<UINT>(ready.topology));
    }
    if (cpuQuadList &&
        command.operation != TranslatedGraphicsOperation::DrawInstanced &&
        command.operation != TranslatedGraphicsOperation::DrawIndexed) {
        return skip(TraceKind::Recording, SkipBucket::Topology, "skip=console-poly-indexed-unsupported",
                    static_cast<UINT>(topology), static_cast<UINT>(command.operation));
    }
    TranslatedGraphicsOperation effectiveOp = command.operation;
    UINT effectiveDrawX = command.x;
    UINT effectiveDrawZ = command.z;
    INT effectiveBaseVertex = command.baseVertex;
    NativeGraphicsInputs inputs{};
    if (!mesh) {
        UINT firstVb = 0u;
        UINT vbCount = 0u;
        if (!StageTranslatedVertexBuffers(inputs, *this, plan, GetBuiltinProviderScratch().vbViews, firstVb, vbCount)) {
            return skip(TraceKind::Recording, SkipBucket::IaStage, "skip=builtin-vb-stage-failed");
        }
        if (cpuQuadList) {
            if (command.operation == TranslatedGraphicsOperation::DrawIndexed) {
                if (!TryExpandQuadListIndices(
                        *this, command.x, command.z, command.baseVertex, ready.indexBuffer, effectiveDrawX)) {
                    return skip(TraceKind::Recording, SkipBucket::Topology,
                                "skip=console-poly-indexed-expand-failed",
                                static_cast<UINT>(topology), command.x);
                }
                effectiveDrawZ = 0u;
            } else {
                // Drive non-indexed quads through a synthetic index buffer
                // (0,1,2,0,2,3 per quad) instead of expanding the vertex
                // buffer: expansion renumbers the duplicated vertices, so
                // SV_VertexID would read 012345 rather than the title's
                // 012023. Indexed fetch from the staged vertex buffers
                // preserves both positions and vertex identity.
                D3D12_INDEX_BUFFER_VIEW synthIb{};
                UINT synthIndexCount = 0u;
                INT synthBaseVertex = 0;
                if (!TryBuildSvVertexIdQuadListIndexBuffer(
                        *this, command.x, command.z, synthIb, synthIndexCount, synthBaseVertex)) {
                    return skip(TraceKind::Recording, SkipBucket::Topology,
                                "skip=quadlist-index-generation-failed",
                                static_cast<UINT>(topology), command.x);
                }
                ready.indexBuffer = synthIb;
                effectiveOp = TranslatedGraphicsOperation::DrawIndexed;
                effectiveDrawX = synthIndexCount;
                effectiveDrawZ = 0u;
                effectiveBaseVertex = synthBaseVertex;
            }
            ready.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        }
        ready.firstVertexBufferSlot = firstVb;
        ready.vertexBuffers = vbCount
            ? std::span<const D3D12_VERTEX_BUFFER_VIEW>(GetBuiltinProviderScratch().vbViews.data() + firstVb, vbCount)
            : std::span<const D3D12_VERTEX_BUFFER_VIEW>{};
        if (!cpuQuadList && command.operation == TranslatedGraphicsOperation::DrawIndexed) {
            if (!StageTranslatedIndexBuffer(*this, ready.indexBuffer, &inputs.index)) {
                return skip(TraceKind::Recording, SkipBucket::IaStage, "skip=builtin-ib-stage-failed");
            }
        }
    } else if (cpuQuadList) {
        if (!ready.vertexBuffers.empty()) {
            return skip(TraceKind::Recording, SkipBucket::Topology, "skip=console-poly-external-vb-unsupported",
                        static_cast<UINT>(topology), ready.vertexBuffers.size());
        }
        ready.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }

    TranslatedResolvers resolvers{
        *this,
        ready,
        nullptr,
        plan
    };
    gfx::TranslatedDrawContext ctx{};
    RetainedDrawBindingsMark retainMark{};
    ComPtr<ID3D12GraphicsCommandList6> list6;
    const PreparedDrawContextStatus prepStatus = PrepareTranslatedDrawContextAndRetain(
        *this, resolvers, ready, plan, targetPso, targetRoot,
        boundViewHeap, boundSamplerHeap, fallbackSamplerHeap, gpuRectList,
        ctx, retainMark, mesh ? list6.GetAddressOf() : nullptr);
    if (prepStatus == PreparedDrawContextStatus::StrideInvalid) {
        constexpr UINT64 strideBytes = UINT64{gfx::kStrideDwords} * sizeof(UINT);
        return skip(TraceKind::Strides, SkipBucket::Strides, "skip=published-stride-buffer-invalid",
                    ctx.strideBufferBytes, strideBytes);
    }
    if (prepStatus == PreparedDrawContextStatus::MeshListUnavailable) {
        return skip(TraceKind::Recording, SkipBucket::Recording, "skip=desktop-mesh-command-list-unavailable",
                    0ull, 0ull, /*poisonList=*/true);
    }
    if (prepStatus == PreparedDrawContextStatus::RetentionFailed) {
        return skip(TraceKind::Lifetime, SkipBucket::Lifetime, "skip=resource-retention-failed");
    }

    BindTranslatedOutputAndRasterState(*this, plan);
    if (FAILED(recordingStatus)) {
        (void)FinishUavShadowPostSyncForDraw(desktop.Get(), descriptors.get(), /*recorded=*/false, resolvers);
        return true;
    }
    if (!inputs.Prepare(*this)) {
        (void)FinishUavShadowPostSyncForDraw(desktop.Get(), descriptors.get(), false, resolvers);
        return skip(TraceKind::Recording, SkipBucket::IaStage, "skip=graphics-input-state", 0, 0, true);
    }

    pc_compat::gpu_pass_profiler::NoteScope(
        gpuPassProfileLease.Get(), desktop.Get(),
        mesh ? pc_compat::gpu_pass_profiler::PassKind::GfxMeshSha
             : pc_compat::gpu_pass_profiler::PassKind::GfxDrawSha,
        pc_compat::gpu_pass_profiler::ShaPrefix64(plan.primarySha256.data()));
    IUnknown* selectedDrawProbe = plan.hasPs
        ? CaptureSelectedGraphicsBefore(*this, plan.psSha256, targetPso, recentOpTotal) : nullptr;
    bool recorded = false;
    switch (effectiveOp) {
    case TranslatedGraphicsOperation::DrawIndexed:
        recorded = gfx::TryRecordTranslatedDrawIndexed(ctx, effectiveDrawX, command.y, effectiveDrawZ,
            effectiveBaseVertex, command.startInstance, g_translatedGfxCounters, &reason);
        break;
    case TranslatedGraphicsOperation::DrawInstanced:
        recorded = gfx::TryRecordTranslatedDrawInstanced(ctx, effectiveDrawX, command.y, effectiveDrawZ,
            command.startInstance, g_translatedGfxCounters, &reason);
        break;
    case TranslatedGraphicsOperation::DispatchMesh:
        recorded = gfx::TryRecordTranslatedDispatchMesh(
            list6.Get(), ctx, command.x, command.y, command.z, g_translatedGfxCounters, &reason);
        break;
    }
    if (recorded) {
        CaptureSelectedGraphicsAfter(*this, selectedDrawProbe);
        UINT64 psLo = 0ull;
        if (plan.hasPs) {
            std::memcpy(&psLo, plan.psSha256.data(), sizeof(psLo));
        }
        PushRecentOpTrace(
            mesh ? 5u : 3u,
            plan.primarySha256.data(),
            effectiveDrawX,
            command.y,
            effectiveDrawZ,
            psLo,
            static_cast<UINT8>(plan.featureMask & 0xFFu),
            plan.hasPs ? plan.psSha256.data() : nullptr, targetPso);
        TraceGeometryDrawCoverage(resolvers);
        if (plan.hasPs && ScarlettPassProbeCapture::WantsExposureTarget()) {
            CaptureExposureRtv(*this, plan.psSha256, targetPso);
        }
    }
    (void)FinishUavShadowPostSyncForDraw(desktop.Get(), descriptors.get(), recorded, resolvers);
    EmitMergedPostDrawBarriers(desktop.Get(), recorded, resolvers);
    if (recorded) {
        // Classify this plan once; callees re-read incompleteTableAccess from
        // the current resolvers, so it is never cached in uavAccess.
        const auto uavAccess = gfx::ClassifyGraphicsUavAccess(plan);
        NoteTranslatedGraphicsDecayEffects(
            plan,
            uavAccess.writes.Any(),
            resolvers.recordedUmaUploads,
            resolvers.uavShadowSyncCount > 0u);
        InvalidateIndirectBatchAfterGraphics(*this, plan, resolvers, uavAccess);
        MarkCrossFormatAliasSourcesAfterGfxDraw(*this, plan, resolvers, uavAccess);
    }
    if (!recorded) {
        // Return deferred RT/DS states to COMMON on recording failure.
        RestoreTextureStates();
        desktopGfxCache.InvalidateOmAndOverlay();
        boundDescriptorHeaps.resize(retainMark.heapsBefore);
        RollbackDynamicTableLeases(retainMark.leasesBefore);
        TraceResult(*this, command, TraceKind::Bridge, reason ? reason : "skip=bridge-rejected",
                    resolvers.lastTitleHandle, resolvers.lastTitleVa);
        if (plan.nativeLayout) return false;
        // Drop only this single draw on transient descriptor/VA rejection so the
        // rest of the render pass remains alive.
        return true;
    }

    CommitTranslatedGraphicsDrawSuccess(*this, targetRoot, mesh);
    cmdlist_telemetry::RecordQuadSampleMaskDraw(
        *this, plan, targetPso, command.operation, false, command.caller);
    if (resolvers.recordedUmaUploads) {
        desktopGfxCache.InvalidateOmAndOverlay();
    } else if (desktopGfxCache.omValid &&
               desktopGfxCache.cmdList == desktop.Get() &&
               desktopGfxCache.recordingGeneration == recordingGeneration) {
        desktopGfxCache.overlayBindingPtr = binding.get();
        desktopGfxCache.overlayBasePtr = binding->translatedOverlay.get();
        desktopGfxCache.overlayTopology = topology;
        desktopGfxCache.overlayPso = targetPso;
        desktopGfxCache.overlayRoot = targetRoot;
        desktopGfxCache.overlayPlan = targetPlan;
        desktopGfxCache.overlayIsRectList = rectListExpandedByGs;
        desktopGfxCache.overlayOwner = target.overlayOwner;
        desktopGfxCache.overlayValid = true;
        desktopGfxCache.formatValidatedPlan = targetPlan;
        desktopGfxCache.formatValidated = true;
        if (!desktopGfxCache.bindingsRetained) {
            desktopGfxCache.retainedPlan = targetPlan;
            desktopGfxCache.retainedStrideBuffer = ready.strideBuffer;
            desktopGfxCache.retainedViewHeap = boundViewHeap;
            desktopGfxCache.retainedSamplerHeap = boundSamplerHeap;
            desktopGfxCache.retainedFallbackSamplerHeap = fallbackSamplerHeap;
            desktopGfxCache.retainedTransfersMin = transferResources.size();
            desktopGfxCache.retainedHeapsMin = boundDescriptorHeaps.size();
            desktopGfxCache.bindingsRetained = true;
        }
    }
    if (TraceTranslatedGfxDrawsEnabled()) {
        static std::atomic<UINT64> s_recordedDrawTraceCount{0ull};
        if (s_recordedDrawTraceCount.load(std::memory_order_relaxed) < 16ull) {
            const UINT64 sample = s_recordedDrawTraceCount.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (sample <= 16ull) {
                const DWORD savedErr = GetLastError();
                const auto& rt0Att = clearAttachments.color[0];
                ID3D12Resource* rt0Res = (clearAttachments.count > 0u) ? rt0Att.resource.Get() : nullptr;
                UINT64 rt0W = 0ull;
                UINT rt0H = 0u;
                if (rt0Res) {
                    const auto d = rt0Res->GetDesc();
                    const UINT mip = (rt0Att.mipSlice < 32u) ? rt0Att.mipSlice : 0u;
                    rt0W = (std::max)(UINT64{1}, d.Width >> mip);
                    rt0H = (std::max)(UINT{1}, d.Height >> mip);
                }
                const auto& dsvAtt = clearAttachments.depth;
                ID3D12Resource* dsvRes = dsvAtt.resource.Get();
                D3D12_VIEWPORT vp{};
                if (lastViewportCount > 0u) {
                    vp = lastViewports[0];
                } else if (!viewportStateSet &&
                           rt0W > 0ull && rt0H > 0u) {
                    vp = {0.0f, 0.0f, static_cast<float>(rt0W), static_cast<float>(rt0H), 0.0f, 1.0f};
                }
                D3D12_RECT sc{};
                if (lastScissorCount > 0u) {
                    sc = lastScissors[0];
                } else if (!scissorStateSet &&
                           rt0W > 0ull && rt0H > 0u) {
                    sc = {0, 0, static_cast<LONG>(rt0W), static_cast<LONG>(rt0H)};
                }
                UINT64 firstTitleHandle = 0ull;
                UINT firstResolvedIdx = 0u;
                UINT firstTableCount = 0u;
                if (resolvers.cachedTableCount > 0u) {
                    firstTitleHandle = resolvers.cachedTables[0].titleHandle;
                    firstResolvedIdx = resolvers.cachedTables[0].resolved.heapIndex;
                    firstTableCount = resolvers.cachedTables[0].tableCount;
                }
                char line[512]{};
                std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][translated-gfx-draw] #%llu op=%u topo=%u->%u args=(%u,%u,%u) "
                    "rt0=(%p,%u,%llux%u) dsv=(%p,%u) vp=(%.1f,%.1f,%.1f,%.1f) "
                    "sc=(%ld,%ld,%ld,%ld) vbCount=%zu firstTable=(0x%llX,%u,%u) pso=%02X%02X%02X%02X",
                    static_cast<unsigned long long>(sample),
                    static_cast<UINT>(command.operation),
                    static_cast<UINT>(topology),
                    static_cast<UINT>(ready.topology),
                    mesh ? command.x : effectiveDrawX,
                    command.y,
                    mesh ? command.z : effectiveDrawZ,
                    static_cast<const void*>(rt0Res),
                    static_cast<UINT>(rt0Res ? rt0Att.format : DXGI_FORMAT_UNKNOWN),
                    static_cast<unsigned long long>(rt0W),
                    rt0H,
                    static_cast<const void*>(dsvRes),
                    static_cast<UINT>(dsvRes ? dsvAtt.format : DXGI_FORMAT_UNKNOWN),
                    static_cast<double>(vp.TopLeftX),
                    static_cast<double>(vp.TopLeftY),
                    static_cast<double>(vp.Width),
                    static_cast<double>(vp.Height),
                    sc.left, sc.top, sc.right, sc.bottom,
                    ready.vertexBuffers.size(),
                    static_cast<unsigned long long>(firstTitleHandle),
                    firstResolvedIdx,
                    firstTableCount,
                    static_cast<UINT>(plan.primarySha256[0]),
                    static_cast<UINT>(plan.primarySha256[1]),
                    static_cast<UINT>(plan.primarySha256[2]),
                    static_cast<UINT>(plan.primarySha256[3]));
                OutputDebugStringA(line);
                SetLastError(savedErr);
            }
        }
    }
    return true;
}

void STDMETHODCALLTYPE ScarlettCommandList::DrawIndexedInstancedX(
    ScarlettCommandList* self, UINT indexCount, UINT instanceCount,
    UINT startIndex, INT baseVertex, UINT startInstance, void* caller)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("DrawIndexedInstancedX", 0x68, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, indexCount, instanceCount);
        return;
    }
    // An empty draw has no shader invocations or resource accesses.
    if (!indexCount || !instanceCount) return;
    if (self->TryRecordTranslatedGraphics(
            {TranslatedGraphicsOperation::DrawIndexed, indexCount, instanceCount,
             startIndex, baseVertex, startInstance, caller})) {
        return;
    }
    if (SUCCEEDED(self->recordingStatus)) {
        self->RecordFailure("DrawIndexedInstancedX: recording rejected", 0x68, _ReturnAddress(),
                            E_NOTIMPL, indexCount, instanceCount);
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::DrawInstancedX(
    ScarlettCommandList* self, UINT vertexCount, UINT instanceCount,
    UINT startVertex, UINT startInstance, void* caller)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("DrawInstancedX", 0x60, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            vertexCount, instanceCount);
        return;
    }
    if (!vertexCount || !instanceCount) return;
    if (self->TryRecordTranslatedGraphics(
            {TranslatedGraphicsOperation::DrawInstanced, vertexCount, instanceCount,
             startVertex, 0, startInstance, caller})) {
        return;
    }
    if (SUCCEEDED(self->recordingStatus)) {
        self->RecordFailure("DrawInstancedX: recording rejected", 0x60, _ReturnAddress(),
                            E_NOTIMPL, vertexCount, instanceCount);
    }
}

} // namespace pc_compat::d3d12_internal
