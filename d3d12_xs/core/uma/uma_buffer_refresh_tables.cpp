#include "uma_buffer_refresh_internal.h"

#include "../../scarlett_resource_registry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

namespace pc_compat::d3d12_internal {
namespace uma_refresh_detail {

static void PreProbeDispatchWriteWatchSpans(
    pc_compat::ScarlettWriteWatchJournal::ScopedDispatchCleanBatch& wwBatch,
    const std::vector<ThreadLocalScratch::CoalescedBufferSpan>& spans,
    size_t spanCount,
    uint32_t skipMask,
    uint32_t roGuardMask) noexcept
{
    if (spanCount < 2u) {
        return;
    }
    constexpr UINT64 kStripeBytes = 2ull * 1024ull * 1024ull;
    constexpr UINT64 kStripeMask = kStripeBytes - 1ull;
    constexpr size_t kMaxBuckets = 16u;
    struct StripeBucket {
        UINT64 windowBase = 0ull;
        UINT64 minStart = 0ull;
        UINT64 maxEnd = 0ull;
        uint16_t count = 0u;
    };
    std::array<StripeBucket, kMaxBuckets> buckets{};
    size_t bucketCount = 0u;

    for (size_t i = 0u; i < spanCount; ++i) {
        if (i < 32u) {
            const uint32_t bit = (uint32_t{1u} << i);
            if (((skipMask | roGuardMask) & bit) != 0u) {
                continue;
            }
        }
        const auto& s = spans[i];
        if (s.baseAddress == 0ull || s.end <= s.begin || s.begin > UINT64_MAX - s.baseAddress) {
            continue;
        }
        const UINT64 spanVa = s.baseAddress + s.begin;
        const UINT64 spanLen = s.end - s.begin;
        if (spanLen == 0ull || spanLen > kStripeBytes || spanLen > UINT64_MAX - spanVa) {
            continue;
        }
        const UINT64 spanEnd = spanVa + spanLen;
        const UINT64 windowBase = spanVa & ~kStripeMask;
        if (((spanEnd - 1ull) & ~kStripeMask) != windowBase) {
            continue;
        }
        if (pc_compat::IsAddressInStreamingPagePool(spanVa, spanLen)) {
            continue;
        }
        size_t found = bucketCount;
        for (size_t b = 0u; b < bucketCount; ++b) {
            if (buckets[b].windowBase == windowBase) {
                found = b;
                break;
            }
        }
        if (found < bucketCount) {
            auto& bkt = buckets[found];
            if (spanVa < bkt.minStart) {
                bkt.minStart = spanVa;
            }
            if (spanEnd > bkt.maxEnd) {
                bkt.maxEnd = spanEnd;
            }
            if (bkt.count < UINT16_MAX) {
                ++bkt.count;
            }
        } else if (bucketCount < kMaxBuckets) {
            buckets[bucketCount++] = StripeBucket{windowBase, spanVa, spanEnd, 1u};
        }
    }
    for (size_t b = 0u; b < bucketCount; ++b) {
        if (buckets[b].count >= 2u) {
            wwBatch.PreProbeWindow(
                static_cast<uintptr_t>(buckets[b].minStart),
                static_cast<uintptr_t>(buckets[b].maxEnd));
        }
    }
}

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
    const bool profEnabled = IsUmaPhaseProfileEnabled();
    const UINT64 profTblStart = profEnabled ? UmaQpcNow() : 0ull;
    UINT64 profRangeCallTicks = 0ull;
    struct TblProfGuard {
        bool enabled;
        UINT64 start;
        UINT64& rangeTicks;
        ~TblProfGuard() noexcept
        {
            if (enabled) {
                const UINT64 elapsed = UmaQpcNow() - start;
                const UINT64 scanOnly = (elapsed > rangeTicks) ? (elapsed - rangeTicks) : 0ull;
                if (scanOnly != 0ull) {
                    g_stats.profTblScanTicks.fetch_add(scanOnly, std::memory_order_relaxed);
                }
            }
        }
    } tblProfGuard{profEnabled, profTblStart, profRangeCallTicks};
    if (allowMetadataMemo) {
        g_stats.tableScans.fetch_add(1ull, std::memory_order_relaxed);
    }

    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const UINT scanLimit = (tableCount > kGlobalBindlessTableThreshold)
        ? kGlobalBindlessFallbackScanSlots
        : (std::min)(tableCount, kMaxTableScanSlots);
    ThreadLocalScratch* const tlsPtr = TryGetTlsScratch();
    if (!tlsPtr) {
        return 0u;
    }
    auto& tls = *tlsPtr;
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
    struct BridgeVersion {
        const Bridge* bridge = nullptr;
        const ScarlettResourceAddressRegistry* registry = nullptr;
        Bridge::MirrorMetadataVersion mirror{};
        bool operator==(const BridgeVersion&) const noexcept = default;
    };
    struct CachedSrv {
        Bridge::CpuMirrorToken token{};
        std::weak_ptr<const void> lifetime;
        ID3D12Resource* resource = nullptr;
        UINT64 byteOffset = 0ull;
        // A cached zero length represents a native registry miss (resource holds the native ptr).
        UINT64 byteLen = 0ull;
        UINT64 version = 0ull;
    };
    struct MetadataMemo {
        BridgeVersion bridgeVersion{};
        UINT64 registryEpoch = 0ull;
        std::weak_ptr<const ScarlettResourceAddressRegistry> registryLifetime;
        UINT64 bridgeGeneration = 0ull;
        UINT64 metadataGeneration = 0ull;
        std::array<CachedSrv, 1024u> entries{};
    };
    static thread_local std::unique_ptr<MetadataMemo> metadataMemoStorage;
    if (!metadataMemoStorage) {
        metadataMemoStorage.reset(new (std::nothrow) MetadataMemo());
    }
    MetadataMemo* const metadataMemoPtr = metadataMemoStorage.get();
    const auto readBridgeVersion = [&]() noexcept {
        return BridgeVersion{descriptors, ctx.resourceRegistry, descriptors->ReadMirrorMetadataVersion()};
    };
    const BridgeVersion bridgeVersion = readBridgeVersion();
    const UINT64 curRegistryEpoch = ctx.resourceRegistry->BufferMutationEpoch();
    const bool versionQuiescent =
        allowMetadataMemo && metadataMemoPtr != nullptr && (curRegistryEpoch & 1ull) == 0ull;
    UINT64 bridgeGeneration = 0ull;
    UINT64 metadataGeneration = 0ull;
    if (metadataMemoPtr != nullptr) {
        auto& metadataMemo = *metadataMemoPtr;
        // Each registry starts at the same epoch, so also detect address reuse.
        const bool registryExpired = metadataMemo.registryLifetime.expired();
        const bool bridgeChanged = (metadataMemo.bridgeVersion != bridgeVersion || registryExpired);
        if (bridgeChanged) {
            metadataMemo.bridgeVersion = bridgeVersion;
            metadataMemo.registryLifetime = ctx.resourceRegistry->weak_from_this();
            ++metadataMemo.bridgeGeneration;
        }
        if (bridgeChanged || metadataMemo.registryEpoch != curRegistryEpoch) {
            metadataMemo.registryEpoch = curRegistryEpoch;
            ++metadataMemo.metadataGeneration;
        }
        bridgeGeneration = metadataMemo.bridgeGeneration;
        metadataGeneration = metadataMemo.metadataGeneration;
    }
    const auto isVersionUnchanged = [&]() noexcept {
        return readBridgeVersion() == bridgeVersion &&
            ctx.resourceRegistry->BufferMutationEpoch() == curRegistryEpoch;
    };
    auto& dsTracker = GetDirectStorageDirtyTracker();
    auto& remapTracker = GetStreamingRemapTracker();
    auto& roDisarmTracker = GetRoDisarmTracker();
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    const UINT64 curDsGlobalSeq = dsTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curDsNonStreamSeq = dsTracker.nonStreamingSeq.load(std::memory_order_acquire);
    const UINT64 curPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    const UINT64 curRoDisarmSeq = roDisarmTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curGpuOwnershipEpoch = pc_compat::GpuWrittenResourceTracker::Instance().CpuReclaimEpoch();
    pc_compat::ScarlettWriteWatchJournal* const wwJournal =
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
    ThreadLocalScratch::TableMemoEntry* matchedPlanEntry = nullptr;
    uint32_t cleanSkipMask = 0u;
    uint32_t skippedStreamingMask = 0u;
    uint32_t skippedRoGuardMask = 0u;
    uint32_t skippedXmemRoMask = 0u;
    uint32_t skippedWwGuardMask = 0u;
    uint32_t skippedGpuWrittenMask = 0u;
    uint32_t skippedWwStripeMask = 0u;
    UINT64 skippedObsRoFaultSeq = 0ull;
    std::array<pc_compat::ScarlettReadOnlyPageGuard::FaultPageRange,
               ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans> planSpanPages{};
    std::array<std::shared_ptr<BufferState>,
               ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans> planBufferStates{};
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
                tm.bridgeGeneration != bridgeGeneration ||
                tm.srvTokenCount != srvTokenCount ||
                tm.tokenDigestLo != tokenDigestLo ||
                tm.tokenDigestHi != tokenDigestHi) {
                continue;
            }
            if (tm.hasResolvedPlan == 0u ||
                tm.planSpanCount > ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans ||
                tm.planLifetimeCount > ThreadLocalScratch::TableMemoEntry::kMaxPlanLifetimes ||
                tm.unresolvedResCount > ThreadLocalScratch::TableMemoEntry::kMaxUnresolvedRes) {
                break;
            }

            const bool regEpochChanged = (tm.registryBufferEpoch != curRegistryEpoch);
            if (regEpochChanged && tm.hasUnresolvedOverflow != 0u) {
                tm.Invalidate();
                break;
            }

            // Pin mirror record lifetimes and verify every BufferState is still alive
            // (per-entry lifetime check replaces global g_forgetEpoch nuclear wipes).
            bool planAlive = true;
            try {
                tls.tableHeldLifetimes.clear();
                tls.tableHeldLifetimes.reserve(tm.planLifetimeCount);
                for (uint8_t li = 0u; li < tm.planLifetimeCount; ++li) {
                    auto pinned = tm.planLifetimes[li].lock();
                    if (!pinned) {
                        planAlive = false;
                        break;
                    }
                    tls.tableHeldLifetimes.push_back(std::move(pinned));
                }
            } catch (...) {
                planAlive = false;
            }
            if (planAlive) {
                for (uint8_t si = 0u; si < tm.planSpanCount; ++si) {
                    auto st = tm.planBufferStates[si].lock();
                    if (!st || !st->alive.load(std::memory_order_acquire)) {
                        planAlive = false;
                        break;
                    }
                    planBufferStates[si] = std::move(st);
                }
            }
            if (!planAlive) {
                tls.tableHeldLifetimes.clear();
                for (uint8_t si = 0u; si < tm.planSpanCount; ++si) {
                    planBufferStates[si].reset();
                }
                tm.Invalidate();
                break;
            }

            // If BufferMutationEpoch() advanced due to buffer registrations elsewhere,
            // surgically verify only this table's unresolved resources and resolved spans
            // instead of nuking the entire TableMemo.
            if (regEpochChanged) {
                bool regStillValid = true;
                for (uint8_t ui = 0u; ui < tm.unresolvedResCount; ++ui) {
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
                    if (ctx.resourceRegistry->TryPeekByNativeMetadata(tm.unresolvedRes[ui], meta) &&
                        meta.baseAddress != 0ull && meta.backingBytes != 0ull) {
                        regStillValid = false;
                        break;
                    }
                }
                if (regStillValid) {
                    for (uint8_t si = 0u; si < tm.planSpanCount; ++si) {
                        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
                        const auto& ps = tm.planSpans[si];
                        if (!ctx.resourceRegistry->TryPeekByNativeMetadata(ps.res, meta) ||
                            meta.baseAddress != ps.baseAddress ||
                            meta.backingBytes != ps.backingBytes) {
                            regStillValid = false;
                            break;
                        }
                    }
                }
                if (!regStillValid) {
                    tls.tableHeldLifetimes.clear();
                    for (uint8_t si = 0u; si < tm.planSpanCount; ++si) {
                        planBufferStates[si].reset();
                    }
                    tm.Invalidate();
                    break;
                }
                if (!isVersionUnchanged()) {
                    tls.tableHeldLifetimes.clear();
                    for (uint8_t si = 0u; si < tm.planSpanCount; ++si) {
                        planBufferStates[si].reset();
                    }
                    break;
                }
                tm.registryBufferEpoch = curRegistryEpoch;
            }

            // Layer 1 + Layer 2 matched: zero-UMA-buffer tables have no backing ranges to sync
            // and are immune to RO/DS/remap/WriteWatch events until tokens or metadata change.
            if (tm.planSpanCount == 0u) {
                if (!isVersionUnchanged()) {
                    tls.tableHeldLifetimes.clear();
                    break;
                }
                g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
                g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                return 0u;
            }

            // Layer 3 per-span event check: evaluate each event-protected span independently
            // via FaultLogRing + DS/remap/disarm/WW/GPU ownership epochs so 1-2 dynamic spans
            // in a table never force re-entering RefreshUmaBufferRangeInternal on clean spans.
            const uint32_t allSpansMask = (tm.planSpanCount >= 32u)
                ? 0xFFFFFFFFu
                : ((uint32_t{1u} << tm.planSpanCount) - 1u);
            uint32_t candidateMask = (tm.eventProtectedSpanMask & allSpansMask);
            uint64_t obsRoFaultSeq = tm.roFaultLogSeq;
            if (candidateMask != 0u) {
                if ((candidateMask & tm.gpuWrittenSpanMask) != 0u &&
                    tm.gpuOwnershipEpoch != curGpuOwnershipEpoch) {
                    candidateMask &= ~tm.gpuWrittenSpanMask;
                }
                const uint32_t xmemGenSensitiveMask = (tm.streamingSpanMask | tm.xmemRoSpanMask);
                if ((candidateMask & xmemGenSensitiveMask) != 0u) {
                    const UINT64 curXmem = getTableXmemMapGen();
                    if (curXmem == 0ull || tm.xmemMapGen != curXmem) {
                        candidateMask &= ~xmemGenSensitiveMask;
                    }
                }
                if ((candidateMask & tm.wwGuardSpanMask) != 0u) {
                    if (tm.wwStripeMask != 0u &&
                        (tm.wwJournal != wwJournal ||
                         wwJournal->StripeDirtyEpochSum(tm.wwStripeMask) != tm.wwStripeEpochSum)) {
                        candidateMask &= ~tm.wwGuardSpanMask;
                    }
                }
                const uint32_t roCandMask = (candidateMask & tm.roGuardSpanMask);
                if (roCandMask != 0u) {
                    const uint64_t roOverlap64 = roGuard.FaultOverlapMaskSince(
                        tm.roFaultLogSeq, tm.spanPages.data(), tm.planSpanCount, &obsRoFaultSeq);
                    candidateMask &= ~(roCandMask & static_cast<uint32_t>(roOverlap64));
                }
                const bool dsGlobalChanged = (tm.dsGlobalSeq != curDsGlobalSeq);
                const bool dsNonStreamChanged = (tm.dsNonStreamSeq != curDsNonStreamSeq);
                const bool remapChanged = (tm.poolRemapEpoch != curPoolRemapEpoch);
                const bool roDisarmChanged = (tm.roDisarmSeq != curRoDisarmSeq);
                if (candidateMask != 0u &&
                    (dsGlobalChanged || dsNonStreamChanged || remapChanged || roDisarmChanged)) {
                    uint32_t iterMask = static_cast<uint32_t>(candidateMask);
                    while (iterMask != 0u) {
                        const unsigned si = static_cast<unsigned>(std::countr_zero(iterMask));
                        iterMask &= (iterMask - 1u);
                        const uint32_t bit = (uint32_t{1u} << si);
                        const auto& pr = tm.spanPages[si];
                        const bool isStream = (tm.streamingSpanMask & bit) != 0u;
                        const bool isRo = (tm.roGuardSpanMask & bit) != 0u;
                        if (isStream && dsGlobalChanged &&
                            dsTracker.HasRangeOverlapSince(
                                tm.dsGlobalSeq, curDsGlobalSeq, pr.firstPage64k, pr.lastPage64k)) {
                            candidateMask &= ~bit;
                            continue;
                        }
                        if (!isStream && dsNonStreamChanged &&
                            dsTracker.HasNonStreamingRangeOverlapSince(
                                tm.dsNonStreamSeq, curDsNonStreamSeq, tm.dsGlobalSeq,
                                pr.firstPage64k, pr.lastPage64k)) {
                            candidateMask &= ~bit;
                            continue;
                        }
                        if (isStream && remapChanged &&
                            remapTracker.HasRangeOverlapSince(
                                tm.poolRemapEpoch, curPoolRemapEpoch, pr.firstPage64k, pr.lastPage64k)) {
                            candidateMask &= ~bit;
                            continue;
                        }
                        if (isRo && roDisarmChanged &&
                            roDisarmTracker.HasRangeOverlapSince(
                                tm.roDisarmSeq, curRoDisarmSeq, pr.firstPage64k, pr.lastPage64k)) {
                            candidateMask &= ~bit;
                            continue;
                        }
                    }
                }
            }

            // Full Layer 3 table skip when every span is event-protected and clean.
            if (candidateMask == allSpansMask) {
                tm.dsGlobalSeq = curDsGlobalSeq;
                tm.dsNonStreamSeq = curDsNonStreamSeq;
                if (tm.streamingSpanMask != 0u) {
                    tm.poolRemapEpoch = curPoolRemapEpoch;
                }
                if (tm.roGuardSpanMask != 0u) {
                    if (obsRoFaultSeq > tm.roFaultLogSeq) {
                        tm.roFaultLogSeq = obsRoFaultSeq;
                    }
                    tm.roDisarmSeq = curRoDisarmSeq;
                }
                if (!isVersionUnchanged()) {
                    tls.tableHeldLifetimes.clear();
                    for (uint8_t si = 0u; si < tm.planSpanCount; ++si) {
                        planBufferStates[si].reset();
                    }
                    break;
                }
                g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
                g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                return 0u;
            }

            // Layer 1 resolved-plan hit (with optional Layer 3 partial skip for clean
            // event-protected spans in cleanSkipMask): reuse coalesced spans without
            // re-running SRV bridge inspection, registry lookup, or span coalescing.
            if (!isVersionUnchanged()) {
                tls.tableHeldLifetimes.clear();
                return RefreshTranslatedTableUmaBuffersImpl(
                    ctx, descriptors, titleHandle, tableCount, preScannedTokens, preScannedHint, false);
            }
            cleanSkipMask = candidateMask;
            skippedStreamingMask = (tm.streamingSpanMask & cleanSkipMask);
            skippedRoGuardMask = (tm.roGuardSpanMask & cleanSkipMask);
            skippedXmemRoMask = (tm.xmemRoSpanMask & cleanSkipMask);
            skippedWwGuardMask = (tm.wwGuardSpanMask & cleanSkipMask);
            skippedGpuWrittenMask = (tm.gpuWrittenSpanMask & cleanSkipMask);
            skippedWwStripeMask = (skippedWwGuardMask != 0u) ? tm.wwStripeMask : 0u;
            skippedObsRoFaultSeq = obsRoFaultSeq;
            hitLayer1Plan = true;
            matchedPlanWay = w;
            matchedPlanEntry = &tm;
            g_stats.tableLayer1Hits.fetch_add(1ull, std::memory_order_relaxed);
            break;
        }
    }

    bool needsSpanSort = false;
    UINT64 localTableBufSrvs = 0ull;
    UINT64 localTableSrvDedup = 0ull;
    bool memoizable = true;
    bool planCacheable = versionQuiescent;
    bool needsVersionCheck = false;
    std::array<std::weak_ptr<const void>, ThreadLocalScratch::TableMemoEntry::kMaxPlanLifetimes> pendingPlanLifetimes{};
    uint8_t pendingPlanLifetimeCount = 0u;
    std::array<ID3D12Resource*, ThreadLocalScratch::TableMemoEntry::kMaxUnresolvedRes> pendingUnresolvedRes{};
    uint8_t pendingUnresolvedResCount = 0u;
    bool pendingUnresolvedOverflow = false;
    const auto recordUnresolvedRes = [&](ID3D12Resource* unresPtr, const std::weak_ptr<const void>& unresLifetime) noexcept {
        if (!unresPtr || unresLifetime.expired()) {
            pendingUnresolvedOverflow = true;
            return;
        }
        for (uint8_t ui = 0u; ui < pendingUnresolvedResCount; ++ui) {
            if (pendingUnresolvedRes[ui] == unresPtr) {
                return;
            }
        }
        if (pendingUnresolvedResCount >= ThreadLocalScratch::TableMemoEntry::kMaxUnresolvedRes ||
            pendingPlanLifetimeCount >= ThreadLocalScratch::TableMemoEntry::kMaxPlanLifetimes) {
            pendingUnresolvedOverflow = true;
            return;
        }
        pendingUnresolvedRes[pendingUnresolvedResCount++] = unresPtr;
        pendingPlanLifetimes[pendingPlanLifetimeCount++] = unresLifetime;
    };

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
                const uint32_t pendingCid = isPendingTok ? static_cast<uint32_t>(token.view.reserved >> 32u) : 0u;
                const UINT64 hashKey = (pendingCid != 0u)
                    ? ((static_cast<UINT64>(Bridge::kPendingRawRecordFlag) << 32u) | static_cast<UINT64>(pendingCid))
                    : (isPendingTok ? token.view.reserved : token.view.recordId);
                const size_t bucket = static_cast<size_t>(hashKey ^ (hashKey >> 16u)) % inspectedSrvIndices.size();
                const uint16_t previous = inspectedSrvIndices[bucket];
                if (previous != 0u &&
                    TokensEquivalentForUmaSrv(tokens[previous - 1u], token)) {
                    ++localTableSrvDedup;
                    continue;
                }

                // Only reuse an exact token and pin its mirror record for the
                // duration of this scan. The thread-local cache itself owns no resource refs.
                const size_t memoIndex = static_cast<size_t>(
                    (token.view.contentHash ^ hashKey) * 0x9E3779B97F4A7C15ull >> 54u);
                CachedSrv* const cachedPtr = metadataMemoPtr ? &metadataMemoPtr->entries[memoIndex] : nullptr;
                bool metadataHit = false;
                std::weak_ptr<const void> cacheLifetime;
                std::shared_ptr<const void> pinnedRecord;
                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                ComPtr<ID3D12Resource> res;
                ID3D12Resource* rawRes = nullptr;
                if (versionQuiescent && cachedPtr != nullptr &&
                    cachedPtr->version == metadataGeneration &&
                    TokensEquivalentForUmaSrv(cachedPtr->token, token)) {
                    pinnedRecord = cachedPtr->lifetime.lock();
                    if (pinnedRecord) {
                        needsVersionCheck = true;
                        if (cachedPtr->byteLen == 0ull) {
                            recordUnresolvedRes(cachedPtr->resource, cachedPtr->lifetime);
                            inspectedSrvIndices[bucket] = static_cast<uint16_t>(tls.tableSrvIndices[si] + 1u);
                            ++localTableBufSrvs;
                            continue;
                        }
                        rawRes = cachedPtr->resource;
                        cacheLifetime = cachedPtr->lifetime;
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
                    if (registryMiss && versionQuiescent && cachedPtr != nullptr && !cacheLifetime.expired()) {
                        recordUnresolvedRes(rawRes, cacheLifetime);
                        *cachedPtr = {token, std::move(cacheLifetime), rawRes, 0ull, 0ull, metadataGeneration};
                        needsVersionCheck = true;
                    } else {
                        recordUnresolvedRes(rawRes, cacheLifetime);
                        memoizable = false;
                        planCacheable = false;
                    }
                    continue;
                }

                UINT64 byteOffset = 0ull;
                UINT64 byteLen = 0ull;
                if (metadataHit) {
                    byteOffset = cachedPtr->byteOffset;
                    byteLen = cachedPtr->byteLen;
                } else {
                    if (!ComputeBufferSrvByteRange(srvDesc, widthVal, byteOffset, byteLen)) {
                        continue;
                    }
                    if (cachedPtr != nullptr && !cacheLifetime.expired()) {
                        *cachedPtr = {token, cacheLifetime, rawRes,
                                      byteOffset, byteLen, metadataGeneration};
                    }
                }
                if (cacheLifetime.expired() || slot == nullptr) {
                    planCacheable = false;
                } else if (slot->spanCount == 0u) {
                    if (pendingPlanLifetimeCount < ThreadLocalScratch::TableMemoEntry::kMaxPlanLifetimes) {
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
        if (needsVersionCheck && !isVersionUnchanged()) {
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
    UINT64 localPartialMemoSkips = 0ull;
    UINT syncedCount = 0u;
    bool allPlanStatesAlive = true;
    uint32_t newEventProtectedMask = 0u;
    uint32_t newStreamingMask = 0u;
    uint32_t newRoGuardMask = 0u;
    uint32_t newXmemRoMask = 0u;
    uint32_t newWwGuardMask = 0u;
    uint32_t newGpuWrittenMask = 0u;
    uint32_t newlyRefreshedRoMask = 0u;
    uint32_t tableWwStripeMask = 0u;
    const auto& activeSpans = (hitLayer1Plan && matchedPlanEntry != nullptr)
        ? matchedPlanEntry->planSpans
        : tls.tableSpans;
    const size_t mergedSpanCount = (hitLayer1Plan && matchedPlanEntry != nullptr)
        ? static_cast<size_t>(matchedPlanEntry->planSpanCount)
        : CoalesceBufferSpansInPlace(tls.tableSpans, needsSpanSort);
    const UINT64 preLoopRoFaultLogSeq = roGuard.CurrentFaultLogSeq();
    pc_compat::ScarlettWriteWatchJournal::ScopedDispatchCleanBatch wwBatch(*wwJournal);
    if (!ctx.forceRescan && mergedSpanCount >= 2u) {
        const uint32_t knownRoMask = (hitLayer1Plan && matchedPlanEntry != nullptr)
            ? matchedPlanEntry->roGuardSpanMask
            : 0u;
        PreProbeDispatchWriteWatchSpans(wwBatch, activeSpans, mergedSpanCount, cleanSkipMask, knownRoMask);
    }
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const bool inlineIdx = (idx < ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans);
        const uint32_t bit = inlineIdx ? (uint32_t{1u} << idx) : 0u;
        if (hitLayer1Plan && inlineIdx && (cleanSkipMask & bit) != 0u) {
            newEventProtectedMask |= bit;
            newStreamingMask |= (skippedStreamingMask & bit);
            newRoGuardMask |= (skippedRoGuardMask & bit);
            newXmemRoMask |= (skippedXmemRoMask & bit);
            newWwGuardMask |= (skippedWwGuardMask & bit);
            newGpuWrittenMask |= (skippedGpuWrittenMask & bit);
            ++localPartialMemoSkips;
            continue;
        }
        const auto& merged = activeSpans[idx];
        const UINT64 spanVa = (merged.begin <= UINT64_MAX - merged.baseAddress)
            ? (merged.baseAddress + merged.begin)
            : UINT64_MAX;
        const UINT64 spanLen = merged.end - merged.begin;
        bool spanStreaming = false;
        bool spanRoGuard = false;
        bool spanXmemRoGuard = false;
        uint8_t spanCleanClass = 0u;
        uint32_t spanWwMask = 0u;
        std::shared_ptr<BufferState> spanState;
        const std::shared_ptr<BufferState>* preState =
            (hitLayer1Plan && inlineIdx && planBufferStates[idx] != nullptr)
                ? &planBufferStates[idx]
                : nullptr;
        ++localRefreshSpans;
        // ListRefreshMemo caches only event-protected spans and RefreshUmaBufferRangeInternal
        // already dispatches ctx.onGpuBufferCopy when a DEFAULT-heap copy is recorded.
        const UINT64 tRange0 = profEnabled ? UmaQpcNow() : 0ull;
        const UmaBufferRefreshResult r = RefreshUmaBufferRangeInternal(
            ctx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, spanLen,
            &spanStreaming, &spanRoGuard, &spanWwMask, &spanCleanClass,
            (inlineIdx && preState == nullptr) ? &spanState : nullptr,
            preState,
            &spanXmemRoGuard);
        if (profEnabled) {
            profRangeCallTicks += (UmaQpcNow() - tRange0);
        }
        if (inlineIdx) {
            auto& pr = planSpanPages[idx];
            CanonicalizeTitleRangePages(spanVa, spanLen, pr.firstPage64k, pr.lastPage64k);
            ComputeTitleRangeAltAliasPages(
                spanVa, spanLen, spanStreaming, pr.altFirstPage64k, pr.altLastPage64k);
            if (preState != nullptr) {
                if (!(*preState)->alive.load(std::memory_order_acquire)) {
                    allPlanStatesAlive = false;
                }
            } else if (spanState && spanState->alive.load(std::memory_order_acquire)) {
                planBufferStates[idx] = std::move(spanState);
            } else {
                allPlanStatesAlive = false;
            }
            if (spanStreaming) {
                newStreamingMask |= bit;
            }
            if (spanRoGuard) {
                newRoGuardMask |= bit;
            }
            if (spanXmemRoGuard) {
                newXmemRoMask |= bit;
            }
            if (spanCleanClass >= 2u) {
                newEventProtectedMask |= bit;
                if (spanRoGuard) {
                    newlyRefreshedRoMask |= bit;
                }
                if (spanWwMask != 0u) {
                    newWwGuardMask |= bit;
                    tableWwStripeMask |= spanWwMask;
                }
                if (spanCleanClass == 3u) {
                    newGpuWrittenMask |= bit;
                }
            }
        }
        memoizable = memoizable &&
            (r.status == UmaBufferRefreshStatus::UpToDate || r.DidSync() ||
             r.status == UmaBufferRefreshStatus::SkippedGpuWritten);
        if (r.DidSync()) {
            ++syncedCount;
        }
    }

    if (localPartialMemoSkips != 0ull) {
        g_stats.memoSkips.fetch_add(localPartialMemoSkips, std::memory_order_relaxed);
        g_stats.tablePartialSpanSkips.fetch_add(localPartialMemoSkips, std::memory_order_relaxed);
    }
    if (localRefreshSpans != 0ull) {
        g_stats.tableRefreshSpans.fetch_add(localRefreshSpans, std::memory_order_relaxed);
    }
    if (tableMemoStore != nullptr && fullCopyOk && isVersionUnchanged()) {
        if (newlyRefreshedRoMask != 0u &&
            mergedSpanCount <= ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans) {
            if (hitLayer1Plan && matchedPlanEntry != nullptr && cleanSkipMask != 0u) {
                for (size_t si = 0u; si < mergedSpanCount; ++si) {
                    if ((cleanSkipMask & (uint32_t{1u} << si)) != 0u) {
                        planSpanPages[si] = matchedPlanEntry->spanPages[si];
                    }
                }
            }
            const uint64_t postRoOverlap = roGuard.FaultOverlapMaskSince(
                preLoopRoFaultLogSeq, planSpanPages.data(), mergedSpanCount);
            newEventProtectedMask &= ~(newlyRefreshedRoMask & static_cast<uint32_t>(postRoOverlap));
            const UINT64 postRoDisarmSeq = roDisarmTracker.globalSeq.load(std::memory_order_acquire);
            if (postRoDisarmSeq != curRoDisarmSeq) {
                uint32_t checkMask = static_cast<uint32_t>(newlyRefreshedRoMask & newEventProtectedMask);
                while (checkMask != 0u) {
                    const unsigned si = static_cast<unsigned>(std::countr_zero(checkMask));
                    checkMask &= (checkMask - 1u);
                    const auto& pr = planSpanPages[si];
                    if (roDisarmTracker.HasRangeOverlapSince(
                            curRoDisarmSeq, postRoDisarmSeq, pr.firstPage64k, pr.lastPage64k)) {
                        newEventProtectedMask &= ~(uint32_t{1u} << si);
                    }
                }
            }
        }
        const uint32_t xmemSensitiveMask = (newStreamingMask | newXmemRoMask);
        const bool anyProtXmemGen = ((newEventProtectedMask & xmemSensitiveMask) != 0u);
        const UINT64 storedXmemGen = anyProtXmemGen ? getTableXmemMapGen() : 0ull;
        if (anyProtXmemGen && storedXmemGen == 0ull) {
            newEventProtectedMask &= ~xmemSensitiveMask;
        }
        const bool canStorePlan =
            memoizable &&
            allPlanStatesAlive &&
            mergedSpanCount <= ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans &&
            (hitLayer1Plan ||
             (planCacheable &&
              pendingPlanLifetimeCount <= ThreadLocalScratch::TableMemoEntry::kMaxPlanLifetimes &&
              pendingUnresolvedResCount <= ThreadLocalScratch::TableMemoEntry::kMaxUnresolvedRes));
        if (mergedSpanCount > ThreadLocalScratch::TableMemoEntry::kMaxInlinePlanSpans) {
            g_stats.profTableMemoSpanOvf.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (canStorePlan) {
            const size_t base = tableMemoSet * ThreadLocalScratch::kTableMemoWays;
            size_t targetWay = matchedPlanWay;
            if (!hitLayer1Plan) {
                targetWay = ThreadLocalScratch::kTableMemoWays;
                for (size_t w = 0u; w < ThreadLocalScratch::kTableMemoWays; ++w) {
                    const auto& tm = tableMemoStore->entries[base + w];
                    if (tm.resetEpoch != curEpoch ||
                        tm.bridgeGeneration != bridgeGeneration ||
                        tm.hasResolvedPlan == 0u ||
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
            const uint32_t finalWwMask = ((newEventProtectedMask & newWwGuardMask) != 0u)
                ? (tableWwStripeMask | skippedWwStripeMask)
                : 0u;
            const UINT64 tableWwSum = (finalWwMask != 0u && wwJournal != nullptr)
                ? wwJournal->StripeDirtyEpochSum(finalWwMask)
                : 0ull;
            const bool anyProtRo = ((newEventProtectedMask & newRoGuardMask) != 0u);
            const bool anySkippedProtRo =
                ((cleanSkipMask & newEventProtectedMask & newRoGuardMask) != 0u);
            const UINT64 storedRoFaultLogSeq = anyProtRo
                ? (anySkippedProtRo
                       ? (std::min)(skippedObsRoFaultSeq, preLoopRoFaultLogSeq)
                       : preLoopRoFaultLogSeq)
                : 0ull;
            auto& dst = tableMemoStore->entries[base + targetWay];
            if (!hitLayer1Plan) {
                // Prepare variable-sized storage before publishing the entry.
                // A failed cache allocation cannot fail the actual refresh.
                dst.Invalidate();
                try {
                    dst.planSpans.assign(tls.tableSpans.begin(), tls.tableSpans.end());
                    dst.planLifetimes.assign(pendingPlanLifetimes.begin(),
                        pendingPlanLifetimes.begin() + pendingPlanLifetimeCount);
                    dst.unresolvedRes.assign(pendingUnresolvedRes.begin(),
                        pendingUnresolvedRes.begin() + pendingUnresolvedResCount);
                    dst.spanPages.resize(mergedSpanCount);
                    dst.planBufferStates.resize(mergedSpanCount);
                } catch (...) {
                    dst.Invalidate();
                    return syncedCount;
                }
                dst.resetEpoch = curEpoch;
                dst.bridgeGeneration = bridgeGeneration;
                dst.srvTokenCount = srvTokenCount;
                dst.tokenDigestLo = tokenDigestLo;
                dst.tokenDigestHi = tokenDigestHi;
                dst.hasResolvedPlan = 1u;
                dst.planSpanCount = static_cast<uint8_t>(mergedSpanCount);
                dst.planLifetimeCount = pendingPlanLifetimeCount;
                dst.unresolvedResCount = pendingUnresolvedResCount;
                dst.hasUnresolvedOverflow = pendingUnresolvedOverflow ? uint8_t{1u} : uint8_t{0u};
                for (size_t i = 0u; i < mergedSpanCount; ++i) {
                    dst.spanPages[i] = planSpanPages[i];
                    dst.planBufferStates[i] = planBufferStates[i];
                }
                g_stats.profTableMemoStores.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                // Layer 1 plan hit: avoid redundant weak_ptr refcount churn on skipped
                // spans and skip no-op stores when masks and epochs did not change.
                bool anySpanMetaChanged = false;
                for (size_t i = 0u; i < mergedSpanCount; ++i) {
                    const uint32_t bit = (uint32_t{1u} << i);
                    if ((cleanSkipMask & bit) != 0u) {
                        continue;
                    }
                    if (dst.spanPages[i].firstPage64k != planSpanPages[i].firstPage64k ||
                        dst.spanPages[i].lastPage64k != planSpanPages[i].lastPage64k ||
                        dst.spanPages[i].altFirstPage64k != planSpanPages[i].altFirstPage64k ||
                        dst.spanPages[i].altLastPage64k != planSpanPages[i].altLastPage64k) {
                        dst.spanPages[i] = planSpanPages[i];
                        anySpanMetaChanged = true;
                    }
                    if (dst.planBufferStates[i].owner_before(planBufferStates[i]) ||
                        planBufferStates[i].owner_before(dst.planBufferStates[i])) {
                        dst.planBufferStates[i] = planBufferStates[i];
                        anySpanMetaChanged = true;
                    }
                }
                const bool masksOrEpochsChanged =
                    anySpanMetaChanged ||
                    dst.registryBufferEpoch != curRegistryEpoch ||
                    dst.wwStripeEpochSum != tableWwSum ||
                    dst.wwJournal != wwJournal ||
                    dst.xmemMapGen != storedXmemGen ||
                    dst.wwStripeMask != finalWwMask ||
                    dst.dsGlobalSeq != curDsGlobalSeq ||
                    dst.dsNonStreamSeq != curDsNonStreamSeq ||
                    dst.poolRemapEpoch != curPoolRemapEpoch ||
                    dst.roFaultLogSeq != storedRoFaultLogSeq ||
                    dst.roDisarmSeq != curRoDisarmSeq ||
                    dst.gpuOwnershipEpoch != curGpuOwnershipEpoch ||
                    dst.eventProtectedSpanMask != newEventProtectedMask ||
                    dst.streamingSpanMask != newStreamingMask ||
                    dst.roGuardSpanMask != newRoGuardMask ||
                    dst.xmemRoSpanMask != newXmemRoMask ||
                    dst.wwGuardSpanMask != newWwGuardMask ||
                    dst.gpuWrittenSpanMask != newGpuWrittenMask;
                if (!masksOrEpochsChanged) {
                    return syncedCount;
                }
                g_stats.profTableMemoStores.fetch_add(1ull, std::memory_order_relaxed);
            }
            dst.registryBufferEpoch = curRegistryEpoch;
            dst.wwStripeEpochSum = tableWwSum;
            dst.wwJournal = wwJournal;
            dst.xmemMapGen = storedXmemGen;
            dst.wwStripeMask = finalWwMask;
            dst.dsGlobalSeq = curDsGlobalSeq;
            dst.dsNonStreamSeq = curDsNonStreamSeq;
            dst.poolRemapEpoch = curPoolRemapEpoch;
            dst.roFaultLogSeq = storedRoFaultLogSeq;
            dst.roDisarmSeq = curRoDisarmSeq;
            dst.gpuOwnershipEpoch = curGpuOwnershipEpoch;
            dst.eventProtectedSpanMask = newEventProtectedMask;
            dst.streamingSpanMask = newStreamingMask;
            dst.roGuardSpanMask = newRoGuardMask;
            dst.xmemRoSpanMask = newXmemRoMask;
            dst.wwGuardSpanMask = newWwGuardMask;
            dst.gpuWrittenSpanMask = newGpuWrittenMask;
        } else if (hitLayer1Plan && matchedPlanWay < ThreadLocalScratch::kTableMemoWays) {
            auto& dst = tableMemoStore->entries[
                tableMemoSet * ThreadLocalScratch::kTableMemoWays + matchedPlanWay];
            dst.Invalidate();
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
                if (IsUmaBufferKnownSkipForBindless(res)) {
                    continue;
                }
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
    if (localCtx.listKey == nullptr) {
        localCtx.listKey = ctx.cmdList;
    }
    auto& dsTracker = GetDirectStorageDirtyTracker();
    auto& remapTracker = GetStreamingRemapTracker();
    auto& roDisarmTracker = GetRoDisarmTracker();
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    const UINT64 curResetEpoch = g_resetEpoch.load(std::memory_order_acquire);
    const UINT64 curDsGlobalSeq = dsTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curDsNonStreamSeq = dsTracker.nonStreamingSeq.load(std::memory_order_acquire);
    const UINT64 curPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    const UINT64 curRoDisarmSeq = roDisarmTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curGpuOwnershipEpoch = pc_compat::GpuWrittenResourceTracker::Instance().CpuReclaimEpoch();
    UINT64 cachedXmemMapGen = UINT64_MAX;
    ListRefreshMemo* const memo =
        (!localCtx.forceRescan && localCtx.listKey != nullptr) ? tls.EnsureMemo() : nullptr;
    UINT64 localMemoSkips = 0ull;
    UINT syncedCount = 0u;
    auto& bindlessWwJournal = localCtx.writeWatchJournal
        ? *localCtx.writeWatchJournal
        : pc_compat::ScarlettWriteWatchJournal::SharedInstance();
    pc_compat::ScarlettWriteWatchJournal::ScopedDispatchCleanBatch bindlessWwBatch(bindlessWwJournal);
    if (!localCtx.forceRescan && mergedSpanCount >= 2u) {
        PreProbeDispatchWriteWatchSpans(bindlessWwBatch, tls.tableSpans, mergedSpanCount, 0u, 0u);
    }
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        const UINT64 spanLen = merged.end - merged.begin;
        if (memo != nullptr &&
            memo->Contains(merged.res, merged.baseAddress, merged.begin, spanLen,
                           curResetEpoch, curDsGlobalSeq, curDsNonStreamSeq,
                           curPoolRemapEpoch, cachedXmemMapGen, curRoDisarmSeq,
                           curGpuOwnershipEpoch, roGuard, dsTracker, remapTracker,
                           roDisarmTracker)) {
            ++localMemoSkips;
            continue;
        }
        const UmaBufferRefreshResult r = RefreshUmaBufferRangeInternal(
            localCtx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, spanLen, nullptr, nullptr);
        if (r.DidSync()) {
            ++syncedCount;
        }
    }
    if (localMemoSkips != 0ull) {
        g_stats.calls.fetch_add(localMemoSkips, std::memory_order_relaxed);
        g_stats.memoSkips.fetch_add(localMemoSkips, std::memory_order_relaxed);
    }
    return syncedCount;
}

} // namespace pc_compat::d3d12_internal
