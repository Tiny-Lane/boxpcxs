#include "uma_buffer_refresh_internal.h"

#include "../../scarlett_resource_registry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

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
    UINT64 byteEnd)
{
    if (byteEnd <= byteOffset) {
        return;
    }
    if (slot != nullptr) {
        auto tryMergeInto = [&](uint32_t spanIdx) noexcept -> bool {
            auto& existing = spans[spanIdx];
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
            resPtr, baseAddr, backingBytesVal, byteOffset, byteEnd});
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
        resPtr, baseAddr, backingBytesVal, byteOffset, byteEnd});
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
        std::sort(spans.begin(), spans.end(),
                  [](const ThreadLocalScratch::CoalescedBufferSpan& a,
                     const ThreadLocalScratch::CoalescedBufferSpan& b) noexcept {
                      if (a.res != b.res) {
                          return a.res < b.res;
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

constexpr UINT64 kUnsizedRootStripeBytes = 1ull * 1024ull * 1024ull;
constexpr UINT kGlobalBindlessFallbackScanSlots = 256u;
constexpr UINT kGlobalBindlessTableThreshold = 1024u;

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

} // namespace

using namespace uma_refresh_detail;

UmaBufferRefreshResult RefreshRegisteredUmaBufferAtVa(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleVa,
    UINT64 requestedBytes) noexcept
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
    if (ctx.isInPlace) {
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
    if (!ctx.resourceRegistry->TryPeekByNativeMetadata(nativeBuffer, spanMeta) ||
        spanMeta.baseAddress == 0ull || spanMeta.backingBytes == 0ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (titleVa < spanMeta.baseAddress || titleVa >= spanMeta.baseAddress + spanMeta.backingBytes) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    const UINT64 offset = titleVa - spanMeta.baseAddress;
    const UINT64 avail = spanMeta.backingBytes - offset;
    UINT64 bytes = 0ull;
    if (requestedBytes != 0ull) {
        bytes = (std::min)(requestedBytes, avail);
    } else {
        const UINT64 cap = UmaBufferRefreshRootSrvCapBytes();
        const UINT64 stripe = (std::min)(
            kUnsizedRootStripeBytes,
            (std::max)(kTitlePageBytes, cap / 2ull));
        const UINT64 maxStripedWindow = (stripe <= UINT64_MAX / 2ull) ? (stripe * 2ull) : cap;
        if ((offset == 0ull && avail <= cap) || avail <= maxStripedWindow) {
            bytes = avail;
        } else {
            // Quantize the right edge to 1 MiB stripes (1..2 MiB window) for sub-allocations and
            // giant pools so sliding offsets reuse already-synced pages without sweeping 8..16 MiB
            // of unrelated dynamic sub-buffers or crossing WriteWatch reservation boundaries.
            const UINT64 stripeIdx = offset / stripe;
            const UINT64 quantizedEnd = (stripeIdx <= (UINT64_MAX / stripe) - 2ull)
                ? (std::min)(spanMeta.backingBytes, (stripeIdx + 2ull) * stripe)
                : spanMeta.backingBytes;
            const UINT64 quantizedSpan = (quantizedEnd > offset) ? (quantizedEnd - offset) : avail;
            bytes = (std::min)(quantizedSpan, cap);
        }
    }
    return RefreshUmaBufferRange(ctx, nativeBuffer, spanMeta.baseAddress, spanMeta.backingBytes, offset, bytes);
}

static UINT RefreshTranslatedTableUmaBuffersImpl(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const PreScannedTableUmaHint* preScannedHint,
    bool allowMetadataMemo) noexcept
{
    if (!UmaBufferRefreshEnabled() || !descriptors || !ctx.resourceRegistry ||
        !descriptors->CpuCopyMirrorEnabled() || titleHandle < 0x10000ull || tableCount == 0u || ctx.isInPlace) {
        return 0u;
    }
    if (preScannedHint != nullptr && preScannedHint->valid && preScannedHint->srvTokenCount == 0u) {
        return 0u;
    }
    EnsureDirectStorageNotifyConnected();
    if (allowMetadataMemo) {
        g_stats.tableScans.fetch_add(1ull, std::memory_order_relaxed);
    }

    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const UINT scanLimit = (tableCount > kGlobalBindlessTableThreshold)
        ? kGlobalBindlessFallbackScanSlots
        : (std::min)(tableCount, kMaxTableScanSlots);
    auto& tls = GetTlsScratch();
    UINT copiedCount = 0u;
    const Bridge::CpuMirrorToken* tokens = nullptr;
    auto ensureTokensCopied = [&]() noexcept -> bool {
        if (tokens != nullptr && copiedCount > 0u) {
            return true;
        }
        copiedCount = static_cast<UINT>((std::min)(preScannedTokens.size(), size_t{scanLimit}));
        tokens = preScannedTokens.data();
        if (copiedCount < scanLimit) {
            const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
            UINT slotStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
            if (ctx.device) {
                if (tls.cachedDescIncDevice != ctx.device || tls.cachedDescIncStride == 0u) {
                    const UINT nativeInc = ctx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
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
                CopyTableTokensSeh(tls.tableTokens.data() + copiedCount,
                                   srcBase + size_t{copiedCount} * slotStride,
                                   size_t{scanLimit - copiedCount} * sizeof(*tokens))) {
                copiedCount = scanLimit;
            } else {
                for (; copiedCount < scanLimit; ++copiedCount) {
                    if (!CopyTableTokensSeh(&tls.tableTokens[copiedCount],
                                            srcBase + size_t{copiedCount} * slotStride, sizeof(*tokens))) {
                        break;
                    }
                }
            }
        }
        return copiedCount > 0u;
    };

    const bool useHintDigest =
        (preScannedHint != nullptr && preScannedHint->valid &&
         preScannedHint->srvTokenCount > 0u && preScannedHint->srvTokenCount <= kMaxTableScanSlots);
    bool fullCopyOk = false;
    UINT64 tokenDigestLo = 0ull;
    UINT64 tokenDigestHi = 0ull;
    UINT srvTokenCount = 0u;
    bool srvIndicesPopulated = false;
    if (useHintDigest) {
        fullCopyOk = true;
        srvTokenCount = preScannedHint->srvTokenCount;
        tokenDigestLo = preScannedHint->tokenDigestLo;
        tokenDigestHi = preScannedHint->tokenDigestHi;
    } else {
        if (!ensureTokensCopied()) {
            return 0u;
        }
        fullCopyOk = (copiedCount == scanLimit);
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
            tls.tableSrvIndices[srvTokenCount++] = static_cast<uint16_t>(i);
            AccumulateUmaSrvTokenDigest(i, token, tokenDigestLo, tokenDigestHi);
        }
        if (srvTokenCount == 0u) {
            return 0u;
        }
        FinalizeUmaSrvTokenDigest(tokenDigestLo, tokenDigestHi);
        srvIndicesPopulated = true;
    }

    const UINT64 curEpoch = g_resetEpoch.load(std::memory_order_acquire);
    struct MetadataVersion {
        const Bridge* bridge = nullptr;
        const ScarlettResourceAddressRegistry* registry = nullptr;
        Bridge::MirrorMetadataVersion mirror{};
        UINT64 registryEpoch = 0ull;
        UINT64 forgetEpoch = 0ull;
        bool operator==(const MetadataVersion&) const noexcept = default;
    };
    struct CachedSrv {
        Bridge::CpuMirrorToken token{};
        std::weak_ptr<const void> lifetime;
        ID3D12Resource* resource = nullptr;
        UINT64 byteOffset = 0ull;
        // A cached zero length represents a native registry miss.
        UINT64 byteLen = 0ull;
        UINT64 version = 0ull;
    };
    struct MetadataMemo {
        MetadataVersion version{};
        std::weak_ptr<const ScarlettResourceAddressRegistry> registryLifetime;
        UINT64 generation = 0ull;
        std::array<CachedSrv, 1024u> entries{};
    };
    static thread_local MetadataMemo metadataMemo;
    const auto readVersion = [&]() noexcept {
        return MetadataVersion{descriptors, ctx.resourceRegistry, descriptors->ReadMirrorMetadataVersion(),
                               ctx.resourceRegistry->BufferMutationEpoch(),
                               g_forgetEpoch.load(std::memory_order_acquire)};
    };
    const MetadataVersion version = readVersion();
    const UINT64 curForgetEpoch = version.forgetEpoch;
    const bool versionQuiescent = allowMetadataMemo && (version.registryEpoch & 1ull) == 0ull;
    // Each registry starts at the same epoch, so also detect address reuse.
    if (metadataMemo.version != version || metadataMemo.registryLifetime.expired()) {
        metadataMemo.version = version;
        metadataMemo.registryLifetime = ctx.resourceRegistry->weak_from_this();
        ++metadataMemo.generation;
    }
    const UINT64 metadataGeneration = metadataMemo.generation;
    auto& dsTracker = GetDirectStorageDirtyTracker();
    auto& remapTracker = GetStreamingRemapTracker();
    auto& roDisarmTracker = GetRoDisarmTracker();
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    const UINT64 curDsGlobalSeq = dsTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curDsNonStreamSeq = dsTracker.nonStreamingSeq.load(std::memory_order_acquire);
    const UINT64 curPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    const UINT64 curRoDisarmSeq = roDisarmTracker.globalSeq.load(std::memory_order_acquire);
    const pc_compat::ScarlettWriteWatchJournal* const wwJournal =
        ctx.writeWatchJournal ? ctx.writeWatchJournal : &pc_compat::ScarlettWriteWatchJournal::SharedInstance();
    size_t tableMemoSet = 0u;
    ThreadLocalScratch::TableMemoStorage* const tableMemoStore =
        (fullCopyOk && versionQuiescent && !ctx.forceRescan && (ctx.listKey != nullptr || ctx.frameKey != 0ull))
            ? tls.EnsureTableMemo()
            : nullptr;
    UINT64 cachedTableXmemMapGen = UINT64_MAX;
    const auto getTableXmemMapGen = [&]() noexcept -> UINT64 {
        if (cachedTableXmemMapGen == UINT64_MAX) {
            cachedTableXmemMapGen = QueryXMemMappingGenerationFast();
        }
        return cachedTableXmemMapGen;
    };

    struct TableScratchGuard {
        ThreadLocalScratch& s;
        ~TableScratchGuard() noexcept
        {
            s.tableHeldResources.clear();
            s.tableHeldLifetimes.clear();
            s.tableSpans.clear();
        }
    } scratchGuard{tls};

    tls.tableHeldResources.clear();
    tls.tableHeldLifetimes.clear();
    tls.tableSpans.clear();

    bool hitLayer1Plan = false;
    size_t matchedPlanWay = ThreadLocalScratch::kTableMemoWays;
    std::array<ThreadLocalScratch::PageRangePod, ThreadLocalScratch::TableMemoEntry::kMaxTrackedRanges> trackedRanges{};
    uint8_t trackedRangeCount = 0u;
    uint8_t trackedRangeOverflow = 0u;
    if (tableMemoStore != nullptr) {
        uint64_t th = tokenDigestLo ^ tokenDigestHi;
        th ^= th >> 33u;
        th *= 0xFF51AFD7ED558CCDull;
        th ^= th >> 33u;
        tableMemoSet = static_cast<size_t>(th) & (ThreadLocalScratch::kTableMemoSets - 1u);
        const size_t base = tableMemoSet * ThreadLocalScratch::kTableMemoWays;
        for (size_t w = 0u; w < ThreadLocalScratch::kTableMemoWays; ++w) {
            auto& tm = tableMemoStore->entries[base + w];
            if (tm.resetEpoch != curEpoch ||
                tm.forgetEpoch != curForgetEpoch ||
                tm.directMirrorEpoch != metadataGeneration ||
                tm.srvTokenCount != srvTokenCount ||
                tm.tokenDigestLo != tokenDigestLo ||
                tm.tokenDigestHi != tokenDigestHi) {
                continue;
            }

            // Layer 1 + Layer 2 matched: zero-UMA-buffer tables have no backing ranges to sync
            // and are immune to RO/DS/remap/WriteWatch events until tokens or metadata change.
            if (tm.hasResolvedPlan != 0u && tm.planSpanCount == 0u) {
                if (readVersion() != version) {
                    break;
                }
                g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
                g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                return 0u;
            }

            // Layer 3 fast check: full table skip when every span is event-protected and clean.
            const bool xmemOk = (tm.anyStreaming == 0u) ||
                (getTableXmemMapGen() != 0ull && tm.xmemMapGen == getTableXmemMapGen());
            if (tm.allEventProtected != 0u &&
                xmemOk &&
                (tm.wwStripeMask == 0u ||
                 (tm.wwJournal == wwJournal &&
                  wwJournal->StripeDirtyEpochSum(tm.wwStripeMask) == tm.wwStripeEpochSum)) &&
                (tm.anyRoGuard == 0u ||
                 roGuard.FaultStripeEpochSum(tm.roFaultStripeMask) == tm.roFaultEpochSum)) {
                const UINT64 expectedDsSeq = (tm.anyStreaming != 0u)
                    ? curDsGlobalSeq
                    : curDsNonStreamSeq;
                const bool dsChanged = (tm.dsSeq != expectedDsSeq);
                const bool remapChanged = (tm.anyStreaming != 0u && tm.poolRemapEpoch != curPoolRemapEpoch);
                const bool roDisarmChanged = (tm.anyRoGuard != 0u && tm.roDisarmSeq != curRoDisarmSeq);
                bool layer3Valid = true;
                if (dsChanged || remapChanged || roDisarmChanged) {
                    if (tm.trackedRangeOverflow != 0u) {
                        layer3Valid = false;
                    } else {
                        for (uint8_t ri = 0u; ri < tm.trackedRangeCount; ++ri) {
                            const auto& pr = tm.trackedRanges[ri];
                            if (dsChanged) {
                                const bool dsOverlap = (tm.anyStreaming != 0u)
                                    ? dsTracker.HasRangeOverlapSince(tm.dsSeq, expectedDsSeq, pr.firstPage, pr.lastPage)
                                    : dsTracker.HasNonStreamingRangeOverlapSince(
                                          tm.dsSeq, expectedDsSeq, tm.dsGlobalSeq, pr.firstPage, pr.lastPage);
                                if (dsOverlap) {
                                    layer3Valid = false;
                                    break;
                                }
                            }
                            if (remapChanged &&
                                remapTracker.HasRangeOverlapSince(tm.poolRemapEpoch, curPoolRemapEpoch, pr.firstPage, pr.lastPage)) {
                                layer3Valid = false;
                                break;
                            }
                            if (roDisarmChanged &&
                                roDisarmTracker.HasRangeOverlapSince(tm.roDisarmSeq, curRoDisarmSeq, pr.firstPage, pr.lastPage)) {
                                layer3Valid = false;
                                break;
                            }
                        }
                    }
                    if (layer3Valid) {
                        tm.dsSeq = expectedDsSeq;
                        tm.dsGlobalSeq = curDsGlobalSeq;
                        if (remapChanged) {
                            tm.poolRemapEpoch = curPoolRemapEpoch;
                        }
                        if (roDisarmChanged) {
                            tm.roDisarmSeq = curRoDisarmSeq;
                        }
                    }
                }
                if (layer3Valid) {
                    if (readVersion() != version) {
                        break;
                    }
                    g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
                    g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                    return 0u;
                }
            }

            // Layer 1 resolved-plan hit (Layer 3 missed because of mixed spans, RO fault,
            // DS/remap overlap, or WriteWatch): pin lifetimes and reuse coalesced spans without
            // re-running SRV bridge inspection, registry lookup, or span coalescing.
            if (tm.hasResolvedPlan != 0u && tm.planSpanCount > 0u &&
                tm.planSpanCount <= ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans &&
                tm.planLifetimeCount <= ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans) {
                bool lifetimesAlive = true;
                try {
                    tls.tableHeldLifetimes.clear();
                    tls.tableHeldLifetimes.reserve(tm.planLifetimeCount);
                    for (uint8_t li = 0u; li < tm.planLifetimeCount; ++li) {
                        auto pinned = tm.planLifetimes[li].lock();
                        if (!pinned) {
                            lifetimesAlive = false;
                            break;
                        }
                        tls.tableHeldLifetimes.push_back(std::move(pinned));
                    }
                    if (lifetimesAlive) {
                        if (readVersion() != version) {
                            tls.tableHeldLifetimes.clear();
                            return RefreshTranslatedTableUmaBuffersImpl(
                                ctx, descriptors, titleHandle, tableCount, preScannedTokens, preScannedHint, false);
                        }
                        tls.tableSpans.assign(
                            tm.planSpans.begin(),
                            tm.planSpans.begin() + static_cast<ptrdiff_t>(tm.planSpanCount));
                        trackedRanges = tm.trackedRanges;
                        trackedRangeCount = tm.trackedRangeCount;
                        trackedRangeOverflow = tm.trackedRangeOverflow;
                        hitLayer1Plan = true;
                        matchedPlanWay = w;
                        break;
                    }
                } catch (...) {
                    lifetimesAlive = false;
                }
                tls.tableHeldLifetimes.clear();
                tls.tableSpans.clear();
                tm.hasResolvedPlan = 0u;
            }
            break;
        }
    }

    bool needsSpanSort = false;
    UINT64 localTableBufSrvs = 0ull;
    UINT64 localTableSrvDedup = 0ull;
    bool memoizable = true;
    bool planCacheable = versionQuiescent;
    bool needsVersionCheck = false;
    std::array<std::weak_ptr<const void>, ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans> pendingPlanLifetimes{};
    uint8_t pendingPlanLifetimeCount = 0u;

    if (!hitLayer1Plan) {
        if (!srvIndicesPopulated) {
            if (!ensureTokensCopied()) {
                return 0u;
            }
            fullCopyOk = (copiedCount == scanLimit);
            bool usedHintIndices = false;
            if (preScannedHint != nullptr &&
                preScannedHint->srvTokenIndices.size() == srvTokenCount) {
                usedHintIndices = true;
                for (UINT si = 0u; si < srvTokenCount; ++si) {
                    const uint16_t slotIdx = preScannedHint->srvTokenIndices[si];
                    if (slotIdx >= copiedCount) {
                        usedHintIndices = false;
                        break;
                    }
                    tls.tableSrvIndices[si] = slotIdx;
                }
            }
            if (!usedHintIndices) {
                srvTokenCount = 0u;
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
                    tls.tableSrvIndices[srvTokenCount++] = static_cast<uint16_t>(i);
                    AccumulateUmaSrvTokenDigest(i, token, tokenDigestLo, tokenDigestHi);
                }
                if (srvTokenCount == 0u) {
                    return 0u;
                }
                FinalizeUmaSrvTokenDigest(tokenDigestLo, tokenDigestHi);
                if (tableMemoStore != nullptr) {
                    uint64_t th = tokenDigestLo ^ tokenDigestHi;
                    th ^= th >> 33u;
                    th *= 0xFF51AFD7ED558CCDull;
                    th ^= th >> 33u;
                    tableMemoSet = static_cast<size_t>(th) & (ThreadLocalScratch::kTableMemoSets - 1u);
                }
            }
            srvIndicesPopulated = true;
        }
        const uint32_t mapGen = tls.NextFastResMapGen();
        std::array<uint16_t, kMaxTableScanSlots> inspectedSrvIndices{};
        try {
            for (UINT si = 0u; si < srvTokenCount; ++si) {
                const auto& token = tokens[tls.tableSrvIndices[si]];
                // A resolved lazy SRV is as eligible for local deduplication as
                // a direct SRV. Never cache an unresolved lookup: materialization
                // can become available before the next occurrence.
                const bool isPendingTok = Bridge::IsPendingRawToken(token);
                const UINT64 hashKey = isPendingTok ? token.view.reserved : token.view.recordId;
                const size_t bucket = static_cast<size_t>(hashKey ^ (hashKey >> 16u)) % inspectedSrvIndices.size();
                const uint16_t previous = inspectedSrvIndices[bucket];
                if (previous != 0u &&
                    std::memcmp(&tokens[previous - 1u], &token, sizeof(token)) == 0) {
                    ++localTableSrvDedup;
                    continue;
                }

                // Only reuse an exact token and pin its mirror record for the
                // duration of this scan. The thread-local cache itself owns no resource refs.
                const size_t memoIndex = static_cast<size_t>(
                    (token.view.contentHash ^ hashKey) * 0x9E3779B97F4A7C15ull >> 54u);
                auto& cached = metadataMemo.entries[memoIndex];
                bool metadataHit = false;
                std::weak_ptr<const void> cacheLifetime;
                std::shared_ptr<const void> pinnedRecord;
                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                ComPtr<ID3D12Resource> res;
                ID3D12Resource* rawRes = nullptr;
                if (versionQuiescent && cached.version == metadataGeneration &&
                    std::memcmp(&cached.token, &token, sizeof(token)) == 0) {
                    pinnedRecord = cached.lifetime.lock();
                    if (pinnedRecord) {
                        needsVersionCheck = true;
                        if (cached.byteLen == 0ull) {
                            inspectedSrvIndices[bucket] = static_cast<uint16_t>(tls.tableSrvIndices[si] + 1u);
                            ++localTableBufSrvs;
                            continue;
                        }
                        rawRes = cached.resource;
                        cacheLifetime = cached.lifetime;
                        metadataHit = true;
                    }
                }
                if (!metadataHit) {
                    const auto inspectStatus = descriptors->InspectCpuMirrorBufferSrvEx(
                        token, srvDesc, res, versionQuiescent ? &cacheLifetime : nullptr);
                    if (inspectStatus == Bridge::BufferSrvInspectStatus::UnresolvedLazy) {
                        memoizable = false;
                        planCacheable = false;
                        continue;
                    }
                    if (inspectStatus != Bridge::BufferSrvInspectStatus::ResolvedBuffer || !res) {
                        inspectedSrvIndices[bucket] = static_cast<uint16_t>(tls.tableSrvIndices[si] + 1u);
                        continue;
                    }
                    rawRes = res.Get();
                }
                inspectedSrvIndices[bucket] = static_cast<uint16_t>(tls.tableSrvIndices[si] + 1u);
                ++localTableBufSrvs;

                bool inserted = false;
                auto* slot = tls.FindOrInsertFastResSlot(rawRes, mapGen, inserted);
                UINT64 baseAddr = 0ull;
                UINT64 backingBytesVal = 0ull;
                UINT64 widthVal = 0ull;
                bool registryMiss = false;
                if (slot != nullptr && !inserted) {
                    if (slot->coversFullBuffer != 0u) {
                        if (cacheLifetime.expired()) {
                            planCacheable = false;
                        }
                        continue;
                    }
                    baseAddr = slot->baseAddress;
                    backingBytesVal = slot->backingBytes;
                    widthVal = slot->width;
                    registryMiss = slot->registryMiss;
                } else {
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                    registryMiss = !ctx.resourceRegistry->TryPeekByNativeMetadata(rawRes, spanMeta);
                    if (!registryMiss && spanMeta.baseAddress != 0ull && spanMeta.backingBytes != 0ull) {
                        baseAddr = spanMeta.baseAddress;
                        backingBytesVal = spanMeta.backingBytes;
                        widthVal = (spanMeta.desc.Width > 0ull) ? spanMeta.desc.Width : spanMeta.backingBytes;
                        if (pinnedRecord) {
                            tls.tableHeldLifetimes.push_back(std::move(pinnedRecord));
                        } else {
                            tls.tableHeldResources.push_back(std::move(res));
                        }
                    }
                    if (slot != nullptr) {
                        slot->registryMiss = registryMiss;
                        slot->baseAddress = baseAddr;
                        slot->backingBytes = backingBytesVal;
                        slot->width = widthVal;
                        slot->valid = (baseAddr != 0ull) ? uint8_t{1u} : uint8_t{0u};
                    }
                }
                if (baseAddr == 0ull) {
                    // A resolved direct SRV can prove the absence of UMA backing for
                    // this registry epoch. A lazy source cannot supply that lifetime.
                    if (registryMiss && versionQuiescent && !cacheLifetime.expired()) {
                        cached = {token, std::move(cacheLifetime), nullptr, 0ull, 0ull, metadataGeneration};
                        needsVersionCheck = true;
                    } else {
                        memoizable = false;
                        planCacheable = false;
                    }
                    continue;
                }

                UINT64 byteOffset = 0ull;
                UINT64 byteLen = 0ull;
                if (metadataHit) {
                    byteOffset = cached.byteOffset;
                    byteLen = cached.byteLen;
                } else {
                    if (!ComputeBufferSrvByteRange(srvDesc, widthVal, byteOffset, byteLen)) {
                        continue;
                    }
                    if (!cacheLifetime.expired()) {
                        cached = {token, cacheLifetime, rawRes,
                                  byteOffset, byteLen, metadataGeneration};
                    }
                }
                if (cacheLifetime.expired() || slot == nullptr) {
                    planCacheable = false;
                } else if (slot->spanCount == 0u) {
                    if (pendingPlanLifetimeCount < ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans) {
                        pendingPlanLifetimes[pendingPlanLifetimeCount++] = std::move(cacheLifetime);
                    } else {
                        planCacheable = false;
                    }
                }
                const UINT64 byteEnd = (byteLen <= UINT64_MAX - byteOffset)
                    ? (byteOffset + byteLen)
                    : UINT64_MAX;
                AccumulateCoalescedBufferSpan(
                    tls.tableSpans, needsSpanSort, slot, rawRes,
                    baseAddr, backingBytesVal, widthVal, byteOffset, byteEnd);
            }
        } catch (...) {
            if (localTableBufSrvs != 0ull) {
                g_stats.tableBufferSrvsSeen.fetch_add(localTableBufSrvs, std::memory_order_relaxed);
            }
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            return 0u;
        }
        if (needsVersionCheck && readVersion() != version) {
            tls.tableHeldResources.clear();
            tls.tableHeldLifetimes.clear();
            tls.tableSpans.clear();
            return RefreshTranslatedTableUmaBuffersImpl(ctx, descriptors, titleHandle, tableCount,
                                                       preScannedTokens, preScannedHint, false);
        }
        if (localTableBufSrvs != 0ull) {
            g_stats.tableBufferSrvsSeen.fetch_add(localTableBufSrvs, std::memory_order_relaxed);
        }
        if (localTableSrvDedup != 0ull) {
            g_stats.tableSrvDedup.fetch_add(localTableSrvDedup, std::memory_order_relaxed);
        }
    }
    UINT64 localRefreshSpans = 0ull;
    UINT syncedCount = 0u;
    bool anyStreaming = false;
    bool anyRoGuard = false;
    bool allEventProtected = true;
    uint32_t tableWwStripeMask = 0u;
    const size_t mergedSpanCount = hitLayer1Plan
        ? tls.tableSpans.size()
        : CoalesceBufferSpansInPlace(tls.tableSpans, needsSpanSort);
    UINT64 allPlanRoStripeMask = 0ull;
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        const UINT64 spanVa = (merged.begin <= UINT64_MAX - merged.baseAddress)
            ? (merged.baseAddress + merged.begin)
            : UINT64_MAX;
        allPlanRoStripeMask |= ComputeSpanRoFaultStripeMask(spanVa, merged.end - merged.begin);
    }
    const UINT64 preTableRoEpochSum = (allPlanRoStripeMask != 0ull)
        ? roGuard.FaultStripeEpochSum(allPlanRoStripeMask)
        : 0ull;
    UINT64 tableRoFaultStripeMask = 0ull;
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        const UINT64 spanVa = (merged.begin <= UINT64_MAX - merged.baseAddress)
            ? (merged.baseAddress + merged.begin)
            : UINT64_MAX;
        if (!hitLayer1Plan && tableMemoStore != nullptr && trackedRangeOverflow == 0u) {
            UINT64 cFirst = 0ull;
            UINT64 cLast = UINT64_MAX;
            CanonicalizeTitleRangePages(spanVa, merged.end - merged.begin, cFirst, cLast);
            bool mergedIntoTracked = false;
            for (uint8_t ri = 0u; ri < trackedRangeCount; ++ri) {
                auto& pr = trackedRanges[ri];
                if (cFirst <= pr.lastPage && cLast >= pr.firstPage) {
                    pr.firstPage = (std::min)(pr.firstPage, cFirst);
                    pr.lastPage = (std::max)(pr.lastPage, cLast);
                    mergedIntoTracked = true;
                    break;
                }
            }
            if (!mergedIntoTracked) {
                if (trackedRangeCount < ThreadLocalScratch::TableMemoEntry::kMaxTrackedRanges) {
                    trackedRanges[trackedRangeCount++] = ThreadLocalScratch::PageRangePod{cFirst, cLast};
                } else {
                    trackedRangeOverflow = 1u;
                }
            }
        }
        bool spanStreaming = false;
        bool spanRoGuard = false;
        uint8_t spanCleanClass = 0u;
        uint32_t spanWwMask = 0u;
        ++localRefreshSpans;
        // ListRefreshMemo caches only event-protected spans and RefreshUmaBufferRangeInternal
        // already dispatches ctx.onGpuBufferCopy when a DEFAULT-heap copy is recorded.
        const UmaBufferRefreshResult r = RefreshUmaBufferRangeInternal(
            ctx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin,
            &spanStreaming, &spanRoGuard, &spanWwMask, &spanCleanClass);
        anyStreaming = anyStreaming || spanStreaming;
        anyRoGuard = anyRoGuard || spanRoGuard;
        if (spanRoGuard) {
            tableRoFaultStripeMask |= ComputeSpanRoFaultStripeMask(spanVa, merged.end - merged.begin);
        }
        allEventProtected = allEventProtected && (spanCleanClass >= 2u);
        tableWwStripeMask |= spanWwMask;
        memoizable = memoizable &&
            (r.status == UmaBufferRefreshStatus::UpToDate || r.DidSync() ||
             r.status == UmaBufferRefreshStatus::SkippedGpuWritten);
        if (r.DidSync()) {
            ++syncedCount;
        }
    }

    if (localRefreshSpans != 0ull) {
        g_stats.tableRefreshSpans.fetch_add(localRefreshSpans, std::memory_order_relaxed);
    }
    if (tableMemoStore != nullptr && fullCopyOk && readVersion() == version) {
        const bool roStillQuiescent = !anyRoGuard ||
            (roGuard.FaultStripeEpochSum(allPlanRoStripeMask) == preTableRoEpochSum &&
             roDisarmTracker.globalSeq.load(std::memory_order_acquire) == curRoDisarmSeq);
        const bool canStoreLayer3 = memoizable && allEventProtected && roStillQuiescent;
        const bool canStoreLayer1 = hitLayer1Plan ||
            (memoizable && planCacheable &&
             mergedSpanCount <= ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans &&
             pendingPlanLifetimeCount <= ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans);
        if (canStoreLayer3 || canStoreLayer1) {
            const size_t base = tableMemoSet * ThreadLocalScratch::kTableMemoWays;
            size_t targetWay = matchedPlanWay;
            if (!hitLayer1Plan) {
                targetWay = ThreadLocalScratch::kTableMemoWays;
                for (size_t w = 0u; w < ThreadLocalScratch::kTableMemoWays; ++w) {
                    const auto& tm = tableMemoStore->entries[base + w];
                    if (tm.resetEpoch != curEpoch || tm.forgetEpoch != curForgetEpoch ||
                        tm.directMirrorEpoch != metadataGeneration ||
                        (tm.srvTokenCount == srvTokenCount &&
                         tm.tokenDigestLo == tokenDigestLo &&
                         tm.tokenDigestHi == tokenDigestHi)) {
                        targetWay = w;
                        break;
                    }
                }
                if (targetWay == ThreadLocalScratch::kTableMemoWays) {
                    targetWay = static_cast<size_t>(
                        tableMemoStore->victim[tableMemoSet]++ & (ThreadLocalScratch::kTableMemoWays - 1u));
                }
            }
            const UINT64 tableWwSum = (tableWwStripeMask != 0u && wwJournal != nullptr)
                ? wwJournal->StripeDirtyEpochSum(tableWwStripeMask)
                : 0ull;
            const UINT64 storedXmemGen = anyStreaming ? getTableXmemMapGen() : 0ull;
            auto& dst = tableMemoStore->entries[base + targetWay];
            if (!hitLayer1Plan) {
                dst.resetEpoch = curEpoch;
                dst.forgetEpoch = curForgetEpoch;
                dst.directMirrorEpoch = metadataGeneration;
                dst.srvTokenCount = srvTokenCount;
                dst.tokenDigestLo = tokenDigestLo;
                dst.tokenDigestHi = tokenDigestHi;
                dst.trackedRangeCount = trackedRangeCount;
                dst.trackedRangeOverflow = trackedRangeOverflow;
                dst.trackedRanges = trackedRanges;
                if (canStoreLayer1) {
                    dst.hasResolvedPlan = 1u;
                    dst.planSpanCount = static_cast<uint8_t>(mergedSpanCount);
                    dst.planLifetimeCount = pendingPlanLifetimeCount;
                    for (size_t i = 0u; i < mergedSpanCount; ++i) {
                        dst.planSpans[i] = tls.tableSpans[i];
                    }
                    for (uint8_t li = 0u; li < pendingPlanLifetimeCount; ++li) {
                        dst.planLifetimes[li] = std::move(pendingPlanLifetimes[li]);
                    }
                    for (size_t li = pendingPlanLifetimeCount;
                         li < ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans; ++li) {
                        dst.planLifetimes[li].reset();
                    }
                } else {
                    dst.hasResolvedPlan = 0u;
                    dst.planSpanCount = 0u;
                    dst.planLifetimeCount = 0u;
                    for (auto& lt : dst.planLifetimes) {
                        lt.reset();
                    }
                }
            }
            dst.listKey = ctx.listKey;
            dst.listGeneration = ctx.listGeneration;
            dst.wwStripeEpochSum = tableWwSum;
            dst.wwJournal = wwJournal;
            dst.xmemMapGen = storedXmemGen;
            dst.wwStripeMask = tableWwStripeMask;
            dst.dsSeq = anyStreaming ? curDsGlobalSeq : curDsNonStreamSeq;
            dst.dsGlobalSeq = curDsGlobalSeq;
            dst.poolRemapEpoch = curPoolRemapEpoch;
            dst.roFaultStripeMask = anyRoGuard ? tableRoFaultStripeMask : 0ull;
            dst.roFaultEpochSum = anyRoGuard
                ? roGuard.FaultStripeEpochSum(tableRoFaultStripeMask)
                : 0ull;
            dst.roDisarmSeq = curRoDisarmSeq;
            dst.anyStreaming = anyStreaming ? uint8_t{1u} : uint8_t{0u};
            dst.anyRoGuard = anyRoGuard ? uint8_t{1u} : uint8_t{0u};
            dst.allEventProtected = canStoreLayer3 ? uint8_t{1u} : uint8_t{0u};
        }
    }

    return syncedCount;
}

UINT RefreshTranslatedTableUmaBuffers(
    const UmaBufferRefreshContext& ctx,
    const ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const PreScannedTableUmaHint* preScannedHint) noexcept
{
    return RefreshTranslatedTableUmaBuffersImpl(ctx, descriptors, titleHandle, tableCount,
                                               preScannedTokens, preScannedHint, true);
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
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    auto& tls = GetTlsScratch();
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
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                    if (ctx.resourceRegistry->TryPeekByNativeMetadata(res, spanMeta) &&
                        spanMeta.baseAddress != 0ull && spanMeta.backingBytes != 0ull) {
                        slot->baseAddress = spanMeta.baseAddress;
                        slot->backingBytes = spanMeta.backingBytes;
                        slot->width = (spanMeta.desc.Width > 0ull)
                            ? spanMeta.desc.Width
                            : spanMeta.backingBytes;
                        slot->valid = 1u;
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
            if (slot != nullptr) {
                if (slot->valid == 0u || slot->coversFullBuffer != 0u) {
                    continue;
                }
                curBase = slot->baseAddress;
                curBacking = slot->backingBytes;
                curWidth = slot->width;
            } else {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                if (!ctx.resourceRegistry->TryPeekByNativeMetadata(res, spanMeta) ||
                    spanMeta.baseAddress == 0ull || spanMeta.backingBytes == 0ull) {
                    continue;
                }
                curBase = spanMeta.baseAddress;
                curBacking = spanMeta.backingBytes;
                curWidth = (spanMeta.desc.Width > 0ull) ? spanMeta.desc.Width : spanMeta.backingBytes;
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
                curBase, curBacking, curWidth, byteOffset, byteEnd);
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
    UINT syncedCount = 0u;
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        const UmaBufferRefreshResult r = RefreshUmaBufferRangeInternal(
            localCtx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin, nullptr, nullptr);
        if (r.DidSync()) {
            ++syncedCount;
        }
    }
    return syncedCount;
}

} // namespace pc_compat::d3d12_internal
