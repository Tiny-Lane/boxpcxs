#include "d3d12_xs_internal.h"
#include "translated_gfx/translated_gfx_internal.h"
#include "binding/binding_internal.h"
#include "binding/uav_shadow_copy.h"
#include "binding/root_buffer_range.h"
#include "binding/translated_ia.h"
#include "uma/uma_buffer_refresh.h"
#include "uma/uma_native_root_cbv.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_sync_diagnostics.h"
#include "../translated/graphics_resource_access.h"
#include "../translated/translated_pipeline_library.h"
#include "../translated/translated_runtime_helpers.h"

#include <chrono>
#include <cstdio>

namespace pc_compat::d3d12_internal {
namespace {

namespace gfx = pc_compat::translated_gfx;
namespace cache = pc_compat::translated_shader_cache;

} // namespace

namespace translated_gfx_detail {
namespace {

void WaitForDemandedGraphicsOverlay(
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding,
    bool indirectDemand) noexcept
{
    const auto& slot = binding.translatedOverlay.Slot();
    if (!slot || slot->LoadRaw() || !slot->HasPendingCompilation()) {
        return;
    }
    const bool screenPriority = slot->IsScreenPassPriority();
    // Bound individual demand and the total shared wait time for the frame.
    constexpr uint32_t waitMs = cache::kCriticalPsoDemandTimeoutMs;
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::milliseconds(waitMs);
    sync_diag::Note(sync_diag::GfxWaitBegin, sync_diag::Ptr(slot.get()), waitMs,
        screenPriority, indirectDemand);
    while (!slot->LoadRaw() && slot->HasPendingCompilation()) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
            break;
        }
        // A retryable completion wakes waiters. Only the slot can claim a new
        // attempt; other recording threads keep waiting on that same request.
        slot->PromotePendingCompile();
        (void)slot->TriggerLazyCompile();
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) {
            break;
        }
        // Share the same ledger as worker waits. A demand is still promoted
        // above even when this frame cannot wait for it.
        const auto wantMs = (std::min)(left, static_cast<decltype(left)>(cache::kPsoDemandPollMs));
        cache::GraphicsPsoWaitSlice slice(screenPriority, static_cast<uint64_t>(wantMs) * 1000ull);
        if (slice.GrantedUs() == 0ull) {
            break;
        }
        (void)slot->WaitForPendingOverlay(static_cast<uint32_t>((slice.GrantedUs() + 999ull) / 1000ull));
    }
    sync_diag::Note(sync_diag::GfxWaitEnd, sync_diag::Ptr(slot.get()),
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count()),
        slot->LoadRaw() != nullptr, static_cast<uint32_t>(slot->LastLazyCompileHr()));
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

void AppendUniqueGfxAliasResource(
    ID3D12Resource* res,
    ID3D12Resource** outArr,
    UINT maxCount,
    UINT& ioCount) noexcept
{
    if (!res || !outArr || ioCount >= maxCount) {
        return;
    }
    for (UINT i = 0u; i < ioCount; ++i) {
        if (outArr[i] == res) {
            return;
        }
    }
    outArr[ioCount++] = res;
}

void ScanGfxTableForAliasTwinsAndSources(
    const ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    ID3D12Resource** outBoundTwins,
    UINT maxBoundTwins,
    UINT& ioBoundTwinCount,
    ID3D12Resource** outWrittenSources,
    UINT maxWrittenSources,
    UINT& ioWrittenSourceCount) noexcept
{
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!list.descriptors || !list.descriptors->CpuCopyMirrorEnabled() ||
        !reg.HasActiveTwins() || titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT kMaxScanTokens = 4096u;
    constexpr UINT kChunkTokens = 64u;
    const UINT scanLimit = (std::min)(tableCount, kMaxScanTokens);
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
    UINT zeroRun = 0u;
    for (UINT offset = 0u; offset < scanLimit; offset += kChunkTokens) {
        const UINT chunkCount = (std::min)(kChunkTokens, scanLimit - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!FastSehCopyCurrentProcessMemory(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            break;
        }
        bool stopped = false;
        for (UINT i = 0u; i < chunkCount; ++i) {
            const auto& tok = chunk[i];
            uint64_t q[4]{};
            std::memcpy(q, &tok, sizeof(q));
            if ((q[0] | q[1] | q[2] | q[3]) == 0ull) {
                ++zeroRun;
                if (scanLimit > 256u && (offset + i + 1u) >= 256u && zeroRun >= 256u) {
                    stopped = true;
                    break;
                }
                continue;
            }
            zeroRun = 0u;
            if (tok.magic != Bridge::kCpuMirrorTokenMagic) {
                continue;
            }
            const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
            if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) {
                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                ComPtr<ID3D12Resource> res;
                list.descriptors->InspectCpuMirrorSrv(tok, srvDesc, res);
                if (res && reg.MayBeTrackedTwin(res.Get()) && reg.IsTrackedTwin(res.Get())) {
                    AppendUniqueGfxAliasResource(res.Get(), outBoundTwins, maxBoundTwins, ioBoundTwinCount);
                }
            } else if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav) {
                Bridge::CpuMirrorToken effectiveTok = tok;
                ComPtr<ID3D12Resource> uavRes;
                if (Bridge::IsPendingRawToken(tok)) {
                    Bridge::PendingRawMaterializeResult matRes{};
                    if (list.descriptors->ResolvePendingRawTokenForExternal(tok, effectiveTok, &matRes) &&
                        matRes.ok && !matRes.isNull && matRes.resource) {
                        uavRes = std::move(matRes.resource);
                    }
                } else {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
                    list.descriptors->InspectCpuMirrorUav(tok, uavDesc, uavRes);
                }
                if (uavRes && reg.MayBeTrackedSource(uavRes.Get()) && reg.IsTrackedSource(uavRes.Get())) {
                    AppendUniqueGfxAliasResource(
                        uavRes.Get(), outWrittenSources, maxWrittenSources, ioWrittenSourceCount);
                }
            }
        }
        if (stopped) {
            break;
        }
    }
}

void RecordUavShadowPreSyncEntries(
    TranslatedResolvers& state,
    const pc_compat::ScarlettDescriptorBridge::UavShadowEntry* shadows,
    size_t shadowCount) noexcept
{
    if (!shadows || shadowCount == 0u || !state.list.desktop || !state.list.descriptors) {
        return;
    }
    ID3D12GraphicsCommandList* const desktop = state.list.desktop.Get();
    if (desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return;
    }
    for (size_t idx = 0u; idx < shadowCount; ++idx) {
        const auto& entry = shadows[idx];
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            continue;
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
        if (dup || state.uavShadowSyncCount >= state.uavShadowSynced.size()) {
            continue;
        }
        D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_COMMON;
        bool foundActiveState = false;
        for (UINT b = 0u; b < state.activePostBarrierCount; ++b) {
            if (state.activePostBarriers[b].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                state.activePostBarriers[b].Transition.pResource == srcRes) {
                srcState = state.activePostBarriers[b].Transition.StateBefore;
                foundActiveState = true;
                break;
            }
        }
        const auto shadowDesc = shadowRes->GetDesc();
        const bool isBufShadow = shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        UINT64 bufferCopyBytes = 0ull;
        if (isBufShadow) {
            const auto srcDesc = srcRes->GetDesc();
            if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                entry.srcByteOffset >= srcDesc.Width) {
                continue;
            }
            bufferCopyBytes = (std::min)(shadowDesc.Width, srcDesc.Width - entry.srcByteOffset);
            if (entry.copyByteSize != 0ull) {
                bufferCopyBytes = (std::min)(bufferCopyBytes, entry.copyByteSize);
            }
            D3D12_HEAP_PROPERTIES heapProps{};
            const bool gotHeap = SUCCEEDED(srcRes->GetHeapProperties(&heapProps, nullptr));
            const bool uploadHeap = gotHeap && (heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
                                                heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
            if (bufferCopyBytes == 0ull || (!entry.readOnly && uploadHeap) ||
                (gotHeap && heapProps.Type == D3D12_HEAP_TYPE_READBACK) ||
                !RetainResource(state.list, srcRes) || !RetainResource(state.list, shadowRes)) {
                continue;
            }
            if (state.list.resourceRegistry) {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata srcMeta{};
                if (state.list.resourceRegistry->TryPeekByNativeMetadata(srcRes, srcMeta) &&
                    srcMeta.baseAddress != 0ull && srcMeta.backingBytes != 0ull) {
                    const UINT64 refreshLen = entry.srcByteOffset < srcMeta.backingBytes
                        ? (std::min)(bufferCopyBytes, srcMeta.backingBytes - entry.srcByteOffset)
                        : 0ull;
                    // The range refresher separates CPU-owned bytes from
                    // tracked GPU writes and GPU-only streaming pages. A
                    // whole-span rejection would leave CPU-owned bytes stale.
                    constexpr UINT64 kGiantSharedPoolBytes = 64ull * 1024ull * 1024ull;
                    const bool mayHaveUntrackedGpuWrites = !entry.readOnly &&
                        (state.list.slotMemoryUsedInList || srcMeta.backingBytes >= kGiantSharedPoolBytes);
                    if (refreshLen != 0ull && !mayHaveUntrackedGpuWrites &&
                        entry.srcByteOffset <= UINT64_MAX - srcMeta.baseAddress) {
                        ComPtr<ID3D12Device> devHold;
                        (void)RefreshUmaBufferRange(
                            MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
                            srcRes, srcMeta.baseAddress, srcMeta.backingBytes,
                            entry.srcByteOffset, refreshLen);
                    }
                }
            }
            srcState = uploadHeap ? D3D12_RESOURCE_STATE_GENERIC_READ
                                  : state.list.computeRecording.UmaPoolStateBeforeCopy(srcRes);
        } else if (!foundActiveState) {
            srcState = TranslatedOutputBarrierTracker::Instance().LookupState(desktop, srcRes);
        }
        constexpr auto graphicsSrvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const D3D12_RESOURCE_STATES bufferUseState = entry.readOnly
            ? graphicsSrvState
            : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (isBufShadow) {
            // Transition directly from COPY_DEST to shader use after the copy.
            binding_common::RecordBufferShadowCopy(desktop, entry, srcState, bufferUseState, bufferCopyBytes, false);
        }
        if (isBufShadow || state.list.descriptors->RecordUavShadowPreSync(
                desktop, entry, srcState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &state.list.transferResources)) {
            state.uavShadowSynced[state.uavShadowSyncCount++] =
                TranslatedResolvers::SyncedUavShadow{
                    entry, srcState, bufferUseState, bufferCopyBytes};
            if (!entry.readOnly &&
                pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MayBeTrackedSource(srcRes)) {
                AppendUniqueGfxAliasResource(
                    srcRes,
                    state.aliasTwinWrittenSources.data(),
                    static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                    state.aliasTwinWrittenSourceCount);
            }
        }
    }
}

void RecordUavShadowPreSyncForLease(
    TranslatedResolvers& state,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease) noexcept
{
    if (!lease || lease->UavShadows().empty()) {
        return;
    }
    RecordUavShadowPreSyncEntries(state, lease->UavShadows().data(), lease->UavShadows().size());
}

void RecordUavShadowPreSyncForDirectTable(
    TranslatedResolvers& state,
    UINT64 titleHandle,
    UINT tableCount) noexcept
{
    if (!state.list.descriptors || titleHandle == 0ull || tableCount == 0u) {
        return;
    }
    thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_directShadows;
    if (state.list.descriptors->CollectUavShadowsForGpuRange(
            D3D12_GPU_DESCRIPTOR_HANDLE{titleHandle}, tableCount, s_directShadows) > 0u) {
        RecordUavShadowPreSyncEntries(state, s_directShadows.data(), s_directShadows.size());
    }
}

thread_local bool g_lastRootVaRecordedGpuCopy = false;

bool DefaultResolveGraphicsRootVa(
    void* context, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type,
    scarlett_compute::ResolvedRootGpuVa& out) noexcept
try
{
    out = {};
    auto* list = static_cast<ScarlettCommandList*>(context);
    if (!list || titleVa < 0x10000ull) {
        return false;
    }
    const UINT64 minBytes = (type == D3D12_ROOT_PARAMETER_TYPE_CBV)
        ? static_cast<UINT64>(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
        : sizeof(UINT);
    if (list->resourceRegistry) {
        pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
        opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        opts.includeProxy = true;
        opts.includeNative = true;
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
        if (list->resourceRegistry->ResolveAny(titleVa, entry, opts)) {
            if (!entry.native && entry.proxy &&
                entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (ID3D12Resource* materialized = pc_compat::ScarlettResource::Unwrap(entry.proxy.Get())) {
                    entry.native = materialized;
                    entry.desc = materialized->GetDesc();
                }
            }
        }
        if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            D3D12_RESOURCE_DESC resolvedDesc = entry.desc;
            if (resolvedDesc.Width == 0ull) {
                resolvedDesc = entry.native->GetDesc();
            }
            const UINT64 remaining = binding_common::RootBufferRemaining(
                resolvedDesc, entry.offset, entry.backingBytes);
            if (binding_common::CanBindRootBuffer(type, resolvedDesc, entry.offset, entry.backingBytes, minBytes)) {
                const UINT64 effectiveWidth = entry.offset + remaining;
                const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = entry.native->GetGPUVirtualAddress();
                const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = baseGpu + entry.offset;
                if (baseGpu && gpuVa >= baseGpu && (gpuVa % minBytes) == 0ull) {
                    out.resource = entry.native;
                    out.gpuVirtualAddress = gpuVa;
                    out.remainingBytes = remaining;
                    out.desc = resolvedDesc;
                    out.isUmaPoolBacked = false;
                    if (type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                        ComPtr<ID3D12Device> devHold;
                        if (!TryStageNativeRootCbv(
                                ResolveDesktopDevice(*list, devHold), titleVa, type, out)) {
                            constexpr UINT64 kMaxCbvBytes =
                                UINT64{D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT} * 4ull * sizeof(UINT32);
                            const UINT64 refreshBytes = (std::min)(out.remainingBytes, kMaxCbvBytes);
                            (void)RefreshRegisteredUmaBufferAtVa(
                                MakeTranslatedBufRefreshCtx(*list, devHold, &g_lastRootVaRecordedGpuCopy),
                                entry.native.Get(), titleVa, refreshBytes);
                        }
                    } else if (type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                        ComPtr<ID3D12Device> devHold;
                        (void)RefreshRegisteredUmaBufferAtVa(
                            MakeTranslatedBufRefreshCtx(*list, devHold, &g_lastRootVaRecordedGpuCopy),
                            entry.native.Get(), titleVa, out.remainingBytes);
                    } else if (type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                        ComPtr<ID3D12Device> devHold;
                        (void)RefreshRegisteredUmaBufferAtVa(
                            MakeTranslatedBufRefreshCtx(*list, devHold, &g_lastRootVaRecordedGpuCopy),
                            entry.native.Get(), titleVa, out.remainingBytes);
                        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                            entry.native.Get(), entry.offset, effectiveWidth);
                    }
                    return true;
                }
            }
        }
    }
    if (list->computeRegistry) {
        ComPtr<ID3D12Device> devHold;
        if (ID3D12Device* dev = ResolveDesktopDevice(*list, devHold)) {
            if (list->computeRegistry->UmaRootBuffers().Resolve(dev, titleVa, type, out)) {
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
    if ((stage.featureMask & (cache::kFeatDirectHeap |
                              cache::kFeatRootIndexedViews |
                              cache::kFeatRootDescriptors |
                              cache::kFeatSlotMemory)) != 0u) {
        return true;
    }
    if (!stage.tableSpans.empty()) {
        return true;
    }
    for (const auto& entry : stage.userData) {
        if (entry.rootKind == cache::kRootKindTable ||
            entry.rootKind == cache::kRootKindDescriptor) {
            return true;
        }
    }
    for (const auto& rd : plan.rootDescriptors) {
        if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            return true;
        }
    }
    return false;
}

const pipeline_binding::GraphicsPipelineRegistry::TranslatedOverlay* SelectTranslatedOverlay(
    const ScarlettCommandList& list,
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding) noexcept
{
    using Registry = pipeline_binding::GraphicsPipelineRegistry;
    const auto* overlay = binding.translatedOverlay.get();
    const auto& slot = binding.translatedOverlay.Slot();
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
                const UINT sc = att.resource->GetDesc().SampleDesc.Count;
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
            const UINT sc = list.clearAttachments.depth.resource->GetDesc().SampleDesc.Count;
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
    if (wantRectList) {
        if (overlay->isRectListVariant && !mismatch) {
            return overlay;
        }
        return slot->ResolveRectListVariant(overlay, mismatch ? &sig : nullptr);
    }
    if (mismatch) {
        if (const auto* variant = slot->ResolveTargetVariant(overlay, sig)) {
            return variant;
        }
    }
    return overlay;
}

struct AliasTwinGfxStateLookupCtx {
    ID3D12GraphicsCommandList* desktop = nullptr;
    const D3D12_RESOURCE_BARRIER* postBarriers = nullptr;
    UINT postBarrierCount = 0u;
};

D3D12_RESOURCE_STATES LookupAliasTwinSourceStateForGfx(void* rawCtx, ID3D12Resource* res) noexcept
{
    const auto* ctx = static_cast<const AliasTwinGfxStateLookupCtx*>(rawCtx);
    if (!ctx || !res) {
        return D3D12_RESOURCE_STATE_COMMON;
    }
    for (UINT b = 0u; b < ctx->postBarrierCount; ++b) {
        if (ctx->postBarriers[b].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
            ctx->postBarriers[b].Transition.pResource == res) {
            return ctx->postBarriers[b].Transition.StateBefore;
        }
    }
    return TranslatedOutputBarrierTracker::Instance().LookupState(ctx->desktop, res);
}

void SyncBoundCrossFormatAliasTwinsForGfxDraw(
    TranslatedResolvers& state,
    ID3D12Resource* const* boundTwins,
    UINT boundTwinCount) noexcept
{
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!boundTwins || boundTwinCount == 0u || !reg.HasActiveTwins() || !state.list.desktop) {
        return;
    }
    auto& list = state.list;
    const auto& plan = state.plan;
    std::array<ID3D12Resource*, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u> excluded{};
    UINT excludedCount = 0u;
    const UINT bindRtvCount = (std::min)(
        (std::min)(list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)),
        EffectivePlanRtvCount(plan));
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN && list.clearAttachments.color[i].resource) {
            excluded[excludedCount++] = list.clearAttachments.color[i].resource.Get();
        }
    }
    if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN && list.clearAttachments.depth.resource) {
        excluded[excludedCount++] = list.clearAttachments.depth.resource.Get();
    }
    AliasTwinGfxStateLookupCtx lookupCtx{
        list.desktop.Get(), state.activePostBarriers, state.activePostBarrierCount};
    const UINT copied = reg.SyncBoundTwins(
        list.cachedDesktopDevice.Get(),
        list.desktop.Get(),
        list.recordingGeneration,
        boundTwins,
        boundTwinCount,
        &list.transferResources,
        excluded.data(),
        excludedCount,
        &LookupAliasTwinSourceStateForGfx,
        &lookupCtx);
    if (copied > 0u) {
        state.recordedUmaUploads = true;
    }
}

} // namespace

bool FinishUavShadowPostSyncForDraw(
    ID3D12GraphicsCommandList* desktop,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    bool recorded,
    TranslatedResolvers& resolvers) noexcept
{
    resolvers.activePostBarriers = nullptr;
    resolvers.activePostBarrierCount = 0u;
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
                    copiedBack = true;
                } else {
                    bufferRestores[restoreCount++] = translated_detail::MakeTransitionBarrier(
                        entry.shadowResource.Get(), item.bufferShadowUseState, D3D12_RESOURCE_STATE_COMMON);
                }
            } else if (recorded && !entry.readOnly &&
                       descriptors->RecordUavShadowPostSync(
                           desktop, entry, item.sourceState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                           &resolvers.list.transferResources, &anyDepthBlitClobbered)) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(source);
                copiedBack = true;
            }
        }
        if (restoreCount != 0u) {
            desktop->ResourceBarrier(restoreCount, bufferRestores.data());
        }
        if (anyDepthBlitClobbered) {
            resolvers.list.RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            // The restore uses title state, which can differ from the translated
            // attachment subset and sanitized raster state cached for this draw.
            GetTranslatedGfxBindFilterCache().InvalidateStreak(&resolvers.list);
        }
    }
    resolvers.uavShadowSyncCount = 0u;
    return copiedBack;
}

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
    const uint64_t halfViewSig = pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots);
    UINT tableCount = 0u;
    bool isUnboundedOrDefault = false;
    UINT shaderCount = 0u;
    bool hasShaderCbv = false;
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
            // A shared handle needs the union of the ranges read by the active
            // stages. Unused root parameters must not enlarge that snapshot.
            const auto span = stage.TableSpan(entry.slot);
            if (span.descriptors != 0u) {
                shaderCount = (std::max)(shaderCount, span.descriptors);
                hasShaderCbv |= span.hasCbv;
                continue;
            }
            bool estimatedUnbounded = true;
            constexpr UINT kDefaultTableCount = 64u;
            const auto* titleRootEntry = ResolveTitleRootEntryLazy(state);
            if (titleRootEntry) {
                hasShaderCbv |= titleRootEntry->TableHasCbvRange(entry.slot);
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
    if (tableCount == 0u && shaderCount == 0u) {
        tableCount = 64u;
        isUnboundedOrDefault = true;
    }
    if (hasHalfViews) {
        shaderCount = (std::max)(shaderCount, halfMinSpan);
    }
    tableCount = (std::max)(tableCount, shaderCount);
    for (UINT i = 0u; i < state.cachedTableCount; ++i) {
        if (state.cachedTables[i].titleHandle == titleHandle &&
            state.cachedTables[i].tableCount == tableCount &&
            state.cachedTables[i].halfViewSig == halfViewSig) {
            out = state.cachedTables[i].resolved;
            return true;
        }
    }
    bool hasTokenDigest = false;
    bool allTokensMirrored = false;
    bool readOnlyCrossListSafe = false;
    uint64_t tokenDigestLo = 0ull;
    uint64_t tokenDigestHi = 0ull;
    UINT populatedEnd = 0u;
    bool scanCompletedNoCbv = false;
    bool scanFoundCbvToken = false;
    const uint64_t curBridgeEpoch = state.list.descriptors->DirectMirrorCacheEpoch();
    const uint64_t curHeapGen = pc_compat::descriptor_bridge_detail::HeapGeneration();
    if (state.list.descriptors->CpuCopyMirrorEnabled() && tableCount <= 4096u) {
        hasTokenDigest = HashCpuMirrorTableTokens(
            titleHandle, tableCount, tokenDigestLo, tokenDigestHi,
            allTokensMirrored, readOnlyCrossListSafe,
            &populatedEnd, &scanCompletedNoCbv, &scanFoundCbvToken);
        if (hasTokenDigest) {
            if (auto* cached = GetTranslatedTableLeaseListCache().Find(
                    &state.list, state.list.recordingGeneration, state.list.cpuCopyMutationEpoch,
                    titleHandle, tableCount, curBridgeEpoch, curHeapGen, halfViewSig)) {
                if (cached->digestLo == tokenDigestLo &&
                    cached->digestHi == tokenDigestHi) {
                    const bool directHit = cached->isDirectVisible;
                    const bool leaseHit = !cached->isDirectVisible &&
                        state.list.dynamicTableLeasesGeneration == state.list.recordingGeneration &&
                        cached->leaseIndex < state.list.dynamicTableLeases.size() &&
                        state.list.dynamicTableLeases[cached->leaseIndex].Get() == cached->leasePtr;
                    const bool halfValid = !hasHalfViews ||
                        (!cached->resolved.isSampler &&
                         cached->resolved.resolvedSpan >= halfMinSpan);
                    if ((directHit || leaseHit) && halfValid) {
                        out = cached->resolved;
                        if (directHit && !out.isSampler && state.list.descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                            (void)state.list.descriptors->EnsureGpuRangeMaterialized(titleHandle, tableCount);
                        }
                        if (!out.isSampler && !cached->umaBuffersRefreshed) {
                            ComPtr<ID3D12Device> devHold;
                            (void)RefreshTranslatedTableUmaBuffers(
                                MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
                                state.list.descriptors.get(), titleHandle, tableCount);
                        }
                        if (!out.isSampler) {
                            const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
                            if (aliasReg.HasActiveTwins()) {
                                const UINT64 curAliasSeq = aliasReg.CreationEpoch();
                                if (cached->aliasTwinCreateSeq != curAliasSeq) {
                                    cached->boundAliasTwinCount = 0u;
                                    cached->writtenAliasSourceCount = 0u;
                                    ScanGfxTableForAliasTwinsAndSources(
                                        state.list, titleHandle, tableCount,
                                        cached->boundAliasTwins.data(),
                                        static_cast<UINT>(cached->boundAliasTwins.size()),
                                        cached->boundAliasTwinCount,
                                        cached->writtenAliasSources.data(),
                                        static_cast<UINT>(cached->writtenAliasSources.size()),
                                        cached->writtenAliasSourceCount);
                                    cached->aliasTwinCreateSeq = curAliasSeq;
                                }
                                if (cached->boundAliasTwinCount > 0u) {
                                    SyncBoundCrossFormatAliasTwinsForGfxDraw(
                                        state, cached->boundAliasTwins.data(), cached->boundAliasTwinCount);
                                }
                                for (UINT si = 0u; si < cached->writtenAliasSourceCount; ++si) {
                                    AppendUniqueGfxAliasResource(
                                        cached->writtenAliasSources[si],
                                        state.aliasTwinWrittenSources.data(),
                                        static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                                        state.aliasTwinWrittenSourceCount);
                                }
                            }
                        }
                        if (state.cachedTableCount < state.cachedTables.size()) {
                            TranslatedResolvers::CachedTable ct{};
                            ct.titleHandle = titleHandle;
                            ct.tableCount = tableCount;
                            ct.resolved = out;
                            ct.halfViewSig = halfViewSig;
                            state.cachedTables[state.cachedTableCount++] = ct;
                        }
                        const auto* const hitLease =
                            leaseHit ? state.list.dynamicTableLeases[cached->leaseIndex].Get() : nullptr;
                        if (hitLease && !hitLease->UavShadows().empty()) {
                            RecordUavShadowPreSyncForLease(state, hitLease);
                        } else if (!hitLease && !out.isSampler) {
                            RecordUavShadowPreSyncForDirectTable(state, titleHandle, tableCount);
                        }
                        return true;
                    }
                }
            }
            if (readOnlyCrossListSafe &&
                tableCount <= SharedReadOnlyTableLeaseCache::kMaxCachedTableCount) {
                ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> sharedLease;
                gfx::ResolvedGraphicsTable sharedResolved{};
                const UINT64 curFrame = CurrentTranslatedFrameIndex(state.list);
                if (SharedReadOnlyTableLeaseCache::Instance().Lookup(
                        state.list.descriptors.get(), titleHandle, tableCount,
                        tokenDigestLo, tokenDigestHi, curBridgeEpoch, curHeapGen,
                        curFrame, sharedResolved, sharedLease, halfViewSig) &&
                    sharedLease &&
                    (!hasHalfViews ||
                     (!sharedResolved.isSampler && sharedLease->Count() >= halfMinSpan))) {
                    out = sharedResolved;
                    if (out.resolvedSpan == 0u) {
                        out.resolvedSpan = sharedLease->Count();
                    }
                    if (!out.isSampler) {
                        SyncTranslatedTableUmaTextures(
                            state.list, titleHandle, tableCount, state.recordedUmaUploads);
                        ComPtr<ID3D12Device> devHold;
                        (void)RefreshTranslatedTableUmaBuffers(
                            MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
                            state.list.descriptors.get(), titleHandle, tableCount);
                    }
                    UINT64 sharedAliasSeq = 0ull;
                    std::array<ID3D12Resource*, 8u> sharedBoundTwins{};
                    UINT sharedBoundTwinCount = 0u;
                    std::array<ID3D12Resource*, 8u> sharedWrittenSources{};
                    UINT sharedWrittenSourceCount = 0u;
                    if (!out.isSampler) {
                        const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
                        if (aliasReg.HasActiveTwins()) {
                            sharedAliasSeq = aliasReg.CreationEpoch();
                            ScanGfxTableForAliasTwinsAndSources(
                                state.list, titleHandle, tableCount,
                                sharedBoundTwins.data(), static_cast<UINT>(sharedBoundTwins.size()),
                                sharedBoundTwinCount,
                                sharedWrittenSources.data(), static_cast<UINT>(sharedWrittenSources.size()),
                                sharedWrittenSourceCount);
                            if (sharedBoundTwinCount > 0u) {
                                SyncBoundCrossFormatAliasTwinsForGfxDraw(
                                    state, sharedBoundTwins.data(), sharedBoundTwinCount);
                            }
                            for (UINT si = 0u; si < sharedWrittenSourceCount; ++si) {
                                AppendUniqueGfxAliasResource(
                                    sharedWrittenSources[si],
                                    state.aliasTwinWrittenSources.data(),
                                    static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                                    state.aliasTwinWrittenSourceCount);
                            }
                        }
                    }
                    state.list.PrepareDynamicTableLeases();
                    const size_t leaseIndex = state.list.dynamicTableLeases.size();
                    const auto* const leaseRaw = sharedLease.Get();
                    state.list.dynamicTableLeases.push_back(std::move(sharedLease));
                    if (leaseRaw && !leaseRaw->UavShadows().empty()) {
                        RecordUavShadowPreSyncForLease(state, leaseRaw);
                    }
                    if (state.cachedTableCount < state.cachedTables.size()) {
                        state.cachedTables[state.cachedTableCount++] =
                            TranslatedResolvers::CachedTable{
                                titleHandle, tableCount, out,
                                true, false, true, true,
                                tokenDigestLo, tokenDigestHi, leaseIndex, leaseRaw,
                                !out.isSampler,
                                sharedAliasSeq, sharedBoundTwinCount, sharedBoundTwins,
                                sharedWrittenSourceCount, sharedWrittenSources,
                                curBridgeEpoch, curHeapGen, halfViewSig};
                    }
                    return true;
                }
            }
        }
    }
    D3D12_GPU_DESCRIPTOR_HANDLE native{};
    D3D12_DESCRIPTOR_HEAP_TYPE type{};
    ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
    UINT resolvedCount = tableCount;
    const bool effectiveRequireCbvSnapshot =
        (hasShaderCbv || scanFoundCbvToken) && !scanCompletedNoCbv;
    const bool reqFullSpan = hasHalfViews || (!isUnboundedOrDefault && tableCount <= 4096u);
    state.lastTableResolveHr = S_OK;
    HRESULT resolveHr = state.list.descriptors->ResolveGpuTableForTranslated(
        titleHandle, resolvedCount, native, &out.heap, &out.heapIndex, &type, &lease,
        reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
    if (resolveHr == E_OUTOFMEMORY) {
        lease.Reset();
        pc_compat::scarlett_compute::NotifyBridgeLeaseOom(state.list.descriptors.get());
        resolveHr = state.list.descriptors->ResolveGpuTableForTranslated(
            titleHandle, resolvedCount, native, &out.heap, &out.heapIndex, &type, &lease,
            reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
    }
    if (shaderCount == 0u) {
        if (FAILED(resolveHr) && reqFullSpan &&
            (resolveHr == E_OUTOFMEMORY || resolveHr == E_INVALIDARG)) {
            resolveHr = state.list.descriptors->ResolveGpuTableForTranslated(
                titleHandle, resolvedCount, native, &out.heap, &out.heapIndex, &type, &lease,
                false, effectiveRequireCbvSnapshot, halfViewRelSlots);
        }
        if (resolveHr == E_OUTOFMEMORY && populatedEnd == 0u &&
            state.list.descriptors->CpuCopyMirrorEnabled() && tableCount > 4096u) {
            uint64_t probeLo = 0ull;
            uint64_t probeHi = 0ull;
            bool probeAll = false;
            bool probeRo = false;
            (void)HashCpuMirrorTableTokens(
                titleHandle, 256u, probeLo, probeHi, probeAll, probeRo, &populatedEnd, nullptr);
        }
        if (resolveHr == E_OUTOFMEMORY && populatedEnd > 0u && populatedEnd < resolvedCount) {
            const HRESULT popHr = state.list.descriptors->ResolveGpuTableForTranslated(
                titleHandle, populatedEnd, native, &out.heap, &out.heapIndex, &type, &lease,
                false, effectiveRequireCbvSnapshot, halfViewRelSlots);
            if (SUCCEEDED(popHr)) {
                resolveHr = popHr;
                resolvedCount = populatedEnd;
            } else {
                resolveHr = popHr;
            }
        }
        if (resolveHr == E_OUTOFMEMORY) {
            const UINT candidates[] = {256u, 128u, 64u, 32u, 16u, 8u};
            for (const UINT stepCount : candidates) {
                if (stepCount == 0u || stepCount >= resolvedCount) {
                    continue;
                }
                const HRESULT retryHr = state.list.descriptors->ResolveGpuTableForTranslated(
                    titleHandle, stepCount, native, &out.heap, &out.heapIndex, &type, &lease,
                    false, effectiveRequireCbvSnapshot, halfViewRelSlots);
                if (SUCCEEDED(retryHr)) {
                    resolveHr = retryHr;
                    resolvedCount = stepCount;
                    break;
                }
                resolveHr = retryHr;
                if (retryHr != E_OUTOFMEMORY) {
                    break;
                }
            }
        }
        if (resolveHr == E_OUTOFMEMORY && effectiveRequireCbvSnapshot) {
            const UINT fbCandidates[4] = {
                (std::min)(resolvedCount, 64u),
                (populatedEnd > 0u && populatedEnd < resolvedCount) ? populatedEnd : 0u,
                (std::min)(resolvedCount, 16u),
                (std::min)(resolvedCount, 8u),
            };
            UINT lastTried = UINT_MAX;
            for (const UINT fallbackCount : fbCandidates) {
                if (fallbackCount == 0u || fallbackCount >= lastTried) {
                    continue;
                }
                lastTried = fallbackCount;
                const HRESULT fbHr = state.list.descriptors->ResolveGpuTableForTranslated(
                    titleHandle, fallbackCount, native, &out.heap, &out.heapIndex, &type, &lease,
                    false, false, halfViewRelSlots);
                if (SUCCEEDED(fbHr)) {
                    resolveHr = fbHr;
                    resolvedCount = fallbackCount;
                    break;
                }
                resolveHr = fbHr;
                if (fbHr != E_OUTOFMEMORY) {
                    break;
                }
            }
        }
    }
    if (SUCCEEDED(resolveHr) && shaderCount != 0u &&
        (resolvedCount < shaderCount || (lease && lease->Count() < shaderCount))) {
        lease.Reset();
        pc_compat::scarlett_compute::NotifyBridgeLeaseOom(state.list.descriptors.get());
        resolvedCount = tableCount;
        resolveHr = state.list.descriptors->ResolveGpuTableForTranslated(
            titleHandle, resolvedCount, native, &out.heap, &out.heapIndex, &type, &lease,
            reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
        if (SUCCEEDED(resolveHr) &&
            (resolvedCount < shaderCount || (lease && lease->Count() < shaderCount))) {
            resolveHr = E_OUTOFMEMORY;
        }
    }
    if (SUCCEEDED(resolveHr) && hasHalfViews &&
        type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        resolveHr = E_INVALIDARG;
    }
    if (FAILED(resolveHr)) {
        state.lastTableResolveHr = resolveHr;
        if (resolveHr == E_OUTOFMEMORY) {
            g_gfxTableResolveOom.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            g_gfxTableResolveInv.fetch_add(1ull, std::memory_order_relaxed);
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
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        SyncTranslatedTableUmaTextures(state.list, titleHandle, resolvedCount, state.recordedUmaUploads);
    }
    bool refreshedUmaBuffers = false;
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        ComPtr<ID3D12Device> devHold;
        (void)RefreshTranslatedTableUmaBuffers(
            MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
            state.list.descriptors.get(), titleHandle, resolvedCount);
        refreshedUmaBuffers = true;
    }
    UINT64 tableAliasSeq = 0ull;
    std::array<ID3D12Resource*, 8u> tableBoundTwins{};
    UINT tableBoundTwinCount = 0u;
    std::array<ID3D12Resource*, 8u> tableWrittenSources{};
    UINT tableWrittenSourceCount = 0u;
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
        if (aliasReg.HasActiveTwins()) {
            tableAliasSeq = aliasReg.CreationEpoch();
            ScanGfxTableForAliasTwinsAndSources(
                state.list, titleHandle, resolvedCount,
                tableBoundTwins.data(), static_cast<UINT>(tableBoundTwins.size()),
                tableBoundTwinCount,
                tableWrittenSources.data(), static_cast<UINT>(tableWrittenSources.size()),
                tableWrittenSourceCount);
            if (tableBoundTwinCount > 0u) {
                SyncBoundCrossFormatAliasTwinsForGfxDraw(
                    state, tableBoundTwins.data(), tableBoundTwinCount);
            }
            for (UINT si = 0u; si < tableWrittenSourceCount; ++si) {
                AppendUniqueGfxAliasResource(
                    tableWrittenSources[si],
                    state.aliasTwinWrittenSources.data(),
                    static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                    state.aliasTwinWrittenSourceCount);
            }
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
                            state.list.resourceRegistry->LookupByNative(res.Get(), entry) &&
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
    out.resolvedSpan = lease ? lease->Count() : resolvedCount;
    size_t leaseIndex = SIZE_MAX;
    const void* leasePtr = nullptr;
    if (lease) {
        state.list.PrepareDynamicTableLeases();
        leaseIndex = state.list.dynamicTableLeases.size();
        const auto* const leaseRaw = lease.Get();
        leasePtr = leaseRaw;
        state.list.dynamicTableLeases.push_back(std::move(lease));
        if (leaseRaw && !leaseRaw->UavShadows().empty()) {
            RecordUavShadowPreSyncForLease(state, leaseRaw);
        }
    } else if (!out.isSampler) {
        RecordUavShadowPreSyncForDirectTable(state, titleHandle, resolvedCount);
    }
    if (state.cachedTableCount < state.cachedTables.size()) {
        const bool spanCovered =
            (resolvedCount == tableCount) ||
            (populatedEnd > 0u && resolvedCount >= populatedEnd);
        const bool directCacheable =
            hasTokenDigest && leasePtr == nullptr && spanCovered;
        const bool leaseCacheable =
            hasTokenDigest && leasePtr != nullptr && spanCovered;
        state.cachedTables[state.cachedTableCount++] =
            TranslatedResolvers::CachedTable{
                titleHandle, tableCount, out,
                directCacheable || leaseCacheable,
                directCacheable,
                leaseCacheable && readOnlyCrossListSafe,
                false,
                tokenDigestLo, tokenDigestHi, leaseIndex, leasePtr,
                refreshedUmaBuffers,
                tableAliasSeq, tableBoundTwinCount, tableBoundTwins,
                tableWrittenSourceCount, tableWrittenSources,
                curBridgeEpoch, curHeapGen, halfViewSig};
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
    const size_t retainedBefore = state.list.transferResources.size();
    const size_t heapsBefore = state.list.boundDescriptorHeaps.size();
    const size_t leasesBefore = state.list.dynamicTableLeases.size();
    bool preparingSourceViews = false;

    ComPtr<Bridge::DynamicTableLease> pendingLease;
    const Bridge::DynamicTableLease* retainedLease = nullptr;
    HRESULT lastResolveHr = S_OK;

    const auto syncAliasRange = [&](UINT64 rangeHandle, UINT rangeCount) noexcept {
        if (rangeHandle < 0x10000ull || rangeCount == 0u) {
            return;
        }
        const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
        if (!aliasReg.HasActiveTwins()) {
            return;
        }
        std::array<ID3D12Resource*, 8u> boundTwins{};
        UINT boundTwinCount = 0u;
        std::array<ID3D12Resource*, 8u> writtenSources{};
        UINT writtenSourceCount = 0u;
        ScanGfxTableForAliasTwinsAndSources(
            state.list, rangeHandle, rangeCount,
            boundTwins.data(), static_cast<UINT>(boundTwins.size()), boundTwinCount,
            writtenSources.data(), static_cast<UINT>(writtenSources.size()), writtenSourceCount);
        if (boundTwinCount > 0u) {
            SyncBoundCrossFormatAliasTwinsForGfxDraw(state, boundTwins.data(), boundTwinCount);
        }
        for (UINT si = 0u; si < writtenSourceCount; ++si) {
            AppendUniqueGfxAliasResource(
                writtenSources[si],
                state.aliasTwinWrittenSources.data(),
                static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                state.aliasTwinWrittenSourceCount);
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
        HRESULT hr = state.list.descriptors->ResolveGpuTableForTranslated(
            r.titleHandle, effectiveSpan, native,
            &resolvedHeap, &resolvedHeapIndex, &type, &pendingLease,
            /*requireFullSpan=*/true, needCbvSnapshot, halfViewRelSlots);
        if (hr == E_OUTOFMEMORY) {
            pendingLease.Reset();
            pc_compat::scarlett_compute::NotifyBridgeLeaseOom(state.list.descriptors.get());
            hr = state.list.descriptors->ResolveGpuTableForTranslated(
                r.titleHandle, effectiveSpan, native,
                &resolvedHeap, &resolvedHeapIndex, &type, &pendingLease,
                /*requireFullSpan=*/true, needCbvSnapshot, halfViewRelSlots);
        }
        if (FAILED(hr)) {
            lastResolveHr = hr;
            state.lastTableResolveHr = hr;
            if (hr == E_OUTOFMEMORY) {
                g_gfxTableResolveOom.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_gfxTableResolveInv.fetch_add(1ull, std::memory_order_relaxed);
            }
            return false;
        }
        if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            cand.isSampler = (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            return false;
        }
        UINT resolvedSpan = 0u;
        if (pendingLease) {
            if (pendingLease->BaseIndex() != resolvedHeapIndex) {
                return false;
            }
            resolvedSpan = pendingLease->Count();
            if (resolvedSpan < effectiveSpan) {
                return false;
            }
        } else {
            D3D12_GPU_DESCRIPTOR_HANDLE directGpu{};
            ID3D12DescriptorHeap* directHeap = nullptr;
            UINT directIndex = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE directType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            const HRESULT directHr = state.list.descriptors->ResolveGpuSlot(
                r.titleHandle, effectiveSpan, directGpu,
                &directHeap, &directIndex, &directType, /*requireInitialized=*/false);
            if (FAILED(directHr) ||
                directHeap != resolvedHeap ||
                directIndex != resolvedHeapIndex ||
                directType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                return false;
            }
            if (state.list.descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                (void)state.list.descriptors->EnsureGpuRangeMaterialized(r.titleHandle, effectiveSpan);
            }
            resolvedSpan = effectiveSpan;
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
            const auto same = [h = cand.heap](const ComPtr<ID3D12DescriptorHeap>& entry) noexcept {
                return entry.Get() == h;
            };
            if (std::none_of(state.list.boundDescriptorHeaps.begin(),
                             state.list.boundDescriptorHeaps.end(), same)) {
                state.list.boundDescriptorHeaps.emplace_back(cand.heap);
            }
            if (pendingLease) {
                const auto* const rawLease = pendingLease.Get();
                state.list.dynamicTableLeases.push_back(std::move(pendingLease));
                retainedLease = rawLease;
            }
            return true;
        } catch (...) {
            return false;
        }
    };

    const auto prepareSourceView = [&](uint8_t /*tableSlot*/, UINT64 sourceHandle,
                                       uint32_t /*relIndex*/, UINT /*absHeapIndex*/) noexcept -> bool {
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
                SyncTranslatedTableUmaTextures(state.list, sourceHandle, 1u, state.recordedUmaUploads);
                ComPtr<ID3D12Device> devHold;
                (void)RefreshTranslatedTableUmaBuffers(
                    MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
                    state.list.descriptors.get(), sourceHandle, 1u);
                syncAliasRange(sourceHandle, 1u);
            }
        }
        if (!retainedLease) {
            if (state.list.descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                (void)state.list.descriptors->EnsureGpuRangeMaterialized(sourceHandle, 1u);
            }
            RecordUavShadowPreSyncForDirectTable(state, sourceHandle, 1u);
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
            state.list.dynamicTableLeases.resize(leasesBefore);
            state.list.transferResources.resize(retainedBefore);
        }
    };

    const char* rivErr = nullptr;
    if (!gfx::PrepareRootIndexedTableScoped(
            req, resolveSpan, retainTable, prepareSourceView, rollback,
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

    if (req.baseTableSpan > 0u) {
        SyncTranslatedTableUmaTextures(
            state.list, req.titleHandle, req.baseTableSpan, state.recordedUmaUploads);
        ComPtr<ID3D12Device> devHold;
        (void)RefreshTranslatedTableUmaBuffers(
            MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
            state.list.descriptors.get(), req.titleHandle, req.baseTableSpan);
        syncAliasRange(req.titleHandle, req.baseTableSpan);
    }
    if (retainedLease) {
        if (!retainedLease->UavShadows().empty()) {
            RecordUavShadowPreSyncForLease(state, retainedLease);
        }
    } else if (req.baseTableSpan > 0u) {
        RecordUavShadowPreSyncForDirectTable(state, req.titleHandle, req.baseTableSpan);
    }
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
    std::vector<uint64_t> addresses;
    std::vector<uint64_t> written;
    std::vector<std::pair<uint8_t, uint32_t>> seenViews;
    uint64_t seenRootSlots = 0;
    const auto append = [&](uint64_t va, bool uav) {
        if (!va) return;
        if (std::find(addresses.begin(), addresses.end(), va) == addresses.end())
            addresses.push_back(va);
        if (uav && std::find(written.begin(), written.end(), va) == written.end())
            written.push_back(va);
    };
    const auto collect = [&](const cache::TranslatedStagePlan& stage) {
        for (const auto& u : stage.userData) {
            if (u.rootKind != cache::kRootKindOther) continue;
            if (u.otherCode == cache::kUserRootAddressLo || u.otherCode == cache::kUserRootAddressHi) {
                if (u.slot >= list.translatedGraphicsRootDescriptors.size()) continue;
                const uint64_t bit = uint64_t{1} << u.slot;
                if (seenRootSlots & bit) continue;
                seenRootSlots |= bit;
                const auto& root = list.translatedGraphicsRootDescriptors[u.slot];
                if (root.bound) append(root.titleVa, root.type == D3D12_ROOT_PARAMETER_TYPE_UAV);
            } else if (u.otherCode == cache::kUserViewAddressLo || u.otherCode == cache::kUserViewAddressHi) {
                if (u.slot >= list.translatedGraphicsTables.size()) continue;
                const auto key = std::pair{u.slot, u.dword};
                if (std::find(seenViews.begin(), seenViews.end(), key) != seenViews.end()) continue;
                seenViews.push_back(key);
                const auto& table = list.translatedGraphicsTables[u.slot];
                uint64_t va = 0;
                bool uav = false;
                if (table.bound && binding_detail::ResolveTableViewTitleVaFromHandle(
                        &list, table.titleHandle, u.dword, va, &uav)) append(va, uav);
            }
        }
    };
    collect(plan.hasMs ? plan.ms : plan.vs);
    if (plan.hasPs) collect(plan.ps);
    // Root constant slots are distinct parameters. Insert a zero separator
    // so adjacent slots cannot be mistaken for a single 64-bit address.
    std::array<uint32_t, 64u> constants{};
    size_t constantCount = 0;
    for (UINT slot = 0; slot < scarlett_compute::StagedRootConstants::kMaxParams &&
            constantCount < constants.size(); ++slot) {
        const UINT32* ptr = nullptr;
        UINT count = 0;
        if (!list.stagedGraphicsRootConstants.TryGetPadded(slot, ptr, count) || !ptr) continue;
        const size_t take = (std::min)(size_t{count}, constants.size() - constantCount);
        std::copy_n(ptr, take, constants.data() + constantCount);
        constantCount += take;
        if (constantCount < constants.size()) constants[constantCount++] = 0;
    }
    req.rootAddresses = addresses.data();
    req.rootAddressCount = addresses.size();
    req.writtenAddresses = written.data();
    req.writtenAddressCount = written.size();
    req.rootConstants = constants.data();
    req.rootConstantCount = constantCount;
    auto binding = directory->PrepareForDispatch(req);
    if (binding.ready) {
        if (!RetainResource(list, directory->DirectoryGpuResourceForTesting()) ||
            !RetainResource(list, directory->FaultResourceForTesting())) {
            return {};
        }
        list.slotMemoryUsedInList = true;
    }
    return binding;
}
catch (...) {
    return {};
}

bool ResolveRootVa(void* context, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type,
                   scarlett_compute::ResolvedRootGpuVa& out) noexcept
{
    auto& state = *static_cast<TranslatedResolvers*>(context);
    state.lastTitleVa = titleVa;
    const size_t transfersBefore = state.list.transferResources.size();
    g_lastRootVaRecordedGpuCopy = false;
    const bool resolved = DefaultResolveGraphicsRootVa(&state.list, titleVa, type, out);
    if (g_lastRootVaRecordedGpuCopy || state.list.transferResources.size() > transfersBefore) {
        state.recordedUmaUploads = true;
    }
    if (!resolved || !RetainResource(state.list, out.resource.Get())) {
        return false;
    }
    if (type == D3D12_ROOT_PARAMETER_TYPE_UAV && out.resource) {
        ID3D12Resource* const res = out.resource.Get();
        bool seen = false;
        for (UINT i = 0u; i < state.umaUavCount; ++i) {
            if (state.umaUavResources[i] == res) {
                seen = true;
                break;
            }
        }
        if (!seen && state.umaUavCount < state.umaUavResources.size()) {
            state.umaUavResources[state.umaUavCount++] = res;
        }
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
    ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
    const UINT64 offset = root.gpuVirtualAddress - root.resource->GetGPUVirtualAddress();
    const bool isUav = (type == D3D12_ROOT_PARAMETER_TYPE_UAV);
    UINT byteBias = 0u;
    if (!list.descriptors) {
        return false;
    }
    const bool biasedView = allowUnalignedBias && (offset & 15ull) != 0ull;
    if (LookupBoundedRootViewCached(
            list, heap, root.resource.Get(), offset, root.remainingBytes, isUav, biasedView,
            out, byteBias)) {
        state.lastBoundedRootViewByteBias = byteBias;
        g_translated3DDiag.rootSrvCacheHit.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    g_translated3DDiag.rootSrvCacheMiss.fetch_add(1ull, std::memory_order_relaxed);
    HRESULT rawHr = list.descriptors->CreateTranslatedRawRootView(
        heap, root.resource.Get(), offset, root.remainingBytes,
        isUav, out, lease, &byteBias, biasedView);
    if (rawHr == E_OUTOFMEMORY) {
        lease.Reset();
        pc_compat::scarlett_compute::NotifyBridgeLeaseOom(list.descriptors.get());
        rawHr = list.descriptors->CreateTranslatedRawRootView(
            heap, root.resource.Get(), offset, root.remainingBytes,
            isUav, out, lease, &byteBias, biasedView);
    }
    if (FAILED(rawHr)) {
        return false;
    }
    state.lastBoundedRootViewByteBias = byteBias;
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
                static_cast<unsigned long long>(offset),
                byteBias);
        }
    }
    list.PrepareDynamicTableLeases();
    const size_t leaseIndex = list.dynamicTableLeases.size();
    const void* const leasePtr = lease.Get();
    list.dynamicTableLeases.push_back(std::move(lease));
    if (leasePtr && out.ptr != 0u) {
        StoreBoundedRootViewCached(
            list, heap, root.resource.Get(), offset, root.remainingBytes, isUav, biasedView,
            out, leaseIndex, leasePtr, byteBias);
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
    if (!list.vertexBufferStaging.hasPendingIb) {
        if (list.lastNativeIbView.BufferLocation && list.lastNativeIbView.SizeInBytes) {
            outIbView = list.lastNativeIbView;
            return true;
        }
        return false;
    }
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
        pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
        opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        opts.includeProxy = true;
        opts.includeNative = true;
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
        if (list.resourceRegistry->ResolveAny(titleIb.BufferLocation, entry, opts)) {
            if (!entry.native && entry.proxy &&
                entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (ID3D12Resource* materialized = pc_compat::ScarlettResource::Unwrap(entry.proxy.Get())) {
                    entry.native = materialized;
                    entry.desc = materialized->GetDesc();
                }
            }
        }
        if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            UINT64 resolvedWidth = entry.desc.Width;
            if (resolvedWidth == 0ull) {
                resolvedWidth = entry.native->GetDesc().Width;
            }
            const UINT64 effectiveWidth = (resolvedWidth > 0ull && entry.backingBytes > 0ull)
                ? (std::min)(resolvedWidth, entry.backingBytes)
                : ((resolvedWidth > 0ull) ? resolvedWidth : entry.backingBytes);
            if (entry.offset < effectiveWidth && (effectiveWidth - entry.offset) >= indexBytes) {
                const UINT64 availBytes = effectiveWidth - entry.offset;
                const UINT64 clampedIbBytes64 =
                    ((std::min)(static_cast<UINT64>(titleIb.SizeInBytes), availBytes) / indexBytes) * indexBytes;
                const UINT clampedIbBytes = static_cast<UINT>(clampedIbBytes64);
                const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = entry.native->GetGPUVirtualAddress();
                if (clampedIbBytes >= indexBytes && baseGpu && entry.offset <= UINT64_MAX - baseGpu &&
                    (baseGpu + entry.offset) % indexBytes == 0u && RetainResource(list, entry.native.Get())) {
                    ComPtr<ID3D12Device> devHold;
                    if (RefreshRegisteredUmaBufferAtVa(
                        MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                        entry.native.Get(), titleIb.BufferLocation, clampedIbBytes).DidSync()) {
                        if (list.indirectClampScratch) {
                            list.indirectClampScratch->CloseLiveBatch();
                        }
                    }
                    outIbView.BufferLocation = baseGpu + entry.offset;
                    outIbView.SizeInBytes = clampedIbBytes;
                    outIbView.Format = titleIb.Format;
                    list.lastStagedIbVa = titleIb.BufferLocation;
                    list.lastStagedIbBytes = titleIb.SizeInBytes;
                    list.lastNativeIbView = outIbView;
                    if (outNativeIbResource) {
                        *outNativeIbResource = entry.native.Get();
                    }
                    return true;
                }
            }
        }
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
    return true;
}
catch (...) {
    outIbView = {};
    return false;
}

bool StageTranslatedVertexBuffers(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT>& outViews,
    UINT& outFirstSlot,
    UINT& outCount) noexcept
try
{
    outViews = {};
    outFirstSlot = 0u;
    outCount = 0u;
    // Only stage IA vertex buffer slots actually referenced by the active PSO's InputLayout.
    // Prevents stale/freed VB bindings from earlier draws from failing SV_VertexID or
    // buffer-pulling draws that consume zero IA slots (fixes [ind-skip] gSt-vbStage).
    uint32_t referencedSlotMask = 0u;
    for (const auto& elem : plan.inputElements) {
        if (elem.inputSlot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
            referencedSlotMask |= (1u << elem.inputSlot);
        }
    }
    if (referencedSlotMask == 0u) {
        return true;
    }
    const uint32_t mask = list.vertexBufferStaging.pendingVbValidMask;
    if (mask == 0u) {
        return true;
    }
    const uint32_t activeMask = mask & referencedSlotMask;
    if (activeMask == 0u) {
        return true;
    }
    UINT firstSlot = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
    UINT lastSlot = 0u;
    for (UINT slot = 0u; slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++slot) {
        if ((activeMask & (1u << slot)) == 0u) {
            continue;
        }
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
                if (!entry.native && entry.proxy &&
                    entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                    if (ID3D12Resource* materialized = pc_compat::ScarlettResource::Unwrap(entry.proxy.Get())) {
                        entry.native = materialized;
                        entry.desc = materialized->GetDesc();
                    }
                }
            }
            if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                UINT64 resolvedWidth = entry.desc.Width;
                if (resolvedWidth == 0ull) {
                    resolvedWidth = entry.native->GetDesc().Width;
                }
                const UINT64 effectiveWidth = (resolvedWidth > 0ull && entry.backingBytes > 0ull)
                    ? (std::min)(resolvedWidth, entry.backingBytes)
                    : ((resolvedWidth > 0ull) ? resolvedWidth : entry.backingBytes);
                if (entry.offset < effectiveWidth) {
                    const UINT64 availBytes = effectiveWidth - entry.offset;
                    const UINT clampedVbBytes = static_cast<UINT>(
                        (std::min)(static_cast<UINT64>(titleView.SizeInBytes), availBytes));
                    const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = entry.native->GetGPUVirtualAddress();
                    if (clampedVbBytes > 0u && baseGpu && entry.offset <= UINT64_MAX - baseGpu &&
                        RetainResource(list, entry.native.Get())) {
                        ComPtr<ID3D12Device> devHold;
                        if (RefreshRegisteredUmaBufferAtVa(
                            MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                            entry.native.Get(), titleView.BufferLocation, clampedVbBytes).DidSync()) {
                            if (list.indirectClampScratch) {
                                list.indirectClampScratch->CloseLiveBatch();
                            }
                        }
                        if (!list.computeRecording.PrepareNativeVertexRead(list.desktop.Get(), entry.native.Get())) {
                            return false;
                        }
                        nativeView.BufferLocation = baseGpu + entry.offset;
                        nativeView.SizeInBytes = clampedVbBytes;
                        nativeView.StrideInBytes = titleView.StrideInBytes;
                        resolvedNative = true;
                    }
                }
            }
        }
        if (!resolvedNative) {
            bool reused = false;
            if (FAILED(list.vertexBufferStaging.StageSingleView(list.desktop.Get(), titleView, nativeView, reused)) ||
                !nativeView.BufferLocation) {
                return false;
            }
        }
        outViews[slot] = nativeView;
        if (firstSlot == D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
            firstSlot = slot;
        }
        lastSlot = slot;
    }
    if (firstSlot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
        outFirstSlot = firstSlot;
        outCount = (lastSlot - firstSlot) + 1u;
    }
    return true;
}
catch (...) {
    outFirstSlot = 0u;
    outCount = 0u;
    return false;
}

void AppendNativeIndexBufferReadBarrier(
    ScarlettCommandList& list,
    ID3D12Resource* ibResource,
    D3D12_RESOURCE_BARRIER* postBarriers,
    UINT& postBarrierCount,
    UINT postBarrierCapacity) noexcept
{
    if (!ibResource || !list.desktop || postBarrierCount >= postBarrierCapacity) {
        return;
    }
    const auto& meta = QueryAttachmentMetaCached(list, ibResource);
    if (meta.isUploadOrReadback) {
        return;
    }
    const D3D12_RESOURCE_STATES prevState = list.computeRecording.UmaPoolStateBeforeCopy(ibResource);
    D3D12_RESOURCE_BARRIER pre[2]{};
    UINT preCount = 0u;
    if ((meta.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
        pre[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        pre[preCount].UAV.pResource = ibResource;
        ++preCount;
    }
    if ((prevState & D3D12_RESOURCE_STATE_INDEX_BUFFER) == 0) {
        const D3D12_RESOURCE_STATES targetState =
            (prevState == D3D12_RESOURCE_STATE_COMMON ||
             (prevState & D3D12_RESOURCE_STATE_GENERIC_READ) != prevState)
                ? D3D12_RESOURCE_STATE_INDEX_BUFFER
                : (prevState | D3D12_RESOURCE_STATE_INDEX_BUFFER);
        pre[preCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        pre[preCount].Transition = {
            ibResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, prevState, targetState};
        ++preCount;
        D3D12_RESOURCE_BARRIER post{};
        post.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        post.Transition = {
            ibResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, targetState, prevState};
        postBarriers[postBarrierCount++] = post;
    }
    if (preCount > 0u) {
        list.desktop->ResourceBarrier(preCount, pre);
    }
}

UINT BindTranslatedOutputAndRasterState(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2u>& postBarriers) noexcept
{
    GetTranslatedGfxBindFilterCache().EnsureList(list);
    const bool deferBarriers = DeferredOutputBarriersEnabled();
    std::array<TranslatedOutputBarrierTracker::AttachmentState,
               TranslatedOutputBarrierTracker::kMaxTrackedAttachments> desiredStates{};
    UINT desiredCount = 0u;
    std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u> preBarriers{};
    UINT barrierCount = 0u;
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
    auto addUniqueBarrier = [&](ID3D12Resource* res, const AttachmentMetaCacheEntry& meta,
                                D3D12_RESOURCE_STATES afterState) noexcept {
        if (!res || !canTransitionMeta(meta, afterState)) {
            return;
        }
        if (deferBarriers) {
            if (desiredCount >= desiredStates.size()) {
                return;
            }
            for (UINT j = 0u; j < desiredCount; ++j) {
                if (desiredStates[j].resource == res) {
                    return;
                }
            }
            desiredStates[desiredCount++] = {res, afterState};
            return;
        }
        if (barrierCount >= preBarriers.size()) {
            return;
        }
        for (UINT j = 0u; j < barrierCount; ++j) {
            if (preBarriers[j].Transition.pResource == res) {
                return;
            }
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = afterState;
        preBarriers[barrierCount] = b;
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        postBarriers[barrierCount] = b;
        ++barrierCount;
    };

    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvHandles{};
    std::array<ID3D12Resource*, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> activeRtvResources{};
    UINT64 rtW = 0ull;
    UINT rtH = 0u;
    const auto intersectRasterExtent = [&](const D3D12_RESOURCE_DESC& desc, UINT mip) noexcept {
        const UINT64 width = (std::max)(UINT64{1}, desc.Width >> mip);
        const UINT height = (std::max)(UINT{1}, desc.Height >> mip);
        rtW = rtW == 0ull ? width : (std::min)(rtW, width);
        rtH = rtH == 0u ? height : (std::min)(rtH, height);
    };
    const UINT effectiveRtvCount = EffectivePlanRtvCount(plan);
    const UINT boundRtvCount = (std::min)(
        list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    UINT bindRtvCount = (std::min)(boundRtvCount, effectiveRtvCount);
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (plan.rtvFormats[i] == DXGI_FORMAT_UNKNOWN) {
            ComPtr<ID3D12Device> devHold;
            if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                rtvHandles[i] = AcquireDeviceNullRtvHandle(list, dev);
            }
            continue;
        }
        const auto& att = list.clearAttachments.color[i];
        rtvHandles[i] = ResolveBoundRtvHandle(list, i);
        if (rtvHandles[i].ptr == 0u) {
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
            addUniqueBarrier(att.resource.Get(), meta, D3D12_RESOURCE_STATE_RENDER_TARGET);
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
                const bool hasStencil =
                    (list.clearAttachments.depth.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
                     list.clearAttachments.depth.format == DXGI_FORMAT_D24_UNORM_S8_UINT);
                const bool depthReadOnly =
                    ((list.clearAttachments.depth.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0) &&
                    (!hasStencil || (list.clearAttachments.depth.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) != 0);
                D3D12_RESOURCE_STATES dsvState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                if (depthReadOnly) {
                    dsvState = D3D12_RESOURCE_STATE_DEPTH_READ;
                    if ((d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0) {
                        if (plan.hasPs && StageCanSampleDepthSrv(plan.ps, plan)) {
                            dsvState |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                        }
                        if (StageCanSampleDepthSrv(plan.hasMs ? plan.ms : plan.vs, plan)) {
                            dsvState |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        }
                    }
                }
                if (canTransitionMeta(meta, dsvState)) {
                    dsvPtr = &boundDsvHandle;
                    const UINT mip = list.clearAttachments.depth.mipSlice < 32u
                        ? list.clearAttachments.depth.mipSlice : 0u;
                    intersectRasterExtent(d, mip);
                    addUniqueBarrier(depthRes, meta, dsvState);
                }
            }
        }
    }
    if (deferBarriers) {
        std::array<D3D12_RESOURCE_BARRIER,
                   TranslatedOutputBarrierTracker::kMaxTrackedAttachments * 2u> deltaBarriers{};
        const UINT deltaCount = TranslatedOutputBarrierTracker::Instance().UpdateAndComputeDeltaBarriers(
            list.desktop.Get(), desiredStates.data(), desiredCount, deltaBarriers);
        if (deltaCount > 0u) {
            list.desktop->ResourceBarrier(deltaCount, deltaBarriers.data());
        }
    } else if (barrierCount > 0u) {
        list.desktop->ResourceBarrier(barrierCount, preBarriers.data());
    }
    bool allRtvHandlesValid = true;
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (rtvHandles[i].ptr == 0u) {
            allRtvHandlesValid = false;
            break;
        }
    }
    auto& bf = GetTranslatedGfxBindFilterCache();
    const UINT effRtvCount = allRtvHandlesValid ? bindRtvCount : 0u;
    const SIZE_T effDsvPtr = dsvPtr ? dsvPtr->ptr : 0u;
    const ID3D12Resource* const effDsvRes = dsvPtr ? list.clearAttachments.depth.resource.Get() : nullptr;
    const DXGI_FORMAT effDsvFmt = dsvPtr ? list.clearAttachments.depth.format : DXGI_FORMAT_UNKNOWN;
    const UINT effDsvMip = dsvPtr ? list.clearAttachments.depth.mipSlice : 0u;
    const UINT effDsvPlane = dsvPtr ? list.clearAttachments.depth.planeSlice : 0u;
    const D3D12_DSV_FLAGS effDsvFlags = dsvPtr ? list.clearAttachments.depth.dsvFlags : D3D12_DSV_FLAG_NONE;
    const bool hadNonZeroOm = bf.omValid && (bf.omRtvCount > 0u || bf.omDsvPtr != 0u);
    if (allRtvHandlesValid || dsvPtr || hadNonZeroOm) {
        bool omMatch = bf.omValid &&
            bf.omRtvCount == effRtvCount &&
            bf.omDsvPtr == effDsvPtr &&
            bf.omDsvResource == effDsvRes &&
            bf.omDsvFormat == effDsvFmt &&
            bf.omDsvMip == effDsvMip &&
            bf.omDsvPlane == effDsvPlane &&
            bf.omDsvFlags == effDsvFlags;
        if (omMatch) {
            for (UINT i = 0u; i < effRtvCount; ++i) {
                const auto& att = list.clearAttachments.color[i];
                const bool validSlot = (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN);
                const ID3D12Resource* const curRes = validSlot ? att.resource.Get() : nullptr;
                const DXGI_FORMAT curFmt = validSlot ? att.format : DXGI_FORMAT_UNKNOWN;
                const UINT curMip = validSlot ? att.mipSlice : 0u;
                const UINT curPlane = validSlot ? att.planeSlice : 0u;
                if (bf.omRtvPtrs[i] != rtvHandles[i].ptr ||
                    bf.omRtvResources[i] != curRes ||
                    bf.omRtvFormats[i] != curFmt ||
                    bf.omRtvMips[i] != curMip ||
                    bf.omRtvPlanes[i] != curPlane) {
                    omMatch = false;
                    break;
                }
            }
        }
        if (!omMatch) {
            list.desktop->OMSetRenderTargets(
                effRtvCount, effRtvCount ? rtvHandles.data() : nullptr, FALSE, dsvPtr);
            bf.omValid = true;
            bf.omRtvCount = effRtvCount;
            for (UINT i = 0u; i < effRtvCount; ++i) {
                bf.omRtvPtrs[i] = rtvHandles[i].ptr;
                const auto& att = list.clearAttachments.color[i];
                const bool validSlot = (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN);
                bf.omRtvResources[i] = validSlot ? att.resource.Get() : nullptr;
                bf.omRtvFormats[i] = validSlot ? att.format : DXGI_FORMAT_UNKNOWN;
                bf.omRtvMips[i] = validSlot ? att.mipSlice : 0u;
                bf.omRtvPlanes[i] = validSlot ? att.planeSlice : 0u;
            }
            bf.omDsvPtr = effDsvPtr;
            bf.omDsvResource = effDsvRes;
            bf.omDsvFormat = effDsvFmt;
            bf.omDsvMip = effDsvMip;
            bf.omDsvPlane = effDsvPlane;
            bf.omDsvFlags = effDsvFlags;
        }
    }
    std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> effectiveVps{};
    UINT effectiveVpCount = 0u;
    const bool hasExplicitVpBind = bf.hasViewportBind;
    bool explicitEmptyVp = false;
    if (list.lastViewportCount > 0u) {
        bf.hasViewportBind = true;
        effectiveVpCount = (std::min)(list.lastViewportCount, static_cast<UINT>(list.lastViewports.size()));
        for (UINT i = 0u; i < effectiveVpCount; ++i) {
            effectiveVps[i] = list.lastViewports[i];
        }
    } else if (list.hasLastViewport) {
        bf.hasViewportBind = true;
        effectiveVpCount = 1u;
        effectiveVps[0] = list.lastViewport;
    } else if (hasExplicitVpBind) {
        explicitEmptyVp = true;
        effectiveVpCount = 0u;
    } else if (rtW > 0ull && rtH > 0u) {
        effectiveVpCount = 1u;
        effectiveVps[0] = D3D12_VIEWPORT{0.0f, 0.0f, static_cast<float>(rtW), static_cast<float>(rtH), 0.0f, 1.0f};
    }
    if (effectiveVpCount > 0u || explicitEmptyVp) {
        const bool vpMatch = bf.vpValid && bf.vpCount == effectiveVpCount &&
            (effectiveVpCount == 0u ||
             std::memcmp(bf.vps.data(), effectiveVps.data(), effectiveVpCount * sizeof(D3D12_VIEWPORT)) == 0);
        if (!vpMatch) {
            list.desktop->RSSetViewports(
                effectiveVpCount, effectiveVpCount > 0u ? effectiveVps.data() : nullptr);
            bf.vpValid = true;
            bf.vpCount = effectiveVpCount;
            if (effectiveVpCount > 0u) {
                std::memcpy(bf.vps.data(), effectiveVps.data(), effectiveVpCount * sizeof(D3D12_VIEWPORT));
            }
        }
    }
    const auto sanitizeScissor = [rtW, rtH](D3D12_RECT r) noexcept -> D3D12_RECT {
        if (r.left < 0) r.left = 0;
        if (r.top < 0) r.top = 0;
        if (r.right < r.left) r.right = r.left;
        if (r.bottom < r.top) r.bottom = r.top;
        if (rtW > 0ull && rtH > 0u) {
            const LONG width = static_cast<LONG>(rtW);
            const LONG height = static_cast<LONG>(rtH);
            r.left = (std::min)(r.left, width);
            r.right = (std::min)(r.right, width);
            r.top = (std::min)(r.top, height);
            r.bottom = (std::min)(r.bottom, height);
        }
        return r;
    };
    std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> effectiveScs{};
    UINT effectiveScCount = 0u;
    const bool hasExplicitScBind = bf.hasScissorBind;
    bool explicitEmptySc = false;
    if (list.lastScissorCount > 0u) {
        bf.hasScissorBind = true;
        effectiveScCount = (std::min)(list.lastScissorCount, static_cast<UINT>(list.lastScissors.size()));
        for (UINT i = 0u; i < effectiveScCount; ++i) {
            effectiveScs[i] = sanitizeScissor(list.lastScissors[i]);
        }
    } else if (list.hasLastScissor) {
        bf.hasScissorBind = true;
        effectiveScCount = 1u;
        effectiveScs[0] = sanitizeScissor(list.lastScissor);
    } else if (hasExplicitScBind) {
        explicitEmptySc = true;
        effectiveScCount = 0u;
    } else if (rtW > 0ull && rtH > 0u) {
        effectiveScCount = 1u;
        effectiveScs[0] = D3D12_RECT{0, 0, static_cast<LONG>(rtW), static_cast<LONG>(rtH)};
    }
    if (effectiveScCount > 0u || explicitEmptySc) {
        const bool scMatch = bf.scValid && bf.scCount == effectiveScCount &&
            (effectiveScCount == 0u ||
             std::memcmp(bf.scs.data(), effectiveScs.data(), effectiveScCount * sizeof(D3D12_RECT)) == 0);
        if (!scMatch) {
            list.desktop->RSSetScissorRects(
                effectiveScCount, effectiveScCount > 0u ? effectiveScs.data() : nullptr);
            bf.scValid = true;
            bf.scCount = effectiveScCount;
            if (effectiveScCount > 0u) {
                std::memcpy(bf.scs.data(), effectiveScs.data(), effectiveScCount * sizeof(D3D12_RECT));
            }
        }
    }
    if (!bf.stencilValid || bf.stencilRef != list.lastStencilRef) {
        list.desktop->OMSetStencilRef(list.lastStencilRef);
        bf.stencilValid = true;
        bf.stencilRef = list.lastStencilRef;
    }
    if (list.hasLastBlendFactor) {
        const bool blendMatch = bf.blendValid &&
            std::memcmp(bf.blendFactor.data(), list.lastBlendFactor.data(), sizeof(bf.blendFactor)) == 0;
        if (!blendMatch) {
            list.desktop->OMSetBlendFactor(list.lastBlendFactor.data());
            bf.blendValid = true;
            bf.blendFactor = list.lastBlendFactor;
        }
    } else if (bf.blendValid) {
        list.desktop->OMSetBlendFactor(nullptr);
        bf.blendValid = false;
        bf.blendFactor = {};
    }
    if (list.hasLastDepthBounds &&
        list.lastDepthBoundsMin >= 0.0f &&
        list.lastDepthBoundsMin <= list.lastDepthBoundsMax &&
        list.lastDepthBoundsMax <= 1.0f) {
        if (!bf.depthBoundsValid ||
            bf.depthBoundsMin != list.lastDepthBoundsMin ||
            bf.depthBoundsMax != list.lastDepthBoundsMax) {
            if (!list.cachedFeatures.initialized) {
                ComPtr<ID3D12Device> devHold;
                if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                    list.cachedFeatures = CachedDeviceFeatures::Query(dev);
                }
            }
            if (list.cachedFeatures.depthBoundsSupported) {
                ComPtr<ID3D12GraphicsCommandList1> list1;
                if (SUCCEEDED(list.desktop.As(&list1)) && list1) {
                    list1->OMSetDepthBounds(list.lastDepthBoundsMin, list.lastDepthBoundsMax);
                    bf.depthBoundsValid = true;
                    bf.depthBoundsMin = list.lastDepthBoundsMin;
                    bf.depthBoundsMax = list.lastDepthBoundsMax;
                }
            }
        }
    }
    return deferBarriers ? 0u : barrierCount;
}

// Merges post-draw UMA UAV barriers and RT/DS restore barriers into a single ResourceBarrier call.
void EmitMergedPostDrawBarriers(
    ID3D12GraphicsCommandList* desktop,
    bool recorded,
    const TranslatedResolvers& resolvers,
    const D3D12_RESOURCE_BARRIER* postBarriers,
    UINT postBarrierCount) noexcept
{
    const UINT uavCount = recorded ? resolvers.umaUavCount : 0u;
    if (uavCount == 0u && postBarrierCount == 0u) {
        return;
    }
    if (uavCount == 0u) {
        desktop->ResourceBarrier(postBarrierCount, postBarriers);
        return;
    }
    std::array<D3D12_RESOURCE_BARRIER, 16u + D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2u> merged{};
    UINT total = 0u;
    for (UINT i = 0u; i < uavCount && total < merged.size(); ++i) {
        merged[total].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        merged[total].UAV.pResource = resolvers.umaUavResources[i];
        ++total;
    }
    for (UINT i = 0u; i < postBarrierCount && total < merged.size(); ++i) {
        merged[total++] = postBarriers[i];
    }
    if (total > 0u) {
        desktop->ResourceBarrier(total, merged.data());
    }
}

DemandedGraphicsPipeline ResolveDemandedGraphicsPipeline(
    const ScarlettCommandList& list,
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding,
    bool indirectDemand) noexcept
{
    const auto select = [&]() noexcept -> DemandedGraphicsPipeline {
        const auto* overlay = SelectTranslatedOverlay(list, binding);
        if (overlay && overlay->pipeline && overlay->root && overlay->plan) {
            return {overlay->pipeline.Get(), overlay->root.Get(), overlay->plan.get(),
                    overlay->isRectListVariant, S_OK};
        }
        if (binding.pipeline && binding.root && binding.translatedPlan) {
            return {binding.pipeline.Get(), binding.root.Get(), binding.translatedPlan.get(),
                    false, S_OK};
        }
        return {};
    };

    if (auto ready = select(); ready.pipeline) {
        return ready;
    }
    // The demand waiter schedules and promotes the lazy compile. Do not
    // charge a second independent wait before starting its deadline.
    WaitForDemandedGraphicsOverlay(binding, indirectDemand);
    auto target = select();
    const auto& slot = binding.translatedOverlay.Slot();
    if (!target.pipeline && slot) {
        const HRESULT demandHr = slot->DemandStatus();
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

// Both recording paths require a view heap and a valid sampler heap.
const char* PrepareTranslatedGraphicsHeaps(
    ScarlettCommandList& list, ID3D12DescriptorHeap*& viewHeap,
    ID3D12DescriptorHeap*& samplerHeap, ID3D12DescriptorHeap*& fallbackSamplerHeap) noexcept
{
    viewHeap = samplerHeap = fallbackSamplerHeap = nullptr;
    if (!list.descriptors || list.activeDesktopDescriptorHeapCount < 1u) {
        return "skip=descriptor-heaps-required";
    }
    ResolveBoundDescriptorHeapsCached(list, viewHeap, samplerHeap);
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
    return nullptr;
}

// Direct and indirect draws retain the same resources until recording retirement.
// Callers roll back only these pre-recording references on failure.
bool RetainTranslatedGraphicsBindings(
    ScarlettCommandList& list, const cache::TranslatedGraphicsPlan& plan,
    ID3D12Resource* strideBuffer, ID3D12DescriptorHeap* viewHeap,
    ID3D12DescriptorHeap* samplerHeap, ID3D12DescriptorHeap* fallbackSamplerHeap) noexcept
{
    if (strideBuffer && !RetainResource(list, strideBuffer)) {
        return false;
    }
    const UINT bindRtvCount = (std::min)(
        (std::min)(list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)),
        EffectivePlanRtvCount(plan));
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
                    [heap](const ComPtr<ID3D12DescriptorHeap>& h) { return h.Get() == heap; })) {
                list.boundDescriptorHeaps.emplace_back(heap);
            }
        }
    } catch (...) {
        return false;
    }
    return true;
}

bool PrepareTranslatedGraphicsState(
    const ScarlettCommandList& list,
    const TranslatedGraphicsCommand& command,
    const cache::TranslatedGraphicsPlan& selectedPlan,
    ID3D12DescriptorHeap* boundViewHeap,
    TranslatedGraphicsReadyState& outReady,
    const char** outReason) noexcept
{
    const auto* plan = &selectedPlan;
    const UINT effectiveRtvCount = EffectivePlanRtvCount(*plan);
    const UINT boundRtvCount = (std::min)(
        list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    const UINT checkRtvCount = (std::min)(boundRtvCount, effectiveRtvCount);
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
    const bool mesh = (command.operation == TranslatedGraphicsOperation::DispatchMesh);
    outReady = {};
    outReady.rawViewsBase = plan->rawViewsBase;
    outReady.topology = mesh ? D3D_PRIMITIVE_TOPOLOGY_UNDEFINED : list.topology;
    const bool needsStrides = plan->strides.Required() ||
        ((plan->featureMask & (cache::kFeatSlotStrides | cache::kFeatSlotTableStrides)) != 0u);
    const bool needsBindlessMaterialize =
        ((plan->featureMask & cache::kFeatDirectHeap) != 0u);
    if (needsBindlessMaterialize && list.descriptors) {
        list.descriptors->MaterializeDirtyForVisibleHeap(boundViewHeap);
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
        if (liveStride) {
            outReady.strideBuffer = liveStride;
        } else {
            ComPtr<ID3D12Device> devHold;
            if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                if (!(GetBuiltinProviderScratch().zeroStrideHold &&
                      GetBuiltinProviderScratch().zeroStrideList == &list &&
                      GetBuiltinProviderScratch().zeroStrideGen == list.recordingGeneration &&
                      GetBuiltinProviderScratch().zeroStrideDev == dev)) {
                    GetBuiltinProviderScratch().zeroStrideHold = cache::AcquireZeroStrideBuffer(dev);
                    GetBuiltinProviderScratch().zeroStrideList = &list;
                    GetBuiltinProviderScratch().zeroStrideGen = list.recordingGeneration;
                    GetBuiltinProviderScratch().zeroStrideDev = dev;
                }
                if (GetBuiltinProviderScratch().zeroStrideHold) {
                    outReady.strideBuffer = GetBuiltinProviderScratch().zeroStrideHold->Get();
                }
            }
        }
        if (!outReady.strideBuffer) {
            if (outReason) *outReason = "skip=provider-stride-buffer-unavailable";
            return false;
        }
    }
    return true;
}

void MarkCrossFormatAliasSourcesAfterGfxDraw(
    const ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    const TranslatedResolvers& resolvers) noexcept
{
    // Opaque graphics UAV writes can also produce indirect arguments.
    // These are candidate writers, not verified byte-level writes.
    if (sync_diag::ActiveRing() && gfx::MayWriteGraphicsUav(plan)) {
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
        emit(nullptr, 1);
    }
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!reg.HasActiveTwins()) {
        return;
    }
    const UINT bindRtvCount = (std::min)(
        (std::min)(list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)),
        EffectivePlanRtvCount(plan));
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
    for (UINT u = 0u; u < resolvers.umaUavCount; ++u) {
        reg.MarkSourceWritten(resolvers.umaUavResources[u]);
    }
    for (UINT u = 0u; u < resolvers.aliasTwinWrittenSourceCount; ++u) {
        reg.MarkSourceWritten(resolvers.aliasTwinWrittenSources[u]);
    }
}

} // namespace translated_gfx_detail

using namespace translated_gfx_detail;
using namespace translated_ia;

bool ScarlettCommandList::TryRecordTranslatedGraphics(const TranslatedGraphicsCommand& command) noexcept
{
    GetPhaseProfileCounters().graphicsRecordingAttempts.fetch_add(1ull);
    const auto& binding = graphicsRecording.Active();
    if (!graphicsPipelineIdentity || !binding) {
        return false;
    }
    const auto target = ResolveDemandedGraphicsPipeline(*this, *binding);
    auto* targetPso = target.pipeline;
    auto* targetRoot = target.root;
    const auto* targetPlan = target.plan;
    const bool rectListExpandedByGs = target.rectListExpandedByGs;
    if (!targetPso || !targetRoot || !targetPlan) {
        if (FAILED(target.failure) && target.failure != E_PENDING) {
            const UINT slot = command.operation == TranslatedGraphicsOperation::DrawIndexed ? 0x68u :
                (command.operation == TranslatedGraphicsOperation::DispatchMesh ? 0x320u : 0x60u);
            RecordFailure("Graphics: demanded PSO unavailable", slot, _ReturnAddress(),
                          target.failure, command.x, command.y, command.z);
        }
        if (desktop) {
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
        }
        GetTranslatedGfxBindFilterCache().InvalidateStreak(this);
        g_translatedGfxNoOverlay.fetch_add(1ull, std::memory_order_relaxed);
        RecordGfxNoOverlayDiag(*binding, graphicsPipelineIdentity, false, static_cast<UINT>(command.operation));
        // True means handled (including a diagnosed pending-PSO no-op).
        // False would trigger the public Draw/Mesh fail-closed wrapper.
        return target.failure == E_PENDING;
    }
    const auto skip = [&](TraceKind kind, SkipBucket bucket, const char* reason,
                          UINT64 a = 0, UINT64 b = 0, bool poisonList = false) {
        if (desktop) {
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
        }
        GetTranslatedGfxBindFilterCache().InvalidateStreak(this);
        RecordPreSkip(bucket);
        TraceResult(*this, command, kind, reason, a, b);
        // Returning true drops only this individual draw without poisoning the
        // entire command list; poisonList=true propagates to the fail-closed wrapper.
        return !poisonList;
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
        if (!desktop || desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            mismatchFlags |= (1ull << 4u);
            hardApiError = true;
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
            *this, boundViewHeap, boundSamplerHeap, fallbackSamplerHeap)) {
        return skip(TraceKind::Heaps, SkipBucket::Heaps, heapFailure, activeDesktopDescriptorHeapCount);
    }
    TranslatedGraphicsReadyState ready{};
    const char* reason = nullptr;
    const bool readyForDraw = PrepareTranslatedGraphicsState(*this, command, plan, boundViewHeap, ready, &reason);
    if (!readyForDraw) {
        return skip(TraceKind::Publisher, ClassifyProviderSkipBucket(reason),
                    reason ? reason : "skip=publisher-state-unready",
                    clearAttachments.count,
                    static_cast<UINT64>(clearAttachments.depth.format));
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
    ID3D12Resource* nativeIbResource = nullptr;
    if (!mesh) {
        UINT firstVb = 0u;
        UINT vbCount = 0u;
        if (!StageTranslatedVertexBuffers(*this, plan, GetBuiltinProviderScratch().vbViews, firstVb, vbCount)) {
            return skip(TraceKind::Recording, SkipBucket::IaStage, "skip=builtin-vb-stage-failed");
        }
        if (cpuQuadList) {
            if (command.operation == TranslatedGraphicsOperation::DrawIndexed) {
                if (!TryExpandQuadListIndices(
                        *this, command.x, command.z, ready.indexBuffer, effectiveDrawX)) {
                    return skip(TraceKind::Recording, SkipBucket::Topology,
                                "skip=console-poly-indexed-expand-failed",
                                static_cast<UINT>(topology), command.x);
                }
                effectiveDrawZ = 0u;
            } else if (!HasPerVertexInputElements(plan)) {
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
            } else {
                if (!TryExpandQuadListVertexBuffers(
                        *this, plan, command.x, command.z,
                        GetBuiltinProviderScratch().vbViews, firstVb, vbCount,
                        effectiveDrawX, effectiveDrawZ)) {
                    return skip(TraceKind::Recording, SkipBucket::Topology, "skip=console-poly-expand-failed",
                                static_cast<UINT>(topology), command.x);
                }
            }
            ready.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        }
        ready.firstVertexBufferSlot = firstVb;
        ready.vertexBuffers = vbCount
            ? std::span<const D3D12_VERTEX_BUFFER_VIEW>(GetBuiltinProviderScratch().vbViews.data() + firstVb, vbCount)
            : std::span<const D3D12_VERTEX_BUFFER_VIEW>{};
        if (!cpuQuadList && command.operation == TranslatedGraphicsOperation::DrawIndexed) {
            if (!StageTranslatedIndexBuffer(*this, ready.indexBuffer, &nativeIbResource)) {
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
    resolvers.boundViewHeap = boundViewHeap;
    gfx::TranslatedDrawContext ctx{};
    ctx.cmdList = desktop.Get();
    ctx.desktopPso = targetPso;
    ctx.translatedRoot = targetRoot;
    ctx.plan = &plan;
    ctx.constants = &stagedGraphicsRootConstants;
    ctx.tables = translatedGraphicsTables;
    ctx.resolveTableEx = ResolveTableEx;
    ctx.tableContext = &resolvers;
    ctx.resolveRootIndexedTable = ResolveRootIndexedTable;
    ctx.rootIndexedTableContext = &resolvers;
    ctx.rootDescriptors = translatedGraphicsRootDescriptors;
    ctx.resolveRootVa = ResolveRootVa;
    ctx.makeBoundedRootViewEx = &MakeBoundedRootView;
    ctx.rootVaContext = &resolvers;
    ctx.resolveTableViewTitleVa = &ResolveGraphicsTableViewTitleVa;
    ctx.tableViewVaContext = this;
    ctx.refreshBindlessHeapBuffers = &RefreshGraphicsBindlessHeapBuffers;
    ctx.bindlessHeapContext = &resolvers;
    ctx.viewHeap = boundViewHeap;
    ctx.samplerHeap = boundSamplerHeap;
    ctx.fallbackSamplerHeap = fallbackSamplerHeap;
    // The publisher has certified the complete shader-accessible range.
    ctx.heapContentsReady = true;
    ctx.rawViewsBase = ready.rawViewsBase;
    ctx.topology = ready.topology;
    ctx.firstVertexBufferSlot = ready.firstVertexBufferSlot;
    ctx.vertexBuffers = ready.vertexBuffers;
    ctx.indexBuffer = ready.indexBuffer;
    ctx.allowZeroDefaultConstants = true;
    ctx.rectListExpandedByGs = gpuRectList;
    ctx.bvhEmpty =
        !(bvhRaytracingActive && translatedPageDirectory &&
          translatedPageDirectory->HasCompletedBvhBuild());
    if (plan.memory.Required()) {
        ctx.pageDirectory = PrepareGraphicsPageDirectory(*this, boundViewHeap, plan);
    }
    if (ready.strideBuffer) {
        constexpr UINT64 strideBytes = UINT64{gfx::kStrideDwords} * sizeof(UINT);
        if (!ValidateStrideBufferCached(*this, ready.strideBuffer, ctx.strideBufferVa, ctx.strideBufferBytes)) {
            return skip(TraceKind::Strides, SkipBucket::Strides, "skip=published-stride-buffer-invalid",
                        ctx.strideBufferBytes, strideBytes);
        }
    }

    ComPtr<ID3D12GraphicsCommandList6> list6;
    if (mesh && FAILED(desktop.As(&list6))) {
        return skip(TraceKind::Recording, SkipBucket::Recording, "skip=desktop-mesh-command-list-unavailable",
                    0ull, 0ull, /*poisonList=*/true);
    }
    PrepareDynamicTableLeases();
    const size_t retainedBefore = transferResources.size();
    const size_t heapsBefore = boundDescriptorHeaps.size();
    const size_t leasesBefore = dynamicTableLeases.size();
    if (!RetainTranslatedGraphicsBindings(*this, plan, ready.strideBuffer,
                                          boundViewHeap, boundSamplerHeap, fallbackSamplerHeap)) {
        transferResources.resize(retainedBefore);
        boundDescriptorHeaps.resize(heapsBefore);
        dynamicTableLeases.resize(leasesBefore);
        return skip(TraceKind::Lifetime, SkipBucket::Lifetime, "skip=resource-retention-failed");
    }

    std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2u> postBarriers{};
    UINT barrierCount = BindTranslatedOutputAndRasterState(*this, plan, postBarriers);
    if (nativeIbResource) {
        AppendNativeIndexBufferReadBarrier(
            *this, nativeIbResource, postBarriers.data(), barrierCount,
            static_cast<UINT>(postBarriers.size()));
    }
    resolvers.activePostBarriers = postBarriers.data();
    resolvers.activePostBarrierCount = barrierCount;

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
            static_cast<UINT8>(plan.featureMask & 0xFFu));
    }
    const bool copiedBack = FinishUavShadowPostSyncForDraw(
        desktop.Get(), descriptors.get(), recorded, resolvers);
    EmitMergedPostDrawBarriers(desktop.Get(), recorded, resolvers, postBarriers.data(), barrierCount);
    // Opaque heap/table writes can change indirect inputs without a root
    // UAV or an UMA writeback. Do not reuse conversions across that draw.
    if (recorded && (resolvers.umaUavCount > 0u || copiedBack ||
                     resolvers.recordedUmaUploads || gfx::MayWriteGraphicsUav(plan))) {
        if (indirectClampScratch) {
            indirectClampScratch->CloseLiveBatch();
        }
    }
    if (recorded) {
        MarkCrossFormatAliasSourcesAfterGfxDraw(*this, plan, resolvers);
    }
    if (!recorded) {
        // Return deferred RT/DS states to COMMON on recording failure.
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
        GetTranslatedGfxBindFilterCache().InvalidateStreak(this);
        boundDescriptorHeaps.resize(heapsBefore);
        dynamicTableLeases.resize(leasesBefore);
        TraceResult(*this, command, TraceKind::Bridge, reason ? reason : "skip=bridge-rejected",
                    resolvers.lastTitleHandle, resolvers.lastTitleVa);
        // Drop only this single draw on transient descriptor/VA rejection so the
        // rest of the render pass remains alive.
        return true;
    }

    CommitResolvedTableLeasesToCache(*this, resolvers);

    // The bridge binds the registered root with translated arguments. Keep
    // legacy title-root updates from writing directly into that layout.
    activeDesktopGraphicsRoot = targetRoot;
    desktopGraphicsRootClobbered = true;
    GetTranslatedGfxBindFilterCache().MarkStreakCommitted(*this, targetRoot);
    computeRecording.InvalidateDesktopPipeline();
    RecordTranslatedFrameDrawCounters(*this, mesh);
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
                } else if (hasLastViewport) {
                    vp = lastViewport;
                } else if (!GetTranslatedGfxBindFilterCache().hasViewportBind &&
                           rt0W > 0ull && rt0H > 0u) {
                    vp = {0.0f, 0.0f, static_cast<float>(rt0W), static_cast<float>(rt0H), 0.0f, 1.0f};
                }
                D3D12_RECT sc{};
                if (lastScissorCount > 0u) {
                    sc = lastScissors[0];
                } else if (hasLastScissor) {
                    sc = lastScissor;
                } else if (!GetTranslatedGfxBindFilterCache().hasScissorBind &&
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
    UINT startIndex, INT baseVertex, UINT startInstance)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("DrawIndexedInstancedX", 0x68, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, indexCount, instanceCount);
        return;
    }
    if (self->TryRecordTranslatedGraphics(
            {TranslatedGraphicsOperation::DrawIndexed, indexCount, instanceCount,
             startIndex, baseVertex, startInstance})) {
        return;
    }
    if (SUCCEEDED(self->recordingStatus)) {
        self->RecordFailure("DrawIndexedInstancedX: recording rejected", 0x68, _ReturnAddress(),
                            E_NOTIMPL, indexCount, instanceCount);
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::DrawInstancedX(
    ScarlettCommandList* self, UINT vertexCount, UINT instanceCount,
    UINT startVertex, UINT startInstance)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("DrawInstancedX", 0x60, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            vertexCount, instanceCount);
        return;
    }
    if (self->TryRecordTranslatedGraphics(
            {TranslatedGraphicsOperation::DrawInstanced, vertexCount, instanceCount,
             startVertex, 0, startInstance})) {
        return;
    }
    if (SUCCEEDED(self->recordingStatus)) {
        self->RecordFailure("DrawInstancedX: recording rejected", 0x60, _ReturnAddress(),
                            E_NOTIMPL, vertexCount, instanceCount);
    }
}

} // namespace pc_compat::d3d12_internal
