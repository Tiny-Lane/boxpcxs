// Optimized translated-compute state caches, token/CBV hashing,
// cross-format alias twin scanning/sync, bind-same fast path, special
// user-data helper, ambient bound-table resolution, direct UAV shadow sync,
// and heap/pipeline/root-VA state application helpers.

#include "cmdlist_binding_internal.h"
#include "../../translated/compute_resource_access.h"
#include "binding_internal.h"
#include "pre_resolved_binding.h"
#include "../uma/uma_buffer_refresh.h"
#include "uma_content_hash.h"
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
#include <span>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {

namespace binding_detail {

void SetActiveComputeRefreshList(ScarlettCommandList* list, UINT64 listGeneration) noexcept;
void RefreshComputeTableUmaBuffersSmart(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount) noexcept;

} // namespace binding_detail

namespace cmdlist_binding_detail {

using namespace binding_detail;

namespace {

thread_local ScopedFallbackComputeUavShadowSync* g_currentFallbackUavShadowSync = nullptr;
thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>
    g_fallbackUavShadowScratch{};


bool HashOptCbvSlices(
    const OptTrackedCbvSlice* slices,
    UINT count,
    uint64_t& outLo,
    uint64_t& outHi) noexcept
{
    uint64_t h0 = 0x9E3779B185EBCA87ull ^ static_cast<uint64_t>(count);
    uint64_t h1 = 0xC2B2AE3D27D4EB4Full;
    for (UINT i = 0u; i < count; ++i) {
        UINT64 sliceHash = 0ull;
        if (!ComputeFastFullContentHash64(slices[i].titleAddr, slices[i].bytes, sliceHash)) {
            outLo = 0ull;
            outHi = 0ull;
            return false;
        }
        h0 ^= sliceHash + 0x9E3779B97F4A7C15ull + (h0 << 6u) + (h0 >> 2u);
        h1 ^= (sliceHash ^ slices[i].titleAddr ^ static_cast<uint64_t>(slices[i].bytes)) * 0x100000001B3ull;
    }
    outLo = h0;
    outHi = h1;
    return true;
}

void HashOptTokenStep(const uint64_t q[4], uint64_t& h0, uint64_t& h1) noexcept
{
    if ((q[0] | q[1] | q[2] | q[3]) == 0ull) {
        h0 *= 0x100000001B3ull;
        h1 ^= 0x9E3779B97F4A7C15ull + (h1 << 6u) + (h1 >> 2u);
        return;
    }
    for (size_t k = 0u; k < 4u; ++k) {
        h0 ^= q[k];
        h0 *= 0x100000001B3ull;
        h1 ^= q[k] + 0x9E3779B97F4A7C15ull + (h1 << 6u) + (h1 >> 2u);
    }
}

void FinalizeOptTokenDigest(
    uint64_t h0, uint64_t h1, UINT count, uint64_t& outLo, uint64_t& outHi) noexcept
{
    outLo = h0 ^ (static_cast<uint64_t>(count) * 0x9E3779B185EBCA87ull);
    outHi = h1 ^ (static_cast<uint64_t>(count) * 0xC2B2AE3D27D4EB4Full);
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
    ID3D12GraphicsCommandList* const desktop = list->desktop.Get();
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
        if (!pc_compat::scarlett_compute::RecordComputeShadowCopy(
                *bridge, desktop, entry, list->computeRecording.UmaPoolStateBeforeCopy(srcRes),
                true, list->transferResources, &clobbered)) {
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
                    false, list->transferResources, &anyClobbered)) {
                pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(source);
                continue;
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

void RefreshComputeTableUmaBuffersTrampoline(
    void* context,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount) noexcept
{
    const auto* refreshCtx = static_cast<const UmaBufferRefreshContext*>(context);
    if (!refreshCtx) {
        return;
    }
    if (refreshCtx->resourceRegistry) {
        RefreshComputeTableUmaBuffersSmart(*refreshCtx, descriptors, titleHandle, tableCount);
    }
    if (g_currentFallbackUavShadowSync && descriptors) {
        g_currentFallbackUavShadowSync->CollectAndPreSync(
            descriptors, titleHandle, tableCount);
    }
}

bool HashOptTableTokenPrefix(
    UINT64 titleHandle,
    UINT count,
    uint64_t& outLo,
    uint64_t& outHi,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> tokensOut) noexcept
{
    outLo = 0ull;
    outHi = 0ull;
    if (titleHandle < 0x10000ull || count == 0u || count > 256u) {
        return false;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr size_t kQwordsPerToken = sizeof(Bridge::CpuMirrorToken) / sizeof(uint64_t);
    Bridge::CpuMirrorToken buf[256u];
    const SIZE_T byteCount = static_cast<SIZE_T>(count) * sizeof(Bridge::CpuMirrorToken);
    if (!CopyTitleTableBytes(buf, reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleHandle)), byteCount)) {
        return false;
    }
    if (!tokensOut.empty()) {
        const UINT copyN = (std::min)(count, static_cast<UINT>(tokensOut.size()));
        std::memcpy(tokensOut.data(), buf, static_cast<size_t>(copyN) * sizeof(Bridge::CpuMirrorToken));
    }
    uint64_t h0 = 0xCBF29CE484222325ull;
    uint64_t h1 = 0x9E3779B97F4A7C15ull ^ titleHandle;
    for (UINT i = 0u; i < count; ++i) {
        uint64_t q[kQwordsPerToken];
        std::memcpy(q, &buf[i], sizeof(q));
        HashOptTokenStep(q, h0, h1);
    }
    FinalizeOptTokenDigest(h0, h1, count, outLo, outHi);
    return true;
}

void ScanOptComputeTableTokensInto(
    UINT64 titleHandle,
    UINT tableCount,
    bool collectComputeViews,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> prefixOut,
    OptComputeTableScan& res) noexcept
try
{
    res.ResetPreservingCapacity();
    if (titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    if (UINT64{tableCount} * sizeof(Bridge::CpuMirrorToken) > UINTPTR_MAX - titleHandle) {
        return;
    }
    res.allSlotsMirrored = true;
    res.ordinarySrvOnly = true;
    constexpr UINT kChunkTokens = 256u;
    constexpr UINT kMaxTrackedCbvSlots = 16u;
    constexpr UINT kMaxTotalCbvHashBytes = 65536u;
    constexpr size_t kQwordsPerToken = sizeof(Bridge::CpuMirrorToken) / sizeof(uint64_t);
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));

    uint64_t h0 = 0xCBF29CE484222325ull;
    uint64_t h1 = 0x9E3779B97F4A7C15ull ^ titleHandle;
    uint64_t populatedH0 = h0;
    uint64_t populatedH1 = h1;
    const UINT umaCap = (tableCount > 1024u) ? 256u : (std::min)(tableCount, 512u);
    UINT64 umaH0 = 0ull;
    UINT64 umaH1 = 0ull;
    InitUmaSrvTokenDigest(umaCap, umaCap, umaH0, umaH1);
    UINT totalCbvBytes = 0u;
    bool cbvHashEligible = true;

    for (UINT offset = 0u; offset < tableCount; offset += (std::min)(kChunkTokens, tableCount - offset)) {
        const UINT chunkCount = (std::min)(kChunkTokens, tableCount - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!CopyTitleTableBytes(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            res.ResetPreservingCapacity();
            return;
        }
        if (offset < prefixOut.size()) {
            const UINT copyN = (std::min)(
                chunkCount, static_cast<UINT>(prefixOut.size() - offset));
            std::memcpy(
                prefixOut.data() + offset, chunk,
                static_cast<size_t>(copyN) * sizeof(Bridge::CpuMirrorToken));
            res.prefixTokenCount = offset + copyN;
        }
        for (UINT i = 0u; i < chunkCount; ++i) {
            const auto& tok = chunk[i];
            const UINT slotIdx = offset + i;
            uint64_t q[kQwordsPerToken];
            std::memcpy(q, &tok, sizeof(q));
            const uint64_t anyBits = q[0] | q[1] | q[2] | q[3];
            HashOptTokenStep(q, h0, h1);
            if (anyBits == 0ull) {
                res.allSlotsMirrored = false;
                continue;
            }
            res.populatedEnd = slotIdx + 1u;
            populatedH0 = h0;
            populatedH1 = h1;
            if (pc_compat::scarlett_compute::ClassifyTableAliasToken(tok).complete) {
                const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                res.hasAnyToken = true;
                res.ordinarySrvOnly &= kind == Bridge::kCpuMirrorKindSrv;
                if (Bridge::IsPendingRawToken(tok)) {
                    res.hasPendingRawToken = true;
                }
                if (kind == Bridge::kCpuMirrorKindLazySrv ||
                    kind == Bridge::kCpuMirrorKindLazyUav) {
                    res.hasLazyToken = true;
                }
                if (kind == Bridge::kCpuMirrorKindCbv && tok.cbv.titleAddr != 0ull) {
                    res.hasCbvToken = true;
                    if (cbvHashEligible) {
                        const UINT cbvBytes = (tok.cbv.titleSize != 0u)
                            ? tok.cbv.titleSize
                            : tok.cbv.alignedSize;
                        if (!Bridge::IsValidCbvMirrorToken(tok) || cbvBytes == 0u) {
                            cbvHashEligible = false;
                        } else if (res.cbvSliceCount < kMaxTrackedCbvSlots &&
                            cbvBytes <= 16384u &&
                            totalCbvBytes + cbvBytes <= kMaxTotalCbvHashBytes) {
                            res.cbvSlices[res.cbvSliceCount++] = OptTrackedCbvSlice{tok.cbv.titleAddr, cbvBytes};
                            totalCbvBytes += cbvBytes;
                        } else {
                            cbvHashEligible = false;
                        }
                    }
                } else if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav) {
                    res.hasUavToken = true;
                    res.lastUavSlot = slotIdx + 1u;
                    if (collectComputeViews) {
                        res.uavTokens.push_back(tok);
                    }
                } else if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) {
                    res.hasSrvOrLazySrvToken = true;
                    res.lastSrvOrLazySrvSlot = slotIdx + 1u;
                    res.lastAnySrvSlot = slotIdx + 1u;
                    if (collectComputeViews) {
                        res.srvTokens.push_back(tok);
                    }
                    if (slotIdx < 128u) {
                        ++res.umaSrv128Count;
                        res.umaSrvLastSlot128 = slotIdx + 1u;
                        if (slotIdx < 64u) {
                            ++res.umaSrv64Count;
                            res.umaSrvLastSlot64 = slotIdx + 1u;
                        }
                    }
                    if (slotIdx < umaCap) {
                        res.umaSrvIndices.push_back(static_cast<uint16_t>(slotIdx));
                        AccumulateUmaSrvTokenDigest(slotIdx, tok, umaH0, umaH1);
                    }
                } else if (kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
                    res.hasDeferredUmaTexToken = true;
                    res.lastAnySrvSlot = slotIdx + 1u;
                    if (collectComputeViews) {
                        res.srvTokens.push_back(tok);
                    }
                }
            } else {
                res.hasNonTokenNonZero = true;
                res.allSlotsMirrored = false;
            }
        }
    }

    if (res.hasCbvToken && cbvHashEligible) {
        if (res.cbvSliceCount > 0u) {
        res.cbvPayloadsHashed = HashOptCbvSlices(
            res.cbvSlices.data(), res.cbvSliceCount, res.cbvDigestLo, res.cbvDigestHi);
        } else {
            res.cbvPayloadsHashed = true;
        }
    }
    res.valid = true;
    res.viewsCollected = collectComputeViews;
    res.scannedCount = tableCount;
    FinalizeOptTokenDigest(
        populatedH0, populatedH1, res.populatedEnd, res.populatedDigestLo, res.populatedDigestHi);
    FinalizeOptTokenDigest(h0, h1, tableCount, res.tokenDigestLo, res.tokenDigestHi);
    if (!res.hasNonTokenNonZero) {
        FinalizeUmaSrvTokenDigest(umaH0, umaH1);
        res.umaHintValid = true;
        res.umaHintScanLimit = umaCap;
        res.umaHintSrvCount = static_cast<UINT>(res.umaSrvIndices.size());
        res.umaHintDigestLo = umaH0;
        res.umaHintDigestHi = umaH1;
    }
    res.cacheable = (!res.hasCbvToken || res.cbvPayloadsHashed);
}
catch (...) {
    res.ResetPreservingCapacity();
}

OptComputeTableScan ScanOptComputeTableTokens(
    UINT64 titleHandle,
    UINT tableCount,
    bool collectComputeViews,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> prefixOut) noexcept
{
    OptComputeTableScan res{};
    ScanOptComputeTableTokensInto(titleHandle, tableCount, collectComputeViews, prefixOut, res);
    return res;
}

bool BuildOptTableUmaHint(
    const OptComputeTableScan* scan,
    UINT refreshCount,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    PreScannedTableUmaHint& outHint) noexcept
{
    outHint = {};
    if (!scan || !scan->valid || scan->hasNonTokenNonZero || refreshCount == 0u) {
        return false;
    }
    const UINT scanLimit = (refreshCount > 1024u) ? 256u : (std::min)(refreshCount, 512u);
    if (scan->scannedCount < scanLimit) {
        return false;
    }
    if (scan->umaHintValid && scan->umaHintScanLimit == scanLimit) {
        outHint.srvTokenCount = scan->umaHintSrvCount;
        outHint.tokenDigestLo = scan->umaHintDigestLo;
        outHint.tokenDigestHi = scan->umaHintDigestHi;
        outHint.srvTokenIndices = std::span<const uint16_t>(
            scan->umaSrvIndices.data(), scan->umaSrvIndices.size());
        outHint.valid = true;
        return true;
    }
    if (scan->umaSrvIndices.empty()) {
        outHint.srvTokenCount = 0u;
        outHint.valid = true;
        return true;
    }
    if (preScannedTokens.size() < scanLimit) {
        return false;
    }
    UINT64 hLo = 0ull;
    UINT64 hHi = 0ull;
    InitUmaSrvTokenDigest(scanLimit, scanLimit, hLo, hHi);
    UINT count = 0u;
    for (const uint16_t idx : scan->umaSrvIndices) {
        if (idx >= scanLimit) {
            break;
        }
        AccumulateUmaSrvTokenDigest(idx, preScannedTokens[idx], hLo, hHi);
        ++count;
    }
    if (count > 0u) {
        FinalizeUmaSrvTokenDigest(hLo, hHi);
    }
    outHint.srvTokenCount = count;
    outHint.tokenDigestLo = hLo;
    outHint.tokenDigestHi = hHi;
    outHint.srvTokenIndices = std::span<const uint16_t>(scan->umaSrvIndices.data(), count);
    outHint.valid = true;
    return true;
}

UINT ComputeTableUmaBufferRefreshCount(
    const OptComputeTableScan* scan,
    UINT resolvedCount) noexcept
{
    if (resolvedCount == 0u) {
        return 0u;
    }
    if (!scan || !scan->valid) {
        return resolvedCount;
    }
    const UINT scanCount =
        (scan->populatedEnd > 0u) ? (std::min)(scan->populatedEnd, resolvedCount) : resolvedCount;
    if (scanCount == 0u) {
        return 0u;
    }
    // RefreshTranslatedTableUmaBuffers only inspects kCpuMirrorKindSrv / kCpuMirrorKindLazySrv
    // tokens within [0, umaWindow), where umaWindow is 256 for tableCount > 1024 and
    // min(tableCount, 512) otherwise; non-token slots, CBVs, UAVs, and trailing slots are no-ops.
    const UINT umaWindow = (scanCount > 1024u) ? 256u : (std::min)(scanCount, 512u);
    if (!scan->hasSrvOrLazySrvToken && scan->scannedCount >= umaWindow) {
        return 0u;
    }
    if (umaWindow <= 64u && scan->scannedCount >= umaWindow) {
        if (scan->umaSrv64Count == 0u) {
            return 0u;
        }
        if (umaWindow >= scan->umaSrvLastSlot64) {
            return scan->umaSrvLastSlot64;
        }
    } else if (umaWindow <= 128u && scan->scannedCount >= umaWindow) {
        if (scan->umaSrv128Count == 0u) {
            return 0u;
        }
        if (umaWindow >= scan->umaSrvLastSlot128) {
            return scan->umaSrvLastSlot128;
        }
    } else if (scan->scannedCount >= umaWindow) {
        if (scan->lastSrvOrLazySrvSlot == 0u) {
            return 0u;
        }
        if (scanCount <= 1024u && scan->lastSrvOrLazySrvSlot < scanCount) {
            return scan->lastSrvOrLazySrvSlot;
        }
    }
    return scanCount;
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
    bindSame.valid = false;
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
    bindFilterEpoch = UINT64_MAX;
    InvalidateBindFilter();
    for (auto& e : tableCache) {
        e.valid = false;
    }
    tableSetVictim.fill(0u);
}

void OptComputeListState::InvalidateResourcePreparation(binding_common::BindingCacheVersion version) noexcept
{
    bindingVersion = version;
    bindSame.valid = false;
    for (auto& e : tableCache) {
        e.valid = false;
    }
}

void OptComputeListState::OnRegistryOrCopyEpochChanged(binding_common::BindingCacheVersion version) noexcept
{
    const bool copiesChanged = (bindingVersion.copies != version.copies);
    bindingVersion = version;
    bindSame.valid = false;
    if (copiesChanged) {
        for (auto& e : tableCache) {
            if (e.valid && e.isDirectVisible) {
                e.uavShadowChecked = false;
                e.hasDirectUavShadows = true;
            }
        }
    }
}

size_t OptComputeListState::HashHandleSet(UINT64 titleHandle, size_t setMask) noexcept
{
    uint64_t h = titleHandle >> 5u;
    h ^= h >> 33u;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33u;
    return static_cast<size_t>(h) & setMask;
}

OptComputeListState::TableCacheEntry* OptComputeListState::FindTableForScan(
    UINT64 titleHandle,
    UINT requestedCount,
    const OptComputeTableScan& scan,
    uint64_t directMirrorEpoch,
    ID3D12DescriptorHeap* expectedHeap,
    uint64_t halfViewSig,
    bool needsVerifiedCbv,
    bool requireFullSpan) noexcept
{
    // Source writes affect twin contents, while descriptor identity and
    // table coverage determine whether this scan can be reused.
    const size_t base = HashHandleSet(titleHandle, kTableCacheSets - 1u) * kTableCacheWays;
    for (size_t w = 0u; w < kTableCacheWays; ++w) {
        auto& e = tableCache[base + w];
        if (!e.valid || e.isSampler || e.titleHandle != titleHandle ||
            e.heap != expectedHeap || e.directMirrorEpoch != directMirrorEpoch ||
            e.halfViewSig != halfViewSig ||
            (needsVerifiedCbv && !e.cbvVerified) ||
            (requireFullSpan && e.resolvedCount < requestedCount) ||
            e.cbvDigestLo != scan.cbvDigestLo || e.cbvDigestHi != scan.cbvDigestHi) {
            continue;
        }
        if (e.requestedCount == requestedCount &&
            e.tokenDigestLo == scan.tokenDigestLo &&
            e.tokenDigestHi == scan.tokenDigestHi) {
            return &e;
        }
        if (e.resolvedCount >= requestedCount &&
            scan.hasAnyToken && !scan.hasNonTokenNonZero && !e.hasNonTokenNonZero &&
            e.populatedEnd == scan.populatedEnd &&
            e.populatedEnd <= requestedCount &&
            e.populatedDigestLo == scan.populatedDigestLo &&
            e.populatedDigestHi == scan.populatedDigestHi) {
            return &e;
        }
    }
    return nullptr;
}

OptComputeListState::TableCacheEntry* OptComputeListState::InsertTable(const TableCacheEntry& entry) noexcept
{
    const size_t setIdx = HashHandleSet(entry.titleHandle, kTableCacheSets - 1u);
    const size_t base = setIdx * kTableCacheWays;
    size_t emptyWay = kTableCacheWays;
    for (size_t w = 0u; w < kTableCacheWays; ++w) {
        auto& e = tableCache[base + w];
        if (e.valid && e.titleHandle == entry.titleHandle &&
            e.requestedCount == entry.requestedCount &&
            e.halfViewSig == entry.halfViewSig) {
            e = entry;
            return &e;
        }
        if (!e.valid && emptyWay == kTableCacheWays) {
            emptyWay = w;
        }
    }
    const size_t victimWay = (emptyWay < kTableCacheWays)
        ? emptyWay
        : static_cast<size_t>(tableSetVictim[setIdx]++ & (kTableCacheWays - 1u));
    auto& slot = tableCache[base + victimWay];
    slot = entry;
    return &slot;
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
            } else if (st.bindingVersion.mirror != version.mirror) {
                st.InvalidateResourcePreparation(version);
            } else if (st.bindingVersion != version) {
                st.OnRegistryOrCopyEpochChanged(version);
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

void ScanTableAliasAccessInto(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const OptComputeTableScan* scan,
    bool scanUavs,
    bool collectTextures,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    AliasTableAccess& access)
{
    access.boundTwins.clear();
    access.writers.clear();
    access.textures.clear();
    access.complete = false;
    access.cacheable = false;
    if (!descriptors || !descriptors->CpuCopyMirrorEnabled() ||
        titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    auto& aliases = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    const bool inspectTwins = aliases.HasActiveTwins();
    access.complete = true;
    access.cacheable = true;
    const auto inspect = [&](const Bridge::CpuMirrorToken& token) {
        const auto kind = token.kindAndGen & 0xFu;
        const auto coverage = pc_compat::scarlett_compute::ClassifyTableAliasToken(token);
        access.complete &= coverage.complete;
        access.cacheable &= coverage.cacheable;
        if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv ||
            kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
            if (inspectTwins || collectTextures) {
                D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                ComPtr<ID3D12Resource> resource;
                descriptors->InspectCpuMirrorSrv(token, view, resource);
                if (!resource) {
                    access.cacheable = false;
                } else {
                    if (inspectTwins && aliases.IsTrackedTwin(resource.Get())) {
                        AppendUniqueResource(access.boundTwins, resource.Get());
                    }
                    if (collectTextures && view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
                        (resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
                        access.textures.push_back({std::move(resource),
                            view.Texture2D.MostDetailedMip, view.Texture2D.MipLevels,
                            0u, 1u, view.Texture2D.PlaneSlice, false});
                    } else if (collectTextures && view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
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
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            if (!pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                    descriptors, token, resource, isNull, &view)) {
                access.complete = false;
            } else if (!isNull) {
                AppendUniqueResource(access.writers, resource.Get());
                // The mirror inspection returns the primary buffer. A
                // structured UAV can also write a separate counter buffer.
                if (view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
                    view.Buffer.StructureByteStride != 0u) {
                    access.complete = false;
                }
                if (collectTextures) {
                    switch (view.ViewDimension) {
                    case D3D12_UAV_DIMENSION_TEXTURE1D:
                        access.textures.push_back({std::move(resource), view.Texture1D.MipSlice, 1u, 0u, 1u, 0u, true});
                        break;
                    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
                        access.textures.push_back({std::move(resource), view.Texture1DArray.MipSlice, 1u,
                            view.Texture1DArray.FirstArraySlice, view.Texture1DArray.ArraySize, 0u, true});
                        break;
                    case D3D12_UAV_DIMENSION_TEXTURE2D:
                        access.textures.push_back({std::move(resource), view.Texture2D.MipSlice, 1u,
                            0u, 1u, view.Texture2D.PlaneSlice, true});
                        break;
                    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                        access.textures.push_back({std::move(resource), view.Texture2DArray.MipSlice, 1u,
                            view.Texture2DArray.FirstArraySlice, view.Texture2DArray.ArraySize,
                            view.Texture2DArray.PlaneSlice, true});
                        break;
                    case D3D12_UAV_DIMENSION_TEXTURE3D:
                        access.textures.push_back({std::move(resource), view.Texture3D.MipSlice, 1u, 0u, 1u, 0u, true});
                        break;
                    default:
                        break;
                    }
                }
            }
        }
    };
    // The scan also covers a shorter resolved span if only empty tail slots
    // were dropped. Otherwise classify the actual bound span.
    const bool scanCoversTable = scan && scan->valid &&
        (tableCount == scan->scannedCount ||
         (!scan->hasNonTokenNonZero && scan->populatedEnd <= tableCount &&
          tableCount < scan->scannedCount));
    auto visitTokenSlot = [&](const Bridge::CpuMirrorToken& token, bool trackUnknown) {
        if (token.magic == Bridge::kCpuMirrorTokenMagic) {
            inspect(token);
        } else if (trackUnknown) {
            uint64_t words[4];
            std::memcpy(words, &token, sizeof(words));
            if ((words[0] | words[1] | words[2] | words[3]) != 0ull) {
                access.complete = false;
            }
        }
    };
    auto scanSlotsRange = [&](UINT limit, bool trackUnknown) {
        const UINT preCount = (std::min)(limit, static_cast<UINT>(preScannedTokens.size()));
        for (UINT i = 0u; i < preCount; ++i) {
            visitTokenSlot(preScannedTokens[i], trackUnknown);
        }
        // Sparse valid tables may contain arbitrarily long runs of empty slots.
        constexpr UINT kChunkTokens = 64u;
        Bridge::CpuMirrorToken chunk[kChunkTokens];
        for (UINT offset = preCount; offset < limit;) {
            const UINT count = (std::min)(kChunkTokens, limit - offset);
            const UINT64 address = titleHandle + UINT64{offset} * sizeof(Bridge::CpuMirrorToken);
            if (address < titleHandle || !CopyTitleTableBytes(
                    chunk, reinterpret_cast<const void*>(static_cast<UINT_PTR>(address)),
                    static_cast<SIZE_T>(count) * sizeof(Bridge::CpuMirrorToken))) {
                access.complete = false;
                break;
            }
            for (UINT i = 0u; i < count; ++i) {
                visitTokenSlot(chunk[i], trackUnknown);
            }
            offset += count;
        }
    };
    if (scanCoversTable && scan->viewsCollected) {
        access.complete = !scan->hasNonTokenNonZero;
        access.cacheable = !scan->hasLazyToken && !scan->hasPendingRawToken &&
            !scan->hasDeferredUmaTexToken;
        for (const auto& token : scan->srvTokens) {
            inspect(token);
        }
        if (scanUavs) {
            for (const auto& token : scan->uavTokens) {
                inspect(token);
            }
        }
    } else if (scanCoversTable) {
        access.complete = !scan->hasNonTokenNonZero;
        access.cacheable = !scan->hasLazyToken && !scan->hasPendingRawToken &&
            !scan->hasDeferredUmaTexToken;
        const bool needSrvInspect = (inspectTwins || collectTextures) &&
            (scan->hasSrvOrLazySrvToken || scan->hasDeferredUmaTexToken);
        const bool needUavInspect = scanUavs && scan->hasUavToken;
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
    access.cacheable = access.cacheable && access.complete;
}

AliasTableAccess ScanTableAliasAccess(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const OptComputeTableScan* scan,
    bool scanUavs,
    bool collectTextures,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens)
{
    AliasTableAccess access;
    ScanTableAliasAccessInto(
        descriptors, titleHandle, tableCount, scan, scanUavs, collectTextures, preScannedTokens, access);
    return access;
}

HRESULT PrepareComputeTextureViews(
    ScarlettCommandList& list, std::span<const TextureViewAccess> views,
    std::span<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry> shadows) noexcept
try {
    if (views.empty()) return S_OK;
    auto* const device = list.cachedDesktopDevice.Get();
    if (!device) return E_POINTER;
    for (const auto& view : views) {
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
        list.transferResources.push_back(view.resource);
        for (UINT slice = view.firstSlice; slice < endSlice; ++slice) {
            for (UINT mip = view.firstMip; mip < endMip; ++mip) {
                const UINT sub = mip + slice * mips + view.plane * mips * slices;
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
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    ID3D12Resource* const* boundTwinResources,
    UINT boundTwinCount,
    ID3D12Resource* const* uavResources,
    UINT uavCount) noexcept
{
    (void)uavResources;
    (void)uavCount;
    if (self) {
        (void)SyncBoundAliasTwins(*self, desktop, boundTwinResources, boundTwinCount, {},
            &RetainExternalObjectForComputeTrampoline);
    }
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

bool TryDispatchBindSameFast(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    OptComputeListState& state,
    const UmaBufferRefreshContext& tableRefreshCtx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& activePso,
    const pc_compat::scarlett_compute::RootSignatureCatalog::Entry& activeRoot,
    const pc_compat::translated_shader_cache::TranslatedComputePlan& plan,
    const pc_compat::scarlett_compute::ComputeResourceAccess& access,
    UINT groupsX,
    UINT groupsY,
    UINT groupsZ,
    UINT rawThreadsX,
    UINT64 curDesktopEpoch,
    UINT64 registryEpoch,
    uint64_t curDirectMirrorEpoch,
    const binding_detail::PreResolvedComputeBinding* preResolved) noexcept
{
    auto& snap = state.bindSame;
    if (!snap.valid ||
        snap.uavBarrierCount > snap.uavBarrierResources.size() ||
        snap.desktopEpoch != curDesktopEpoch ||
        snap.nonConstEpoch != self->computeRecording.StageNonConstEpoch() ||
        snap.registryEpoch != registryEpoch ||
        snap.directMirrorEpoch != curDirectMirrorEpoch ||
        snap.aliasTwinCreateSeq != pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().CreationEpoch() ||
        snap.titlePso != self->computeRecording.ActiveTitlePso() ||
        snap.titleRoot != self->computeRecording.ActiveTitleRoot() ||
        snap.psoPtr != activePso.pipeline.Get() ||
        snap.rootPtr != activePso.translatedRoot.Get() ||
        snap.viewHeap != state.viewHeap ||
        snap.samplerHeap != state.samplerHeap ||
        (snap.hasDispatchThreadsX && snap.rawThreadsX != rawThreadsX)) {
        return false;
    }
    if (self->dynamicTableLeasesGeneration != self->recordingGeneration) {
        snap.valid = false;
        return false;
    }
    using Token = pc_compat::ScarlettDescriptorBridge::CpuMirrorToken;
    // HashOptTableTokenPrefix writes the verified slots before UMA refresh reads them.
    // Keep per-table scratch in thread-local storage so multi-table BindSame dispatches
    // forward preScannedTokens for every bound table without inflating stack usage.
    static thread_local std::array<std::array<Token, 256u>, OptComputeListState::kMaxBindSameTables> tlsTableTokens{};
    std::array<UINT, OptComputeListState::kMaxBindSameTables> capturedTokenCounts{};
    const bool refreshTableUma = tableRefreshCtx.resourceRegistry && descriptors;
    for (UINT ti = 0u; ti < snap.viewTableCount; ++ti) {
        const auto& vt = snap.viewTables[ti];
        if (!vt.isDirectVisible) {
            if (vt.leaseIndex >= self->dynamicTableLeases.size() ||
                self->dynamicTableLeases[vt.leaseIndex].Get() != vt.leasePtr) {
                snap.valid = false;
                return false;
            }
        }
        uint64_t pLo = 0ull;
        uint64_t pHi = 0ull;
        const UINT wantCapture = refreshTableUma
            ? static_cast<UINT>((std::min)(tlsTableTokens[ti].size(), size_t{vt.verifyCount}))
            : 0u;
        const auto captureSpan = (wantCapture > 0u)
            ? std::span(tlsTableTokens[ti]).first(wantCapture)
            : std::span<Token>{};
        if (!HashOptTableTokenPrefix(vt.titleHandle, vt.verifyCount, pLo, pHi, captureSpan) ||
            pLo != vt.prefixDigestLo || pHi != vt.prefixDigestHi) {
            snap.valid = false;
            return false;
        }
        capturedTokenCounts[ti] = wantCapture;
        if (vt.hasCbv) {
            uint64_t cLo = 0ull;
            uint64_t cHi = 0ull;
            if (!HashOptCbvSlices(vt.cbvSlices.data(), vt.cbvSliceCount, cLo, cHi) ||
                cLo != vt.cbvDigestLo || cHi != vt.cbvDigestHi) {
                snap.valid = false;
                return false;
            }
        }
    }

    const UINT64 curConstEpoch = self->computeRecording.StageConstEpoch();
    if (curConstEpoch != snap.constEpoch) {
        bool anyChanged = false;
        if (preResolved && preResolved->canUseFastPack) {
            for (const auto& run : preResolved->constRuns) {
                if (UINT32{run.destUdIndex} + UINT32{run.count} > snap.udCount ||
                    UINT32{run.srcDword} + UINT32{run.count} >
                        pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam) {
                    snap.valid = false;
                    return false;
                }
                const UINT32* ptr = nullptr;
                UINT stagedCount = 0u;
                if (self->computeRecording.TryGetStagedConstantsPadded(run.titleSlot, ptr, stagedCount) && ptr) {
                    for (UINT i = 0u; i < run.count; ++i) {
                        const UINT src = UINT{run.srcDword} + i;
                        const UINT32 val = (src < stagedCount) ? ptr[src] : 0u;
                        const UINT dst = UINT{run.destUdIndex} + i;
                        if (snap.udDwords[dst] != val) {
                            snap.udDwords[dst] = val;
                            anyChanged = true;
                        }
                    }
                } else if (run.rootAllowsZeroFallback &&
                           UINT32{run.srcDword} + UINT32{run.count} <= run.rootNum32BitValues) {
                    for (UINT i = 0u; i < run.count; ++i) {
                        const UINT dst = UINT{run.destUdIndex} + i;
                        if (snap.udDwords[dst] != 0u) {
                            snap.udDwords[dst] = 0u;
                            anyChanged = true;
                        }
                    }
                } else {
                    snap.valid = false;
                    return false;
                }
            }
        } else {
            for (const auto& u : plan.cs.userData) {
                if (u.rootKind != pc_compat::translated_shader_cache::kRootKindConstants) {
                    continue;
                }
                if (u.index >= snap.udCount ||
                    u.dword >= pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam) {
                    snap.valid = false;
                    return false;
                }
                UINT32 val = 0u;
                const UINT32* ptr = nullptr;
                UINT stagedCount = 0u;
                if (self->computeRecording.TryGetStagedConstantsPadded(u.slot, ptr, stagedCount) && ptr) {
                    val = (u.dword < stagedCount) ? ptr[u.dword] : 0u;
                } else if (u.slot < activeRoot.params.size() &&
                           activeRoot.params[u.slot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                           u.dword < activeRoot.params[u.slot].num32BitValues) {
                    val = 0u;
                } else {
                    snap.valid = false;
                    return false;
                }
                if (snap.udDwords[u.index] != val) {
                    snap.udDwords[u.index] = val;
                    anyChanged = true;
                }
            }
        }
        if (anyChanged && snap.udCount > 0u) {
            ScopedPhaseTimer subNativeRec(GetPhaseProfileCounters().computeSubNativeRecTicks);
            desktop->SetComputeRoot32BitConstants(snap.udParamIndex, snap.udCount, snap.udDwords.data(), 0u);
            subNativeRec.Stop();
            state.lastUdParam = snap.udParamIndex;
            state.lastUdCount = snap.udCount;
            std::memcpy(state.lastUdDwords.data(), snap.udDwords.data(),
                        static_cast<size_t>(snap.udCount) * sizeof(uint32_t));
        }
        snap.constEpoch = curConstEpoch;
    }

    // Enforce the same UMA buffer coherency contract as the regular compute path
    // even when descriptors are unchanged across consecutive dispatches.
    if (refreshTableUma) {
        bool recordedTexUpload = false;
        for (UINT ti = 0u; ti < snap.viewTableCount; ++ti) {
            const auto& vt = snap.viewTables[ti];
            if (vt.verifyCount == 0u || !vt.hasAnySrv || !vt.mayAccessTextureSrv) {
                continue;
            }
            const auto tableTokens = (capturedTokenCounts[ti] > 0u)
                ? std::span<const Token>(tlsTableTokens[ti].data(), capturedTokenCounts[ti])
                : std::span<const Token>{};
            translated_gfx_detail::SyncTranslatedTableUmaTextures(
                *self, vt.titleHandle, vt.verifyCount, recordedTexUpload, nullptr, tableTokens);
        }
        if (recordedTexUpload) {
            self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            state.InvalidateBindFilter();
            return false;
        }
        for (UINT ti = 0u; ti < snap.viewTableCount; ++ti) {
            const auto& vt = snap.viewTables[ti];
            if (vt.umaRefreshCount == 0u || !vt.mayAccessBufferSrv) {
                continue;
            }
            PreScannedTableUmaHint umaHint{};
            if (vt.umaHintValid) {
                umaHint.srvTokenCount = vt.umaHintSrvCount;
                umaHint.tokenDigestLo = vt.umaHintDigestLo;
                umaHint.tokenDigestHi = vt.umaHintDigestHi;
                if (vt.umaHintIndexCount == vt.umaHintSrvCount) {
                    umaHint.srvTokenIndices = std::span<const uint16_t>(
                        vt.umaHintIndices.data(), vt.umaHintIndexCount);
                }
                umaHint.valid = true;
            }
            const auto tableTokens = (capturedTokenCounts[ti] > 0u)
                ? std::span<const Token>(tlsTableTokens[ti].data(), capturedTokenCounts[ti])
                : std::span<const Token>{};
            ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
            (void)RefreshTranslatedTableUmaBuffers(
                tableRefreshCtx, descriptors, vt.titleHandle, vt.umaRefreshCount,
                tableTokens,
                umaHint.valid ? &umaHint : nullptr);
        }
    }

    if (!snap.boundAliasTwins.empty()) {
        // Resolve per-source writes on this list even when the descriptors have
        // not changed. Unrelated alias writes do not invalidate the bind cache.
        SyncCrossFormatAliasTwinsBeforeCompute(
            self, desktop,
            snap.boundAliasTwins.data(), static_cast<UINT>(snap.boundAliasTwins.size()),
            snap.uavBarrierResources.data(), snap.uavBarrierCount);
    }
    const auto uavs = std::span(snap.uavBarrierResources).first(snap.uavBarrierCount);
    {
        ScopedPhaseTimer subNativeRec(GetPhaseProfileCounters().computeSubNativeRecTicks);
        desktop->Dispatch(groupsX, groupsY, groupsZ);
        self->EnqueuePostDispatchUavBarriers(uavs, snap.needsGlobalUavBarrier);
    }
    // A compute snapshot has one stage and shares its coverage state across
    // both write kinds. Reuse the recorded union with the per-kind write proof.
    const bool unknownBufferWrites = access.HasUnknownBufferWrites(snap.hasUnknownUavWrites, false);
    TraceIndirectProducer(*self, plan.sourceSha256.data(), uavs.data(),
        access.mayWriteBufferUav ? snap.uavBarrierCount : 0u, nullptr, 0u, unknownBufferWrites, false);
    if (access.mayWriteTextureUav) {
        const bool unknownTextureWrites = access.HasUnknownTextureWrites(snap.hasUnknownUavWrites, false);
        MarkCrossFormatAliasSourcesAfterCompute(uavs, unknownTextureWrites);
    }
    self->computeRecording.NotifyFastTranslatedDesktopBind();
    pc_compat::scarlett_compute::GetComputeDispatchCounters()
        .nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
    pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters()
        .recorded.fetch_add(1ull, std::memory_order_relaxed);
    return true;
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

bool OptSpecialUdHelper::ResolveViewBias(
    void* raw, uint8_t rootSlot, uint32_t& outBiasBytes) noexcept
{
    outBiasBytes = 0u;
    static_cast<void>(raw);
    static_cast<void>(rootSlot);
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
    if (!staged.bound) {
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

bool RetainObjectForAmbientPassTrampoline(void* ctx, IUnknown* obj) noexcept
{
    auto* self = static_cast<ScarlettCommandList*>(ctx);
    return self && obj && self->computeRecording.RetainExternalObject(obj);
}

bool IsBvh4Constructor(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& pso) noexcept
{
    // ConstructBVH4 and PT_ConstructBVH4 both use root 0 for the BVH header.
    constexpr std::array<unsigned char, 16> construct = {
        0x91, 0xCC, 0xA6, 0x4E, 0x97, 0x2B, 0xA7, 0xB9, 0xEB, 0x12, 0x6E, 0x12, 0xF3, 0x80, 0x66, 0xDC};
    constexpr std::array<unsigned char, 16> constructPt = {
        0xA7, 0xC7, 0xC9, 0xF8, 0xFD, 0xD4, 0x7D, 0x2B, 0x05, 0x21, 0x08, 0xF0, 0x8F, 0x19, 0xA9, 0xD0};
    return pso.hasHash && (pso.shaderHash == construct || pso.shaderHash == constructPt);
}

namespace {

constexpr UINT64 ComputeMipDimension64(UINT64 base, UINT mip) noexcept
{
    if (base == 0ull) {
        return 0ull;
    }
    if (mip >= 64u) {
        return 1ull;
    }
    const UINT64 scaled = base >> mip;
    return scaled ? scaled : 1ull;
}

constexpr UINT ComputeMipDimension32(UINT base, UINT mip) noexcept
{
    if (base == 0u) {
        return 0u;
    }
    if (mip >= 32u) {
        return 1u;
    }
    const UINT scaled = base >> mip;
    return scaled ? scaled : 1u;
}

struct ResolvedTextureSubresourceView {
    D3D12_RESOURCE_DESC viewDesc{};
    UINT firstMip = 0u;
    UINT planeSlice = 0u;
    bool is2D = false;
    bool is3D = false;
};

bool ResolveTextureUavSubresourceView(
    const D3D12_RESOURCE_DESC& resDesc,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& uavDesc,
    ResolvedTextureSubresourceView& out) noexcept
{
    out = {};
    if (resDesc.Width == 0ull || resDesc.Height == 0u || resDesc.SampleDesc.Count > 1u) {
        return false;
    }
    const UINT totalMips = pc_compat::view_reconcile_detail::EffectiveResourceMipLevels(resDesc);
    const UINT totalSlices = pc_compat::view_reconcile_detail::EffectiveResourceArrayOrDepth(resDesc);
    const bool isDefaultDesc = (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN);
    D3D12_UAV_DIMENSION effDim = uavDesc.ViewDimension;
    if (isDefaultDesc) {
        switch (resDesc.Dimension) {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            effDim = (totalSlices > 1u) ? D3D12_UAV_DIMENSION_TEXTURE1DARRAY : D3D12_UAV_DIMENSION_TEXTURE1D;
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
            effDim = (totalSlices > 1u) ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            effDim = D3D12_UAV_DIMENSION_TEXTURE3D;
            break;
        default:
            return false;
        }
    }

    UINT mipSlice = 0u;
    UINT planeSlice = 0u;
    UINT viewDepthOrSlices = 1u;
    switch (effDim) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:
        if (resDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
            return false;
        }
        mipSlice = isDefaultDesc ? 0u : uavDesc.Texture1D.MipSlice;
        if (mipSlice >= totalMips) {
            return false;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
        if (resDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
            return false;
        }
        mipSlice = isDefaultDesc ? 0u : uavDesc.Texture1DArray.MipSlice;
        const UINT firstSlice = isDefaultDesc ? 0u : uavDesc.Texture1DArray.FirstArraySlice;
        const UINT reqSlices = isDefaultDesc ? UINT(-1) : uavDesc.Texture1DArray.ArraySize;
        if (mipSlice >= totalMips || firstSlice >= totalSlices || reqSlices == 0u) {
            return false;
        }
        const UINT remaining = totalSlices - firstSlice;
        if (reqSlices != UINT(-1) && reqSlices > remaining) {
            return false;
        }
        viewDepthOrSlices = (reqSlices == UINT(-1)) ? remaining : reqSlices;
        break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE2D:
        if (resDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return false;
        }
        mipSlice = isDefaultDesc ? 0u : uavDesc.Texture2D.MipSlice;
        planeSlice = isDefaultDesc ? 0u : uavDesc.Texture2D.PlaneSlice;
        if (mipSlice >= totalMips) {
            return false;
        }
        out.is2D = true;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
        if (resDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return false;
        }
        mipSlice = isDefaultDesc ? 0u : uavDesc.Texture2DArray.MipSlice;
        planeSlice = isDefaultDesc ? 0u : uavDesc.Texture2DArray.PlaneSlice;
        const UINT firstSlice = isDefaultDesc ? 0u : uavDesc.Texture2DArray.FirstArraySlice;
        const UINT reqSlices = isDefaultDesc ? UINT(-1) : uavDesc.Texture2DArray.ArraySize;
        if (mipSlice >= totalMips || firstSlice >= totalSlices || reqSlices == 0u) {
            return false;
        }
        const UINT remaining = totalSlices - firstSlice;
        if (reqSlices != UINT(-1) && reqSlices > remaining) {
            return false;
        }
        viewDepthOrSlices = (reqSlices == UINT(-1)) ? remaining : reqSlices;
        break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
        if (resDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            return false;
        }
        mipSlice = isDefaultDesc ? 0u : uavDesc.Texture3D.MipSlice;
        if (mipSlice >= totalMips) {
            return false;
        }
        const UINT mipDepth = pc_compat::view_reconcile_detail::EffectiveMipDepth3D(totalSlices, mipSlice);
        const UINT firstW = isDefaultDesc ? 0u : uavDesc.Texture3D.FirstWSlice;
        const UINT reqW = isDefaultDesc ? UINT(-1) : uavDesc.Texture3D.WSize;
        if (firstW >= mipDepth || reqW == 0u) {
            return false;
        }
        const UINT remaining = mipDepth - firstW;
        if (reqW != UINT(-1) && reqW > remaining) {
            return false;
        }
        viewDepthOrSlices = (reqW == UINT(-1)) ? remaining : reqW;
        out.is3D = true;
        break;
    }
    default:
        return false;
    }

    if (viewDepthOrSlices == 0u || viewDepthOrSlices > 0xFFFFu) {
        return false;
    }
    out.viewDesc = resDesc;
    out.viewDesc.Width = ComputeMipDimension64(resDesc.Width, mipSlice);
    out.viewDesc.Height = (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
        ? 1u
        : ComputeMipDimension32(resDesc.Height, mipSlice);
    out.viewDesc.DepthOrArraySize = static_cast<UINT16>(viewDepthOrSlices);
    out.viewDesc.MipLevels = 1u;
    out.planeSlice = planeSlice;
    return out.viewDesc.Width != 0ull && out.viewDesc.Height != 0u;
}

bool ResolveTexture2DSrvSubresourceView(
    const D3D12_RESOURCE_DESC& resDesc,
    const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc,
    ResolvedTextureSubresourceView& out) noexcept
{
    out = {};
    if (resDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        resDesc.Width == 0ull || resDesc.Height == 0u ||
        resDesc.SampleDesc.Count > 1u) {
        return false;
    }
    const UINT totalMips = pc_compat::view_reconcile_detail::EffectiveResourceMipLevels(resDesc);
    const UINT totalSlices = pc_compat::view_reconcile_detail::EffectiveResourceArrayOrDepth(resDesc);
    const bool isDefaultDesc = (srvDesc.ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN);
    D3D12_SRV_DIMENSION effDim = srvDesc.ViewDimension;
    if (isDefaultDesc) {
        effDim = (totalSlices > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
    }
    if (effDim != D3D12_SRV_DIMENSION_TEXTURE2D) {
        return false;
    }
    const UINT mostDetailedMip = isDefaultDesc ? 0u : srvDesc.Texture2D.MostDetailedMip;
    const UINT reqMips = isDefaultDesc ? UINT(-1) : srvDesc.Texture2D.MipLevels;
    const UINT planeSlice = isDefaultDesc ? 0u : srvDesc.Texture2D.PlaneSlice;
    if (mostDetailedMip >= totalMips || reqMips == 0u) {
        return false;
    }
    const UINT remainingMips = totalMips - mostDetailedMip;
    if (reqMips != UINT(-1) && reqMips > remainingMips) {
        return false;
    }
    const UINT visibleMips = (reqMips == UINT(-1)) ? remainingMips : reqMips;
    if (visibleMips == 0u || visibleMips > 0xFFFFu) {
        return false;
    }
    out.viewDesc = resDesc;
    out.viewDesc.Width = ComputeMipDimension64(resDesc.Width, mostDetailedMip);
    out.viewDesc.Height = ComputeMipDimension32(resDesc.Height, mostDetailedMip);
    out.viewDesc.DepthOrArraySize = 1u;
    out.viewDesc.MipLevels = static_cast<UINT16>(visibleMips);
    out.firstMip = mostDetailedMip;
    out.planeSlice = planeSlice;
    out.is2D = true;
    return out.viewDesc.Width != 0ull && out.viewDesc.Height != 0u;
}

// Mirror records for a default lazy SRV can still name the depth backing's
// format. Validate it as depth only when the backing actually supports DSVs.
bool IsAmbientDepthViewFormat(DXGI_FORMAT fmt, bool defaultDepthView) noexcept
{
    if (defaultDepthView) {
        const auto dsv = pc_compat::DefaultDsvFormatForTypeless(fmt);
        fmt = pc_compat::MapDepthFormatToSrvFormat(dsv != DXGI_FORMAT_UNKNOWN ? dsv : fmt);
    }
    return fmt == DXGI_FORMAT_R32_FLOAT || fmt == DXGI_FORMAT_R16_UNORM ||
           (pc_compat::IsDepthStencilSrvViewFormat(fmt) && !pc_compat::IsStencilSrvViewFormat(fmt));
}

// Resolve the original mirror identity even when the bound SRV names stencil.
bool TryReadAmbientToken(const AmbientBoundTable& tbl, UINT descIdx,
    pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok) noexcept
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    if (!tbl.bound || tbl.titleHandle < 0x10000ull || descIdx >= tbl.resolvedCount) {
        return false;
    }
    if (tbl.hasPrefetchedToken && tbl.prefetchedDescIndex == descIdx) {
        tok = tbl.prefetchedToken;
    } else if (!pc_compat::detail::SehCopyCurrentProcessMemory(
                   &tok,
                   reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(tbl.titleHandle)) +
                       static_cast<SIZE_T>(descIdx) * sizeof(Bridge::CpuMirrorToken),
                   sizeof(tok))) {
        return false;
    }
    return tok.magic == Bridge::kCpuMirrorTokenMagic;
}

} // namespace

bool TryResolveAmbientTableView(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* viewHeap,
    UINT descriptorIncrement,
    UINT viewHeapSize,
    const std::array<AmbientBoundTable, 4u>& ambientTables,
    pc_compat::ScarlettTranslatedAmbientPass::TableSlotRef slotRef,
    bool expectUav,
    D3D12_RESOURCE_DESC& outResDesc,
    DXGI_FORMAT& outViewFormat,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpuHandle,
    ComPtr<ID3D12Resource>* outResource,
    UINT* outFirstMip) noexcept
{
    outResDesc = {};
    outViewFormat = DXGI_FORMAT_UNKNOWN;
    outGpuHandle = {};
    if (outResource) {
        outResource->Reset();
    }
    if (outFirstMip) {
        *outFirstMip = 0u;
    }
    if (!descriptors || !viewHeap || descriptorIncrement == 0u ||
        slotRef.rootParam >= ambientTables.size()) {
        return false;
    }
    const AmbientBoundTable& tbl = ambientTables[slotRef.rootParam];
    const UINT descIdx = slotRef.DescriptorIndex();
    if (!tbl.bound || tbl.titleHandle < 0x10000ull ||
        descIdx >= tbl.resolvedCount ||
        UINT64{tbl.heapIndex} + UINT64{descIdx} >= UINT64{viewHeapSize}) {
        return false;
    }
    pc_compat::ScarlettDescriptorBridge::CpuMirrorToken tok{};
    if (!TryReadAmbientToken(tbl, descIdx, tok)) {
        return false;
    }
    ComPtr<ID3D12Resource> res;
    ResolvedTextureSubresourceView view{};
    if (expectUav) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        bool isNull = false;
        if (!pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                descriptors, tok, res, isNull, &uavDesc) || isNull || !res) {
            return false;
        }
        const auto resDesc = res->GetDesc();
        if (!ResolveTextureUavSubresourceView(resDesc, uavDesc, view) ||
            view.planeSlice != 0u || (!view.is2D && !view.is3D)) {
            return false;
        }
        outViewFormat = uavDesc.Format != DXGI_FORMAT_UNKNOWN ? uavDesc.Format : resDesc.Format;
    } else {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        descriptors->InspectCpuMirrorSrv(tok, srvDesc, res);
        if (!res) {
            return false;
        }
        const auto resDesc = res->GetDesc();
        const bool defaultFormat = srvDesc.Format == DXGI_FORMAT_UNKNOWN;
        const auto viewFormat = defaultFormat ? resDesc.Format : srvDesc.Format;
        if (!IsAmbientDepthViewFormat(viewFormat, defaultFormat &&
                (resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u) ||
            !ResolveTexture2DSrvSubresourceView(resDesc, srvDesc, view) || view.planeSlice != 0u) {
            return false;
        }
        outViewFormat = viewFormat;
    }
    outResDesc = view.viewDesc;
    if (outResource) {
        *outResource = std::move(res);
    }
    if (outFirstMip) {
        *outFirstMip = view.firstMip;
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE heapStart = viewHeap->GetGPUDescriptorHandleForHeapStart();
    outGpuHandle.ptr =
        heapStart.ptr + UINT64{tbl.heapIndex + descIdx} * UINT64{descriptorIncrement};
    return outGpuHandle.ptr != 0ull;
}

bool TryFindAmbientDepthFallbackView(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* viewHeap,
    UINT descriptorIncrement,
    UINT viewHeapSize,
    const std::array<AmbientBoundTable, 4u>& ambientTables,
    pc_compat::ScarlettTranslatedAmbientPass::TableSlotRef preferredSlot,
    UINT64 targetWidth,
    UINT targetHeight,
    D3D12_RESOURCE_DESC& outResDesc,
    DXGI_FORMAT& outViewFormat,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpuHandle,
    ComPtr<ID3D12Resource>* outResource,
    UINT* outFirstMip) noexcept
{
    outResDesc = {};
    outViewFormat = DXGI_FORMAT_UNKNOWN;
    outGpuHandle = {};
    if (outResource) outResource->Reset();
    if (outFirstMip) *outFirstMip = 0u;
    if (!descriptors || !viewHeap || descriptorIncrement == 0u ||
        preferredSlot.rootParam >= ambientTables.size()) {
        return false;
    }
    const auto& table = ambientTables[preferredSlot.rootParam];
    const UINT preferredIndex = preferredSlot.DescriptorIndex();
    if (!table.bound || UINT64{table.heapIndex} + preferredIndex >= viewHeapSize) {
        return false;
    }
    pc_compat::ScarlettDescriptorBridge::CpuMirrorToken token{};
    if (!TryReadAmbientToken(table, preferredIndex, token)) return false;
    D3D12_SHADER_RESOURCE_VIEW_DESC preferredSrv{};
    ComPtr<ID3D12Resource> preferredResource;
    descriptors->InspectCpuMirrorSrv(token, preferredSrv, preferredResource);
    if (!preferredResource) return false;
    const auto preferredDesc = preferredResource->GetDesc();
    ResolvedTextureSubresourceView preferredView{};
    // Only a known stencil binding can identify the corresponding depth plane.
    // A different DSV with equal dimensions is never evidence of identity.
    if (!(preferredDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        !pc_compat::IsStencilSrvViewFormat(preferredSrv.Format) ||
        !ResolveTexture2DSrvSubresourceView(preferredDesc, preferredSrv, preferredView) ||
        preferredView.planeSlice != 1u ||
        preferredView.viewDesc.Width != targetWidth ||
        preferredView.viewDesc.Height != targetHeight) {
        return false;
    }
    constexpr UINT kMaxFallbackSlots = 512u;
    const UINT count = (std::min)({table.resolvedCount, viewHeapSize - table.heapIndex, kMaxFallbackSlots});
    for (UINT i = 0u; i < count; ++i) {
        if (i == preferredIndex) continue;
        D3D12_RESOURCE_DESC candidateDesc{};
        DXGI_FORMAT candidateFormat{};
        D3D12_GPU_DESCRIPTOR_HANDLE candidateHandle{};
        ComPtr<ID3D12Resource> candidateResource;
        UINT candidateMip = 0u;
        if (TryResolveAmbientTableView(descriptors, viewHeap, descriptorIncrement, viewHeapSize,
                ambientTables, {preferredSlot.rootParam, i * 8u}, false,
                candidateDesc, candidateFormat, candidateHandle, &candidateResource, &candidateMip) &&
            candidateResource.Get() == preferredResource.Get() &&
            candidateMip == preferredView.firstMip &&
            candidateDesc.MipLevels == preferredView.viewDesc.MipLevels &&
            candidateDesc.Width == targetWidth && candidateDesc.Height == targetHeight) {
            outResDesc = candidateDesc;
            outViewFormat = candidateFormat;
            outGpuHandle = candidateHandle;
            if (outResource) *outResource = std::move(candidateResource);
            if (outFirstMip) *outFirstMip = candidateMip;
            return true;
        }
    }
    return false;
}

bool CollectAndSyncOptUavShadows(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    const UmaBufferRefreshContext& tableRefreshCtx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    std::span<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* const> leases,
    std::span<const OptDirectUavShadowTable> directTables,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& synced) noexcept
try
{
    if (!descriptors || (leases.empty() && directTables.empty())) {
        return true;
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
            return true;
        }
    }
    using Shadow = pc_compat::ScarlettDescriptorBridge::UavShadowEntry;
    constexpr size_t kCleanShadowSlots = 32u;
    struct ShadowScratch {
        std::vector<Shadow> candidates;
        std::vector<Shadow> directScratch;
        struct CleanReadOnlyEntry {
            const ScarlettCommandList* list = nullptr;
            UINT64 recGen = 0ull;
            const ID3D12Resource* shadowRes = nullptr;
            const ID3D12Resource* srcRes = nullptr;
            UINT64 srcOffset = 0ull;
            UINT64 bytes = 0ull;
            uint64_t srcWriteEpoch = 0ull;
        };
        std::array<CleanReadOnlyEntry, kCleanShadowSlots> cleanRo{};
        uint8_t nextCleanVictim = 0u;
    };
    static thread_local ShadowScratch tlsShadow{};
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
        const UINT found = descriptors->CollectUavShadowsForGpuRange(
            D3D12_GPU_DESCRIPTOR_HANDLE{table.titleHandle}, table.count, directScratch);
        auto* const cached = table.cacheEntry;
        if (cached && cached->valid && cached->isDirectVisible &&
            cached->titleHandle == table.titleHandle && cached->resolvedCount == table.count) {
            cached->uavShadowChecked = true;
            cached->hasDirectUavShadows = found != 0u;
        }
        candidates.insert(candidates.end(), directScratch.begin(), directScratch.end());
    }
    // Reserve the copy-back list before recording any pre-copies.
    synced.reserve(candidates.size());
    bool failedDepthSync = false;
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
        const auto shadowDesc = shadowRes->GetDesc();
        bool isCleanReadOnlyBufShadow = false;
        UINT64 roCopyOffset = 0ull;
        UINT64 roCopyBytes = 0ull;
        uint64_t curSrcWriteEpoch = 0ull;
        if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            const auto plan = binding_common::PlanBufferShadowCopy(entry, shadowDesc);
            const bool umaSynced = RefreshBufferShadowSource(
                tableRefreshCtx, entry, plan.bytes, false, false);
            if (entry.readOnly && plan.bytes > 0ull) {
                roCopyOffset = entry.srcByteOffset;
                roCopyBytes = plan.bytes;
                curSrcWriteEpoch =
                    pc_compat::GpuWrittenResourceTracker::Instance().QueryAliasWriteEpoch(srcRes);
                if (!umaSynced) {
                    for (const auto& ce : tlsShadow.cleanRo) {
                        if (ce.list == self &&
                            ce.recGen == self->recordingGeneration &&
                            ce.shadowRes == shadowRes &&
                            ce.srcRes == srcRes &&
                            ce.srcOffset == roCopyOffset &&
                            ce.bytes == roCopyBytes &&
                            ce.srcWriteEpoch == curSrcWriteEpoch) {
                            isCleanReadOnlyBufShadow = true;
                            break;
                        }
                    }
                }
            }
        }
        if (isCleanReadOnlyBufShadow) {
            return;
        }
        bool clobbered = false;
        if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(srcRes),
                true, self->transferResources, &clobbered)) {
            self->NotifyIndirectClampBarrierOrWrite(shadowRes);
            synced.push_back(entry);
            if (entry.readOnly && roCopyBytes > 0ull) {
                bool updated = false;
                for (auto& ce : tlsShadow.cleanRo) {
                    if (ce.list == self && ce.recGen == self->recordingGeneration &&
                        ce.shadowRes == shadowRes && ce.srcRes == srcRes &&
                        ce.srcOffset == roCopyOffset && ce.bytes == roCopyBytes) {
                        ce.srcWriteEpoch = curSrcWriteEpoch;
                        updated = true;
                        break;
                    }
                }
                if (!updated) {
                    const size_t slot = static_cast<size_t>(
                        tlsShadow.nextCleanVictim++ & (kCleanShadowSlots - 1u));
                    tlsShadow.cleanRo[slot] = ShadowScratch::CleanReadOnlyEntry{
                        self, self->recordingGeneration, shadowRes, srcRes,
                        roCopyOffset, roCopyBytes, curSrcWriteEpoch};
                }
            }
        } else if (entry.isDepthStencil) {
            self->recordingStatus = DXGI_ERROR_UNSUPPORTED;
            failedDepthSync = true;
        }
        if (clobbered) self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
    };
    for (const auto& entry : candidates) {
        preSyncEntry(entry);
        if (failedDepthSync) return false;
    }
    return true;
}
catch (...) {
    return false;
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
            state.bindSame.valid = false;
        }
        if (state.samplerHeap != heaps.sampler) {
            state.bindSame.valid = false;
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
    out.hasSlotStrides = (plan.cs.featureMask & cache::kFeatSlotStrides) != 0u;
    out.needsBindlessUmaRefresh = cache::NeedsBindlessHeapUmaRefresh(plan.cs.featureMask);
    out.hasRootDescriptors = !plan.rootDescriptors.empty();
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
            case cache::kUserBvhEmpty:
                out.readsBvhState = true;
                break;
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
            case cache::kUserMemoryBase:
            case cache::kUserViewBias:
            case cache::kUserNanSlot:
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
    out.hasAnyTableUd = false;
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
            out.hasAnyTableUd = true;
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
