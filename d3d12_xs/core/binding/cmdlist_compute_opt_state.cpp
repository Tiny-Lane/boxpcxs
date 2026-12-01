// Optimized translated-compute state caches, token/CBV hashing,
// cross-format alias twin scanning/sync, bind-same fast path, special
// user-data helper, ambient bound-table resolution, direct UAV shadow sync,
// and heap/pipeline/root-VA state application helpers.

#include "cmdlist_binding_internal.h"
#include "binding_internal.h"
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
    const ScarlettCommandList* list,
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

bool CopyOptTableBytesFast(void* dst, const void* src, SIZE_T bytes) noexcept
{
    if (bytes == 0u) {
        return true;
    }
    if (!dst || !src) {
        return false;
    }
    const UINT64 srcAddr = static_cast<UINT64>(reinterpret_cast<uintptr_t>(src));
    uint64_t cpuVa = 0ull;
    if (pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(srcAddr, bytes, &cpuVa) &&
        cpuVa != 0ull) {
        std::memcpy(dst, reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuVa)), bytes);
        return true;
    }
    return pc_compat::detail::SehCopyCurrentProcessMemory(dst, src, bytes);
}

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
        const auto* list = static_cast<const ScarlettCommandList*>(refreshCtx->listKey);
        RefreshComputeTableUmaBuffersSmart(*refreshCtx, list, descriptors, titleHandle, tableCount);
    }
    if (g_currentFallbackUavShadowSync && descriptors) {
        g_currentFallbackUavShadowSync->CollectAndPreSync(
            descriptors, titleHandle, tableCount);
    }
}

void NotifyComputeUmaGpuBufferCopyForIndirectClamp(
    const void* listKey, ID3D12Resource* dstBuffer) noexcept
{
    if (listKey && dstBuffer) {
        const_cast<ScarlettCommandList*>(static_cast<const ScarlettCommandList*>(listKey))
            ->NotifyIndirectClampBarrierOrWrite(dstBuffer);
    }
}

bool HashOptTableTokenPrefix(
    UINT64 titleHandle,
    UINT count,
    uint64_t& outLo,
    uint64_t& outHi) noexcept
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
    if (!CopyOptTableBytesFast(buf, reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleHandle)), byteCount)) {
        return false;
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

OptComputeTableScan ScanOptComputeTableTokens(
    UINT64 titleHandle,
    UINT tableCount) noexcept
try
{
    OptComputeTableScan res{};
    if (titleHandle < 0x10000ull || tableCount == 0u) {
        return res;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT kChunkTokens = 256u;
    constexpr UINT kMaxTrackedCbvSlots = 16u;
    constexpr UINT kMaxTotalCbvHashBytes = 65536u;
    constexpr size_t kQwordsPerToken = sizeof(Bridge::CpuMirrorToken) / sizeof(uint64_t);
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));

    uint64_t h0 = 0xCBF29CE484222325ull;
    uint64_t h1 = 0x9E3779B97F4A7C15ull ^ titleHandle;
    uint64_t srv64H0 = 0xCBF29CE484222325ull;
    uint64_t srv64H1 = 0x9E3779B97F4A7C15ull;
    uint64_t srv128H0 = 0xCBF29CE484222325ull;
    uint64_t srv128H1 = 0x9E3779B97F4A7C15ull;
    UINT totalCbvBytes = 0u;
    bool cbvHashEligible = true;

    for (UINT offset = 0u; offset < tableCount; offset += (std::min)(kChunkTokens, tableCount - offset)) {
        const UINT chunkCount = (std::min)(kChunkTokens, tableCount - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!CopyOptTableBytesFast(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            return OptComputeTableScan{};
        }
        for (UINT i = 0u; i < chunkCount; ++i) {
            const auto& tok = chunk[i];
            const UINT slotIdx = offset + i;
            uint64_t q[kQwordsPerToken];
            std::memcpy(q, &tok, sizeof(q));
            const uint64_t anyBits = q[0] | q[1] | q[2] | q[3];
            HashOptTokenStep(q, h0, h1);
            if (anyBits == 0ull) {
                continue;
            }
            res.populatedEnd = slotIdx + 1u;
            FinalizeOptTokenDigest(h0, h1, res.populatedEnd, res.populatedDigestLo, res.populatedDigestHi);
            if (tok.magic == Bridge::kCpuMirrorTokenMagic) {
                const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                res.hasAnyToken = true;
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
                        if (cbvBytes == 0u) {
                            // Empty CBV carries no payload bytes to hash.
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
                    res.uavTokens.push_back(tok);
                } else if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) {
                    res.hasSrvOrLazySrvToken = true;
                    res.srvTokens.push_back(tok);
                    if (slotIdx < 128u) {
                        const uint64_t srvQ[4] = {
                            (static_cast<uint64_t>(tok.kindAndGen) << 32u) | static_cast<uint64_t>(tok.view.recordId),
                            static_cast<uint64_t>(tok.view.encodedStride),
                            tok.view.contentHash,
                            tok.view.reserved};
                        ++res.umaSrv128Count;
                        res.umaSrvLastSlot128 = slotIdx + 1u;
                        HashOptTokenStep(srvQ, srv128H0, srv128H1);
                        if (slotIdx < 64u) {
                            ++res.umaSrv64Count;
                            res.umaSrvLastSlot64 = slotIdx + 1u;
                            HashOptTokenStep(srvQ, srv64H0, srv64H1);
                        }
                    }
                } else if (kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
                    res.hasDeferredUmaTexToken = true;
                }
            } else {
                res.hasNonTokenNonZero = true;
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
    res.scannedCount = tableCount;
    if (res.populatedEnd == 0u) {
        FinalizeOptTokenDigest(
            0xCBF29CE484222325ull, 0x9E3779B97F4A7C15ull ^ titleHandle,
            0u, res.populatedDigestLo, res.populatedDigestHi);
    }
    FinalizeOptTokenDigest(h0, h1, tableCount, res.tokenDigestLo, res.tokenDigestHi);
    if (res.umaSrv64Count > 0u) {
        FinalizeOptTokenDigest(srv64H0, srv64H1, res.umaSrv64Count, res.umaSrv64DigestLo, res.umaSrv64DigestHi);
    }
    if (res.umaSrv128Count > 0u) {
        FinalizeOptTokenDigest(srv128H0, srv128H1, res.umaSrv128Count, res.umaSrv128DigestLo, res.umaSrv128DigestHi);
    }
    res.cacheable = (!res.hasCbvToken || res.cbvPayloadsHashed);
    return res;
}
catch (...) {
    return {};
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
    UINT64 inRecGen,
    UINT64 inCopyEpoch) noexcept
{
    list = inList;
    desktop = inDesktop;
    recGen = inRecGen;
    bindingIdentity = inList->bindingIdentity;
    copyEpoch = inCopyEpoch;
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
    uavResCacheBridge = nullptr;
    uavResCacheEpoch = 0ull;
    bindFilterEpoch = UINT64_MAX;
    InvalidateBindFilter();
    for (auto& e : tableCache) {
        e.valid = false;
    }
    tableSetVictim.fill(0u);
    for (auto& m : umaMemo) {
        m.valid = false;
    }
    umaSetVictim.fill(0u);
    for (auto& u : uavResCache) {
        u.valid = false;
    }
}

void OptComputeListState::OnCopyEpochChanged(UINT64 newCopyEpoch) noexcept
{
    copyEpoch = newCopyEpoch;
    bindSame.valid = false;
    for (auto& e : tableCache) {
        if (e.valid && !e.isSampler) {
            e.valid = false;
        }
    }
    for (auto& m : umaMemo) {
        m.valid = false;
    }
}

void OptComputeListState::EnsureUavResCacheEpoch(
    const pc_compat::ScarlettDescriptorBridge* bridge,
    uint64_t directMirrorEpoch) noexcept
{
    if (uavResCacheBridge != bridge || uavResCacheEpoch != directMirrorEpoch) {
        uavResCacheBridge = bridge;
        uavResCacheEpoch = directMirrorEpoch;
        for (auto& u : uavResCache) {
            u.valid = false;
        }
    }
}

ID3D12Resource* OptComputeListState::FindCachedUavRes(
    const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok) const noexcept
{
    const size_t idx =
        ((static_cast<size_t>(tok.view.recordId) * 2654435761u) ^
         static_cast<size_t>(tok.view.reserved) ^
         (static_cast<size_t>(tok.kindAndGen) >> 4u)) & (kUavResCacheSlots - 1u);
    const auto& e = uavResCache[idx];
    if (e.valid && e.recordId == tok.view.recordId &&
        e.kindAndGen == tok.kindAndGen &&
        e.encodedStride == tok.view.encodedStride && e.reserved == tok.view.reserved) {
        return e.resource;
    }
    return nullptr;
}

void OptComputeListState::StoreCachedUavRes(
    const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok,
    ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return;
    }
    const size_t idx =
        ((static_cast<size_t>(tok.view.recordId) * 2654435761u) ^
         static_cast<size_t>(tok.view.reserved) ^
         (static_cast<size_t>(tok.kindAndGen) >> 4u)) & (kUavResCacheSlots - 1u);
    uavResCache[idx] = UavResCacheEntry{
        true, tok.view.recordId, tok.kindAndGen, tok.view.encodedStride, tok.view.reserved, resource};
}

size_t OptComputeListState::HashHandleSet(UINT64 titleHandle, size_t setMask) noexcept
{
    uint64_t h = titleHandle >> 5u;
    h ^= h >> 33u;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33u;
    return static_cast<size_t>(h) & setMask;
}

size_t OptComputeListState::HashUmaSet(uint64_t k0, uint64_t k1) noexcept
{
    uint64_t h = k0 ^ (k1 * 0x9E3779B97F4A7C15ull);
    h ^= h >> 33u;
    return static_cast<size_t>(h) & (kUmaMemoSets - 1u);
}

const OptComputeListState::TableCacheEntry* OptComputeListState::FindTable(UINT64 titleHandle, UINT requestedCount) const noexcept
{
    const size_t base = HashHandleSet(titleHandle, kTableCacheSets - 1u) * kTableCacheWays;
    for (size_t w = 0u; w < kTableCacheWays; ++w) {
        const auto& e = tableCache[base + w];
        if (e.valid && e.titleHandle == titleHandle && e.requestedCount == requestedCount) {
            return &e;
        }
    }
    return nullptr;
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

bool OptComputeListState::AlreadyRefreshedUmaBySrvDigest(
    UINT srvCount, uint64_t dLo, uint64_t dHi,
    uint64_t directMirrorEpoch, UINT64 registryEpoch) const noexcept
{
    const size_t base = HashUmaSet(dLo, dHi ^ static_cast<uint64_t>(srvCount)) * kUmaMemoWays;
    for (size_t w = 0u; w < kUmaMemoWays; ++w) {
        const auto& m = umaMemo[base + w];
        if (m.valid && m.isSrvDigestKey && m.scanCount == srvCount &&
            m.digestLo == dLo && m.digestHi == dHi &&
            m.directMirrorEpoch == directMirrorEpoch &&
            m.registryEpoch == registryEpoch) {
            return true;
        }
    }
    return false;
}

void OptComputeListState::RecordUmaRefreshBySrvDigest(
    UINT srvCount, uint64_t dLo, uint64_t dHi,
    uint64_t directMirrorEpoch, UINT64 registryEpoch) noexcept
{
    const size_t setIdx = HashUmaSet(dLo, dHi ^ static_cast<uint64_t>(srvCount));
    const size_t base = setIdx * kUmaMemoWays;
    size_t emptyWay = kUmaMemoWays;
    for (size_t w = 0u; w < kUmaMemoWays; ++w) {
        auto& m = umaMemo[base + w];
        if (m.valid && m.isSrvDigestKey && m.scanCount == srvCount &&
            m.digestLo == dLo && m.digestHi == dHi) {
            m = UmaMemoEntry{true, true, 0ull, srvCount, dLo, dHi, directMirrorEpoch, registryEpoch};
            return;
        }
        if (!m.valid && emptyWay == kUmaMemoWays) {
            emptyWay = w;
        }
    }
    const size_t victimWay = (emptyWay < kUmaMemoWays)
        ? emptyWay
        : static_cast<size_t>(umaSetVictim[setIdx]++ & (kUmaMemoWays - 1u));
    umaMemo[base + victimWay] =
        UmaMemoEntry{true, true, 0ull, srvCount, dLo, dHi, directMirrorEpoch, registryEpoch};
}

bool OptComputeListState::AlreadyRefreshedUma(
    UINT64 titleHandle, UINT scanCount, uint64_t dLo, uint64_t dHi,
    uint64_t directMirrorEpoch, UINT64 registryEpoch) const noexcept
{
    const size_t base = HashUmaSet(titleHandle >> 5u, static_cast<uint64_t>(scanCount)) * kUmaMemoWays;
    for (size_t w = 0u; w < kUmaMemoWays; ++w) {
        const auto& m = umaMemo[base + w];
        if (m.valid && !m.isSrvDigestKey && m.titleHandle == titleHandle &&
            m.scanCount >= scanCount && m.digestLo == dLo && m.digestHi == dHi &&
            m.directMirrorEpoch == directMirrorEpoch &&
            m.registryEpoch == registryEpoch) {
            return true;
        }
    }
    return false;
}

void OptComputeListState::RecordUmaRefresh(
    UINT64 titleHandle, UINT scanCount, uint64_t dLo, uint64_t dHi,
    uint64_t directMirrorEpoch, UINT64 registryEpoch) noexcept
{
    const size_t setIdx = HashUmaSet(titleHandle >> 5u, static_cast<uint64_t>(scanCount));
    const size_t base = setIdx * kUmaMemoWays;
    size_t emptyWay = kUmaMemoWays;
    for (size_t w = 0u; w < kUmaMemoWays; ++w) {
        auto& m = umaMemo[base + w];
        if (m.valid && !m.isSrvDigestKey && m.titleHandle == titleHandle && m.scanCount == scanCount) {
            m = UmaMemoEntry{true, false, titleHandle, scanCount, dLo, dHi, directMirrorEpoch, registryEpoch};
            return;
        }
        if (!m.valid && emptyWay == kUmaMemoWays) {
            emptyWay = w;
        }
    }
    const size_t victimWay = (emptyWay < kUmaMemoWays)
        ? emptyWay
        : static_cast<size_t>(umaSetVictim[setIdx]++ & (kUmaMemoWays - 1u));
    umaMemo[base + victimWay] =
        UmaMemoEntry{true, false, titleHandle, scanCount, dLo, dHi, directMirrorEpoch, registryEpoch};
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
    for (size_t i = 0u; i < kSlots; ++i) {
        auto& st = pool->states[i];
        if (st.list == self) {
            if (st.bindingIdentity != self->bindingIdentity || st.desktop != desktop ||
                st.recGen != self->recordingGeneration) {
                st.ResetForGeneration(self, desktop, self->recordingGeneration, self->cpuCopyMutationEpoch);
            } else if (st.copyEpoch != self->cpuCopyMutationEpoch) {
                st.OnCopyEpochChanged(self->cpuCopyMutationEpoch);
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
    state.ResetForGeneration(self, desktop, self->recordingGeneration, self->cpuCopyMutationEpoch);
    return &state;
}

void AppendUniqueResource(std::vector<ID3D12Resource*>& resources, ID3D12Resource* resource)
{
    if (resource && std::find(resources.begin(), resources.end(), resource) == resources.end()) {
        resources.push_back(resource);
    }
}

AliasTableAccess ScanTableAliasAccess(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const OptComputeTableScan* scan,
    bool scanUavs,
    bool collectTextures)
{
    AliasTableAccess access;
    if (!descriptors || !descriptors->CpuCopyMirrorEnabled() ||
        titleHandle < 0x10000ull || tableCount == 0u) {
        return access;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    auto& aliases = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    const bool inspectTwins = aliases.HasActiveTwins();
    access.complete = true;
    access.cacheable = true;
    const auto inspect = [&](const Bridge::CpuMirrorToken& token) {
        const auto kind = token.kindAndGen & 0xFu;
        if (Bridge::IsPendingRawToken(token) || kind == Bridge::kCpuMirrorKindLazySrv ||
            kind == Bridge::kCpuMirrorKindLazyUav || kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
            // Late resolution can change the resource even when the token bytes match.
            access.cacheable = false;
        }
        if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) {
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
                    descriptors, token, resource, isNull, collectTextures ? &view : nullptr)) {
                access.complete = false;
            } else if (!isNull) {
                AppendUniqueResource(access.writers, resource.Get());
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
        } else if (kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
            access.complete = false;
        }
    };
    if (scan && scan->valid && tableCount == scan->scannedCount) {
        access.complete = !scan->hasNonTokenNonZero && !scan->hasDeferredUmaTexToken;
        access.cacheable = !scan->hasLazyToken && !scan->hasPendingRawToken;
        for (const auto& token : scan->srvTokens) {
            inspect(token);
        }
        if (scanUavs) {
            for (const auto& token : scan->uavTokens) {
                inspect(token);
            }
        }
    } else {
        // Sparse valid tables may contain arbitrarily long runs of empty slots.
        constexpr UINT kChunkTokens = 64u;
        Bridge::CpuMirrorToken chunk[kChunkTokens];
        for (UINT offset = 0u; offset < tableCount;) {
            const UINT count = (std::min)(kChunkTokens, tableCount - offset);
            const UINT64 address = titleHandle + UINT64{offset} * sizeof(Bridge::CpuMirrorToken);
            if (address < titleHandle || !CopyOptTableBytesFast(
                    chunk, reinterpret_cast<const void*>(static_cast<UINT_PTR>(address)),
                    static_cast<SIZE_T>(count) * sizeof(Bridge::CpuMirrorToken))) {
                access.complete = false;
                break;
            }
            for (UINT i = 0u; i < count; ++i) {
                const auto& token = chunk[i];
                if (token.magic == Bridge::kCpuMirrorTokenMagic) {
                    inspect(token);
                } else {
                    uint64_t words[4];
                    std::memcpy(words, &token, sizeof(words));
                    if ((words[0] | words[1] | words[2] | words[3]) != 0ull) {
                        access.complete = false;
                    }
                }
            }
            offset += count;
        }
    }
    access.cacheable = access.cacheable && access.complete;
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
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!self || !desktop || !boundTwinResources || boundTwinCount == 0u || !reg.HasActiveTwins()) {
        return;
    }
    (void)uavResources;
    (void)uavCount;
    (void)reg.SyncBoundTwins(
        self->cachedDesktopDevice.Get(),
        desktop,
        self->recordingGeneration,
        boundTwinResources,
        boundTwinCount,
        &self->transferResources,
        nullptr,
        0u,
        +[](void* ctx, ID3D12Resource* res) noexcept {
            return static_cast<ScarlettCommandList*>(ctx)->textureStates.Lookup(res);
        },
        self,
        &RetainExternalObjectForComputeTrampoline,
        self);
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
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& activePso,
    const pc_compat::scarlett_compute::RootSignatureCatalog::Entry& activeRoot,
    const pc_compat::translated_shader_cache::TranslatedComputePlan& plan,
    UINT groupsX,
    UINT groupsY,
    UINT groupsZ,
    UINT rawThreadsX,
    UINT64 curDesktopEpoch,
    UINT64 registryEpoch,
    uint64_t curDirectMirrorEpoch) noexcept
{
    auto& snap = state.bindSame;
    if (!snap.valid ||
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
        if (!HashOptTableTokenPrefix(vt.titleHandle, vt.verifyCount, pLo, pHi) ||
            pLo != vt.prefixDigestLo || pHi != vt.prefixDigestHi) {
            snap.valid = false;
            return false;
        }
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
        if (anyChanged && snap.udCount > 0u) {
            desktop->SetComputeRoot32BitConstants(snap.udParamIndex, snap.udCount, snap.udDwords.data(), 0u);
            state.lastUdParam = snap.udParamIndex;
            state.lastUdCount = snap.udCount;
            std::memcpy(state.lastUdDwords.data(), snap.udDwords.data(),
                        static_cast<size_t>(snap.udCount) * sizeof(uint32_t));
        }
        snap.constEpoch = curConstEpoch;
    }

    if (!snap.boundAliasTwins.empty()) {
        // Resolve per-source writes on this list even when the descriptors have
        // not changed. Unrelated alias writes do not invalidate the bind cache.
        SyncCrossFormatAliasTwinsBeforeCompute(
            self, desktop,
            snap.boundAliasTwins.data(), static_cast<UINT>(snap.boundAliasTwins.size()),
            snap.uavBarrierResources.data(), snap.uavBarrierCount);
    }
    desktop->Dispatch(groupsX, groupsY, groupsZ);
    if (snap.needsGlobalUavBarrier) {
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = nullptr;
        desktop->ResourceBarrier(1u, &uavBarrier);
    } else if (snap.uavBarrierCount > 0u) {
        std::array<D3D12_RESOURCE_BARRIER, OptComputeListState::kMaxBindSameUavBarriers> uavBarriers{};
        const UINT safeBarrierCount = (std::min)(
            snap.uavBarrierCount, static_cast<UINT>(uavBarriers.size()));
        for (UINT k = 0u; k < safeBarrierCount; ++k) {
            uavBarriers[k].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarriers[k].UAV.pResource = snap.uavBarrierResources[k];
        }
        desktop->ResourceBarrier(safeBarrierCount, uavBarriers.data());
    }
    TraceIndirectProducer(*self, plan.sourceSha256.data(), snap.uavBarrierResources.data(),
        snap.uavBarrierCount, nullptr, 0u, snap.hasUnknownUavWrites, false);
    MarkCrossFormatAliasSourcesAfterCompute(
        std::span(snap.uavBarrierResources).first(snap.uavBarrierCount), snap.hasUnknownUavWrites);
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
    const bool ok = ResolveTableViewTitleVaFromHandle(
        h->self, staged.titleHandle, dwordOffset, resolvedVa, &h->cachedViewUav);
    h->hasCachedViewAddr = true;
    h->cachedTableSlot = tableSlot;
    h->cachedDwordOffset = dwordOffset;
    h->cachedViewOk = ok;
    h->cachedViewTitleVa = ok ? resolvedVa : 0ull;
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
    ComPtr<ID3D12Resource>* outResource) noexcept
{
    outResDesc = {};
    outViewFormat = DXGI_FORMAT_UNKNOWN;
    outGpuHandle = {};
    if (outResource) {
        outResource->Reset();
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
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    Bridge::CpuMirrorToken tok{};
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(
            &tok,
            reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(tbl.titleHandle)) +
                static_cast<SIZE_T>(descIdx) * sizeof(Bridge::CpuMirrorToken),
            sizeof(tok))) {
        return false;
    }
    if (tok.magic != Bridge::kCpuMirrorTokenMagic) {
        return false;
    }
    ComPtr<ID3D12Resource> res;
    if (expectUav) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        descriptors->InspectCpuMirrorUav(tok, uavDesc, res);
        if (!res) {
            return false;
        }
        outResDesc = res->GetDesc();
        outViewFormat = (uavDesc.Format != DXGI_FORMAT_UNKNOWN) ? uavDesc.Format : outResDesc.Format;
    } else {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        descriptors->InspectCpuMirrorSrv(tok, srvDesc, res);
        if (!res || srvDesc.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
            srvDesc.Texture2D.PlaneSlice != 0u) {
            return false;
        }
        switch (srvDesc.Format) {
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_R16_UNORM:
            break;
        default:
            return false;
        }
        outResDesc = res->GetDesc();
        outViewFormat = srvDesc.Format;
    }
    if (outResource) {
        *outResource = res;
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE heapStart = viewHeap->GetGPUDescriptorHandleForHeapStart();
    outGpuHandle.ptr =
        heapStart.ptr + UINT64{tbl.heapIndex + descIdx} * UINT64{descriptorIncrement};
    return outGpuHandle.ptr != 0ull;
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
    using Shadow = pc_compat::ScarlettDescriptorBridge::UavShadowEntry;
    std::vector<Shadow> candidates;
    std::vector<Shadow> directScratch;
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
        const bool isBufShadow = (shadowRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        if (isBufShadow && self && self->resourceRegistry) {
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata srcMeta{};
            if (self->resourceRegistry->TryPeekByNativeMetadata(srcRes, srcMeta) &&
                srcMeta.baseAddress != 0ull && srcMeta.backingBytes != 0ull) {
                const UINT64 refreshLen = (entry.copyByteSize != 0ull)
                    ? entry.copyByteSize
                    : ((srcMeta.backingBytes > entry.srcByteOffset)
                           ? (srcMeta.backingBytes - entry.srcByteOffset)
                           : 0ull);
                // RefreshUmaBufferRange subtracts GPU-owned spans even when this
                // view straddles a GPU write and still has CPU-owned input bytes.
                if (refreshLen > 0ull && entry.srcByteOffset < srcMeta.backingBytes) {
                    (void)RefreshUmaBufferRange(
                        tableRefreshCtx, srcRes, srcMeta.baseAddress, srcMeta.backingBytes,
                        entry.srcByteOffset, refreshLen);
                }
            }
        }
        bool clobbered = false;
        if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(srcRes),
                true, self->transferResources, &clobbered)) {
            synced.push_back(entry);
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
        ID3D12DescriptorHeap* newViewHeap = nullptr;
        UINT newViewHeapNumDescriptors = 0u;
        ID3D12DescriptorHeap* newSamplerHeap = nullptr;
        for (auto* heap : activeDesktopHeaps) {
            if (!heap) {
                continue;
            }
            const auto desc = heap->GetDesc();
            if ((desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0) {
                if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                    newViewHeap = heap;
                    newViewHeapNumDescriptors = desc.NumDescriptors;
                } else if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                    newSamplerHeap = heap;
                }
            }
        }
        state.heapCount = heapCount;
        state.heapKey0 = hk0;
        state.heapKey1 = hk1;
        if (state.viewHeap != newViewHeap) {
            state.strideBridge = nullptr;
            state.liveStride = nullptr;
            state.bindSame.valid = false;
        }
        if (state.samplerHeap != newSamplerHeap) {
            state.bindSame.valid = false;
        }
        state.viewHeap = newViewHeap;
        state.viewHeapNumDescriptors = newViewHeapNumDescriptors;
        state.samplerHeap = newSamplerHeap;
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

} // namespace pc_compat::d3d12_internal
