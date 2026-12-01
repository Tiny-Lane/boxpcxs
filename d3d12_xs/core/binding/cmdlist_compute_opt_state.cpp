// Optimized translated-compute state caches, token/CBV hashing,
// cross-format alias twin scanning/sync, bind-same fast path, special
// user-data helper, ambient bound-table resolution, direct UAV shadow sync,
// and heap/pipeline/root-VA state application helpers.

#include "cmdlist_binding_internal.h"
#include "binding_internal.h"
#include "uma_content_hash.h"
#include "uav_shadow_copy.h"
#include "../../scarlett_sync_diagnostics.h"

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

struct OptSrvTwinCache {
    static constexpr size_t kSlots = 512u;
    struct Entry {
        bool valid = false;
        uint32_t recordId = 0u;
        uint32_t kindAndGen = 0u;
        uint32_t encodedStride = 0u;
        uint64_t reserved = 0ull;
        ID3D12Resource* twinOrNull = nullptr;
    };
    const pc_compat::ScarlettDescriptorBridge* bridge = nullptr;
    uint64_t directMirrorEpoch = 0ull;
    UINT64 aliasTwinCreateSeq = 0ull;
    std::array<Entry, kSlots> entries{};

    static OptSrvTwinCache* ThreadInstance(
        const pc_compat::ScarlettDescriptorBridge* inBridge,
        uint64_t inDirectEpoch,
        UINT64 inAliasSeq) noexcept
    {
        static thread_local std::unique_ptr<OptSrvTwinCache> s_cache;
        OptSrvTwinCache* c = s_cache.get();
        if (!c) {
            try {
                s_cache = std::make_unique<OptSrvTwinCache>();
                c = s_cache.get();
            } catch (...) {
                return nullptr;
            }
        }
        if (c->bridge != inBridge || c->directMirrorEpoch != inDirectEpoch ||
            c->aliasTwinCreateSeq != inAliasSeq) {
            c->bridge = inBridge;
            c->directMirrorEpoch = inDirectEpoch;
            c->aliasTwinCreateSeq = inAliasSeq;
            for (auto& e : c->entries) {
                e.valid = false;
            }
        }
        return c;
    }

    bool Lookup(
        const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok,
        ID3D12Resource*& outTwinOrNull) const noexcept
    {
        const size_t idx =
            ((static_cast<size_t>(tok.view.recordId) * 2654435761u) ^
             static_cast<size_t>(tok.view.reserved) ^
             (static_cast<size_t>(tok.kindAndGen) >> 4u)) & (kSlots - 1u);
        const auto& e = entries[idx];
        if (e.valid && e.recordId == tok.view.recordId &&
            e.kindAndGen == tok.kindAndGen &&
            e.encodedStride == tok.view.encodedStride && e.reserved == tok.view.reserved) {
            outTwinOrNull = e.twinOrNull;
            return true;
        }
        return false;
    }

    void Store(
        const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok,
        ID3D12Resource* twinOrNull) noexcept
    {
        const size_t idx =
            ((static_cast<size_t>(tok.view.recordId) * 2654435761u) ^
             static_cast<size_t>(tok.view.reserved) ^
             (static_cast<size_t>(tok.kindAndGen) >> 4u)) & (kSlots - 1u);
        entries[idx] = Entry{
            true, tok.view.recordId, tok.kindAndGen, tok.view.encodedStride, tok.view.reserved, twinOrNull};
    }
};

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
    if (!finished && syncedCount > 0u) {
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
    const bool isComputeList = (desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
    for (const auto& entry : g_fallbackUavShadowScratch) {
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            continue;
        }
        if (isComputeList) {
            if (entry.isDepthStencil) {
                // Depth-stencil texture copies/transitions are invalid on COMPUTE queues.
                continue;
            }
            const D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
            if ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                srcDesc.SampleDesc.Count > 1u) {
                continue;
            }
        }
        bool dup = false;
        for (UINT k = 0u; k < syncedCount; ++k) {
            const auto& p = synced[k].entry;
            if (binding_common::IsSameShadowCopy(p, entry)) {
                dup = true;
                break;
            }
        }
        if (dup || syncedCount >= synced.size()) {
            continue;
        }
        const bool isBufShadow =
            (shadowRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        const bool transitionBufToUav = isBufShadow && !entry.readOnly;
        if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                *bridge, desktop, entry, list->computeRecording.UmaPoolStateBeforeCopy(srcRes),
                true, list->transferResources)) {
            synced[syncedCount++] = SyncedEntry{entry, transitionBufToUav};
        }
    }
    g_fallbackUavShadowScratch.clear();
}

void ScopedFallbackComputeUavShadowSync::Finish(bool recordedNative) noexcept
{
    finished = true;
    if (syncedCount == 0u || !list || !list->desktop || !descriptors) {
        syncedCount = 0u;
        return;
    }
    ID3D12GraphicsCommandList* const desktop = list->desktop.Get();
    bool anyClobbered = false;
    std::array<D3D12_RESOURCE_BARRIER, 32u> restores{};
    UINT restoreCount = 0u;
    for (UINT k = 0u; k < syncedCount; ++k) {
        const auto& item = synced[k];
        if (recordedNative && !item.entry.readOnly) {
            if (item.entry.isDepthStencil && desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop);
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
        }
    }
    if (restoreCount > 0u) {
        desktop->ResourceBarrier(restoreCount, restores.data());
    }
    if (anyClobbered) {
        list->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
    }
    syncedCount = 0u;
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
    UINT tableCount,
    bool allowZeroRunEarlyStop) noexcept
{
    OptComputeTableScan res{};
    if (titleHandle < 0x10000ull || tableCount == 0u || tableCount > 4096u) {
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
    uint64_t nonCbvH0 = 0xCBF29CE484222325ull;
    uint64_t nonCbvH1 = 0x9E3779B97F4A7C15ull ^ titleHandle;
    uint64_t srv64H0 = 0xCBF29CE484222325ull;
    uint64_t srv64H1 = 0x9E3779B97F4A7C15ull;
    uint64_t srv128H0 = 0xCBF29CE484222325ull;
    uint64_t srv128H1 = 0x9E3779B97F4A7C15ull;
    UINT totalCbvBytes = 0u;
    bool cbvHashEligible = true;
    UINT zeroRun = 0u;
    UINT scanned = 0u;

    for (UINT offset = 0u; offset < tableCount; offset += kChunkTokens) {
        const UINT chunkCount = (std::min)(kChunkTokens, tableCount - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!CopyOptTableBytesFast(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            return OptComputeTableScan{};
        }
        bool stopped = false;
        for (UINT i = 0u; i < chunkCount; ++i) {
            const auto& tok = chunk[i];
            const UINT slotIdx = offset + i;
            uint64_t q[kQwordsPerToken];
            std::memcpy(q, &tok, sizeof(q));
            const uint64_t anyBits = q[0] | q[1] | q[2] | q[3];
            HashOptTokenStep(q, h0, h1);
            if (slotIdx + 1u == 64u) {
                FinalizeOptTokenDigest(h0, h1, 64u, res.prefix64Lo, res.prefix64Hi);
            }
            if (anyBits == 0ull) {
                HashOptTokenStep(q, nonCbvH0, nonCbvH1);
                ++zeroRun;
                scanned = slotIdx + 1u;
                if (allowZeroRunEarlyStop && tableCount > 256u && scanned >= 256u && zeroRun >= 256u) {
                    res.earlyStopped = true;
                    stopped = true;
                    break;
                }
                continue;
            }
            zeroRun = 0u;
            scanned = slotIdx + 1u;
            res.populatedEnd = scanned;
            FinalizeOptTokenDigest(h0, h1, res.populatedEnd, res.populatedDigestLo, res.populatedDigestHi);
            const bool isCbvSlot =
                (tok.magic == Bridge::kCpuMirrorTokenMagic) &&
                (static_cast<uint8_t>(tok.kindAndGen & 0xFu) == Bridge::kCpuMirrorKindCbv);
            if (isCbvSlot) {
                const uint64_t cbvTag[4] = {0x434256534C4F5431ull, static_cast<uint64_t>(slotIdx), 0ull, 0ull};
                HashOptTokenStep(cbvTag, nonCbvH0, nonCbvH1);
            } else {
                HashOptTokenStep(q, nonCbvH0, nonCbvH1);
            }
            FinalizeOptTokenDigest(
                nonCbvH0, nonCbvH1, res.populatedEnd, res.nonCbvPopulatedDigestLo, res.nonCbvPopulatedDigestHi);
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
                    if (res.uavSlotCount < res.uavTokens.size()) {
                        res.uavTokens[res.uavSlotCount++] = tok;
                    } else {
                        res.uavSlotsOverflow = true;
                    }
                } else if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) {
                    res.hasSrvOrLazySrvToken = true;
                    if (res.srvTokenCount < res.srvTokens.size()) {
                        res.srvTokens[res.srvTokenCount++] = tok;
                    } else {
                        res.srvTokensOverflow = true;
                    }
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
        if (stopped) {
            break;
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
    res.scannedCount = scanned;
    if (res.populatedEnd == 0u) {
        FinalizeOptTokenDigest(
            0xCBF29CE484222325ull, 0x9E3779B97F4A7C15ull ^ titleHandle,
            0u, res.populatedDigestLo, res.populatedDigestHi);
        res.nonCbvPopulatedDigestLo = res.populatedDigestLo;
        res.nonCbvPopulatedDigestHi = res.populatedDigestHi;
    }
    FinalizeOptTokenDigest(h0, h1, scanned, res.tokenDigestLo, res.tokenDigestHi);
    if (res.umaSrv64Count > 0u) {
        FinalizeOptTokenDigest(srv64H0, srv64H1, res.umaSrv64Count, res.umaSrv64DigestLo, res.umaSrv64DigestHi);
    }
    if (res.umaSrv128Count > 0u) {
        FinalizeOptTokenDigest(srv128H0, srv128H1, res.umaSrv128Count, res.umaSrv128DigestLo, res.umaSrv128DigestHi);
    }
    res.cacheable = (!res.hasCbvToken || res.cbvPayloadsHashed);
    return res;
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
    for (auto& tm : tokenMetaCache) {
        tm.valid = false;
    }
    tokenMetaSetVictim.fill(0u);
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
    for (auto& tm : tokenMetaCache) {
        tm.valid = false;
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

OptComputeListState::TokenMetaEntry* OptComputeListState::FindTokenMeta(
    UINT64 titleHandle,
    UINT populatedEnd,
    uint64_t nonCbvDigestLo,
    uint64_t nonCbvDigestHi,
    uint64_t directMirrorEpoch) noexcept
{
    const size_t base = HashHandleSet(titleHandle, kTokenMetaSets - 1u) * kTokenMetaWays;
    for (size_t w = 0u; w < kTokenMetaWays; ++w) {
        auto& tm = tokenMetaCache[base + w];
        if (tm.valid && tm.titleHandle == titleHandle &&
            tm.populatedEnd == populatedEnd &&
            tm.nonCbvDigestLo == nonCbvDigestLo &&
            tm.nonCbvDigestHi == nonCbvDigestHi &&
            tm.directMirrorEpoch == directMirrorEpoch) {
            return &tm;
        }
    }
    return nullptr;
}

OptComputeListState::TokenMetaEntry* OptComputeListState::UpsertTokenMeta(const TokenMetaEntry& entry) noexcept
{
    const size_t setIdx = HashHandleSet(entry.titleHandle, kTokenMetaSets - 1u);
    const size_t base = setIdx * kTokenMetaWays;
    size_t emptyWay = kTokenMetaWays;
    for (size_t w = 0u; w < kTokenMetaWays; ++w) {
        auto& tm = tokenMetaCache[base + w];
        if (tm.valid && tm.titleHandle == entry.titleHandle &&
            tm.populatedEnd == entry.populatedEnd) {
            tm = entry;
            return &tm;
        }
        if (!tm.valid && emptyWay == kTokenMetaWays) {
            emptyWay = w;
        }
    }
    const size_t victimWay = (emptyWay < kTokenMetaWays)
        ? emptyWay
        : static_cast<size_t>(tokenMetaSetVictim[setIdx]++ & (kTokenMetaWays - 1u));
    auto& slot = tokenMetaCache[base + victimWay];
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

void AppendUniqueAliasResource(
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

void ScanOptTableForAliasTwinsAndSources(
    const ScarlettCommandList* self,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    ID3D12Resource** outBoundTwins,
    UINT maxBoundTwins,
    UINT& ioBoundTwinCount,
    ID3D12Resource** outWrittenSources,
    UINT maxWrittenSources,
    UINT& ioWrittenSourceCount,
    const OptComputeTableScan* optScan,
    ID3D12Resource* const* knownUavRes,
    UINT knownUavCount,
    bool knownUavValid,
    bool* outAllSrvsResolved) noexcept
{
    if (outAllSrvsResolved) {
        *outAllSrvsResolved = true;
    }
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!self || !descriptors || !descriptors->CpuCopyMirrorEnabled() ||
        !reg.HasActiveTwins() || titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    if (knownUavValid && knownUavRes) {
        for (UINT k = 0u; k < knownUavCount; ++k) {
            ID3D12Resource* const uavRes = knownUavRes[k];
            if (uavRes && reg.MayBeTrackedSource(uavRes) && reg.IsTrackedSource(uavRes)) {
                AppendUniqueAliasResource(
                    uavRes, outWrittenSources, maxWrittenSources, ioWrittenSourceCount);
            }
        }
    }
    const bool hasValidScan = (optScan != nullptr && optScan->valid);
    const bool needSrvScan = !hasValidScan || optScan->hasSrvOrLazySrvToken;
    const bool needUavScan = !knownUavValid && (!hasValidScan || optScan->hasUavToken);
    if (!needSrvScan && !needUavScan) {
        return;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const uint64_t curDirectEpoch = descriptors->DirectMirrorCacheEpoch();
    const UINT64 curAliasSeq = reg.CreationEpoch();
    OptSrvTwinCache* const srvCache =
        needSrvScan ? OptSrvTwinCache::ThreadInstance(descriptors, curDirectEpoch, curAliasSeq) : nullptr;
    auto inspectSrvToken = [&](const Bridge::CpuMirrorToken& tok) noexcept {
        ID3D12Resource* cachedTwin = nullptr;
        if (srvCache && srvCache->Lookup(tok, cachedTwin)) {
            if (cachedTwin) {
                AppendUniqueAliasResource(cachedTwin, outBoundTwins, maxBoundTwins, ioBoundTwinCount);
            }
            return;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        ComPtr<ID3D12Resource> res;
        descriptors->InspectCpuMirrorSrv(tok, srvDesc, res);
        if (!res) {
            if (outAllSrvsResolved) {
                *outAllSrvsResolved = false;
            }
            return;
        }
        ID3D12Resource* twinPtr = nullptr;
        if (reg.MayBeTrackedTwin(res.Get()) && reg.IsTrackedTwin(res.Get())) {
            twinPtr = res.Get();
            AppendUniqueAliasResource(twinPtr, outBoundTwins, maxBoundTwins, ioBoundTwinCount);
        }
        if (srvCache) {
            srvCache->Store(tok, twinPtr);
        }
    };
    if (hasValidScan && tableCount >= optScan->populatedEnd &&
        (!needSrvScan || !optScan->srvTokensOverflow) &&
        (!needUavScan || !optScan->uavSlotsOverflow)) {
        if (needSrvScan) {
            for (UINT i = 0u; i < optScan->srvTokenCount; ++i) {
                inspectSrvToken(optScan->srvTokens[i]);
            }
        }
        if (needUavScan) {
            for (UINT i = 0u; i < optScan->uavSlotCount; ++i) {
                ComPtr<ID3D12Resource> uavRes;
                bool isNull = false;
                if (pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                        descriptors, optScan->uavTokens[i], uavRes, isNull) &&
                    !isNull && uavRes &&
                    reg.MayBeTrackedSource(uavRes.Get()) && reg.IsTrackedSource(uavRes.Get())) {
                    AppendUniqueAliasResource(
                        uavRes.Get(), outWrittenSources, maxWrittenSources, ioWrittenSourceCount);
                }
            }
        }
        return;
    }
    constexpr UINT kMaxScanTokens = 4096u;
    constexpr UINT kChunkTokens = 64u;
    UINT scanLimit = (std::min)(tableCount, kMaxScanTokens);
    if (hasValidScan) {
        scanLimit = (std::min)(scanLimit, optScan->populatedEnd);
    }
    if (scanLimit == 0u) {
        return;
    }
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
    UINT zeroRun = 0u;
    for (UINT offset = 0u; offset < scanLimit; offset += kChunkTokens) {
        const UINT chunkCount = (std::min)(kChunkTokens, scanLimit - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!CopyOptTableBytesFast(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            if (outAllSrvsResolved) {
                *outAllSrvsResolved = false;
            }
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
            if (needSrvScan &&
                (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv)) {
                inspectSrvToken(tok);
            } else if (needUavScan &&
                       (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav)) {
                ComPtr<ID3D12Resource> uavRes;
                bool isNull = false;
                if (pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                        descriptors, tok, uavRes, isNull) &&
                    !isNull && uavRes &&
                    reg.MayBeTrackedSource(uavRes.Get()) && reg.IsTrackedSource(uavRes.Get())) {
                    AppendUniqueAliasResource(
                        uavRes.Get(), outWrittenSources, maxWrittenSources, ioWrittenSourceCount);
                }
            }
        }
        if (stopped) {
            break;
        }
    }
}

void CollectFallbackComputeStagedAliasResources(
    const ScarlettCommandList* self,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12Resource** outBoundTwins,
    UINT maxBoundTwins,
    UINT& outBoundTwinCount,
    ID3D12Resource** outWrittenSources,
    UINT maxWrittenSources,
    UINT& outWrittenSourceCount) noexcept
{
    outBoundTwinCount = 0u;
    outWrittenSourceCount = 0u;
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!self || !descriptors || !reg.HasActiveTwins()) {
        return;
    }
    constexpr UINT kMaxRootSlots = pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables;
    const auto& activeRoot = self->computeRecording.ActiveRoot();
    const UINT slotLimit = activeRoot
        ? static_cast<UINT>((std::min)(activeRoot->params.size(), static_cast<size_t>(kMaxRootSlots)))
        : kMaxRootSlots;
    std::array<UINT64, kMaxRootSlots> seenHandles{};
    UINT seenCount = 0u;
    for (UINT slot = 0u; slot < slotLimit; ++slot) {
        const auto staged = self->computeRecording.GetStagedTable(slot);
        if (!staged.bound || staged.titleHandle < 0x10000ull) {
            continue;
        }
        bool dup = false;
        for (UINT s = 0u; s < seenCount; ++s) {
            if (seenHandles[s] == staged.titleHandle) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (seenCount < seenHandles.size()) {
            seenHandles[seenCount++] = staged.titleHandle;
        }
        const UINT estCount = activeRoot
            ? activeRoot->EstimateTableDescriptorCount(slot, 64u, 4096u)
            : 64u;
        ScanOptTableForAliasTwinsAndSources(
            self, descriptors, staged.titleHandle, estCount,
            outBoundTwins, maxBoundTwins, outBoundTwinCount,
            outWrittenSources, maxWrittenSources, outWrittenSourceCount);
    }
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
    if (desktop->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop);
    }
    (void)reg.SyncBoundTwins(
        self->cachedDesktopDevice.Get(),
        desktop,
        self->recordingGeneration,
        boundTwinResources,
        boundTwinCount,
        &self->transferResources,
        uavResources,
        uavCount,
        nullptr,
        nullptr,
        &RetainExternalObjectForComputeTrampoline,
        self);
}

void MarkCrossFormatAliasSourcesAfterCompute(
    ID3D12Resource* const* uavResources,
    UINT uavCount,
    ID3D12Resource* const* extraWrittenSources,
    UINT extraWrittenCount) noexcept
{
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!reg.HasActiveTwins()) {
        return;
    }
    for (UINT k = 0u; k < uavCount; ++k) {
        reg.MarkSourceWritten(uavResources[k]);
    }
    const std::span<ID3D12Resource* const> primary(uavResources, uavCount);
    for (UINT k = 0u; k < extraWrittenCount; ++k) {
        if (std::find(primary.begin(), primary.end(), extraWrittenSources[k]) == primary.end()) {
            reg.MarkSourceWritten(extraWrittenSources[k]);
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

    if (snap.boundAliasTwinCount > 0u) {
        // Resolve per-source writes on this list even when the descriptors have
        // not changed. Unrelated alias writes do not invalidate the bind cache.
        SyncCrossFormatAliasTwinsBeforeCompute(
            self, desktop,
            snap.boundAliasTwins.data(), snap.boundAliasTwinCount,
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
        snap.uavBarrierCount, snap.writtenAliasSources.data(), snap.writtenAliasSourceCount,
        snap.needsGlobalUavBarrier, false);
    MarkCrossFormatAliasSourcesAfterCompute(
        snap.uavBarrierResources.data(),
        snap.uavBarrierCount,
        snap.writtenAliasSources.data(),
        snap.writtenAliasSourceCount);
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
        if (!res) {
            return false;
        }
        outResDesc = res->GetDesc();
        outViewFormat = (srvDesc.Format != DXGI_FORMAT_UNKNOWN) ? srvDesc.Format : outResDesc.Format;
    }
    if (outResource) {
        *outResource = res;
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE heapStart = viewHeap->GetGPUDescriptorHandleForHeapStart();
    outGpuHandle.ptr =
        heapStart.ptr + UINT64{tbl.heapIndex + descIdx} * UINT64{descriptorIncrement};
    return outGpuHandle.ptr != 0ull;
}

void CollectAndSyncOptUavShadows(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    const UmaBufferRefreshContext& tableRefreshCtx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    bool isComputeQueueList,
    const std::array<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease*, 16u>& uavShadowLeases,
    UINT uavShadowLeaseCount,
    const std::array<OptDirectUavShadowTable, 16u>& directTables,
    UINT directTableCount,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& directScratch,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& directTmp,
    std::array<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry*, 32u>& outEntries,
    UINT& outCount) noexcept
{
    outCount = 0u;
    directScratch.clear();
    directTmp.clear();
    if (!descriptors || (uavShadowLeaseCount == 0u && directTableCount == 0u)) {
        return;
    }
    for (UINT di = 0u; di < directTableCount; ++di) {
        const auto& table = directTables[di];
        auto& scratch = di == 0u ? directScratch : directTmp;
        const UINT found = descriptors->CollectUavShadowsForGpuRange(
            D3D12_GPU_DESCRIPTOR_HANDLE{table.titleHandle}, table.count, scratch);
        auto* const cached = table.cacheEntry;
        if (cached && cached->valid && cached->isDirectVisible &&
            cached->titleHandle == table.titleHandle && cached->resolvedCount == table.count) {
            cached->uavShadowChecked = true;
            cached->hasDirectUavShadows = found != 0u;
        }
        if (di != 0u && found > 0u) {
            try {
                for (auto& item : directTmp) {
                    directScratch.push_back(std::move(item));
                }
            } catch (...) {
            }
            directTmp.clear();
        }
    }
    auto preSyncEntry = [&](const pc_compat::ScarlettDescriptorBridge::UavShadowEntry& entry) noexcept {
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            return;
        }
        if (isComputeQueueList) {
            if (entry.isDepthStencil) {
                return;
            }
            const D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
            if ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                srcDesc.SampleDesc.Count > 1u) {
                return;
            }
        }
        for (UINT k = 0u; k < outCount; ++k) {
            const auto* prev = outEntries[k];
            if (binding_common::IsSameShadowCopy(*prev, entry)) {
                return;
            }
        }
        if (outCount >= outEntries.size()) {
            return;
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
        if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(srcRes),
                true, self->transferResources)) {
            outEntries[outCount++] = &entry;
        }
    };
    for (UINT li = 0u; li < uavShadowLeaseCount; ++li) {
        for (const auto& entry : uavShadowLeases[li]->UavShadows()) {
            preSyncEntry(entry);
        }
    }
    for (const auto& entry : directScratch) {
        preSyncEntry(entry);
    }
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
