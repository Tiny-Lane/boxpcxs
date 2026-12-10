#include "uma_buffer_refresh_internal.h"

#include "../../scarlett_resource_registry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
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
    EnsureDirectStorageNotifyConnected();
    if (!nativeBuffer || !ctx.resourceRegistry || titleVa < 0x10000ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (ctx.isInPlace && expectedBindingToken == 0ull) {
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
    bool resolvedFromCache = false;
    bool hadStaleRootVa = false;
    ThreadLocalScratch::RootVaLookupCache::Entry prevRootVaMeta{};
    ThreadLocalScratch* tlsPtr = nullptr;
    size_t vaCacheIdx = 0u;
    UINT64 curRegEpoch = 0ull;
    UINT64 curResetEpoch = 0ull;
    UINT64 curRegInstGen = 0ull;
    bool regQuiescent = false;
    if (ctx.forceRescan) {
        g_stats.attrPlanInvalidExternalWrite.fetch_add(1ull, std::memory_order_relaxed);
        g_stats.rootVaCacheMisses.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        curRegEpoch = ctx.resourceRegistry->BufferMutationEpoch();
        regQuiescent = ((curRegEpoch & 1ull) == 0ull);
        tlsPtr = TryGetTlsScratch();
        if (tlsPtr) {
            curResetEpoch = g_resetEpoch.load(std::memory_order_acquire);
            curRegInstGen = tlsPtr->registryTracker.InstanceGenFor(ctx.resourceRegistry);
            uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(nativeBuffer)) >> 4u;
            h ^= titleVa * 0x9E3779B97F4A7C15ull;
            h ^= expectedBindingToken * 0xBF58476D1CE4E5B9ull;
            h ^= h >> 33u;
            h *= 0xFF51AFD7ED558CCDull;
            h ^= h >> 33u;
            vaCacheIdx = static_cast<size_t>(h) & (ThreadLocalScratch::RootVaLookupCache::kSlots - 1u);
            const auto& e = tlsPtr->rootVaCache.entries[vaCacheIdx];
            const bool keyMatch = e.valid &&
                e.nativeBuffer == nativeBuffer &&
                e.titleVa == titleVa &&
                e.expectedBindingToken == expectedBindingToken &&
                e.registryInstanceGen == curRegInstGen &&
                e.resetEpoch == curResetEpoch;
            if (regQuiescent && keyMatch && e.registryEpoch == curRegEpoch) {
                spanMeta.baseAddress = e.baseAddress;
                spanMeta.backingBytes = e.backingBytes;
                spanMeta.offset = e.offset;
                spanMeta.token = e.token;
                spanMeta.nativeBaseOffset = e.nativeBaseOffset;
                spanMeta.isProjectedBuffer = e.isProjectedBuffer;
                resolvedFromCache = true;
                g_stats.rootVaCacheHits.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_stats.rootVaCacheMisses.fetch_add(1ull, std::memory_order_relaxed);
                if (keyMatch && e.registryEpoch != curRegEpoch) {
                    hadStaleRootVa = true;
                    prevRootVaMeta = e;
                }
            }
        } else {
            g_stats.rootVaCacheMisses.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (!resolvedFromCache) {
        if (hadStaleRootVa) {
            g_stats.attrRegRepeeksTotal.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (!ctx.resourceRegistry->TryPeekBufferMetadataAtAddress(
                nativeBuffer, titleVa, spanMeta, expectedBindingToken) || spanMeta.baseAddress == 0ull) {
            if (hadStaleRootVa) {
                g_stats.attrPlanInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
            }
            result.status = UmaBufferRefreshStatus::SkippedInvalid;
            return result;
        }
        const UINT64 postRegEpoch = ctx.resourceRegistry->BufferMutationEpoch();
        if (hadStaleRootVa) {
            const bool sameMeta =
                spanMeta.baseAddress == prevRootVaMeta.baseAddress &&
                spanMeta.backingBytes == prevRootVaMeta.backingBytes &&
                spanMeta.offset == prevRootVaMeta.offset &&
                spanMeta.token == prevRootVaMeta.token &&
                spanMeta.nativeBaseOffset == prevRootVaMeta.nativeBaseOffset &&
                spanMeta.isProjectedBuffer == prevRootVaMeta.isProjectedBuffer;
            if (!sameMeta) {
                g_stats.attrPlanInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
            } else if (regQuiescent && postRegEpoch == curRegEpoch) {
                g_stats.attrPlanInvalidUnrelated.fetch_add(1ull, std::memory_order_relaxed);
                g_stats.attrRegRepeeksUnrelated.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (tlsPtr && regQuiescent && postRegEpoch == curRegEpoch) {
            auto& dst = tlsPtr->rootVaCache.entries[vaCacheIdx];
            dst.nativeBuffer = nativeBuffer;
            dst.titleVa = titleVa;
            dst.expectedBindingToken = expectedBindingToken;
            dst.registryInstanceGen = curRegInstGen;
            dst.registryEpoch = curRegEpoch;
            dst.resetEpoch = curResetEpoch;
            dst.baseAddress = spanMeta.baseAddress;
            dst.backingBytes = spanMeta.backingBytes;
            dst.offset = spanMeta.offset;
            dst.token = spanMeta.token;
            dst.nativeBaseOffset = spanMeta.nativeBaseOffset;
            dst.isProjectedBuffer = spanMeta.isProjectedBuffer;
            dst.valid = true;
        }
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
    return RefreshUmaBufferRange(
        ctx, nativeBuffer, spanMeta.baseAddress, spanMeta.backingBytes, offset, bytes, spanMeta.token,
        spanMeta.nativeBaseOffset, spanMeta.isProjectedBuffer);
}

namespace {

bool DoesSummaryCaptureMatchSpans(
    const TableResourceAccessSummary& summary,
    UINT relativeSlotStart,
    UINT rangeEnd,
    const std::vector<ThreadLocalScratch::CoalescedBufferSpan>& spans,
    std::vector<ThreadLocalScratch::CoalescedBufferSpan>& scratchSpans,
    bool& outHasCompleteBaseline) noexcept
{
    outHasCompleteBaseline = (summary.registryBufferMutationEpoch != 0ull);
    if (!outHasCompleteBaseline) {
        return false;
    }
    scratchSpans.clear();
    bool needsSort = false;
    ID3D12Resource* prevRes = nullptr;
    UINT64 prevToken = 0ull;
    UINT64 prevBegin = 0ull;
    try {
        for (const auto& entry : summary.bufferEntries) {
            if (!HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ReadSrv) ||
                entry.relativeSlot < relativeSlotStart || entry.relativeSlot >= rangeEnd ||
                !entry.nativeBuffer ||
                HasResourceAccessFlag(entry.flags, ResourceAccessFlags::GpuOwnedAliasPool)) {
                continue;
            }
            const bool isResolvedAtCapture =
                HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ResolvedBacking);
            const bool isUnregisteredAtCapture =
                HasResourceAccessFlag(entry.flags, ResourceAccessFlags::UnregisteredAtCapture);
            if (!isResolvedAtCapture && !isUnregisteredAtCapture) {
                outHasCompleteBaseline = false;
                return false;
            }
            if (isUnregisteredAtCapture) {
                continue;
            }
            const bool isProjected =
                HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ProjectedBuffer);
            const bool isUnbounded =
                HasResourceAccessFlag(entry.flags, ResourceAccessFlags::UnboundedSpan) ||
                entry.byteLength == 0ull;
            if (entry.titleBaseAddr < 0x10000ull ||
                entry.backingBytes == 0ull ||
                (isProjected && entry.bindingToken == 0ull) ||
                entry.byteOffset >= entry.backingBytes) {
                outHasCompleteBaseline = false;
                return false;
            }
            const UINT64 spanBegin = entry.byteOffset;
            const UINT64 avail = entry.backingBytes - spanBegin;
            const UINT64 spanEnd = isUnbounded
                ? entry.backingBytes
                : (spanBegin + (std::min)(entry.byteLength, avail));
            if (spanEnd <= spanBegin) {
                continue;
            }
            if (!scratchSpans.empty()) {
                auto& back = scratchSpans.back();
                if (back.res == entry.nativeBuffer &&
                    back.bindingToken == entry.bindingToken &&
                    back.baseAddress == entry.titleBaseAddr &&
                    back.backingBytes == entry.backingBytes &&
                    back.nativeBaseOffset == entry.nativeBaseOffset &&
                    back.isProjectedBuffer == isProjected &&
                    spanBegin <= back.end && spanEnd >= back.begin) {
                    if (spanBegin < back.begin) {
                        back.begin = spanBegin;
                        if (scratchSpans.size() > 1u) {
                            needsSort = true;
                        }
                    }
                    back.end = (std::max)(back.end, spanEnd);
                    continue;
                }
                if (entry.nativeBuffer < prevRes ||
                    (entry.nativeBuffer == prevRes &&
                     (entry.bindingToken < prevToken ||
                      (entry.bindingToken == prevToken && spanBegin < prevBegin)))) {
                    needsSort = true;
                }
            }
            scratchSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
                entry.nativeBuffer, entry.titleBaseAddr, entry.backingBytes,
                spanBegin, spanEnd, entry.bindingToken, entry.nativeBaseOffset, isProjected});
            prevRes = entry.nativeBuffer;
            prevToken = entry.bindingToken;
            prevBegin = spanBegin;
        }
    } catch (...) {
        outHasCompleteBaseline = false;
        return false;
    }
    if (needsSort && scratchSpans.size() > 1u) {
        static_cast<void>(CoalesceBufferSpansInPlace(scratchSpans, true));
    }
    return scratchSpans == spans;
}

// R120: initialMirrorProof, when non-null, is a mirror version snapshot the
// caller certified for the same descriptors/summary/lease during this same
// access resolution with no intermediate materialization (see the public
// overload below for the caller contract). A tuple mismatch falls through to
// full re-certification; the tail mirror/registry rechecks are unchanged.
bool TryRefreshTableUmaBuffersFromSummaryImpl(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    const TableResourceAccessSummary* summary,
    UINT refreshCount,
    UINT* outSyncedCount,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT relativeSlotStart,
    const pc_compat::ScarlettDescriptorBridge::MirrorMetadataVersion* initialMirrorProof) noexcept
{
    if (outSyncedCount) {
        *outSyncedCount = 0u;
    }
    if (!UmaBufferRefreshEnabled() || ctx.isInPlace || refreshCount == 0u) {
        return true;
    }
    const auto noteFallback = [](std::atomic<UINT64>& subCounter) noexcept -> bool {
        g_stats.summaryFallbacks.fetch_add(1ull, std::memory_order_relaxed);
        subCounter.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    };
    if (!summary) {
        return false;
    }
    if (!descriptors || !ctx.resourceRegistry) {
        return noteFallback(g_stats.summaryFbInvalidContext);
    }
    if (ctx.forceRescan) {
        g_stats.attrPlanInvalidExternalWrite.fetch_add(1ull, std::memory_order_relaxed);
        return noteFallback(g_stats.summaryFbForcedRescan);
    }
    if (summary->summaryId == 0ull) {
        return noteFallback(g_stats.summaryFbInvalidContext);
    }
    if (summary->hasUnresolvedBufferSrv) {
        return noteFallback(g_stats.summaryFbUnresolvedBufSrv);
    }
    const UINT requiredSpan = UmaTableScanLimit(refreshCount);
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
    const UINT64 curRegEpoch = ctx.resourceRegistry->BufferMutationEpoch();
    if ((curRegEpoch & 1ull) != 0ull) {
        return noteFallback(g_stats.summaryFbRegEpoch);
    }
    const bool regEpochMatchesCapture =
        summary->registryBufferMutationEpoch != 0ull &&
        summary->registryBufferMutationEpoch == curRegEpoch;

    const auto curMirrorVer = descriptors->ReadMirrorMetadataVersion();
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
        if (nowVer.topology == curMirrorVer.topology &&
            nowVer.records == curMirrorVer.records &&
            (!summary->hasPendingRaw || nowVer.history == curMirrorVer.history)) {
            return true;
        }
        return descriptors->IsAccessSummaryMirrorCurrent(lease, *summary);
    };

    if (!summary->HasBufferReads()) {
        if (!isMirrorStillCurrent()) {
            return noteFallback(g_stats.summaryFbMirrorEpoch);
        }
        if (ctx.resourceRegistry->BufferMutationEpoch() != curRegEpoch) {
            return noteFallback(g_stats.summaryFbRegEpoch);
        }
        g_stats.summaryZeroReadSkips.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    EnsureDirectStorageNotifyConnected();
    ThreadLocalScratch* const tlsPtr = TryGetTlsScratch();
    if (!tlsPtr) {
        return noteFallback(g_stats.summaryFbTlsCache);
    }
    auto& tls = *tlsPtr;

    const UINT64 curResetEpoch = g_resetEpoch.load(std::memory_order_acquire);
    const UINT64 curForgetEpoch = g_listForgetEpoch.load(std::memory_order_acquire);
    const UINT64 curRegInstGen = tls.registryTracker.InstanceGenFor(ctx.resourceRegistry);
    // The per-list summaryId dedup and the plan cache below are keyed for the
    // slot-0 range only; a non-zero start must not read or populate either.
    const bool useListDedup =
        relativeSlotStart == 0u && ctx.deferSyncToSubmit && ctx.listKey != nullptr &&
        !ctx.requireGpuReadOnlyUpload;
    ThreadLocalScratch::CmdListBindingCache::ListSlot* listSlot = nullptr;
    size_t dedupSlotIdx = 0u;
    bool hadStaleDedup = false;
    UINT64 prevDedupEpoch = 0ull;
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
            sd.registryInstanceGen == curRegInstGen) {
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
                g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                return true;
            } else {
                hadStaleDedup = true;
                prevDedupEpoch = sd.registryEpoch;
            }
        }
    }

    // Pin weak backing lifetimes before touching any non-owning nativeBuffer pointer.
    struct SummaryPinGuard {
        std::vector<std::shared_ptr<const void>>& v;
        ~SummaryPinGuard() noexcept { v.clear(); }
    } pinGuard{tls.tablePinnedLifetimes};
    tls.tablePinnedLifetimes.clear();
    if (!summary->backingLifetimes.empty()) {
        try {
            if (tls.tablePinnedLifetimes.capacity() < summary->backingLifetimes.size()) {
                tls.tablePinnedLifetimes.reserve(summary->backingLifetimes.size());
            }
            for (const auto& wk : summary->backingLifetimes) {
                auto sp = wk.lock();
                if (!sp) {
                    return noteFallback(g_stats.summaryFbBackingExpired);
                }
                tls.tablePinnedLifetimes.push_back(std::move(sp));
            }
        } catch (...) {
            return noteFallback(g_stats.summaryFbTlsCache);
        }
    }
    if (!isMirrorStillCurrent()) {
        return noteFallback(g_stats.summaryFbMirrorEpoch);
    }
    if (ctx.resourceRegistry->BufferMutationEpoch() != curRegEpoch) {
        return noteFallback(g_stats.summaryFbRegEpoch);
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
    for (size_t w = 0u; w < ThreadLocalScratch::kSummaryPlanCacheWays; ++w) {
        const auto& cand = tls.summaryPlanCache[planSetBase + w];
        if (relativeSlotStart == 0u && cand.valid &&
            cand.summaryId == summary->summaryId &&
            cand.coveredLimit == requiredSpan &&
            cand.resetEpoch == curResetEpoch &&
            cand.registryInstanceGen == curRegInstGen &&
            cand.registryEpoch == curRegEpoch) {
            hitWay = w;
            break;
        }
    }
    // A02 first phase: a plan whose keys match except for the buffer registry
    // epoch may still be reused when a local proof shows every captured
    // registration fact is still current. The proof never rewrites the
    // candidate epoch; failure falls through to the full rebuild below.
    bool localProofHit = false;
    if (hitWay == ThreadLocalScratch::kSummaryPlanCacheWays && relativeSlotStart == 0u) {
        size_t staleWay = ThreadLocalScratch::kSummaryPlanCacheWays;
        for (size_t w = 0u; w < ThreadLocalScratch::kSummaryPlanCacheWays; ++w) {
            const auto& cand = tls.summaryPlanCache[planSetBase + w];
            if (cand.valid &&
                cand.summaryId == summary->summaryId &&
                cand.coveredLimit == requiredSpan &&
                cand.resetEpoch == curResetEpoch &&
                cand.registryInstanceGen == curRegInstGen &&
                cand.registryEpoch != curRegEpoch) {
                staleWay = w;
                break;
            }
        }
        if (staleWay < ThreadLocalScratch::kSummaryPlanCacheWays) {
            const auto& cand = tls.summaryPlanCache[planSetBase + staleWay];
            bool disqualified = cand.spans.empty();
            for (const auto& sp : cand.spans) {
                if (sp.bindingToken == 0ull) disqualified = true;
            }
            if (!disqualified) {
                for (const auto& entry : summary->bufferEntries) {
                    if (!HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ReadSrv) ||
                        entry.relativeSlot < relativeSlotStart || entry.relativeSlot >= rangeEnd ||
                        !entry.nativeBuffer ||
                        HasResourceAccessFlag(entry.flags, ResourceAccessFlags::GpuOwnedAliasPool)) {
                        continue;
                    }
                    // An unregistered-at-capture entry is a negative dependency
                    // the plan cannot prove still absent; never reuse across epochs.
                    if (HasResourceAccessFlag(entry.flags, ResourceAccessFlags::UnregisteredAtCapture)) {
                        disqualified = true;
                        break;
                    }
                }
            }
            if (!disqualified) {
                bool hasBaseline = false;
                const bool matchesCapture = DoesSummaryCaptureMatchSpans(
                    *summary, relativeSlotStart, rangeEnd, cand.spans, tls.tableSpans, hasBaseline);
                if (!matchesCapture || !hasBaseline) {
                    disqualified = true;
                }
            }
            if (disqualified) {
                g_stats.summaryPlanLocalProofDisqualified.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                bool proofFailed = false;
                struct ProofSeen {
                    ID3D12Resource* res = nullptr;
                    UINT64 token = 0ull;
                    bool projected = false;
                };
                std::vector<ProofSeen> seen;
                try {
                    for (const auto& entry : summary->bufferEntries) {
                        if (!HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ReadSrv) ||
                            entry.relativeSlot < relativeSlotStart || entry.relativeSlot >= rangeEnd ||
                            !entry.nativeBuffer ||
                            HasResourceAccessFlag(entry.flags, ResourceAccessFlags::GpuOwnedAliasPool)) {
                            continue;
                        }
                        if (entry.bindingToken == 0ull) {
                            proofFailed = true;
                            break;
                        }
                        const bool isProjected =
                            HasResourceAccessFlag(entry.flags, ResourceAccessFlags::ProjectedBuffer);
                        bool already = false;
                        for (const auto& s : seen) {
                            if (s.res == entry.nativeBuffer && s.token == entry.bindingToken &&
                                s.projected == isProjected) {
                                already = true;
                                break;
                            }
                        }
                        if (already) continue;
                        seen.push_back(ProofSeen{entry.nativeBuffer, entry.bindingToken, isProjected});
                        if (isProjected) {
                            if (entry.titleBaseAddr < 0x10000ull ||
                                entry.byteOffset > UINT64_MAX - entry.titleBaseAddr) {
                                proofFailed = true;
                                break;
                            }
                            ScarlettResourceAddressRegistry::SpanMetadata meta{};
                            if (!ctx.resourceRegistry->TryPeekBufferMetadataAtAddress(
                                    entry.nativeBuffer,
                                    entry.titleBaseAddr + entry.byteOffset, meta, entry.bindingToken) ||
                                !meta.isProjectedBuffer || meta.baseAddress == 0ull ||
                                meta.backingBytes == 0ull || meta.offset >= meta.backingBytes ||
                                meta.baseAddress != entry.titleBaseAddr ||
                                meta.backingBytes != entry.backingBytes ||
                                meta.token != entry.bindingToken ||
                                meta.nativeBaseOffset != entry.nativeBaseOffset ||
                                meta.offset != entry.byteOffset) {
                                proofFailed = true;
                                break;
                            }
                        } else {
                            ScarlettResourceAddressRegistry::SpanMetadata meta{};
                            if (!ctx.resourceRegistry->TryPeekUnprojectedBufferMetadata(
                                    entry.nativeBuffer, meta) ||
                                meta.baseAddress != entry.titleBaseAddr ||
                                meta.backingBytes != entry.backingBytes ||
                                meta.token != entry.bindingToken) {
                                proofFailed = true;
                                break;
                            }
                        }
                    }
                } catch (...) {
                    proofFailed = true;
                }
                if (!proofFailed &&
                    ctx.resourceRegistry->BufferMutationEpoch() == curRegEpoch &&
                    isMirrorStillCurrent()) {
                    hitWay = staleWay;
                    localProofHit = true;
                } else {
                    g_stats.summaryPlanLocalProofFailures.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }
    }
    if (hitWay < ThreadLocalScratch::kSummaryPlanCacheWays) {
        if (hitWay > 0u) {
            std::swap(tls.summaryPlanCache[planSetBase], tls.summaryPlanCache[planSetBase + hitWay]);
        }
        spansToDispatch = &tls.summaryPlanCache[planSetBase].spans;
        g_stats.summaryPlanHits.fetch_add(1ull, std::memory_order_relaxed);
        if (localProofHit) {
            g_stats.summaryPlanLocalProofHits.fetch_add(1ull, std::memory_order_relaxed);
        }
        // Anchored dedup return: the stale dedup entry was written at the
        // capture epoch, so its recorded deferred refs are exactly the
        // capture-derived spans the local proof just revalidated. Without
        // the anchor, a superseded-then-restored registration could leave
        // the bucket holding refs the proof cannot see.
        if (localProofHit && hadStaleDedup) {
            const bool anchored = summary->registryBufferMutationEpoch != 0ull &&
                prevDedupEpoch == summary->registryBufferMutationEpoch;
            if (!anchored) {
                g_stats.summaryDedupLocalProofDisqualified.fetch_add(1ull, std::memory_order_relaxed);
            } else if (isMirrorStillCurrent() &&
                       ctx.resourceRegistry->BufferMutationEpoch() == curRegEpoch &&
                       g_listForgetEpoch.load(std::memory_order_acquire) == curForgetEpoch &&
                       g_resetEpoch.load(std::memory_order_acquire) == curResetEpoch) {
                g_stats.summaryDedupHits.fetch_add(1ull, std::memory_order_relaxed);
                g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                g_stats.summaryDedupLocalProofHits.fetch_add(1ull, std::memory_order_relaxed);
                return true;
            }
        }
        if (hadStaleDedup) {
            bool hasBaseline = false;
            const bool matchesCapture = DoesSummaryCaptureMatchSpans(
                *summary, relativeSlotStart, rangeEnd, *spansToDispatch, tls.tableSpans, hasBaseline);
            UINT64 spanBytes = 0ull;
            for (const auto& sp : *spansToDispatch) {
                spanBytes += (sp.end - sp.begin);
            }
            if (hasBaseline) {
                if (matchesCapture) {
                    g_stats.attrPlanRescanBytes.fetch_add(spanBytes, std::memory_order_relaxed);
                    g_stats.attrUnrelatedRescanBytes.fetch_add(spanBytes, std::memory_order_relaxed);
                    g_stats.attrDedupInvalidUnrelated.fetch_add(1ull, std::memory_order_relaxed);
                } else if (prevDedupEpoch == summary->registryBufferMutationEpoch) {
                    g_stats.attrPlanRescanBytes.fetch_add(spanBytes, std::memory_order_relaxed);
                    g_stats.attrDedupInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }
    } else {
        size_t stalePlanWay = ThreadLocalScratch::kSummaryPlanCacheWays;
        if (relativeSlotStart == 0u) {
            g_stats.summaryPlanMisses.fetch_add(1ull, std::memory_order_relaxed);
            for (size_t w = 0u; w < ThreadLocalScratch::kSummaryPlanCacheWays; ++w) {
                const auto& cand = tls.summaryPlanCache[planSetBase + w];
                if (cand.valid &&
                    cand.summaryId == summary->summaryId &&
                    cand.coveredLimit == requiredSpan &&
                    cand.resetEpoch == curResetEpoch &&
                    cand.registryInstanceGen == curRegInstGen &&
                    cand.registryEpoch != curRegEpoch) {
                    stalePlanWay = w;
                    break;
                }
            }
        }
        const bool hadStalePlan = (stalePlanWay < ThreadLocalScratch::kSummaryPlanCacheWays);
        UINT64 localRepeeks = 0ull;
        bool hasCompleteCaptureBaseline = (summary->registryBufferMutationEpoch != 0ull);
        bool captureLocalChanged = false;
        const auto flushPartialAttributionOnFailure = [&](bool markLocalInvalid) noexcept {
            if (localRepeeks != 0ull) {
                g_stats.attrRegRepeeksTotal.fetch_add(localRepeeks, std::memory_order_relaxed);
            }
            if (markLocalInvalid) {
                if (hadStaleDedup) {
                    g_stats.attrDedupInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
                }
                if (hadStalePlan) {
                    g_stats.attrPlanInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        };

        tls.tableSpans.clear();
        bool needsSpanSort = false;
        ID3D12Resource* prevRes = nullptr;
        UINT64 prevToken = 0ull;
        UINT64 prevBegin = 0ull;
        ID3D12Resource* prevUnprojectedRes = nullptr;
        ScarlettResourceAddressRegistry::SpanMetadata prevUnprojectedMeta{};
        bool prevUnprojectedFound = false;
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
                if (!isResolvedAtCapture && !isUnregisteredAtCapture) {
                    hasCompleteCaptureBaseline = false;
                }

                if (regEpochMatchesCapture && isUnregisteredAtCapture) {
                    continue;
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
                        flushPartialAttributionOnFailure(true);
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
                        flushPartialAttributionOnFailure(true);
                        return noteFallback(g_stats.summaryFbBindingStale);
                    }
                    const UINT64 lookupVa = isResolvedAtCapture
                        ? (entry.titleBaseAddr + entry.byteOffset)
                        : entry.titleBaseAddr;
                    if (!regEpochMatchesCapture) {
                        ++localRepeeks;
                    }
                    ScarlettResourceAddressRegistry::SpanMetadata meta{};
                    if (!ctx.resourceRegistry->TryPeekBufferMetadataAtAddress(
                            entry.nativeBuffer, lookupVa, meta, entry.bindingToken) ||
                        !meta.isProjectedBuffer || meta.baseAddress == 0ull ||
                        meta.backingBytes == 0ull || meta.offset >= meta.backingBytes) {
                        flushPartialAttributionOnFailure(true);
                        return noteFallback(g_stats.summaryFbBindingStale);
                    }
                    baseAddr = meta.baseAddress;
                    backingBytes = meta.backingBytes;
                    bindingToken = meta.token;
                    nativeBaseOffset = meta.nativeBaseOffset;
                    spanBegin = meta.offset;
                    const UINT64 avail = backingBytes - spanBegin;
                    if (!isUnbounded && entry.byteLength > avail) {
                        flushPartialAttributionOnFailure(true);
                        return noteFallback(g_stats.summaryFbBindingStale);
                    }
                    spanEnd = isUnbounded ? backingBytes : (spanBegin + entry.byteLength);
                    if (!regEpochMatchesCapture && isResolvedAtCapture &&
                        (baseAddr != entry.titleBaseAddr ||
                         backingBytes != entry.backingBytes ||
                         bindingToken != entry.bindingToken ||
                         nativeBaseOffset != entry.nativeBaseOffset ||
                         spanBegin != entry.byteOffset)) {
                        captureLocalChanged = true;
                    }
                } else {
                    // Most-recent unprojected query only, mirroring the token
                    // path's per-resource slot reuse below: same buffer reuses
                    // the stored result, a different buffer re-queries. The
                    // projected and resolved-at-capture branches do not use it.
                    if (entry.nativeBuffer != prevUnprojectedRes) {
                        prevUnprojectedRes = entry.nativeBuffer;
                        prevUnprojectedMeta = {};
                        if (!regEpochMatchesCapture) {
                            ++localRepeeks;
                        }
                        prevUnprojectedFound =
                            ctx.resourceRegistry->TryPeekUnprojectedBufferMetadata(
                                entry.nativeBuffer, prevUnprojectedMeta) &&
                            prevUnprojectedMeta.baseAddress != 0ull &&
                            prevUnprojectedMeta.backingBytes != 0ull;
                    }
                    if (!regEpochMatchesCapture) {
                        if (isUnregisteredAtCapture) {
                            if (prevUnprojectedFound) {
                                captureLocalChanged = true;
                            }
                        } else if (isResolvedAtCapture) {
                            if (!prevUnprojectedFound ||
                                prevUnprojectedMeta.baseAddress != entry.titleBaseAddr ||
                                prevUnprojectedMeta.backingBytes != entry.backingBytes ||
                                prevUnprojectedMeta.token != entry.bindingToken) {
                                captureLocalChanged = true;
                            }
                        }
                    }
                    if (!prevUnprojectedFound) {
                        continue;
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
            flushPartialAttributionOnFailure(false);
            return noteFallback(g_stats.summaryFbTlsCache);
        }
        if (!isMirrorStillCurrent()) {
            flushPartialAttributionOnFailure(false);
            return noteFallback(g_stats.summaryFbMirrorEpoch);
        }
        if (ctx.resourceRegistry->BufferMutationEpoch() != curRegEpoch) {
            flushPartialAttributionOnFailure(false);
            return noteFallback(g_stats.summaryFbRegEpoch);
        }
        if (needsSpanSort && tls.tableSpans.size() > 1u) {
            static_cast<void>(CoalesceBufferSpansInPlace(tls.tableSpans, true));
        }
        if (hadStalePlan || hadStaleDedup || localRepeeks != 0ull) {
            UINT64 spanBytes = 0ull;
            for (const auto& sp : tls.tableSpans) {
                spanBytes += (sp.end - sp.begin);
            }
            bool sameSpans = false;
            if (hadStalePlan) {
                sameSpans = (tls.tableSpans == tls.summaryPlanCache[planSetBase + stalePlanWay].spans);
                if (sameSpans) {
                    g_stats.attrPlanInvalidUnrelated.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    g_stats.attrPlanInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
            const bool dedupHasExactEpochBaseline =
                hadStalePlan ||
                (hasCompleteCaptureBaseline &&
                 (!captureLocalChanged || prevDedupEpoch == summary->registryBufferMutationEpoch));
            const bool dedupUnrelated =
                hadStalePlan ? sameSpans : (hasCompleteCaptureBaseline && !captureLocalChanged);
            if (hadStaleDedup && dedupHasExactEpochBaseline) {
                if (dedupUnrelated) {
                    g_stats.attrDedupInvalidUnrelated.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    g_stats.attrDedupInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
            if (localRepeeks != 0ull) {
                g_stats.attrRegRepeeksTotal.fetch_add(localRepeeks, std::memory_order_relaxed);
                if ((hadStalePlan && sameSpans) ||
                    (!hadStalePlan && hasCompleteCaptureBaseline && !captureLocalChanged)) {
                    g_stats.attrRegRepeeksUnrelated.fetch_add(localRepeeks, std::memory_order_relaxed);
                }
            }
            if (hadStalePlan || (hadStaleDedup && dedupHasExactEpochBaseline)) {
                g_stats.attrPlanRescanBytes.fetch_add(spanBytes, std::memory_order_relaxed);
                if (dedupUnrelated) {
                    g_stats.attrUnrelatedRescanBytes.fetch_add(spanBytes, std::memory_order_relaxed);
                }
            }
        }
        if (relativeSlotStart != 0u) {
            spansToDispatch = &tls.tableSpans;
        } else {
            if (hadStalePlan) {
                if (stalePlanWay > 0u) {
                    std::swap(tls.summaryPlanCache[planSetBase], tls.summaryPlanCache[planSetBase + stalePlanWay]);
                }
            } else if (ThreadLocalScratch::kSummaryPlanCacheWays > 1u) {
                std::swap(tls.summaryPlanCache[planSetBase], tls.summaryPlanCache[planSetBase + 1u]);
            }
            auto& dstPlan = tls.summaryPlanCache[planSetBase];
            try {
                dstPlan.spans = tls.tableSpans;
                dstPlan.summaryId = summary->summaryId;
                dstPlan.coveredLimit = requiredSpan;
                dstPlan.resetEpoch = curResetEpoch;
                dstPlan.registryInstanceGen = curRegInstGen;
                dstPlan.registryEpoch = curRegEpoch;
                dstPlan.valid = true;
                spansToDispatch = &dstPlan.spans;
            } catch (...) {
                dstPlan.valid = false;
                spansToDispatch = &tls.tableSpans;
            }
        }
    }

    UINT syncedCount = 0u;
    bool allRecordedOk = true;
    for (const auto& sp : *spansToDispatch) {
        const auto r = RefreshUmaBufferRange(
            ctx, sp.res, sp.baseAddress, sp.backingBytes, sp.begin, sp.end - sp.begin,
            sp.bindingToken, sp.nativeBaseOffset, sp.isProjectedBuffer);
        if (r.DidSync()) {
            ++syncedCount;
        } else if (r.status == UmaBufferRefreshStatus::Error ||
                   r.status == UmaBufferRefreshStatus::SkippedInvalid) {
            allRecordedOk = false;
            g_stats.summarySpanRefreshFailed.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (allRecordedOk && listSlot != nullptr &&
        isMirrorStillCurrent() &&
        ctx.resourceRegistry->BufferMutationEpoch() == curRegEpoch &&
        g_listForgetEpoch.load(std::memory_order_acquire) == curForgetEpoch &&
        g_resetEpoch.load(std::memory_order_acquire) == curResetEpoch) {
        auto& sd = listSlot->summaryDedup[dedupSlotIdx];
        sd.summaryId = summary->summaryId;
        sd.listGen = ctx.listGeneration;
        sd.registryInstanceGen = curRegInstGen;
        sd.registryEpoch = curRegEpoch;
        sd.coveredLimit = requiredSpan;
        sd.gen = listSlot->entryGen;
    }
    g_stats.summaryFirstBinds.fetch_add(1ull, std::memory_order_relaxed);
    if (outSyncedCount) {
        *outSyncedCount = syncedCount;
    }
    return true;
}

} // namespace

bool TryRefreshTableUmaBuffersFromSummary(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    const TableResourceAccessSummary* summary,
    UINT refreshCount,
    UINT* outSyncedCount,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT relativeSlotStart) noexcept
{
    return TryRefreshTableUmaBuffersFromSummaryImpl(ctx, descriptors, summary, refreshCount,
        outSyncedCount, lease, relativeSlotStart, nullptr);
}

// R120 overload for callers that already certified this summary in the same
// access resolution. Caller contract: IsAccessSummaryMirrorCurrent(lease,
// *summary) returned true for the same descriptors/summary/lease, the passed
// snapshot was read immediately before that call and re-read immediately
// after with an equal value, and no materialization (texture sync, lazy or
// pending-raw upgrade) or other resolve step ran between certification and
// this call. Pass nullptr (existing overload) whenever that cannot be
// guaranteed; a version-tuple mismatch here re-certifies in full, and the
// tail mirror/registry rechecks inside the implementation always apply.
bool TryRefreshTableUmaBuffersFromSummary(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    const TableResourceAccessSummary* summary,
    UINT refreshCount,
    UINT* outSyncedCount,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    const pc_compat::ScarlettDescriptorBridge::MirrorMetadataVersion* initialMirrorProof,
    UINT relativeSlotStart) noexcept
{
    return TryRefreshTableUmaBuffersFromSummaryImpl(ctx, descriptors, summary, refreshCount,
        outSyncedCount, lease, relativeSlotStart, initialMirrorProof);
}

UINT RefreshTranslatedTableUmaBuffers(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const PreScannedTableUmaHint* preScannedHint) noexcept
{
    if (!UmaBufferRefreshEnabled() || !descriptors || !ctx.resourceRegistry ||
        !descriptors->CpuCopyMirrorEnabled() || titleHandle < 0x10000ull || tableCount == 0u || ctx.isInPlace) {
        return 0u;
    }
    const UINT scanLimit = UmaTableScanLimit(tableCount);
    const bool useHint = preScannedHint != nullptr && preScannedHint->scanLimit == scanLimit &&
        preScannedTokens.size() >= scanLimit &&
        preScannedHint->srvTokenIndices.size() <= scanLimit &&
        (preScannedHint->srvTokenIndices.empty() || preScannedHint->srvTokenIndices.back() < scanLimit);
    if (useHint && preScannedHint->srvTokenIndices.empty()) {
        return 0u;
    }
    EnsureDirectStorageNotifyConnected();
    const bool profEnabled = IsUmaPhaseProfileEnabled();
    const UINT64 profTblStart = profEnabled ? UmaQpcNow() : 0ull;
    g_stats.tableScans.fetch_add(1ull, std::memory_order_relaxed);

    using Bridge = pc_compat::ScarlettDescriptorBridge;
    ThreadLocalScratch* const tlsPtr = TryGetTlsScratch();
    if (!tlsPtr) {
        return 0u;
    }
    auto& tls = *tlsPtr;

    // Reuse a complete caller snapshot. Only read the missing suffix.
    UINT copiedCount = static_cast<UINT>((std::min)(preScannedTokens.size(), size_t{scanLimit}));
    const Bridge::CpuMirrorToken* tokens = preScannedTokens.data();
    if (copiedCount < scanLimit) {
        const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
        UINT slotStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
        if (ctx.device) {
            if (tls.cachedDescIncDevice != ctx.device || tls.cachedDescIncStride == 0u) {
                const UINT nativeInc =
                    ctx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                tls.cachedDescIncDevice = ctx.device;
                tls.cachedDescIncStride = (nativeInc > slotStride && nativeInc <= 256u) ? nativeInc : slotStride;
            }
            slotStride = tls.cachedDescIncStride;
        }
        if (copiedCount != 0u) {
            std::memmove(tls.tableTokens.data(), tokens, size_t{copiedCount} * sizeof(*tokens));
        }
        tokens = tls.tableTokens.data();
        if (slotStride == sizeof(*tokens) &&
            CopyTableTokensSeh(
                tls.tableTokens.data() + copiedCount,
                srcBase + size_t{copiedCount} * slotStride,
                size_t{scanLimit - copiedCount} * sizeof(*tokens))) {
            copiedCount = scanLimit;
        } else {
            for (; copiedCount < scanLimit; ++copiedCount) {
                if (!CopyTableTokensSeh(
                        &tls.tableTokens[copiedCount],
                        srcBase + size_t{copiedCount} * slotStride,
                        sizeof(*tokens))) {
                    break;
                }
            }
        }
    }

    UINT64 tokenDigestLo = 0ull;
    UINT64 tokenDigestHi = 0ull;
    std::span<const uint16_t> srvIndices;
    // Hint reuse requires the caller's same-snapshot prefix (see useHint
    // gates). Without a matching hint this digest is recomputed over the
    // effective tokens (prefix plus any freshly read suffix) as the table
    // memo key; it is not interchangeable with the scan digest above.
    if (useHint) {
        srvIndices = preScannedHint->srvTokenIndices;
        tokenDigestLo = preScannedHint->tokenDigestLo;
        tokenDigestHi = preScannedHint->tokenDigestHi;
    } else {
        UINT count = 0u;
        InitUmaSrvTokenDigest(copiedCount, scanLimit, tokenDigestLo, tokenDigestHi);
        for (UINT i = 0u; i < copiedCount; ++i) {
            const auto& token = tokens[i];
            if (token.magic != Bridge::kCpuMirrorTokenMagic) {
                continue;
            }
            const uint8_t kind = static_cast<uint8_t>(token.kindAndGen & 0xFu);
            if (kind != Bridge::kCpuMirrorKindSrv && kind != Bridge::kCpuMirrorKindLazySrv) {
                continue;
            }
            tls.tableSrvIndices[count++] = static_cast<uint16_t>(i);
            AccumulateUmaSrvTokenDigest(i, token, tokenDigestLo, tokenDigestHi);
        }
        if (count == 0u) {
            return 0u;
        }
        srvIndices = std::span<const uint16_t>(tls.tableSrvIndices.data(), count);
        FinalizeUmaSrvTokenDigest(tokenDigestLo, tokenDigestHi);
    }
    const UINT srvTokenCount = static_cast<UINT>(srvIndices.size());

    // Step 2: Check the per-thread table memo keyed by tokens +
    // bridge topology/records epochs + registry epoch (decoupled from unrelated
    // texture PendingRaw history wraps and DirectMirrorCache epoch bumps).
    struct BridgeEpochTracker {
        const Bridge* bridge = nullptr;
        const ScarlettResourceAddressRegistry* registry = nullptr;
        UINT64 topologyVersion = 0ull;
        UINT64 recordsVersion = 0ull;
        std::weak_ptr<const ScarlettResourceAddressRegistry> registryLifetime;
        UINT64 bridgeGen = 0ull;
    };
    static thread_local BridgeEpochTracker s_bridgeTracker{};
    const auto curMirrorVer = descriptors->ReadMirrorMetadataVersion();
    const UINT64 curRegistryEpoch = ctx.resourceRegistry->BufferMutationEpoch();
    const bool versionQuiescent = ((curRegistryEpoch & 1ull) == 0ull);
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
    const UINT64 curForgetEpoch = g_listForgetEpoch.load(std::memory_order_acquire);

    uint64_t cacheHash = tokenDigestLo ^ tokenDigestHi ^
                         (static_cast<uint64_t>(srvTokenCount) << 32u) ^
                         static_cast<uint64_t>(scanLimit);
    cacheHash ^= cacheHash >> 33u;
    cacheHash *= 0xFF51AFD7ED558CCDull;
    cacheHash ^= cacheHash >> 33u;
    const size_t cacheSetBase =
        (static_cast<size_t>(cacheHash) & (ThreadLocalScratch::kSimpleTableCacheSets - 1u)) *
        ThreadLocalScratch::kSimpleTableCacheWays;

    if (ctx.forceRescan) {
        g_stats.attrPlanInvalidExternalWrite.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (!ctx.forceRescan && versionQuiescent) {
        size_t hitWay = ThreadLocalScratch::kSimpleTableCacheWays;
        size_t staleProofWay = ThreadLocalScratch::kSimpleTableCacheWays;
        for (size_t way = 0u; way < ThreadLocalScratch::kSimpleTableCacheWays; ++way) {
            const auto& cand = tls.tableCache[cacheSetBase + way];
            if (cand.valid &&
                cand.resetEpoch == curResetEpoch &&
                cand.scanLimit == scanLimit &&
                cand.srvTokenCount == srvTokenCount &&
                cand.tokenDigestLo == tokenDigestLo &&
                cand.tokenDigestHi == tokenDigestHi &&
                cand.bridgeGeneration == curBridgeGen &&
                (!cand.hasPendingRaw || cand.pendingHistoryEpoch == curMirrorVer.history)) {
                if (cand.registryMutationEpoch == curRegistryEpoch) {
                    hitWay = way;
                    break;
                }
                if (staleProofWay == ThreadLocalScratch::kSimpleTableCacheWays) {
                    staleProofWay = way;
                }
            }
        }
        // Cross-epoch local proof: identical content keys with a stale
        // registry epoch may reuse the entry when its spans still match
        // current registration facts. Eligibility was built completeness;
        // the stored epoch is never rewritten by a proof hit.
        bool tableLocalProofHit = false;
        if (hitWay == ThreadLocalScratch::kSimpleTableCacheWays &&
            staleProofWay < ThreadLocalScratch::kSimpleTableCacheWays) {
            const auto& cand = tls.tableCache[cacheSetBase + staleProofWay];
            bool disqualified = !cand.proofEligible || cand.spans.empty();
            for (const auto& sp : cand.spans) {
                if (sp.bindingToken == 0ull) disqualified = true;
            }
            if (disqualified) {
                g_stats.tablePlanLocalProofDisqualified.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                bool proofOk = true;
                tls.tablePinnedLifetimes.clear();
                try {
                    if (tls.tablePinnedLifetimes.capacity() < cand.lifetimes.size()) {
                        tls.tablePinnedLifetimes.reserve(cand.lifetimes.size());
                    }
                    for (const auto& wk : cand.lifetimes) {
                        auto sp = wk.lock();
                        if (!sp) {
                            proofOk = false;
                            break;
                        }
                        tls.tablePinnedLifetimes.push_back(std::move(sp));
                    }
                } catch (...) {
                    proofOk = false;
                }
                if (proofOk) {
                    for (const auto& sp : cand.spans) {
                        ScarlettResourceAddressRegistry::SpanMetadata meta{};
                        if (sp.isProjectedBuffer) {
                            if (sp.begin > UINT64_MAX - sp.baseAddress ||
                                !ctx.resourceRegistry->TryPeekBufferMetadataAtAddress(
                                    sp.res, sp.baseAddress + sp.begin, meta, sp.bindingToken) ||
                                !meta.isProjectedBuffer || meta.baseAddress == 0ull ||
                                meta.backingBytes == 0ull || meta.offset >= meta.backingBytes ||
                                meta.baseAddress != sp.baseAddress ||
                                meta.backingBytes != sp.backingBytes ||
                                meta.token != sp.bindingToken ||
                                meta.nativeBaseOffset != sp.nativeBaseOffset ||
                                meta.offset != sp.begin) {
                                proofOk = false;
                                break;
                            }
                        } else if (!ctx.resourceRegistry->TryPeekUnprojectedBufferMetadata(sp.res, meta) ||
                                   meta.baseAddress != sp.baseAddress ||
                                   meta.backingBytes != sp.backingBytes ||
                                   meta.token != sp.bindingToken) {
                            proofOk = false;
                            break;
                        }
                    }
                }
                tls.tablePinnedLifetimes.clear();
                if (proofOk) {
                    const auto v = descriptors->ReadMirrorMetadataVersion();
                    proofOk = v.topology == curMirrorVer.topology &&
                              v.records == curMirrorVer.records &&
                              (!cand.hasPendingRaw || v.history == curMirrorVer.history) &&
                              ctx.resourceRegistry->BufferMutationEpoch() == curRegistryEpoch;
                }
                if (proofOk) {
                    hitWay = staleProofWay;
                    tableLocalProofHit = true;
                } else {
                    g_stats.tablePlanLocalProofFailures.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }
        if (hitWay < ThreadLocalScratch::kSimpleTableCacheWays) {
            for (size_t w = hitWay; w > 0u; --w) {
                std::swap(tls.tableCache[cacheSetBase + w - 1u], tls.tableCache[cacheSetBase + w]);
            }
            auto& cacheEntry = tls.tableCache[cacheSetBase];
            const auto isMirrorStillClean = [&](const Bridge::MirrorMetadataVersion& v) noexcept -> bool {
                return v.topology == curMirrorVer.topology &&
                       v.records == curMirrorVer.records &&
                       (!cacheEntry.hasPendingRaw || v.history == curMirrorVer.history);
            };
            // Same-list deferred repeat skip: if every span in this exact table was
            // already recorded into (listKey, listIdentity, listGeneration) with no
            // intervening Forget/Reset/Registry/Mirror change, return 0 in O(1).
            bool recordedOnThisList = false;
            // The shared table-cache entry is not used for cross-list attribution; per-list dedup state remains authoritative.
            if (ctx.deferSyncToSubmit && ctx.listKey != nullptr) {
                for (const auto& lr : cacheEntry.lastRecorded) {
                    if (lr.listKey == ctx.listKey &&
                        lr.listIdentity == ctx.listIdentity &&
                        lr.listGen == ctx.listGeneration &&
                        lr.forgetEpoch == curForgetEpoch &&
                        lr.device == ctx.device) {
                        recordedOnThisList = true;
                        break;
                    }
                }
            }
            if (recordedOnThisList &&
                isMirrorStillClean(descriptors->ReadMirrorMetadataVersion()) &&
                ctx.resourceRegistry->BufferMutationEpoch() == curRegistryEpoch &&
                g_listForgetEpoch.load(std::memory_order_acquire) == curForgetEpoch &&
                g_resetEpoch.load(std::memory_order_acquire) == curResetEpoch) {
                g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                g_stats.tablePlanHits.fetch_add(1ull, std::memory_order_relaxed);
                if (tableLocalProofHit) {
                    g_stats.tablePlanLocalProofHits.fetch_add(1ull, std::memory_order_relaxed);
                }
                if (profEnabled) {
                    g_stats.profTblScanTicks.fetch_add(UmaQpcNow() - profTblStart, std::memory_order_relaxed);
                }
                return 0u;
            }
            struct PinnedClearGuard {
                std::vector<std::shared_ptr<const void>>& v;
                ~PinnedClearGuard() noexcept { v.clear(); }
            } pinnedGuard{tls.tablePinnedLifetimes};
            tls.tablePinnedLifetimes.clear();
            bool lifetimesValid = true;
            if (!cacheEntry.lifetimes.empty()) {
                try {
                    if (tls.tablePinnedLifetimes.capacity() < cacheEntry.lifetimes.size()) {
                        tls.tablePinnedLifetimes.reserve(cacheEntry.lifetimes.size());
                    }
                    for (const auto& wk : cacheEntry.lifetimes) {
                        auto sp = wk.lock();
                        if (!sp) {
                            lifetimesValid = false;
                            break;
                        }
                        tls.tablePinnedLifetimes.push_back(std::move(sp));
                    }
                } catch (...) {
                    lifetimesValid = false;
                }
            }
            if (lifetimesValid &&
                isMirrorStillClean(descriptors->ReadMirrorMetadataVersion()) &&
                ctx.resourceRegistry->BufferMutationEpoch() == curRegistryEpoch) {
                g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                g_stats.tablePlanHits.fetch_add(1ull, std::memory_order_relaxed);
                if (tableLocalProofHit) {
                    g_stats.tablePlanLocalProofHits.fetch_add(1ull, std::memory_order_relaxed);
                }
                if (profEnabled) {
                    g_stats.profTblScanTicks.fetch_add(UmaQpcNow() - profTblStart, std::memory_order_relaxed);
                }
                UINT syncedCount = 0u;
                bool allRecordedOk = true;
                for (const auto& sp : cacheEntry.spans) {
                    const auto r = RefreshUmaBufferRange(
                        ctx, sp.res, sp.baseAddress, sp.backingBytes, sp.begin, sp.end - sp.begin,
                        sp.bindingToken, sp.nativeBaseOffset, sp.isProjectedBuffer);
                    if (r.DidSync()) {
                        ++syncedCount;
                    } else if (r.status == UmaBufferRefreshStatus::Error ||
                               r.status == UmaBufferRefreshStatus::SkippedInvalid) {
                        allRecordedOk = false;
                    }
                }
                if (ctx.deferSyncToSubmit && ctx.listKey != nullptr && allRecordedOk) {
                    const size_t lrIdx = cacheEntry.lastRecordedNext++ & 1u;
                    cacheEntry.lastRecorded[lrIdx] = {
                        ctx.listKey, ctx.listIdentity, ctx.listGeneration, curForgetEpoch, ctx.device};
                }
                return syncedCount;
            }
            cacheEntry.valid = false;
        }
    }

    // Step 3: Cache miss -> resolve the selected buffer SRVs and coalesce spans.
    g_stats.tablePlanMisses.fetch_add(1ull, std::memory_order_relaxed);
    size_t staleTableWay = ThreadLocalScratch::kSimpleTableCacheWays;
    if (!ctx.forceRescan && versionQuiescent) {
        for (size_t way = 0u; way < ThreadLocalScratch::kSimpleTableCacheWays; ++way) {
            const auto& cand = tls.tableCache[cacheSetBase + way];
            if (cand.valid &&
                cand.resetEpoch == curResetEpoch &&
                cand.scanLimit == scanLimit &&
                cand.srvTokenCount == srvTokenCount &&
                cand.tokenDigestLo == tokenDigestLo &&
                cand.tokenDigestHi == tokenDigestHi &&
                cand.bridgeGeneration == curBridgeGen &&
                (!cand.hasPendingRaw || cand.pendingHistoryEpoch == curMirrorVer.history) &&
                cand.registryMutationEpoch != curRegistryEpoch) {
                staleTableWay = way;
                break;
            }
        }
    }
    const bool hadStaleTable = (staleTableWay < ThreadLocalScratch::kSimpleTableCacheWays);
    UINT64 localRepeeks = 0ull;
    tls.tableSpans.clear();
    tls.tableHeldResources.clear();
    tls.tablePlanLifetimes.clear();
    tls.tablePinnedLifetimes.clear();
    struct TableMissScratchGuard {
        ThreadLocalScratch& s;
        ~TableMissScratchGuard() noexcept
        {
            s.tableHeldResources.clear();
            s.tablePlanLifetimes.clear();
            s.tablePinnedLifetimes.clear();
        }
    } missGuard{tls};
    auto& heldResources = tls.tableHeldResources;
    auto& planLifetimes = tls.tablePlanLifetimes;
    const uint32_t mapGen = tls.NextFastResMapGen();
    const bool useDedup = (srvTokenCount > 1u);
    uint32_t dedupGen = 0u;
    if (useDedup) {
        dedupGen = ++tls.inspectedSrvCurGen;
        if (dedupGen == 0u) {
            tls.inspectedSrvGen.fill(0u);
            dedupGen = ++tls.inspectedSrvCurGen;
        }
    }
    bool needsSpanSort = false;
    bool cacheable = versionQuiescent && copiedCount == scanLimit && !ctx.forceRescan;
    bool buildComplete = true;
    const bool useTokenCache = versionQuiescent && !ctx.forceRescan;
    bool sawPendingRaw = false;
    UINT64 localBufSrvs = 0ull;
    UINT64 localDedup = 0ull;
    UINT64 localTokenHits = 0ull;
    UINT64 localTokenMisses = 0ull;
    UINT64 localTokenKind1 = 0ull;
    UINT64 localTokenKind2 = 0ull;
    UINT64 localTokenLifetimeInvalid = 0ull;

    const auto computeTokenCacheSetBase = [](const Bridge::CpuMirrorToken& tok) noexcept -> size_t {
        uint64_t h = (static_cast<uint64_t>(tok.kindAndGen) << 32u) ^ static_cast<uint64_t>(tok.view.recordId);
        h ^= tok.view.contentHash;
        h ^= tok.view.reserved * 0x9E3779B97F4A7C15ull;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return (static_cast<size_t>(h) & (ThreadLocalScratch::kTokenInspectCacheSets - 1u)) *
               ThreadLocalScratch::kTokenInspectCacheWays;
    };

    try {
        for (const uint16_t tokIdx : srvIndices) {
            const auto& token = tokens[tokIdx];
            const bool isPending = Bridge::IsPendingRawToken(token);
            if (isPending) {
                sawPendingRaw = true;
            }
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
            size_t tokSetBase = 0u;
            if (useTokenCache) {
                tokSetBase = computeTokenCacheSetBase(token);
                size_t tokHitWay = ThreadLocalScratch::kTokenInspectCacheWays;
                for (size_t w = 0u; w < ThreadLocalScratch::kTokenInspectCacheWays; ++w) {
                    const auto& te = tls.tokenInspectCache[tokSetBase + w];
                    if (te.kind != 0u &&
                        te.resetEpoch == curResetEpoch &&
                        te.bridgeGeneration == curBridgeGen &&
                        te.registryMutationEpoch == curRegistryEpoch &&
                        (!te.isPending || te.pendingHistoryEpoch == curMirrorVer.history) &&
                        std::memcmp(&te.token, &token, sizeof(token)) == 0) {
                        tokHitWay = w;
                        break;
                    }
                }
                if (tokHitWay == ThreadLocalScratch::kTokenInspectCacheWays) {
                    ++localTokenMisses;
                }
                if (tokHitWay < ThreadLocalScratch::kTokenInspectCacheWays) {
                    ++localTokenHits;
                    if (tokHitWay > 0u) {
                        std::swap(tls.tokenInspectCache[tokSetBase], tls.tokenInspectCache[tokSetBase + tokHitWay]);
                    }
                    auto& te = tls.tokenInspectCache[tokSetBase];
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
                            buildComplete = false;
                            if (cacheable) {
                                planLifetimes.push_back(te.lifetime);
                            }
                            continue;
                        }
                        tls.tablePinnedLifetimes.push_back(std::move(pinnedSp));
                        if (cacheable) {
                            planLifetimes.push_back(te.lifetime);
                        }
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
                token, srvDesc, res, (cacheable || useTokenCache) ? &lifetime : nullptr, &projection);
            if (inspectStatus == Bridge::BufferSrvInspectStatus::UnresolvedLazy) {
                cacheable = false;
                buildComplete = false;
                continue;
            }
            if (inspectStatus != Bridge::BufferSrvInspectStatus::ResolvedBuffer || !res) {
                if (useDedup) {
                    tls.inspectedSrvGen[bucket] = dedupGen;
                    tls.inspectedSrvIndices[bucket] = static_cast<uint16_t>(tokIdx + 1u);
                }
                if (useTokenCache && inspectStatus == Bridge::BufferSrvInspectStatus::NotBuffer) {
                    if (ThreadLocalScratch::kTokenInspectCacheWays > 1u) {
                        std::swap(tls.tokenInspectCache[tokSetBase], tls.tokenInspectCache[tokSetBase + 1u]);
                    }
                    auto& dst = tls.tokenInspectCache[tokSetBase];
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
                if (hadStaleTable) {
                    ++localRepeeks;
                }
                if (!ResolveProjectedSrvSpan(*ctx.resourceRegistry, rawRes, projection, projected)) {
                    cacheable = false;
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
                if (hadStaleTable) {
                    ++localRepeeks;
                }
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
                buildComplete = false;
                if (useTokenCache && !lifetime.expired()) {
                    if (ThreadLocalScratch::kTokenInspectCacheWays > 1u) {
                        std::swap(tls.tokenInspectCache[tokSetBase], tls.tokenInspectCache[tokSetBase + 1u]);
                    }
                    auto& dst = tls.tokenInspectCache[tokSetBase];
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
                if (cacheable && !lifetime.expired()) {
                    planLifetimes.push_back(std::move(lifetime));
                } else {
                    cacheable = false;
                }
                continue;
            }

            if (!isProjectedBuffer && !ComputeBufferSrvByteRange(srvDesc, widthVal, byteOffset, byteLen)) {
                buildComplete = false;
                continue;
            }
            const UINT64 byteEnd = (byteLen <= UINT64_MAX - byteOffset)
                ? (byteOffset + byteLen)
                : UINT64_MAX;
            if (useTokenCache && !lifetime.expired()) {
                if (ThreadLocalScratch::kTokenInspectCacheWays > 1u) {
                    std::swap(tls.tokenInspectCache[tokSetBase], tls.tokenInspectCache[tokSetBase + 1u]);
                }
                auto& dst = tls.tokenInspectCache[tokSetBase];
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
            if (cacheable) {
                if (!lifetime.expired()) {
                    planLifetimes.push_back(std::move(lifetime));
                } else {
                    cacheable = false;
                }
            }
            AccumulateCoalescedBufferSpan(
                tls.tableSpans, needsSpanSort, slot, rawRes,
                baseAddr, backingBytesVal, widthVal, byteOffset, byteEnd,
                bindingToken, nativeBaseOffset, isProjectedBuffer);
        }
    } catch (...) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        cacheable = false;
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

    const size_t mergedSpanCount = CoalesceBufferSpansInPlace(tls.tableSpans, needsSpanSort);
    if (mergedSpanCount != 0u) {
        g_stats.tableRefreshSpans.fetch_add(static_cast<UINT64>(mergedSpanCount), std::memory_order_relaxed);
    }

    ThreadLocalScratch::SimpleTableCacheEntry* insertedCacheEntry = nullptr;
    const auto postScanVer = descriptors->ReadMirrorMetadataVersion();
    const bool postScanMirrorClean =
        postScanVer.topology == curMirrorVer.topology &&
        postScanVer.records == curMirrorVer.records &&
        (!sawPendingRaw || postScanVer.history == curMirrorVer.history);
    const bool postScanRegClean =
        (ctx.resourceRegistry->BufferMutationEpoch() == curRegistryEpoch);
    if (hadStaleTable && postScanMirrorClean && postScanRegClean) {
        const bool sameSpans =
            cacheable && (tls.tableSpans == tls.tableCache[cacheSetBase + staleTableWay].spans);
        UINT64 spanBytes = 0ull;
        for (const auto& sp : tls.tableSpans) {
            spanBytes += (sp.end - sp.begin);
        }
        if (localRepeeks != 0ull) {
            g_stats.attrRegRepeeksTotal.fetch_add(localRepeeks, std::memory_order_relaxed);
            if (sameSpans) {
                g_stats.attrRegRepeeksUnrelated.fetch_add(localRepeeks, std::memory_order_relaxed);
            }
        }
        g_stats.attrPlanRescanBytes.fetch_add(spanBytes, std::memory_order_relaxed);
        if (sameSpans) {
            g_stats.attrPlanInvalidUnrelated.fetch_add(1ull, std::memory_order_relaxed);
            g_stats.attrUnrelatedRescanBytes.fetch_add(spanBytes, std::memory_order_relaxed);
        } else {
            g_stats.attrPlanInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else if (localRepeeks != 0ull) {
        g_stats.attrRegRepeeksTotal.fetch_add(localRepeeks, std::memory_order_relaxed);
    }
    if (cacheable && postScanMirrorClean && postScanRegClean) {
        uint64_t finalHash = tokenDigestLo ^ tokenDigestHi ^
                             (static_cast<uint64_t>(srvTokenCount) << 32u) ^
                             static_cast<uint64_t>(scanLimit);
        finalHash ^= finalHash >> 33u;
        finalHash *= 0xFF51AFD7ED558CCDull;
        finalHash ^= finalHash >> 33u;
        const size_t dstSetBase =
            (static_cast<size_t>(finalHash) & (ThreadLocalScratch::kSimpleTableCacheSets - 1u)) *
            ThreadLocalScratch::kSimpleTableCacheWays;
        if (hadStaleTable && dstSetBase == cacheSetBase) {
            for (size_t w = staleTableWay; w > 0u; --w) {
                std::swap(tls.tableCache[dstSetBase + w - 1u], tls.tableCache[dstSetBase + w]);
            }
        } else {
            // 4-way LRU insert into way 0 (shifting ways [0..k-2] right by 1).
            for (size_t w = ThreadLocalScratch::kSimpleTableCacheWays - 1u; w > 0u; --w) {
                std::swap(tls.tableCache[dstSetBase + w - 1u], tls.tableCache[dstSetBase + w]);
            }
        }
        auto& dstEntry = tls.tableCache[dstSetBase];
        try {
            dstEntry.spans = tls.tableSpans;
            dstEntry.lifetimes = planLifetimes;
            dstEntry.resetEpoch = curResetEpoch;
            dstEntry.scanLimit = scanLimit;
            dstEntry.srvTokenCount = srvTokenCount;
            dstEntry.tokenDigestLo = tokenDigestLo;
            dstEntry.tokenDigestHi = tokenDigestHi;
            dstEntry.bridgeGeneration = curBridgeGen;
            dstEntry.registryMutationEpoch = curRegistryEpoch;
            dstEntry.pendingHistoryEpoch = curMirrorVer.history;
            dstEntry.hasPendingRaw = sawPendingRaw;
            dstEntry.proofEligible = cacheable && buildComplete;
            dstEntry.ClearLastRecorded();
            dstEntry.valid = true;
            insertedCacheEntry = &dstEntry;
        } catch (...) {
            dstEntry.valid = false;
        }
    }

    if (profEnabled) {
        g_stats.profTblScanTicks.fetch_add(UmaQpcNow() - profTblStart, std::memory_order_relaxed);
    }

    UINT syncedCount = 0u;
    bool allRecordedOk = true;
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        const auto r = RefreshUmaBufferRange(
            ctx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin, merged.bindingToken,
            merged.nativeBaseOffset, merged.isProjectedBuffer);
        if (r.DidSync()) {
            ++syncedCount;
        } else if (r.status == UmaBufferRefreshStatus::Error ||
                   r.status == UmaBufferRefreshStatus::SkippedInvalid) {
            allRecordedOk = false;
        }
    }
    if (insertedCacheEntry != nullptr && ctx.deferSyncToSubmit && !ctx.forceRescan &&
        ctx.listKey != nullptr && allRecordedOk) {
        const size_t lrIdx = insertedCacheEntry->lastRecordedNext++ & 1u;
        insertedCacheEntry->lastRecorded[lrIdx] = {
            ctx.listKey, ctx.listIdentity, ctx.listGeneration, curForgetEpoch, ctx.device};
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
    const UINT collected = descriptors->CollectDirectBufferSrvViewsForFrame(
        visibleHeap, frameKey, tls.bindlessEntries);
    if (collected == 0u) {
        return 0u;
    }
    g_stats.bindlessHeapScans.fetch_add(1ull, std::memory_order_relaxed);
    g_stats.bindlessBufferSrvsSeen.fetch_add(static_cast<UINT64>(collected), std::memory_order_relaxed);

    const uint32_t mapGen = tls.NextFastResMapGen();
    bool needsSpanSort = false;
    try {
        ID3D12Resource* prevRes = nullptr;
        UINT64 prevFirstElem = 0ull;
        UINT prevNumElems = 0u;
        UINT prevStride = 0u;
        DXGI_FORMAT prevFormat = DXGI_FORMAT_UNKNOWN;
        D3D12_BUFFER_SRV_FLAGS prevFlags = D3D12_BUFFER_SRV_FLAG_NONE;
        ThreadLocalScratch::FastResAccumSlot* prevSlot = nullptr;

        for (const auto& entry : tls.bindlessEntries) {
            ID3D12Resource* const res = entry.resource.Get();
            if (!res || entry.srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
                continue;
            }
            if (entry.projection.token) {
                ThreadLocalScratch::CoalescedBufferSpan projected{};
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
            const UINT64 byteEnd = (byteLen <= UINT64_MAX - byteOffset)
                ? (byteOffset + byteLen)
                : UINT64_MAX;
            AccumulateCoalescedBufferSpan(
                tls.tableSpans, needsSpanSort, slot, res,
                curBase, curBacking, curWidth, byteOffset, byteEnd, bindingToken);
        }
    } catch (...) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        return 0u;
    }

    const size_t mergedSpanCount = CoalesceBufferSpansInPlace(tls.tableSpans, needsSpanSort);
    UmaBufferRefreshContext localCtx = ctx;
    if (localCtx.frameKey == 0ull && frameKey != 0ull) {
        localCtx.frameKey = frameKey;
    }
    if (localCtx.listKey == nullptr) {
        localCtx.listKey = ctx.cmdList;
    }
    UINT syncedCount = 0u;
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        const UmaBufferRefreshResult r = RefreshUmaBufferRange(
            localCtx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin, merged.bindingToken,
            merged.nativeBaseOffset, merged.isProjectedBuffer);
        if (r.DidSync()) {
            ++syncedCount;
        }
    }
    return syncedCount;
}

} // namespace pc_compat::d3d12_internal
