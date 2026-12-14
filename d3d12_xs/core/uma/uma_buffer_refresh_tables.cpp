#include "uma_buffer_refresh_internal.h"
#include "../../../common/phase_profile_clock.h"

#include "../../scarlett_resource_registry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {
namespace uma_refresh_detail {

void AccumulateCoalescedBufferSpan(
    std::vector<ThreadLocalScratch::CoalescedBufferSpan>& spans,
    bool& needsSpanSort,
    ThreadLocalScratch::FastResAccumSlot* slot,
    ID3D12Resource* resPtr,
    UINT64 baseAddr,
    UINT64 backingBytesVal,
    UINT64 widthVal,
    UINT64 byteOffset,
    UINT64 byteEnd,
    UINT64 bindingToken,
    UINT64 nativeBaseOffset,
    bool isProjectedBuffer)
{
    if (byteEnd <= byteOffset) {
        return;
    }
    if (slot != nullptr && slot->bindingToken == bindingToken) {
        auto tryMergeInto = [&](uint32_t spanIdx) noexcept -> bool {
            auto& existing = spans[spanIdx];
            if (existing.baseAddress != baseAddr || existing.backingBytes != backingBytesVal ||
                existing.bindingToken != bindingToken || existing.nativeBaseOffset != nativeBaseOffset ||
                existing.isProjectedBuffer != isProjectedBuffer) return false;
            if (byteOffset >= existing.begin && byteEnd <= existing.end) {
                return true;
            }
            if (byteOffset <= existing.end && byteEnd >= existing.begin) {
                existing.begin = (std::min)(existing.begin, byteOffset);
                existing.end = (std::max)(existing.end, byteEnd);
                if (existing.begin == 0ull && existing.end >= widthVal) {
                    slot->coversFullBuffer = 1u;
                }
                return true;
            }
            return false;
        };
        if (slot->spanCount > 0u) {
            if (tryMergeInto(slot->lastSpanIdx)) {
                return;
            }
            if (slot->firstSpanIdx != slot->lastSpanIdx && tryMergeInto(slot->firstSpanIdx)) {
                return;
            }
        }
        const uint32_t newIdx = static_cast<uint32_t>(spans.size());
        spans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
            resPtr, baseAddr, backingBytesVal, byteOffset, byteEnd, bindingToken, nativeBaseOffset, isProjectedBuffer});
        if (slot->spanCount == 0u) {
            slot->firstSpanIdx = newIdx;
        } else {
            needsSpanSort = true;
        }
        slot->lastSpanIdx = newIdx;
        ++slot->spanCount;
        if (byteOffset == 0ull && byteEnd >= widthVal) {
            slot->coversFullBuffer = 1u;
        }
        return;
    }
    spans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
        resPtr, baseAddr, backingBytesVal, byteOffset, byteEnd, bindingToken, nativeBaseOffset, isProjectedBuffer});
    needsSpanSort = true;
}

size_t CoalesceBufferSpansInPlace(
    std::vector<ThreadLocalScratch::CoalescedBufferSpan>& spans,
    bool needsSpanSort) noexcept
{
    const size_t spanCount = spans.size();
    if (spanCount == 0u) {
        return 0u;
    }
    if (needsSpanSort && spanCount > 1u) {
        std::sort(
            spans.begin(), spans.end(),
            [](const ThreadLocalScratch::CoalescedBufferSpan& a,
               const ThreadLocalScratch::CoalescedBufferSpan& b) noexcept {
                if (a.res != b.res) {
                    return a.res < b.res;
                }
                if (a.bindingToken != b.bindingToken) {
                    return a.bindingToken < b.bindingToken;
                }
                if (a.begin != b.begin) {
                    return a.begin < b.begin;
                }
                return a.end < b.end;
            });
    }
    size_t writeIdx = 0u;
    for (size_t idx = 0u; idx < spanCount; ) {
        auto merged = spans[idx++];
        while (idx < spanCount &&
               spans[idx].res == merged.res &&
               spans[idx].bindingToken == merged.bindingToken &&
               spans[idx].baseAddress == merged.baseAddress &&
               spans[idx].backingBytes == merged.backingBytes &&
               spans[idx].nativeBaseOffset == merged.nativeBaseOffset &&
               spans[idx].isProjectedBuffer == merged.isProjectedBuffer &&
               spans[idx].begin <= merged.end) {
            if (spans[idx].end > merged.end) {
                merged.end = spans[idx].end;
            }
            ++idx;
        }
        if (merged.end <= merged.begin) {
            continue;
        }
        spans[writeIdx++] = merged;
    }
    spans.resize(writeIdx);
    return writeIdx;
}

} // namespace uma_refresh_detail

namespace {

using Microsoft::WRL::ComPtr;

bool ResolveProjectedSrvSpan(
    const ScarlettResourceAddressRegistry& registry, ID3D12Resource* resource,
    const ScarlettDescriptorBridge::BufferProjectionRange& projection,
    uma_refresh_detail::ThreadLocalScratch::CoalescedBufferSpan& out) noexcept
{
    ScarlettResourceAddressRegistry::SpanMetadata meta{};
    if (!projection.spanBytes || !registry.TryPeekBufferMetadataAtAddress(
            resource, projection.titleVa, meta, projection.token) || !meta.isProjectedBuffer ||
        projection.spanBytes > meta.backingBytes - meta.offset) {
        return false;
    }
    // The published descriptor supplies the source window even when another
    // title view uses the same native bytes. The registration proves its bounds.
    out = {resource, meta.baseAddress, meta.backingBytes, meta.offset,
           meta.offset + projection.spanBytes, meta.token, meta.nativeBaseOffset, true};
    return true;
}

__declspec(noinline) bool CopyTableTokensSeh(void* dst, const void* src, SIZE_T bytes) noexcept
{
    if (bytes == 0u) {
        return true;
    }
    if (!dst || !src) {
        return false;
    }
    const uintptr_t srcAddr = reinterpret_cast<uintptr_t>(src);
    if (srcAddr < 0x10000u || bytes > (~static_cast<uintptr_t>(0u)) - srcAddr) {
        return false;
    }
    __try {
        std::memcpy(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TokensEquivalentForUmaSrv(
    const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& a,
    const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& b) noexcept
{
    if (std::memcmp(&a, &b, sizeof(a)) == 0) {
        return true;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    if (Bridge::IsPendingRawToken(a) && Bridge::IsPendingRawToken(b)) {
        const uint32_t cidA = static_cast<uint32_t>(a.view.reserved >> 32u);
        const uint32_t cidB = static_cast<uint32_t>(b.view.reserved >> 32u);
        return cidA != 0u &&
               cidA == cidB &&
               (a.kindAndGen & 0xFu) == (b.kindAndGen & 0xFu) &&
               a.view.contentHash == b.view.contentHash;
    }
    return false;
}

} // namespace

using namespace uma_refresh_detail;

UmaBufferRefreshResult RefreshRegisteredUmaBufferAtVa(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleVa,
    UINT64 requestedBytes,
    UINT64 expectedBindingToken) noexcept
{
    UmaBufferRefreshResult result{};
    if (!UmaBufferRefreshEnabled()) {
        result.status = UmaBufferRefreshStatus::Disabled;
        return result;
    }
    if (!nativeBuffer || !ctx.resourceRegistry || titleVa < 0x10000ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (ctx.isInPlace && expectedBindingToken == 0ull) {
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
    if (!ctx.resourceRegistry->TryPeekBufferMetadataAtAddress(
            nativeBuffer, titleVa, spanMeta, expectedBindingToken) || spanMeta.baseAddress == 0ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    const UINT64 offset = spanMeta.offset;
    const UINT64 avail = spanMeta.backingBytes - offset;
    UINT64 bytes = 0ull;
    if (requestedBytes != 0ull) {
        bytes = (std::min)(requestedBytes, avail);
    } else {
        const UINT64 cap = UmaBufferRefreshRootSrvCapBytes();
        bytes = (std::min)(avail, cap);
    }
    return RefreshUnwrappedUmaBufferRange(
        ctx, nativeBuffer, spanMeta.baseAddress, spanMeta.backingBytes, offset, bytes, spanMeta.token,
        spanMeta.nativeBaseOffset, spanMeta.isProjectedBuffer);
}

namespace {

struct TableUmaTokenPins {
    ThreadLocalScratch& scratch;
    explicit TableUmaTokenPins(ThreadLocalScratch& tls) noexcept : scratch(tls)
    {
        scratch.tableHeldResources.clear();
        scratch.tablePinnedLifetimes.clear();
    }
    ~TableUmaTokenPins() noexcept
    {
        scratch.tableHeldResources.clear();
        scratch.tablePinnedLifetimes.clear();
    }
};

bool CanInspectUmaTable(const UmaBufferRefreshContext& ctx, const ScarlettDescriptorBridge* descriptors,
                        UINT64 titleHandle, UINT tableCount) noexcept
{
    return descriptors && ctx.resourceRegistry && descriptors->CpuCopyMirrorEnabled() &&
        titleHandle >= 0x10000ull && tableCount != 0u &&
        UINT64{tableCount} * sizeof(ScarlettDescriptorBridge::CpuMirrorToken) <= UINTPTR_MAX - titleHandle;
}

HRESULT CollectTableUmaBufferSpans(
    const UmaBufferRefreshContext& ctx, const ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle, UINT tableCount,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const PreScannedTableUmaHint* preScannedHint, ThreadLocalScratch& tls,
    bool& needsSpanSort, std::span<const UnresolvedBufferSrv> unresolved,
    UINT sourceCpuStride = 0u) noexcept;

// R120: initialMirrorProof, when non-null, is a mirror version snapshot the
// caller certified for the same descriptors/summary/lease during this same
// access resolution with no intermediate materialization. A tuple mismatch falls through to
// full re-certification; the tail mirror/registry rechecks are unchanged.
HRESULT TryRefreshTableUmaBuffersFromSummaryImpl(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    const TableResourceAccessSummary* summary,
    UINT refreshCount,
    UINT* outSyncedCount,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT relativeSlotStart,
    UINT64 tableHandle,
    const pc_compat::ScarlettDescriptorBridge::MirrorMetadataVersion* initialMirrorProof) noexcept
{
    if (outSyncedCount) {
        *outSyncedCount = 0u;
    }
    if (!UmaBufferRefreshEnabled() || ctx.isInPlace || refreshCount == 0u) {
        return S_OK;
    }
    const auto noteFallback = [](std::atomic<UINT64>& subCounter) noexcept -> HRESULT {
        g_stats.summaryFallbacks.fetch_add(1ull, std::memory_order_relaxed);
        subCounter.fetch_add(1ull, std::memory_order_relaxed);
        return S_FALSE;
    };
    if (!summary) {
        return S_FALSE;
    }
    if (!descriptors || !ctx.resourceRegistry) {
        return noteFallback(g_stats.summaryFbInvalidContext);
    }
    if (ctx.forceRescan) {
        return noteFallback(g_stats.summaryFbForcedRescan);
    }
    if (summary->summaryId == 0ull) {
        return noteFallback(g_stats.summaryFbInvalidContext);
    }
    if (summary->requiresRetainingLease && (!lease || lease->ResourceAccessSummary().get() != summary)) {
        return noteFallback(g_stats.summaryFbBackingExpired);
    }
    const UINT requiredSpan = refreshCount;
    // The summary must cover the whole requested slot range. A non-zero
    // start addresses a later slice of the same summary (single-slot root
    // preparation), never slot 0.
    const UINT64 rangeEnd64 = UINT64{relativeSlotStart} + requiredSpan;
    if (rangeEnd64 > UINT32_MAX) {
        return noteFallback(g_stats.summaryFbRangeShort);
    }
    const UINT rangeEnd = static_cast<UINT>(rangeEnd64);
    if (summary->coveredSlotCount < rangeEnd) {
        return noteFallback(g_stats.summaryFbRangeShort);
    }
    std::span<const UnresolvedBufferSrv> unresolved{};
    if (summary->hasUnknownBufferSrvCoverage) {
        return noteFallback(g_stats.summaryFbUnresolvedBufSrv);
    }
    if (!summary->unresolvedBufferSrvs.empty()) {
        const auto slotLess = [](const UnresolvedBufferSrv& item, UINT slot) noexcept {
            return item.slot < slot;
        };
        const auto& slots = summary->unresolvedBufferSrvs;
        const auto begin = std::lower_bound(slots.begin(), slots.end(), relativeSlotStart, slotLess);
        const auto end = std::lower_bound(begin, slots.end(), rangeEnd, slotLess);
        unresolved = {begin, end};
        if (!unresolved.empty() &&
            (summary->sourceCpuStride == 0u || summary->sourceTableHandle != tableHandle)) {
            return noteFallback(g_stats.summaryFbUnresolvedBufSrv);
        }
    }
    const UINT64 curRegEpoch = ctx.resourceRegistry->BufferMutationEpoch();
    if ((curRegEpoch & 1ull) != 0ull) {
        return noteFallback(g_stats.summaryFbRegEpoch);
    }
    const UINT64 registryId = ctx.resourceRegistry->RegistryId();
    const bool regEpochMatchesCapture =
        summary->registryBufferMutationEpoch != 0ull &&
        summary->registryBufferMutationEpoch == curRegEpoch &&
        (summary->registryBufferIdentity == 0ull || summary->registryBufferIdentity == registryId);

    const auto curMirrorVer = descriptors->ReadMirrorMetadataVersion();
    if (!unresolved.empty() && summary->sourceHeapGeneration != curMirrorVer.heaps) {
        return noteFallback(g_stats.summaryFbMirrorEpoch);
    }
    const bool proofReused = initialMirrorProof != nullptr &&
        initialMirrorProof->mirror == curMirrorVer.mirror &&
        initialMirrorProof->topology == curMirrorVer.topology &&
        initialMirrorProof->records == curMirrorVer.records &&
        initialMirrorProof->history == curMirrorVer.history;
    if (!proofReused && !descriptors->IsAccessSummaryMirrorCurrent(lease, *summary)) {
        return noteFallback(g_stats.summaryFbMirrorEpoch);
    }
    const auto isMirrorStillCurrent = [&]() noexcept -> bool {
        const auto nowVer = descriptors->ReadMirrorMetadataVersion();
        if (!unresolved.empty()) {
            // The sparse reads contribute new facts outside the immutable lease.
            return nowVer == curMirrorVer;
        }
        if (nowVer.topology == curMirrorVer.topology &&
            nowVer.records == curMirrorVer.records &&
            (!summary->hasLazyBufferSrv || nowVer.mirror == curMirrorVer.mirror) &&
            (!summary->hasPendingRaw || nowVer.history == curMirrorVer.history)) {
            return true;
        }
        return descriptors->IsAccessSummaryMirrorCurrent(lease, *summary);
    };

    if (!summary->HasBufferReads() && unresolved.empty()) {
        if (!isMirrorStillCurrent()) {
            return noteFallback(g_stats.summaryFbMirrorEpoch);
        }
        if (ctx.resourceRegistry->BufferMutationEpoch() != curRegEpoch) {
            return noteFallback(g_stats.summaryFbRegEpoch);
        }
        g_stats.summaryZeroReadSkips.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    }

    EnsureDirectStorageNotifyConnected();
    ThreadLocalScratch* const tlsPtr = TryGetTlsScratch();
    if (!tlsPtr) {
        return noteFallback(g_stats.summaryFbTlsCache);
    }
    auto& tls = *tlsPtr;

    const UINT64 curResetEpoch = g_resetEpoch.load(std::memory_order_acquire);
    const UINT64 curForgetEpoch = g_listForgetEpoch.load(std::memory_order_acquire);
    // The per-list summaryId dedup and the plan cache below are keyed for the
    // slot-0 range only; a non-zero start must not read or populate either.
    // A refreshed unknown token was not certified by summary identity and
    // can change independently. Never cache the hybrid table under that key.
    const bool useCachedPlan = relativeSlotStart == 0u && unresolved.empty();
    const bool useListDedup =
        useCachedPlan && ctx.deferSyncToSubmit && ctx.listKey != nullptr &&
        !ctx.requireGpuReadOnlyUpload;
    ThreadLocalScratch::CmdListBindingCache::ListSlot* listSlot = nullptr;
    size_t dedupSlotIdx = 0u;
    if (useListDedup) {
        const UINT64 bucketGeneration =
            (ctx.listRecordingGeneration != 0ull) ? ctx.listRecordingGeneration : ctx.listGeneration;
        listSlot = &tls.listBindingCache.AcquireListSlot(
            ctx.device, ctx.listKey, ctx.listIdentity, bucketGeneration,
            curResetEpoch, curForgetEpoch);
        uint64_t dh = summary->summaryId * 0x9E3779B97F4A7C15ull;
        dh ^= dh >> 33u;
        dedupSlotIdx = static_cast<size_t>(dh) &
            (ThreadLocalScratch::CmdListBindingCache::kSummaryDedupSlots - 1u);
        const auto& sd = listSlot->summaryDedup[dedupSlotIdx];
        if (sd.gen == listSlot->entryGen &&
            sd.summaryId == summary->summaryId &&
            sd.coveredLimit >= requiredSpan &&
            sd.registryId == registryId) {
            if (sd.listGen != ctx.listGeneration) {
                g_stats.attrDedupInvalidExternalWrite.fetch_add(1ull, std::memory_order_relaxed);
            } else if (sd.registryEpoch == curRegEpoch) {
                if (!isMirrorStillCurrent()) {
                    return noteFallback(g_stats.summaryFbMirrorEpoch);
                }
                if (ctx.resourceRegistry->BufferMutationEpoch() != curRegEpoch) {
                    return noteFallback(g_stats.summaryFbRegEpoch);
                }
                if (g_listForgetEpoch.load(std::memory_order_acquire) != curForgetEpoch ||
                    g_resetEpoch.load(std::memory_order_acquire) != curResetEpoch) {
                    return noteFallback(g_stats.summaryFbForgetOrReset);
                }
                g_stats.summaryDedupHits.fetch_add(1ull, std::memory_order_relaxed);
                return S_OK;
            }
        }
    }

    if (!isMirrorStillCurrent()) {
        return noteFallback(g_stats.summaryFbMirrorEpoch);
    }
    if (ctx.resourceRegistry->BufferMutationEpoch() != curRegEpoch) {
        return noteFallback(g_stats.summaryFbRegEpoch);
    }

    UINT syncedCount = 0u;
    bool recordedSync = false;
    const auto recordSpan = [&](const ThreadLocalScratch::CoalescedBufferSpan& span) noexcept {
        const auto result = RefreshUnwrappedUmaBufferRange(
            ctx, span.res, span.baseAddress, span.backingBytes, span.begin, span.end - span.begin,
            span.bindingToken, span.nativeBaseOffset, span.isProjectedBuffer);
        if (result.DidSync()) {
            ++syncedCount;
        }
        recordedSync |= result.DidSync() || result.recordedGpuCopy;
        if (result.status == UmaBufferRefreshStatus::Error ||
            result.status == UmaBufferRefreshStatus::SkippedInvalid) {
            g_stats.summarySpanRefreshFailed.fetch_add(1ull, std::memory_order_relaxed);
            if (result.status == UmaBufferRefreshStatus::Error) return E_FAIL;
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        return S_OK;
    };
    const auto finish = [&](HRESULT status) noexcept -> HRESULT {
        if (outSyncedCount) *outSyncedCount = syncedCount;
        if (status != S_OK) return status;
        // The exact pass can augment deferred references after a mutation.
        // An inline upload or recorded GPU copy already belongs to this list.
        if (!isMirrorStillCurrent()) {
            return recordedSync ? HRESULT_FROM_WIN32(ERROR_RETRY) : noteFallback(g_stats.summaryFbMirrorEpoch);
        }
        if (ctx.resourceRegistry->BufferMutationEpoch() != curRegEpoch) {
            return recordedSync ? HRESULT_FROM_WIN32(ERROR_RETRY) : noteFallback(g_stats.summaryFbRegEpoch);
        }
        if (listSlot != nullptr &&
            g_listForgetEpoch.load(std::memory_order_acquire) == curForgetEpoch &&
            g_resetEpoch.load(std::memory_order_acquire) == curResetEpoch) {
            auto& sd = listSlot->summaryDedup[dedupSlotIdx];
            sd.summaryId = summary->summaryId;
            sd.listGen = ctx.listGeneration;
            sd.registryId = registryId;
            sd.registryEpoch = curRegEpoch;
            sd.coveredLimit = requiredSpan;
            sd.gen = listSlot->entryGen;
        }
        g_stats.summaryFirstBinds.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    };

    if (unresolved.empty() && regEpochMatchesCapture && summary->hasCompleteBufferBackingProof &&
        summary->registryBufferIdentity == registryId) {
        // Publication resolved and bounded these ranges, then sorted them by
        // resource, binding token and offset. Coalesce in that order without
        // allocating a second plan. Refresh still records current data ownership.
        using Flags = ResourceAccessFlags;
        constexpr uint16_t kRead = ResourceAccessFlagBits(Flags::ReadSrv) |
            ResourceAccessFlagBits(Flags::ResolvedBacking);
        constexpr uint16_t kReadMask = kRead | ResourceAccessFlagBits(Flags::GpuOwnedAliasPool);
        const bool wholeTable = relativeSlotStart == 0u && rangeEnd == summary->coveredSlotCount;
        ThreadLocalScratch::CoalescedBufferSpan pending{};
        for (const auto& entry : summary->bufferEntries) {
            if ((entry.flags & kReadMask) != kRead ||
                (!wholeTable && (entry.relativeSlot < relativeSlotStart || entry.relativeSlot >= rangeEnd))) {
                continue;
            }
            const UINT64 end = entry.byteOffset + entry.byteLength;
            // A live registry token uniquely identifies its backing window and
            // projected native offset within this quiescent epoch.
            if (pending.res == entry.nativeBuffer && pending.bindingToken == entry.bindingToken &&
                entry.byteOffset <= pending.end) {
                pending.end = (std::max)(pending.end, end);
                continue;
            }
            if (pending.res != nullptr) {
                const HRESULT hr = recordSpan(pending);
                if (hr != S_OK) return finish(hr);
            }
            pending = {entry.nativeBuffer, entry.titleBaseAddr, entry.backingBytes,
                       entry.byteOffset, end, entry.bindingToken, entry.nativeBaseOffset,
                       HasResourceAccessFlag(entry.flags, Flags::ProjectedBuffer)};
        }
        g_stats.summaryPlanCaptureUses.fetch_add(1ull, std::memory_order_relaxed);
        return finish(pending.res != nullptr ? recordSpan(pending) : S_OK);
    }

    // Cross-list per-thread resolved plan cache keyed by monotonic immutable summaryId +
    // current quiescent registry buffer epoch (re-peeks once on BufferMutationEpoch bump).
    uint64_t ph = summary->summaryId ^ (static_cast<uint64_t>(requiredSpan) << 32u);
    ph ^= ph >> 33u;
    ph *= 0xFF51AFD7ED558CCDull;
    ph ^= ph >> 33u;
    const size_t planSetBase =
        (static_cast<size_t>(ph) & (ThreadLocalScratch::kSummaryPlanCacheSets - 1u)) *
        ThreadLocalScratch::kSummaryPlanCacheWays;

    const std::vector<ThreadLocalScratch::CoalescedBufferSpan>* spansToDispatch = nullptr;
    size_t hitWay = ThreadLocalScratch::kSummaryPlanCacheWays;
    size_t replacementWay = ThreadLocalScratch::kSummaryPlanCacheWays;
    for (size_t w = 0u; useCachedPlan && w < ThreadLocalScratch::kSummaryPlanCacheWays; ++w) {
        const auto& cand = tls.summaryPlanCache[planSetBase + w];
        if (cand.valid &&
            cand.summaryId == summary->summaryId &&
            cand.coveredLimit == requiredSpan &&
            cand.resetEpoch == curResetEpoch &&
            cand.registryId == registryId) {
            replacementWay = w;
            if (cand.registryEpoch == curRegEpoch) {
                hitWay = w;
            }
            break;
        }
    }
    std::optional<TableUmaTokenPins> tokenPins;
    if (hitWay < ThreadLocalScratch::kSummaryPlanCacheWays) {
        if (hitWay > 0u) {
            std::swap(tls.summaryPlanCache[planSetBase], tls.summaryPlanCache[planSetBase + hitWay]);
        }
        spansToDispatch = &tls.summaryPlanCache[planSetBase].spans;
        g_stats.summaryPlanHits.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        if (useCachedPlan) {
            auto& misses = (replacementWay < ThreadLocalScratch::kSummaryPlanCacheWays)
                ? g_stats.summaryPlanEpochMisses : g_stats.summaryPlanColdMisses;
            misses.fetch_add(1ull, std::memory_order_relaxed);
        }
        tls.tableSpans.clear();
        bool needsSpanSort = false;
        ID3D12Resource* prevRes = nullptr;
        UINT64 prevToken = 0ull;
        UINT64 prevBegin = 0ull;
        ID3D12Resource* prevUnprojectedRes = nullptr;
        ScarlettResourceAddressRegistry::SpanMetadata prevUnprojectedMeta{};
        bool prevUnprojectedFound = false;
        // Attribution for capture-epoch rechecks that complete the loop:
        // fallback returns inside the loop are not classified.
        const bool summaryRegAttribution = !regEpochMatchesCapture;
        bool summarySawUnknown = false;
        bool summarySawDifferent = false;
        try {
            for (const auto& entry : summary->bufferEntries) {
                if (!HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ReadSrv) ||
                    entry.relativeSlot < relativeSlotStart || entry.relativeSlot >= rangeEnd ||
                    !entry.nativeBuffer ||
                    HasResourceAccessFlag(entry.flags, ResourceAccessFlags::GpuOwnedAliasPool)) {
                    continue;
                }
                const bool isProjected =
                    HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ProjectedBuffer);
                const bool isResolvedAtCapture =
                    HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ResolvedBacking);
                const bool isUnregisteredAtCapture =
                    HasResourceAccessFlag(entry.flags, ResourceAccessFlags::UnregisteredAtCapture);
                const bool isUnbounded =
                    HasResourceAccessFlag(entry.flags, ResourceAccessFlags::UnboundedSpan) ||
                    entry.byteLength == 0ull;
                if (regEpochMatchesCapture && isUnregisteredAtCapture) {
                    continue;
                }
                if (summaryRegAttribution && entry.bindingToken == 0ull) {
                    summarySawUnknown = true;
                }

                UINT64 baseAddr = 0ull;
                UINT64 backingBytes = 0ull;
                UINT64 bindingToken = entry.bindingToken;
                UINT64 nativeBaseOffset = entry.nativeBaseOffset;
                UINT64 spanBegin = 0ull;
                UINT64 spanEnd = 0ull;

                if (regEpochMatchesCapture && isResolvedAtCapture) {
                    if (entry.titleBaseAddr < 0x10000ull ||
                        entry.backingBytes == 0ull ||
                        (isProjected && entry.bindingToken == 0ull) ||
                        entry.byteOffset >= entry.backingBytes) {
                        return noteFallback(g_stats.summaryFbBindingStale);
                    }
                    baseAddr = entry.titleBaseAddr;
                    backingBytes = entry.backingBytes;
                    spanBegin = entry.byteOffset;
                    const UINT64 avail = backingBytes - spanBegin;
                    spanEnd = isUnbounded
                        ? backingBytes
                        : (spanBegin + (std::min)(entry.byteLength, avail));
                } else if (isProjected) {
                    if (entry.bindingToken == 0ull || entry.titleBaseAddr < 0x10000ull ||
                        (isResolvedAtCapture && entry.byteOffset > UINT64_MAX - entry.titleBaseAddr)) {
                        return noteFallback(g_stats.summaryFbBindingStale);
                    }
                    const UINT64 lookupVa = isResolvedAtCapture
                        ? (entry.titleBaseAddr + entry.byteOffset)
                        : entry.titleBaseAddr;
                    ScarlettResourceAddressRegistry::SpanMetadata meta{};
                    if (!ctx.resourceRegistry->TryPeekBufferMetadataAtAddress(
                            entry.nativeBuffer, lookupVa, meta, entry.bindingToken) ||
                        !meta.isProjectedBuffer || meta.baseAddress == 0ull ||
                        meta.backingBytes == 0ull || meta.offset >= meta.backingBytes) {
                        return noteFallback(g_stats.summaryFbBindingStale);
                    }
                    if (summaryRegAttribution &&
                        (meta.token != entry.bindingToken ||
                         (isResolvedAtCapture &&
                          (meta.baseAddress != entry.titleBaseAddr ||
                           meta.backingBytes != entry.backingBytes ||
                           meta.nativeBaseOffset != entry.nativeBaseOffset)))) {
                        summarySawDifferent = true;
                    }
                    baseAddr = meta.baseAddress;
                    backingBytes = meta.backingBytes;
                    bindingToken = meta.token;
                    nativeBaseOffset = meta.nativeBaseOffset;
                    spanBegin = meta.offset;
                    const UINT64 avail = backingBytes - spanBegin;
                    if (!isUnbounded && entry.byteLength > avail) {
                        return noteFallback(g_stats.summaryFbBindingStale);
                    }
                    spanEnd = isUnbounded ? backingBytes : (spanBegin + entry.byteLength);
                } else {
                    // Most-recent unprojected query only, mirroring the token
                    // path's per-resource slot reuse below: same buffer reuses
                    // the stored result, a different buffer re-queries. The
                    // projected and resolved-at-capture branches do not use it.
                    if (entry.nativeBuffer != prevUnprojectedRes) {
                        prevUnprojectedRes = entry.nativeBuffer;
                        prevUnprojectedMeta = {};
                        prevUnprojectedFound =
                            ctx.resourceRegistry->TryPeekUnprojectedBufferMetadata(
                                entry.nativeBuffer, prevUnprojectedMeta) &&
                            prevUnprojectedMeta.baseAddress != 0ull &&
                            prevUnprojectedMeta.backingBytes != 0ull;
                    }
                    if (!prevUnprojectedFound) {
                        if (summaryRegAttribution && entry.bindingToken != 0ull) {
                            summarySawDifferent = true;
                        }
                        continue;
                    }
                    if (summaryRegAttribution && entry.bindingToken != 0ull &&
                        (prevUnprojectedMeta.token != entry.bindingToken ||
                         (entry.titleBaseAddr != 0ull && prevUnprojectedMeta.baseAddress != entry.titleBaseAddr) ||
                         (entry.backingBytes != 0ull && prevUnprojectedMeta.backingBytes != entry.backingBytes))) {
                        summarySawDifferent = true;
                    }
                    baseAddr = prevUnprojectedMeta.baseAddress;
                    backingBytes = prevUnprojectedMeta.backingBytes;
                    bindingToken = prevUnprojectedMeta.token;
                    nativeBaseOffset = 0ull;
                    if (entry.byteOffset >= backingBytes) {
                        continue;
                    }
                    spanBegin = entry.byteOffset;
                    const UINT64 avail = backingBytes - spanBegin;
                    spanEnd = isUnbounded
                        ? backingBytes
                        : (spanBegin + (std::min)(entry.byteLength, avail));
                }
                if (spanEnd <= spanBegin) {
                    continue;
                }
                if (!tls.tableSpans.empty()) {
                    auto& back = tls.tableSpans.back();
                    if (back.res == entry.nativeBuffer &&
                        back.bindingToken == bindingToken &&
                        back.baseAddress == baseAddr &&
                        back.backingBytes == backingBytes &&
                        back.nativeBaseOffset == nativeBaseOffset &&
                        back.isProjectedBuffer == isProjected &&
                        spanBegin <= back.end && spanEnd >= back.begin) {
                        if (spanBegin < back.begin) {
                            back.begin = spanBegin;
                            if (tls.tableSpans.size() > 1u) {
                                needsSpanSort = true;
                            }
                        }
                        back.end = (std::max)(back.end, spanEnd);
                        continue;
                    }
                    if (entry.nativeBuffer < prevRes ||
                        (entry.nativeBuffer == prevRes &&
                         (bindingToken < prevToken ||
                          (bindingToken == prevToken && spanBegin < prevBegin)))) {
                        needsSpanSort = true;
                    }
                }
                tls.tableSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
                    entry.nativeBuffer, baseAddr, backingBytes, spanBegin, spanEnd,
                    bindingToken, nativeBaseOffset, isProjected});
                prevRes = entry.nativeBuffer;
                prevToken = bindingToken;
                prevBegin = spanBegin;
            }
        } catch (...) {
            return noteFallback(g_stats.summaryFbTlsCache);
        }
        if (!unresolved.empty()) {
            tokenPins.emplace(tls);
            const HRESULT hr = CollectTableUmaBufferSpans(ctx, descriptors, summary->sourceCpuHandle, refreshCount,
                {}, nullptr, tls, needsSpanSort, unresolved, summary->sourceCpuStride);
            if (FAILED(hr)) return hr;
            if (hr == S_FALSE) return noteFallback(g_stats.summaryFbUnresolvedBufSrv);
            needsSpanSort = true;
        }
        if (summaryRegAttribution) {
            if (summarySawUnknown) {
                g_stats.attrSummaryRegUnknown.fetch_add(1ull, std::memory_order_relaxed);
            } else if (summarySawDifferent) {
                g_stats.attrSummaryRegRelated.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_stats.attrSummaryRegUnrelated.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (!isMirrorStillCurrent()) {
            return noteFallback(g_stats.summaryFbMirrorEpoch);
        }
        if (ctx.resourceRegistry->BufferMutationEpoch() != curRegEpoch) {
            return noteFallback(g_stats.summaryFbRegEpoch);
        }
        if (needsSpanSort && tls.tableSpans.size() > 1u) {
            static_cast<void>(CoalesceBufferSpansInPlace(tls.tableSpans, true));
        }
        spansToDispatch = &tls.tableSpans;
        if (useCachedPlan) {
            auto& seen = tls.summaryPlanSeen[planSetBase / ThreadLocalScratch::kSummaryPlanCacheWays];
            // Dynamic summaries commonly occur once. Admit a repeated summary
            // and transfer the vector's storage without copying the span list.
            // A resident plan at an obsolete epoch already proved repeat use.
            if (seen == summary->summaryId || replacementWay < ThreadLocalScratch::kSummaryPlanCacheWays) {
                replacementWay = (std::min)(replacementWay, ThreadLocalScratch::kSummaryPlanCacheWays - 1u);
                if (replacementWay != 0u) {
                    std::swap(tls.summaryPlanCache[planSetBase], tls.summaryPlanCache[planSetBase + replacementWay]);
                }
                auto& dstPlan = tls.summaryPlanCache[planSetBase];
                dstPlan.spans.swap(tls.tableSpans);
                dstPlan.summaryId = summary->summaryId;
                dstPlan.coveredLimit = requiredSpan;
                dstPlan.resetEpoch = curResetEpoch;
                dstPlan.registryId = registryId;
                dstPlan.registryEpoch = curRegEpoch;
                dstPlan.valid = true;
                spansToDispatch = &dstPlan.spans;
                g_stats.summaryPlanAdmissions.fetch_add(1ull, std::memory_order_relaxed);
            }
            seen = summary->summaryId;
        }
    }

    for (const auto& sp : *spansToDispatch) {
        const HRESULT hr = recordSpan(sp);
        if (hr != S_OK) return finish(hr);
    }
    return finish(S_OK);
}

} // namespace

HRESULT TryRefreshTableUmaBuffersFromSummary(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    const TableResourceAccessSummary* summary,
    UINT refreshCount,
    UINT* outSyncedCount,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT relativeSlotStart,
    UINT64 tableHandle,
    const pc_compat::ScarlettDescriptorBridge::MirrorMetadataVersion* initialMirrorProof) noexcept
{
    return TryRefreshTableUmaBuffersFromSummaryImpl(ctx, descriptors, summary, refreshCount,
        outSyncedCount, lease, relativeSlotStart, tableHandle, initialMirrorProof);
}

namespace {

HRESULT CollectTableUmaBufferSpans(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const PreScannedTableUmaHint* preScannedHint, ThreadLocalScratch& tls, bool& needsSpanSort,
    std::span<const UnresolvedBufferSrv> unresolved, UINT sourceCpuStride) noexcept
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const bool sparse = !unresolved.empty();
    bool allDescribed = true;
    const auto snapshotCount = static_cast<UINT>((std::min)(preScannedTokens.size(), size_t{tableCount}));
    const UINT hintCount = preScannedHint ? preScannedHint->coveredSlots : 0u;
    const bool useHint = hintCount != 0u && hintCount <= snapshotCount && hintCount <= kTableScanBatchSlots &&
        preScannedHint->srvTokenIndices.size() <= hintCount &&
        (preScannedHint->srvTokenIndices.empty() || preScannedHint->srvTokenIndices.back() < hintCount);
    if (useHint && hintCount == tableCount && preScannedHint->srvTokenIndices.empty()) {
        return S_OK;
    }
    if (!sparse) EnsureDirectStorageNotifyConnected();
    const bool profEnabled = PhaseProfileEnabled();
    const UINT64 profTblStart = profEnabled ? UmaQpcNow() : 0ull;
    g_stats.tableScans.fetch_add(1ull, std::memory_order_relaxed);

    // Revalidate per-token results against bridge and registry identity.
    struct BridgeEpochTracker {
        const Bridge* bridge = nullptr;
        const ScarlettResourceAddressRegistry* registry = nullptr;
        UINT64 topologyVersion = 0ull;
        UINT64 recordsVersion = 0ull;
        std::weak_ptr<const ScarlettResourceAddressRegistry> registryLifetime;
        UINT64 bridgeGen = 0ull;
    };
    static thread_local BridgeEpochTracker s_bridgeTracker{};
    auto& heldResources = tls.tableHeldResources;
    UINT64 localBufSrvs = 0ull;
    UINT64 localDedup = 0ull;
    UINT64 localTokenHits = 0ull;
    UINT64 localTokenMisses = 0ull;
    UINT64 localTokenKind1 = 0ull;
    UINT64 localTokenKind2 = 0ull;
    UINT64 localTokenLifetimeInvalid = 0ull;

    const auto computeTokenCacheSet = [](const Bridge::CpuMirrorToken& tok) noexcept -> size_t {
        uint64_t h = (static_cast<uint64_t>(tok.kindAndGen) << 32u) ^ static_cast<uint64_t>(tok.view.recordId);
        h ^= tok.view.contentHash;
        h ^= tok.view.reserved * 0x9E3779B97F4A7C15ull;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return static_cast<size_t>(h) & (ThreadLocalScratch::kTokenInspectCacheSets - 1u);
    };
    const auto replaceOldestTokenEntry = [&](size_t set) noexcept -> ThreadLocalScratch::TokenInspectCacheEntry& {
        // Change the age ordering without moving the surviving token and its
        // weak lifetime into a different physical way.
        const bool way = !tls.tokenInspectMru[set];
        tls.tokenInspectMru[set] = way;
        return tls.tokenInspectCache[set * ThreadLocalScratch::kTokenInspectCacheWays + static_cast<size_t>(way)];
    };

    const auto inspectBatch = [&](std::span<const Bridge::CpuMirrorToken> tokens,
                                  std::span<const uint16_t> srvIndices) {
        if (srvIndices.empty()) {
            return;
        }
        // Certify against the registry and mirror state after the token
        // snapshot. A later batch may have read a different publication.
        const auto curMirrorVer = descriptors->ReadMirrorMetadataVersion();
        const UINT64 curRegistryEpoch = ctx.resourceRegistry->BufferMutationEpoch();
        const bool useTokenCache = (curRegistryEpoch & 1ull) == 0ull && !ctx.forceRescan;
        if (s_bridgeTracker.bridge != descriptors ||
            s_bridgeTracker.registry != ctx.resourceRegistry ||
            s_bridgeTracker.topologyVersion != curMirrorVer.topology ||
            s_bridgeTracker.recordsVersion != curMirrorVer.records ||
            s_bridgeTracker.registryLifetime.expired()) {
            s_bridgeTracker.bridge = descriptors;
            s_bridgeTracker.registry = ctx.resourceRegistry;
            s_bridgeTracker.topologyVersion = curMirrorVer.topology;
            s_bridgeTracker.recordsVersion = curMirrorVer.records;
            s_bridgeTracker.registryLifetime = ctx.resourceRegistry->weak_from_this();
            ++s_bridgeTracker.bridgeGen;
        }
        const UINT64 curBridgeGen = s_bridgeTracker.bridgeGen;
        const UINT64 curResetEpoch = g_resetEpoch.load(std::memory_order_acquire);
        const uint32_t mapGen = tls.NextFastResMapGen();
        const bool useDedup = srvIndices.size() > 1u;
        uint32_t dedupGen = 0u;
        if (useDedup) {
            dedupGen = ++tls.inspectedSrvCurGen;
            if (dedupGen == 0u) {
                tls.inspectedSrvGen.fill(0u);
                dedupGen = ++tls.inspectedSrvCurGen;
            }
        }
        for (const uint16_t tokIdx : srvIndices) {
            const auto& token = tokens[tokIdx];
            const bool isPending = Bridge::IsPendingRawToken(token);
            size_t bucket = 0u;
            if (useDedup) {
                const uint32_t pendingCid = isPending ? static_cast<uint32_t>(token.view.reserved >> 32u) : 0u;
                const UINT64 hashKey = (pendingCid != 0u)
                    ? ((static_cast<UINT64>(Bridge::kPendingRawRecordFlag) << 32u) | static_cast<UINT64>(pendingCid))
                    : (isPending ? token.view.reserved : token.view.recordId);
                bucket = static_cast<size_t>(hashKey ^ (hashKey >> 16u)) % tls.inspectedSrvIndices.size();
                if (tls.inspectedSrvGen[bucket] == dedupGen) {
                    const uint16_t prev = tls.inspectedSrvIndices[bucket];
                    if (prev != 0u && TokensEquivalentForUmaSrv(tokens[prev - 1u], token)) {
                        ++localDedup;
                        continue;
                    }
                }
            }

            // Per-token lock-free cache: avoids re-locking bridge/registry for unchanged
            // individual SRV tokens when a draw mutates only 1 slot in a descriptor table.
            size_t tokenSet = 0u;
            if (useTokenCache) {
                static_assert(ThreadLocalScratch::kTokenInspectCacheWays == 2u);
                tokenSet = computeTokenCacheSet(token);
                const size_t setBase = tokenSet * ThreadLocalScratch::kTokenInspectCacheWays;
                const size_t mostRecentWay = tls.tokenInspectMru[tokenSet] ? 1u : 0u;
                size_t tokHitWay = ThreadLocalScratch::kTokenInspectCacheWays;
                for (size_t age = 0u; age < ThreadLocalScratch::kTokenInspectCacheWays; ++age) {
                    const size_t way = mostRecentWay ^ age;
                    const auto& te = tls.tokenInspectCache[setBase + way];
                    if (te.kind != 0u &&
                        te.resetEpoch == curResetEpoch &&
                        te.bridgeGeneration == curBridgeGen &&
                        te.registryMutationEpoch == curRegistryEpoch &&
                        (!te.isPending || te.pendingHistoryEpoch == curMirrorVer.history) &&
                        std::memcmp(&te.token, &token, sizeof(token)) == 0) {
                        tokHitWay = way;
                        break;
                    }
                }
                if (tokHitWay == ThreadLocalScratch::kTokenInspectCacheWays) {
                    ++localTokenMisses;
                }
                if (tokHitWay < ThreadLocalScratch::kTokenInspectCacheWays) {
                    ++localTokenHits;
                    if (tokHitWay != mostRecentWay) {
                        tls.tokenInspectMru[tokenSet] = tokHitWay != 0u;
                    }
                    auto& te = tls.tokenInspectCache[setBase + tokHitWay];
                    if (te.kind == 1u) {
                        if (useDedup) {
                            tls.inspectedSrvGen[bucket] = dedupGen;
                            tls.inspectedSrvIndices[bucket] = static_cast<uint16_t>(tokIdx + 1u);
                        }
                        continue;
                    }
                    if (auto pinnedSp = te.lifetime.lock()) {
                        if (useDedup) {
                            tls.inspectedSrvGen[bucket] = dedupGen;
                            tls.inspectedSrvIndices[bucket] = static_cast<uint16_t>(tokIdx + 1u);
                        }
                        ++localBufSrvs;
                        if (te.baseAddress == 0ull) {
                            continue;
                        }
                        tls.tablePinnedLifetimes.push_back(std::move(pinnedSp));
                        if (te.byteEnd > te.byteOffset) {
                            bool inserted = false;
                            // A single native resource can have several title projections.
                            // The native-only fast slot cannot represent their coverage.
                            auto* slot = te.isProjectedBuffer ? nullptr : tls.FindOrInsertFastResSlot(te.res, mapGen, inserted);
                            if (slot != nullptr && inserted) {
                                slot->baseAddress = te.baseAddress;
                                slot->backingBytes = te.backingBytes;
                                slot->width = te.width;
                                slot->bindingToken = te.bindingToken;
                                slot->valid = 1u;
                            }
                            if (slot == nullptr || slot->bindingToken != te.bindingToken ||
                                slot->coversFullBuffer == 0u) {
                                AccumulateCoalescedBufferSpan(
                                    tls.tableSpans, needsSpanSort, slot, te.res,
                                    te.baseAddress, te.backingBytes, te.width, te.byteOffset, te.byteEnd,
                                    te.bindingToken, te.nativeBaseOffset, te.isProjectedBuffer);
                            }
                        }
                        continue;
                    }
                    te.kind = 0u;
                    ++localTokenLifetimeInvalid;
                }
            }

            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            ComPtr<ID3D12Resource> res;
            std::weak_ptr<const void> lifetime;
            Bridge::BufferProjectionRange projection{};
            const auto inspectStatus = descriptors->InspectCpuMirrorBufferSrvEx(
                token, srvDesc, res, useTokenCache ? &lifetime : nullptr, &projection);
            if (inspectStatus == Bridge::BufferSrvInspectStatus::UnresolvedLazy) {
                allDescribed = false;
                continue;
            }
            if (inspectStatus != Bridge::BufferSrvInspectStatus::ResolvedBuffer || !res) {
                if (useDedup) {
                    tls.inspectedSrvGen[bucket] = dedupGen;
                    tls.inspectedSrvIndices[bucket] = static_cast<uint16_t>(tokIdx + 1u);
                }
                if (useTokenCache && inspectStatus == Bridge::BufferSrvInspectStatus::NotBuffer) {
                    auto& dst = replaceOldestTokenEntry(tokenSet);
                    dst.token = token;
                    dst.resetEpoch = curResetEpoch;
                    dst.bridgeGeneration = curBridgeGen;
                    dst.registryMutationEpoch = curRegistryEpoch;
                    dst.pendingHistoryEpoch = curMirrorVer.history;
                    dst.res = nullptr;
                    dst.baseAddress = 0ull;
                    dst.backingBytes = 0ull;
                    dst.width = 0ull;
                    dst.byteOffset = 0ull;
                    dst.byteEnd = 0ull;
                    dst.lifetime.reset();
                    dst.kind = 1u;
                    ++localTokenKind1;
                    dst.isPending = isPending;
                }
                continue;
            }
            if (useDedup) {
                tls.inspectedSrvGen[bucket] = dedupGen;
                tls.inspectedSrvIndices[bucket] = static_cast<uint16_t>(tokIdx + 1u);
            }
            ++localBufSrvs;

            ID3D12Resource* const rawRes = res.Get();
            bool inserted = false;
            const bool isProjectedBuffer = projection.token != 0ull;
            auto* slot = isProjectedBuffer ? nullptr : tls.FindOrInsertFastResSlot(rawRes, mapGen, inserted);
            UINT64 baseAddr = 0ull;
            UINT64 backingBytesVal = 0ull;
            UINT64 widthVal = 0ull;
            UINT64 bindingToken = 0ull;
            UINT64 nativeBaseOffset = 0ull;
            UINT64 byteOffset = 0ull;
            UINT64 byteLen = 0ull;
            if (isProjectedBuffer) {
                ThreadLocalScratch::CoalescedBufferSpan projected{};
                if (!ResolveProjectedSrvSpan(*ctx.resourceRegistry, rawRes, projection, projected)) {
                    allDescribed = false;
                    continue;
                }
                baseAddr = projected.baseAddress;
                backingBytesVal = projected.backingBytes;
                widthVal = projected.backingBytes;
                bindingToken = projected.bindingToken;
                nativeBaseOffset = projected.nativeBaseOffset;
                byteOffset = projected.begin;
                byteLen = projected.end - projected.begin;
                heldResources.push_back(std::move(res));
            } else if (slot != nullptr && !inserted) {
                if (slot->coversFullBuffer != 0u) {
                    continue;
                }
                baseAddr = slot->baseAddress;
                backingBytesVal = slot->backingBytes;
                widthVal = slot->width;
                bindingToken = slot->bindingToken;
            } else {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                const bool found = ctx.resourceRegistry->TryPeekUnprojectedBufferMetadata(rawRes, spanMeta) &&
                                   spanMeta.baseAddress != 0ull && spanMeta.backingBytes != 0ull;
                if (found) {
                    baseAddr = spanMeta.baseAddress;
                    backingBytesVal = spanMeta.backingBytes;
                    widthVal = (spanMeta.desc.Width > 0ull) ? spanMeta.desc.Width : spanMeta.backingBytes;
                    bindingToken = spanMeta.token;
                    heldResources.push_back(std::move(res));
                }
                if (slot != nullptr) {
                    slot->baseAddress = baseAddr;
                    slot->backingBytes = backingBytesVal;
                    slot->width = widthVal;
                    slot->bindingToken = bindingToken;
                    slot->valid = found ? uint8_t{1u} : uint8_t{0u};
                }
            }
            if (baseAddr == 0ull) {
                if (useTokenCache && !lifetime.expired()) {
                    auto& dst = replaceOldestTokenEntry(tokenSet);
                    dst.token = token;
                    dst.resetEpoch = curResetEpoch;
                    dst.bridgeGeneration = curBridgeGen;
                    dst.registryMutationEpoch = curRegistryEpoch;
                    dst.pendingHistoryEpoch = curMirrorVer.history;
                    dst.res = rawRes;
                    dst.baseAddress = 0ull;
                    dst.backingBytes = 0ull;
                    dst.width = 0ull;
                    dst.byteOffset = 0ull;
                    dst.byteEnd = 0ull;
                    dst.lifetime = lifetime;
                    dst.kind = 2u;
                    ++localTokenKind2;
                    dst.isPending = isPending;
                }
                continue;
            }

            if (!isProjectedBuffer && !ComputeBufferSrvByteRange(srvDesc, widthVal, byteOffset, byteLen)) {
                continue;
            }
            const UINT64 byteEnd = (byteLen <= UINT64_MAX - byteOffset)
                ? (byteOffset + byteLen)
                : UINT64_MAX;
            if (useTokenCache && !lifetime.expired()) {
                auto& dst = replaceOldestTokenEntry(tokenSet);
                dst.token = token;
                dst.resetEpoch = curResetEpoch;
                dst.bridgeGeneration = curBridgeGen;
                dst.registryMutationEpoch = curRegistryEpoch;
                dst.pendingHistoryEpoch = curMirrorVer.history;
                dst.res = rawRes;
                dst.baseAddress = baseAddr;
                dst.backingBytes = backingBytesVal;
                dst.bindingToken = bindingToken;
                dst.width = widthVal;
                dst.byteOffset = byteOffset;
                dst.byteEnd = byteEnd;
                dst.nativeBaseOffset = nativeBaseOffset;
                dst.lifetime = lifetime;
                dst.kind = 2u;
                ++localTokenKind2;
                dst.isPending = isPending;
                dst.isProjectedBuffer = isProjectedBuffer;
            }
            AccumulateCoalescedBufferSpan(
                tls.tableSpans, needsSpanSort, slot, rawRes,
                baseAddr, backingBytesVal, widthVal, byteOffset, byteEnd,
                bindingToken, nativeBaseOffset, isProjectedBuffer);
        }
    };

    const auto scanBatch = [&](std::span<const Bridge::CpuMirrorToken> tokens) {
        size_t count = 0u;
        for (size_t i = 0u; i < tokens.size(); ++i) {
            const auto& token = tokens[i];
            const uint8_t kind = static_cast<uint8_t>(token.kindAndGen & 0xFu);
            if (token.magic == Bridge::kCpuMirrorTokenMagic &&
                (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv)) {
                tls.tableSrvIndices[count++] = static_cast<uint16_t>(i);
            }
        }
        inspectBatch(tokens, std::span<const uint16_t>(tls.tableSrvIndices.data(), count));
    };

    try {
        UINT offset = 0u;
        if (!sparse && useHint) {
            inspectBatch(preScannedTokens.first(hintCount), preScannedHint->srvTokenIndices);
            offset = hintCount;
        }
        while (!sparse && offset < snapshotCount) {
            const UINT count = (std::min)(snapshotCount - offset, kTableScanBatchSlots);
            scanBatch(preScannedTokens.subspan(offset, count));
            offset += count;
        }
        // Placed title heaps use the device's descriptor increment, which
        // may include padding after the CPU mirror token. Only the uncovered
        // suffix needs to query that stride.
        UINT stride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
        if (sparse) {
            stride = sourceCpuStride;
        } else if (offset < tableCount && ctx.device) {
            if (tls.cachedDescIncDevice != ctx.device || tls.cachedDescIncStride == 0u) {
                tls.cachedDescIncDevice = ctx.device;
                tls.cachedDescIncStride = ctx.device->GetDescriptorHandleIncrementSize(
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            stride = (std::max)(stride, tls.cachedDescIncStride);
        }
        if (!sparse && offset < tableCount &&
            UINT64{tableCount - 1u} * stride + sizeof(Bridge::CpuMirrorToken) > UINTPTR_MAX - titleHandle) {
            return S_FALSE;
        }
        const auto* const table = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
        if (sparse) {
            // Missing entries need the current title token. The caller's
            // pre-scan may predate the materialization which made it inspectable.
            while (!unresolved.empty()) {
                const size_t count = (std::min)(unresolved.size(), size_t{kTableScanBatchSlots});
                for (size_t i = 0u; i < count; ++i) {
                    const auto slot = unresolved[i].slot;
                    auto& token = tls.tableTokens[i];
                    if (!CopyTableTokensSeh(&token, table + size_t{slot} * stride, sizeof(token)) ||
                        token.magic != Bridge::kCpuMirrorTokenMagic ||
                        (token.kindAndGen & 0xFu) > Bridge::kCpuMirrorKindDeferredUmaTex) {
                        return S_FALSE;
                    }
                }
                scanBatch(std::span<const Bridge::CpuMirrorToken>(tls.tableTokens.data(), count));
                unresolved = unresolved.subspan(count);
            }
        }
        while (!sparse && offset < tableCount) {
            const UINT count = (std::min)(tableCount - offset, kTableScanBatchSlots);
            const auto* const batch = table + size_t{offset} * stride;
            if (stride == sizeof(Bridge::CpuMirrorToken) &&
                CopyTableTokensSeh(tls.tableTokens.data(), batch, size_t{count} * stride)) {
                scanBatch(std::span<const Bridge::CpuMirrorToken>(tls.tableTokens.data(), count));
                offset += count;
                continue;
            }
            // Read padded token slots individually. On a fault, preserve the
            // readable prefix and avoid reading past the inaccessible slot.
            UINT copied = 0u;
            while (copied < count &&
                   CopyTableTokensSeh(&tls.tableTokens[copied], batch + size_t{copied} * stride,
                                      sizeof(Bridge::CpuMirrorToken))) {
                ++copied;
            }
            scanBatch(std::span<const Bridge::CpuMirrorToken>(tls.tableTokens.data(), copied));
            if (copied != count) {
                break;
            }
            offset += count;
        }
    } catch (...) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        if (sparse) return E_OUTOFMEMORY;
    }

    if (localBufSrvs != 0ull) {
        g_stats.tableBufferSrvsSeen.fetch_add(localBufSrvs, std::memory_order_relaxed);
    }
    if (localDedup != 0ull) {
        g_stats.tableSrvDedup.fetch_add(localDedup, std::memory_order_relaxed);
    }
    if (localTokenHits != 0ull) g_stats.tokenInspectHits.fetch_add(localTokenHits, std::memory_order_relaxed);
    if (localTokenMisses != 0ull) g_stats.tokenInspectMisses.fetch_add(localTokenMisses, std::memory_order_relaxed);
    if (localTokenKind1 != 0ull) g_stats.tokenInspectFillsKind1.fetch_add(localTokenKind1, std::memory_order_relaxed);
    if (localTokenKind2 != 0ull) g_stats.tokenInspectFillsKind2.fetch_add(localTokenKind2, std::memory_order_relaxed);
    if (localTokenLifetimeInvalid != 0ull) {
        g_stats.tokenInspectLifetimeInvalidations.fetch_add(localTokenLifetimeInvalid, std::memory_order_relaxed);
    }

    if (profEnabled) {
        g_stats.profTblScanTicks.fetch_add(UmaQpcNow() - profTblStart, std::memory_order_relaxed);
    }
    return sparse && !allDescribed ? S_FALSE : S_OK;
}

} // namespace

UINT RefreshTranslatedTableUmaBuffers(
    const UmaBufferRefreshContext& ctx,
    const ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const PreScannedTableUmaHint* preScannedHint) noexcept
{
    if (!UmaBufferRefreshEnabled() || ctx.isInPlace || !CanInspectUmaTable(ctx, descriptors, titleHandle, tableCount)) {
        return 0u;
    }
    ThreadLocalScratch* const scratch = TryGetTlsScratch();
    if (!scratch) return 0u;
    auto& tls = *scratch;
    tls.tableSpans.clear();
    TableUmaTokenPins pins(tls);
    bool needsSpanSort = false;
    if (CollectTableUmaBufferSpans(ctx, descriptors, titleHandle, tableCount, preScannedTokens,
            preScannedHint, tls, needsSpanSort, {}) != S_OK) return 0u;

    const size_t mergedSpanCount = CoalesceBufferSpansInPlace(tls.tableSpans, needsSpanSort);
    if (mergedSpanCount != 0u) {
        g_stats.tableRefreshSpans.fetch_add(static_cast<UINT64>(mergedSpanCount), std::memory_order_relaxed);
    }

    UINT syncedCount = 0u;
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        const auto r = RefreshUnwrappedUmaBufferRange(
            ctx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin, merged.bindingToken,
            merged.nativeBaseOffset, merged.isProjectedBuffer);
        if (r.DidSync()) {
            ++syncedCount;
        }
    }
    return syncedCount;
}

UINT RefreshBindlessHeapUmaBuffers(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* visibleHeap,
    UINT64 frameKey) noexcept
{
    if (!UmaBufferRefreshEnabled() || !descriptors || !ctx.resourceRegistry ||
        !ctx.cmdList || !visibleHeap || ctx.isInPlace) {
        return 0u;
    }
    EnsureDirectStorageNotifyConnected();
    ThreadLocalScratch* const tlsPtr = TryGetTlsScratch();
    if (!tlsPtr) {
        return 0u;
    }
    auto& tls = *tlsPtr;
    UmaBufferRefreshContext localCtx = ctx;
    if (localCtx.frameKey == 0ull) localCtx.frameKey = frameKey;
    if (localCtx.listKey == nullptr) localCtx.listKey = ctx.cmdList;
    const bool registersDeferredRanges =
        localCtx.deferSyncToSubmit && !localCtx.forceRescan && localCtx.listIdentity != 0ull;
    const UINT64 generation = localCtx.listRecordingGeneration != 0ull
        ? localCtx.listRecordingGeneration : localCtx.listGeneration;
    std::shared_ptr<const ScarlettDescriptorBridge::BindlessDirectBufferState> state;
    const auto snapshot = [&]() noexcept {
        const auto [identity, structure] = state
            ? std::pair{state->identity, state->structureEpoch.load(std::memory_order_acquire)}
            : descriptors->BindlessDirectBufferGeneration(visibleHeap);
        return BindlessAccessStamp{
            identity, structure,
            ctx.resourceRegistry->RegistryId(), ctx.resourceRegistry->BufferMutationEpoch(),
            g_resetEpoch.load(std::memory_order_acquire), g_bindlessRefLossEpoch.load(std::memory_order_acquire),
            localCtx.requireGpuReadOnlyUpload};
    };
    ThreadLocalScratch::CmdListBindingCache::ListSlot* listSlot = nullptr;
    BindlessAccessStamp observed{};
    UINT64 forgetEpoch = 0ull;
    std::unique_lock<SrwLock> planLock;
    const auto markRegistered = [&]() noexcept {
        if (listSlot->resetEpoch == observed.resetEpoch && forgetEpoch == g_listForgetEpoch.load(std::memory_order_acquire) &&
            observed == snapshot()) listSlot->bindlessAccess = observed;
    };
    if (registersDeferredRanges) {
        observed = snapshot();
        forgetEpoch = g_listForgetEpoch.load(std::memory_order_acquire);
        listSlot = &tls.listBindingCache.AcquireListSlot(
            localCtx.device, localCtx.listKey, localCtx.listIdentity, generation, observed.resetEpoch, forgetEpoch);
        if (observed.heapEpoch != 0ull && (observed.registryEpoch & 1ull) == 0ull &&
            listSlot->bindlessAccess == observed && forgetEpoch == g_listForgetEpoch.load(std::memory_order_acquire)) {
            // The recorded bucket will sample CPU bytes again at submission.
            // A different list does not own these references even in the same frame.
            return 0u;
        }
        listSlot->bindlessAccess = {};
        if (observed.heapEpoch != 0ull) state = descriptors->AcquireBindlessDirectBufferState(visibleHeap);
    }
    std::shared_ptr<const BindlessDeferredAccessPlan> attributionOldPlan;
    bool attributionActive = false;
    if (state) {
        // A stable heap has one builder across recording threads. Descriptor
        // writers do not take this lock and advance their own structure epoch.
        planLock = std::unique_lock(state->planMutex);
        observed = snapshot();
        if (state->plan && state->plan->stamp == observed) {
            const auto plan = state->plan;
            planLock.unlock();
            if (RecordBindlessDeferredAccess(localCtx, listSlot->bucketOpaque, plan)) {
                markRegistered();
                return 0u;
            }
        }
        if (state->plan && state->plan->stamp != observed) {
            // Attribution only when the registry epoch is the sole stamp
            // difference; every other difference already has its own cause.
            const auto& oldStamp = state->plan->stamp;
            if ((observed.registryEpoch & 1ull) == 0ull &&
                oldStamp.heapIdentity == observed.heapIdentity &&
                oldStamp.heapEpoch == observed.heapEpoch &&
                oldStamp.registryId == observed.registryId &&
                oldStamp.registryEpoch != observed.registryEpoch &&
                oldStamp.resetEpoch == observed.resetEpoch &&
                oldStamp.refLossEpoch == observed.refLossEpoch &&
                oldStamp.requireGpuReadOnlyUpload == observed.requireGpuReadOnlyUpload) {
                attributionOldPlan = state->plan;
                attributionActive = true;
            }
        }
    }
    struct BindlessScratchGuard {
        ThreadLocalScratch& s;
        ~BindlessScratchGuard() noexcept
        {
            s.bindlessEntries.clear();
            s.tableSpans.clear();
        }
    } guard{tls};

    tls.bindlessEntries.clear();
    tls.tableSpans.clear();
    const HRESULT collectHr = descriptors->CollectDirectBufferSrvViews(visibleHeap, tls.bindlessEntries);
    if (collectHr != S_OK) {
        if (FAILED(collectHr)) g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        return 0u;
    }
    if (!tls.bindlessEntries.empty()) {
        g_stats.bindlessHeapScans.fetch_add(1ull, std::memory_order_relaxed);
        g_stats.bindlessBufferSrvsSeen.fetch_add(tls.bindlessEntries.size(), std::memory_order_relaxed);
    }

    const uint32_t mapGen = tls.NextFastResMapGen();
    bool needsSpanSort = false;
    bool allRecorded = true;
    try {
        ID3D12Resource* prevRes = nullptr;
        UINT64 prevFirstElem = 0ull;
        UINT prevNumElems = 0u;
        UINT prevStride = 0u;
        DXGI_FORMAT prevFormat = DXGI_FORMAT_UNKNOWN;
        D3D12_BUFFER_SRV_FLAGS prevFlags = D3D12_BUFFER_SRV_FLAG_NONE;
        ThreadLocalScratch::FastResAccumSlot* prevSlot = nullptr;

        for (const auto& entry : tls.bindlessEntries) {
            // The collector only publishes buffer SRVs with a retained source.
            ID3D12Resource* const res = entry.resource.Get();
            if (entry.projection.token) {
                ThreadLocalScratch::CoalescedBufferSpan projected{};
                // A missing or out-of-range token is an exact negative under
                // the same heap and registry generations, checked before sharing.
                if (ResolveProjectedSrvSpan(*ctx.resourceRegistry, res, entry.projection, projected)) {
                    tls.tableSpans.push_back(projected);
                    needsSpanSort = true;
                }
                continue;
            }
            if (res == prevRes &&
                entry.srv.Buffer.FirstElement == prevFirstElem &&
                entry.srv.Buffer.NumElements == prevNumElems &&
                entry.srv.Buffer.StructureByteStride == prevStride &&
                entry.srv.Format == prevFormat &&
                entry.srv.Buffer.Flags == prevFlags) {
                continue;
            }

            ThreadLocalScratch::FastResAccumSlot* slot = nullptr;
            if (res == prevRes && prevSlot != nullptr) {
                slot = prevSlot;
            } else {
                bool inserted = false;
                slot = tls.FindOrInsertFastResSlot(res, mapGen, inserted);
                if (slot != nullptr && inserted) {
                    if (!IsUmaBufferKnownSkipForBindless(res)) {
                        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                        if (ctx.resourceRegistry->TryPeekUnprojectedBufferMetadata(res, spanMeta) &&
                            spanMeta.baseAddress != 0ull && spanMeta.backingBytes != 0ull) {
                            slot->baseAddress = spanMeta.baseAddress;
                            slot->backingBytes = spanMeta.backingBytes;
                            slot->bindingToken = spanMeta.token;
                            slot->width = (spanMeta.desc.Width > 0ull)
                                ? spanMeta.desc.Width
                                : spanMeta.backingBytes;
                            slot->valid = 1u;
                        }
                    }
                }
            }

            prevRes = res;
            prevFirstElem = entry.srv.Buffer.FirstElement;
            prevNumElems = entry.srv.Buffer.NumElements;
            prevStride = entry.srv.Buffer.StructureByteStride;
            prevFormat = entry.srv.Format;
            prevFlags = entry.srv.Buffer.Flags;
            prevSlot = slot;

            UINT64 curBase = 0ull;
            UINT64 curBacking = 0ull;
            UINT64 curWidth = 0ull;
            UINT64 bindingToken = 0ull;
            if (slot != nullptr) {
                if (slot->valid == 0u || slot->coversFullBuffer != 0u) {
                    continue;
                }
                curBase = slot->baseAddress;
                curBacking = slot->backingBytes;
                curWidth = slot->width;
                bindingToken = slot->bindingToken;
            } else {
                if (IsUmaBufferKnownSkipForBindless(res)) {
                    continue;
                }
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                if (!ctx.resourceRegistry->TryPeekUnprojectedBufferMetadata(res, spanMeta) ||
                    spanMeta.baseAddress == 0ull || spanMeta.backingBytes == 0ull) {
                    continue;
                }
                curBase = spanMeta.baseAddress;
                curBacking = spanMeta.backingBytes;
                curWidth = (spanMeta.desc.Width > 0ull) ? spanMeta.desc.Width : spanMeta.backingBytes;
                bindingToken = spanMeta.token;
            }

            UINT64 byteOffset = 0ull;
            UINT64 byteLen = 0ull;
            if (!ComputeBufferSrvByteRange(entry.srv, curWidth, byteOffset, byteLen)) {
                continue;
            }
            // ComputeBufferSrvByteRange clips the length to curWidth - byteOffset.
            const UINT64 byteEnd = byteOffset + byteLen;
            AccumulateCoalescedBufferSpan(
                tls.tableSpans, needsSpanSort, slot, res,
                curBase, curBacking, curWidth, byteOffset, byteEnd, bindingToken);
        }
    } catch (...) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        return 0u;
    }

    const size_t mergedSpanCount = CoalesceBufferSpansInPlace(tls.tableSpans, needsSpanSort);
    if (attributionActive && attributionOldPlan) {
        // Classify this rebuild before any reuse decision: unrelated when
        // the rebuilt span set is identical and every token is still
        // current, unknown when a proof input is missing, related otherwise.
        g_stats.attrBindlessPlanRegMismatch.fetch_add(1ull, std::memory_order_relaxed);
        bool unknown = attributionOldPlan->refs.empty() || observed != snapshot();
        bool unrelated = !unknown;
        if (!unknown) {
            for (const auto& ref : attributionOldPlan->refs) {
                if (ref.binding.token == 0ull) {
                    unknown = true;
                    break;
                }
            }
        }
        if (!unknown) {
            if (attributionOldPlan->refs.size() != mergedSpanCount) {
                unrelated = false;
            } else {
                struct SpanKey {
                    ID3D12Resource* native = nullptr;
                    UINT64 base = 0ull;
                    UINT64 backing = 0ull;
                    UINT64 begin = 0ull;
                    UINT64 end = 0ull;
                    UINT64 token = 0ull;
                    UINT64 nativeOff = 0ull;
                    bool projected = false;
                    auto operator<=>(const SpanKey&) const = default;
                    bool operator==(const SpanKey&) const = default;
                };
                std::vector<SpanKey> oldKeys;
                std::vector<SpanKey> newKeys;
                oldKeys.reserve(attributionOldPlan->refs.size());
                newKeys.reserve(mergedSpanCount);
                for (const auto& ref : attributionOldPlan->refs) {
                    oldKeys.push_back(SpanKey{ref.nativeBuffer, ref.titleBaseAddr, ref.backingBytes,
                        ref.begin, ref.end, ref.binding.token, ref.binding.nativeBaseOffset,
                        ref.binding.isProjectedBuffer});
                    if (!ref.binding.IsCurrent(ref.nativeBuffer)) unrelated = false;
                }
                for (size_t i = 0u; i < mergedSpanCount; ++i) {
                    const auto& span = tls.tableSpans[i];
                    newKeys.push_back(SpanKey{span.res, span.baseAddress, span.backingBytes,
                        span.begin, span.end, span.bindingToken, span.nativeBaseOffset,
                        span.isProjectedBuffer});
                }
                std::sort(oldKeys.begin(), oldKeys.end());
                std::sort(newKeys.begin(), newKeys.end());
                if (oldKeys != newKeys) unrelated = false;
            }
        }
        if (unknown) {
            g_stats.attrBindlessPlanRegUnknown.fetch_add(1ull, std::memory_order_relaxed);
        } else if (unrelated) {
            g_stats.attrBindlessPlanRegUnrelated.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            g_stats.attrBindlessPlanRegRelated.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (planLock.owns_lock() && observed.heapEpoch != 0ull && (observed.registryEpoch & 1ull) == 0ull) {
        try {
            auto plan = std::make_shared<BindlessDeferredAccessPlan>();
            plan->stamp = observed;
            plan->refs.reserve(mergedSpanCount);
            for (size_t i = 0; i < mergedSpanCount; ++i) {
                DeferredBufferRef ref{};
                const auto result = CaptureBindlessDeferredBufferRef(localCtx, tls.tableSpans[i], ref);
                if (result.status != UmaBufferRefreshStatus::UpToDate) {
                    allRecorded = false;
                    break;
                }
                if (ref.nativeBuffer) plan->refs.push_back(std::move(ref));
            }
            if (allRecorded && observed == snapshot()) {
                // Publication of this structural plan only certifies that each
                // referring list will have its own upload preparation at submission.
                state->plan = plan;
                planLock.unlock();
                if (RecordBindlessDeferredAccess(localCtx, listSlot->bucketOpaque, plan)) {
                    markRegistered();
                    return 0u;
                }
            }
        } catch (const std::bad_alloc&) {
            // Reuse the ordinary per-range recording path if sharing fails.
        }
    }
    if (planLock.owns_lock()) planLock.unlock();
    allRecorded = true;
    UINT syncedCount = 0u;
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        // Both metadata paths have looked up this exact native backing.
        const UmaBufferRefreshResult r = RefreshUnwrappedUmaBufferRange(
            localCtx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin, merged.bindingToken,
            merged.nativeBaseOffset, merged.isProjectedBuffer);
        if (r.DidSync()) {
            ++syncedCount;
        }
        if (r.status != UmaBufferRefreshStatus::UpToDate) allRecorded = false;
    }
    if (listSlot && allRecorded && observed.heapEpoch != 0ull && (observed.registryEpoch & 1ull) == 0ull &&
        observed == snapshot() && listSlot->listKey == localCtx.listKey &&
        listSlot->listIdentity == localCtx.listIdentity && listSlot->bucketGen == generation &&
        listSlot->resetEpoch == observed.resetEpoch &&
        listSlot->forgetEpoch == forgetEpoch && forgetEpoch == g_listForgetEpoch.load(std::memory_order_acquire)) {
        listSlot->bindlessAccess = observed;
    }
    return syncedCount;
}

} // namespace pc_compat::d3d12_internal
