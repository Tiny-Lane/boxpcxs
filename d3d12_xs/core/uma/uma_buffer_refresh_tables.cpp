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
    bool allowMetadataMemo) noexcept
{
    if (!UmaBufferRefreshEnabled() || !descriptors || !ctx.resourceRegistry ||
        !descriptors->CpuCopyMirrorEnabled() || titleHandle < 0x10000ull || tableCount == 0u || ctx.isInPlace) {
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
    UINT copiedCount = static_cast<UINT>((std::min)(preScannedTokens.size(), size_t{scanLimit}));
    const auto* tokens = preScannedTokens.data();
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
    if (copiedCount == 0u) {
        return 0u;
    }

    const bool fullCopyOk = (copiedCount == scanLimit);
    UINT64 tokenDigestLo = 0xCBF29CE484222325ull ^ static_cast<UINT64>(copiedCount);
    UINT64 tokenDigestHi = 0x9E3779B97F4A7C15ull ^ (static_cast<UINT64>(scanLimit) << 16u);
    UINT srvTokenCount = 0u;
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
        const UINT64 w0 = (static_cast<UINT64>(i) << 32u) | static_cast<UINT64>(token.kindAndGen);
        const UINT64 w1 = (static_cast<UINT64>(token.view.recordId) << 32u) | static_cast<UINT64>(token.view.encodedStride);
        tokenDigestLo = (tokenDigestLo ^ w0) * 0x100000001B3ull;
        tokenDigestLo = (tokenDigestLo ^ w1) * 0x100000001B3ull;
        tokenDigestLo = (tokenDigestLo ^ token.view.contentHash) * 0x100000001B3ull;
        tokenDigestLo = (tokenDigestLo ^ token.view.reserved) * 0x100000001B3ull;
        tokenDigestHi = (tokenDigestHi ^ (w1 + 0x9E3779B97F4A7C15ull)) * 0xBF58476D1CE4E5B9ull;
        tokenDigestHi = (tokenDigestHi ^ (token.view.contentHash ^ (w0 >> 17u))) * 0x94D049BB133111EBull;
    }
    if (srvTokenCount == 0u) {
        return 0u;
    }
    tokenDigestLo ^= tokenDigestLo >> 33u;
    tokenDigestLo *= 0xFF51AFD7ED558CCDull;
    tokenDigestLo ^= tokenDigestLo >> 33u;
    tokenDigestHi ^= tokenDigestHi >> 31u;
    tokenDigestHi *= 0xC4CEB9FE1A85EC53ull;
    tokenDigestHi ^= tokenDigestHi >> 31u;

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
        UINT64 byteLen = 0ull;
        UINT64 version = 0ull;
    };
    struct MetadataMemo {
        MetadataVersion version{};
        UINT64 generation = 0ull;
        std::array<CachedSrv, 1024u> entries{};
    };
    static thread_local MetadataMemo metadataMemo;
    const auto readVersion = [&]() noexcept {
        return MetadataVersion{descriptors, ctx.resourceRegistry, descriptors->ReadMirrorMetadataVersion(),
                               ctx.resourceRegistry->MutationEpoch(),
                               g_forgetEpoch.load(std::memory_order_acquire)};
    };
    const MetadataVersion version = readVersion();
    const UINT64 curForgetEpoch = version.forgetEpoch;
    const bool versionQuiescent = allowMetadataMemo && (version.registryEpoch & 1ull) == 0ull;
    if (metadataMemo.version != version) {
        metadataMemo.version = version;
        ++metadataMemo.generation;
    }
    const UINT64 metadataGeneration = metadataMemo.generation;
    auto& dsTracker = GetDirectStorageDirtyTracker();
    auto& remapTracker = GetStreamingRemapTracker();
    const UINT64 curDsGlobalSeq = dsTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curDsNonStreamSeq = dsTracker.nonStreamingSeq.load(std::memory_order_acquire);
    const UINT64 curPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    const UINT64 curRoFaultSeq = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().FaultCount();
    const pc_compat::ScarlettWriteWatchJournal* const wwJournal =
        ctx.writeWatchJournal ? ctx.writeWatchJournal : &pc_compat::ScarlettWriteWatchJournal::SharedInstance();
    size_t tableMemoSet = 0u;
    ThreadLocalScratch::TableMemoStorage* const tableMemoStore =
        (fullCopyOk && versionQuiescent && !ctx.forceRescan && (ctx.listKey != nullptr || ctx.frameKey != 0ull))
            ? tls.EnsureTableMemo()
            : nullptr;
    const UINT64 tableXmemMapGen = tableMemoStore != nullptr ? QueryXMemMappingGenerationFast() : 0ull;
    if (tableMemoStore != nullptr) {
        uint64_t th = tokenDigestLo ^ tokenDigestHi;
        th ^= th >> 33u;
        th *= 0xFF51AFD7ED558CCDull;
        th ^= th >> 33u;
        tableMemoSet = static_cast<size_t>(th) & (ThreadLocalScratch::kTableMemoSets - 1u);
        const size_t base = tableMemoSet * ThreadLocalScratch::kTableMemoWays;
        for (size_t w = 0u; w < ThreadLocalScratch::kTableMemoWays; ++w) {
            auto& tm = tableMemoStore->entries[base + w];
            const UINT64 expectedDsSeq = (tm.anyStreaming != 0u)
                ? curDsGlobalSeq
                : curDsNonStreamSeq;
            // Non-event-protected spans must always reach the range refresh.
            if (tm.resetEpoch == curEpoch &&
                tm.forgetEpoch == curForgetEpoch &&
                tm.directMirrorEpoch == metadataGeneration &&
                tm.allEventProtected != 0u &&
                (tm.anyStreaming == 0u ||
                 (tableXmemMapGen != 0ull && tm.xmemMapGen == tableXmemMapGen)) &&
                (tm.wwStripeMask == 0u ||
                 (tm.wwJournal == wwJournal &&
                  wwJournal->StripeDirtyEpochSum(tm.wwStripeMask) == tm.wwStripeEpochSum)) &&
                tm.srvTokenCount == srvTokenCount &&
                tm.tokenDigestLo == tokenDigestLo &&
                tm.tokenDigestHi == tokenDigestHi &&
                (tm.anyRoGuard == 0u || tm.roFaultSeq == curRoFaultSeq)) {
                const bool dsChanged = (tm.dsSeq != expectedDsSeq);
                const bool remapChanged = (tm.anyStreaming != 0u && tm.poolRemapEpoch != curPoolRemapEpoch);
                if (dsChanged || remapChanged) {
                    if (tm.trackedRangeOverflow != 0u) {
                        continue;
                    }
                    bool overlaps = false;
                    for (uint8_t ri = 0u; ri < tm.trackedRangeCount; ++ri) {
                        const auto& pr = tm.trackedRanges[ri];
                        if (dsChanged) {
                            const bool dsOverlap = (tm.anyStreaming != 0u)
                                ? dsTracker.HasRangeOverlapSince(tm.dsSeq, expectedDsSeq, pr.firstPage, pr.lastPage)
                                : dsTracker.HasNonStreamingRangeOverlapSince(
                                      tm.dsSeq, expectedDsSeq, tm.dsGlobalSeq, pr.firstPage, pr.lastPage);
                            if (dsOverlap) {
                                overlaps = true;
                                break;
                            }
                        }
                        if (remapChanged &&
                            remapTracker.HasRangeOverlapSince(tm.poolRemapEpoch, curPoolRemapEpoch, pr.firstPage, pr.lastPage)) {
                            overlaps = true;
                            break;
                        }
                    }
                    if (overlaps) {
                        continue;
                    }
                    tm.dsSeq = expectedDsSeq;
                    tm.dsGlobalSeq = curDsGlobalSeq;
                    if (remapChanged) {
                        tm.poolRemapEpoch = curPoolRemapEpoch;
                    }
                }
                if (readVersion() != version) {
                    break;
                }
                g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
                g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                return 0u;
            }
        }
    }

    struct TableScratchGuard {
        ThreadLocalScratch& s;
        ~TableScratchGuard() noexcept
        {
            s.tableHeldResources.clear();
            s.tableSpans.clear();
        }
    } scratchGuard{tls};

    tls.tableHeldResources.clear();
    tls.tableSpans.clear();
    const uint32_t mapGen = tls.NextFastResMapGen();
    bool needsSpanSort = false;
    UINT64 localTableBufSrvs = 0ull;
    UINT64 localTableSrvDedup = 0ull;
    bool memoizable = true;
    bool usedCachedMetadata = false;
    std::array<uint16_t, kMaxTableScanSlots> inspectedSrvIndices{};

    try {
        auto accumulateSpan = [&](ThreadLocalScratch::FastResAccumSlot* slot,
                                  ID3D12Resource* resPtr,
                                  UINT64 baseAddr,
                                  UINT64 backingBytesVal,
                                  UINT64 widthVal,
                                  UINT64 byteOffset,
                                  UINT64 byteEnd) {
            if (slot != nullptr) {
                if (slot->spanCount > 0u) {
                    auto& lastSpan = tls.tableSpans[slot->lastSpanIdx];
                    if (byteOffset >= lastSpan.begin && byteEnd <= lastSpan.end) {
                        return;
                    }
                    if (byteOffset <= lastSpan.end && byteEnd >= lastSpan.begin) {
                        lastSpan.begin = (std::min)(lastSpan.begin, byteOffset);
                        lastSpan.end = (std::max)(lastSpan.end, byteEnd);
                        if (lastSpan.begin == 0ull && lastSpan.end >= widthVal) {
                            slot->coversFullBuffer = 1u;
                        }
                        return;
                    }
                    if (slot->firstSpanIdx != slot->lastSpanIdx) {
                        auto& firstSpan = tls.tableSpans[slot->firstSpanIdx];
                        if (byteOffset >= firstSpan.begin && byteEnd <= firstSpan.end) {
                            return;
                        }
                        if (byteOffset <= firstSpan.end && byteEnd >= firstSpan.begin) {
                            firstSpan.begin = (std::min)(firstSpan.begin, byteOffset);
                            firstSpan.end = (std::max)(firstSpan.end, byteEnd);
                            if (firstSpan.begin == 0ull && firstSpan.end >= widthVal) {
                                slot->coversFullBuffer = 1u;
                            }
                            return;
                        }
                    }
                }
                const uint32_t newIdx = static_cast<uint32_t>(tls.tableSpans.size());
                tls.tableSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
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
            tls.tableSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
                resPtr, baseAddr, backingBytesVal, byteOffset, byteEnd});
            needsSpanSort = true;
        };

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
            // AddRef. The thread-local cache itself owns no resource refs.
            const size_t memoIndex = static_cast<size_t>(
                (token.view.contentHash ^ hashKey) * 0x9E3779B97F4A7C15ull >> 54u);
            auto& cached = metadataMemo.entries[memoIndex];
            bool metadataHit = false;
            std::weak_ptr<const void> cacheLifetime;
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            ComPtr<ID3D12Resource> res;
            if (versionQuiescent && cached.version == metadataGeneration &&
                std::memcmp(&cached.token, &token, sizeof(token)) == 0) {
                const auto keep = cached.lifetime.lock();
                if (keep) {
                    res = cached.resource;
                    metadataHit = true;
                    usedCachedMetadata = true;
                }
            }
            if (!metadataHit) {
                const auto inspectStatus = descriptors->InspectCpuMirrorBufferSrvEx(
                    token, srvDesc, res, versionQuiescent ? &cacheLifetime : nullptr);
                if (inspectStatus == Bridge::BufferSrvInspectStatus::UnresolvedLazy) {
                    memoizable = false;
                    continue;
                }
                if (inspectStatus != Bridge::BufferSrvInspectStatus::ResolvedBuffer || !res) {
                    inspectedSrvIndices[bucket] = static_cast<uint16_t>(tls.tableSrvIndices[si] + 1u);
                    continue;
                }
            }
            inspectedSrvIndices[bucket] = static_cast<uint16_t>(tls.tableSrvIndices[si] + 1u);
            ++localTableBufSrvs;

            ID3D12Resource* const rawRes = res.Get();
            bool inserted = false;
            auto* slot = tls.FindOrInsertFastResSlot(rawRes, mapGen, inserted);
            UINT64 baseAddr = 0ull;
            UINT64 backingBytesVal = 0ull;
            UINT64 widthVal = 0ull;
            if (slot != nullptr) {
                if (inserted) {
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                    if (ctx.resourceRegistry->TryPeekByNativeMetadata(rawRes, spanMeta) &&
                        spanMeta.baseAddress != 0ull && spanMeta.backingBytes != 0ull) {
                        slot->baseAddress = spanMeta.baseAddress;
                        slot->backingBytes = spanMeta.backingBytes;
                        slot->width = (spanMeta.desc.Width > 0ull)
                            ? spanMeta.desc.Width
                            : spanMeta.backingBytes;
                        slot->valid = 1u;
                        tls.tableHeldResources.push_back(std::move(res));
                    }
                }
                if (slot->valid == 0u) {
                    // A native resource without published registry metadata
                    // cannot establish that this table is clean across lists.
                    memoizable = false;
                    continue;
                }
                if (slot->coversFullBuffer != 0u) continue;
                baseAddr = slot->baseAddress;
                backingBytesVal = slot->backingBytes;
                widthVal = slot->width;
            } else {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                if (!ctx.resourceRegistry->TryPeekByNativeMetadata(rawRes, spanMeta) ||
                    spanMeta.baseAddress == 0ull || spanMeta.backingBytes == 0ull) {
                    memoizable = false;
                    continue;
                }
                baseAddr = spanMeta.baseAddress;
                backingBytesVal = spanMeta.backingBytes;
                widthVal = (spanMeta.desc.Width > 0ull) ? spanMeta.desc.Width : spanMeta.backingBytes;
                tls.tableHeldResources.push_back(std::move(res));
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
                    cached = {token, std::move(cacheLifetime), rawRes,
                              byteOffset, byteLen, metadataGeneration};
                }
            }
            const UINT64 byteEnd = (byteLen <= UINT64_MAX - byteOffset)
                ? (byteOffset + byteLen)
                : UINT64_MAX;
            accumulateSpan(slot, rawRes, baseAddr, backingBytesVal, widthVal, byteOffset, byteEnd);
        }
    } catch (...) {
        if (localTableBufSrvs != 0ull) {
            g_stats.tableBufferSrvsSeen.fetch_add(localTableBufSrvs, std::memory_order_relaxed);
        }
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        return 0u;
    }
    if (usedCachedMetadata && readVersion() != version) {
        tls.tableHeldResources.clear();
        tls.tableSpans.clear();
        return RefreshTranslatedTableUmaBuffersImpl(ctx, descriptors, titleHandle, tableCount,
                                                   preScannedTokens, false);
    }
    if (localTableBufSrvs != 0ull) {
        g_stats.tableBufferSrvsSeen.fetch_add(localTableBufSrvs, std::memory_order_relaxed);
    }

    if (localTableSrvDedup != 0ull) {
        g_stats.tableSrvDedup.fetch_add(localTableSrvDedup, std::memory_order_relaxed);
    }
    UINT64 localRefreshSpans = 0ull;
    UINT syncedCount = 0u;
    bool anyStreaming = false;
    bool anyRoGuard = false;
    bool allEventProtected = true;
    uint32_t tableWwStripeMask = 0u;
    std::array<ThreadLocalScratch::PageRangePod, ThreadLocalScratch::TableMemoEntry::kMaxTrackedRanges> trackedRanges{};
    uint8_t trackedRangeCount = 0u;
    uint8_t trackedRangeOverflow = 0u;
    const size_t spanCount = tls.tableSpans.size();
    if (needsSpanSort && spanCount > 1u) {
        std::sort(tls.tableSpans.begin(), tls.tableSpans.end(),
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
    // The per-list range memo can cover unmonitored memory. Preserve GPU
    // copy notifications while disabling that shortcut for table scans.
    auto rangeCtx = ctx;
    rangeCtx.listKey = nullptr;
    for (size_t idx = 0u; idx < spanCount; ) {
        ThreadLocalScratch::CoalescedBufferSpan merged = tls.tableSpans[idx++];
        while (idx < spanCount &&
               tls.tableSpans[idx].res == merged.res &&
               tls.tableSpans[idx].begin <= merged.end) {
            if (tls.tableSpans[idx].end > merged.end) {
                merged.end = tls.tableSpans[idx].end;
            }
            ++idx;
        }
        if (merged.end <= merged.begin) {
            continue;
        }
        if (tableMemoStore != nullptr && trackedRangeOverflow == 0u) {
            UINT64 cFirst = 0ull;
            UINT64 cLast = UINT64_MAX;
            const UINT64 spanVa = (merged.begin <= UINT64_MAX - merged.baseAddress)
                ? (merged.baseAddress + merged.begin)
                : UINT64_MAX;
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
        const UmaBufferRefreshResult r = RefreshUmaBufferRangeInternal(
            rangeCtx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin,
            &spanStreaming, &spanRoGuard, &spanWwMask, &spanCleanClass);
        if (r.recordedGpuCopy && ctx.onGpuBufferCopy && ctx.listKey) {
            ctx.onGpuBufferCopy(ctx.listKey, merged.res);
        }
        anyStreaming = anyStreaming || spanStreaming;
        anyRoGuard = anyRoGuard || spanRoGuard;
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
    if (tableMemoStore != nullptr && memoizable && allEventProtected &&
        (!anyRoGuard || pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().FaultCount() == curRoFaultSeq) &&
        readVersion() == version) {
        const size_t base = tableMemoSet * ThreadLocalScratch::kTableMemoWays;
        size_t targetWay = ThreadLocalScratch::kTableMemoWays;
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
        const UINT64 tableWwSum = (tableWwStripeMask != 0u && wwJournal != nullptr)
            ? wwJournal->StripeDirtyEpochSum(tableWwStripeMask)
            : 0ull;
        tableMemoStore->entries[base + targetWay] = ThreadLocalScratch::TableMemoEntry{
            curEpoch,
            curForgetEpoch,
            metadataGeneration,
            ctx.listKey,
            ctx.listGeneration,
            tableWwSum,
            wwJournal,
            tableXmemMapGen,
            tableWwStripeMask,
            srvTokenCount,
            tokenDigestLo,
            tokenDigestHi,
            anyStreaming ? curDsGlobalSeq : curDsNonStreamSeq,
            curDsGlobalSeq,
            curPoolRemapEpoch,
            curRoFaultSeq,
            anyStreaming ? uint8_t{1u} : uint8_t{0u},
            anyRoGuard ? uint8_t{1u} : uint8_t{0u},
            allEventProtected ? uint8_t{1u} : uint8_t{0u},
            trackedRangeCount,
            trackedRangeOverflow,
            trackedRanges};
    }

    return syncedCount;
}

UINT RefreshTranslatedTableUmaBuffers(
    const UmaBufferRefreshContext& ctx,
    const ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens) noexcept
{
    return RefreshTranslatedTableUmaBuffersImpl(ctx, descriptors, titleHandle, tableCount,
                                               preScannedTokens, true);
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
            if (slot != nullptr) {
                if (slot->spanCount > 0u) {
                    auto& lastSpan = tls.tableSpans[slot->lastSpanIdx];
                    if (byteOffset >= lastSpan.begin && byteEnd <= lastSpan.end) {
                        continue;
                    }
                    if (byteOffset <= lastSpan.end && byteEnd >= lastSpan.begin) {
                        lastSpan.begin = (std::min)(lastSpan.begin, byteOffset);
                        lastSpan.end = (std::max)(lastSpan.end, byteEnd);
                        if (lastSpan.begin == 0ull && lastSpan.end >= curWidth) {
                            slot->coversFullBuffer = 1u;
                        }
                        continue;
                    }
                    if (slot->firstSpanIdx != slot->lastSpanIdx) {
                        auto& firstSpan = tls.tableSpans[slot->firstSpanIdx];
                        if (byteOffset >= firstSpan.begin && byteEnd <= firstSpan.end) {
                            continue;
                        }
                        if (byteOffset <= firstSpan.end && byteEnd >= firstSpan.begin) {
                            firstSpan.begin = (std::min)(firstSpan.begin, byteOffset);
                            firstSpan.end = (std::max)(firstSpan.end, byteEnd);
                            if (firstSpan.begin == 0ull && firstSpan.end >= curWidth) {
                                slot->coversFullBuffer = 1u;
                            }
                            continue;
                        }
                    }
                }
                const uint32_t newIdx = static_cast<uint32_t>(tls.tableSpans.size());
                tls.tableSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
                    res, curBase, curBacking, byteOffset, byteEnd});
                if (slot->spanCount == 0u) {
                    slot->firstSpanIdx = newIdx;
                } else {
                    needsSpanSort = true;
                }
                slot->lastSpanIdx = newIdx;
                ++slot->spanCount;
                if (byteOffset == 0ull && byteEnd >= curWidth) {
                    slot->coversFullBuffer = 1u;
                }
                continue;
            }
            tls.tableSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
                res, curBase, curBacking, byteOffset, byteEnd});
            needsSpanSort = true;
        }
    } catch (...) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        return 0u;
    }

    const size_t spanCount = tls.tableSpans.size();
    if (needsSpanSort && spanCount > 1u) {
        std::sort(tls.tableSpans.begin(), tls.tableSpans.end(),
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
    UmaBufferRefreshContext localCtx = ctx;
    if (localCtx.frameKey == 0ull && frameKey != 0ull) {
        localCtx.frameKey = frameKey;
    }
    UINT syncedCount = 0u;
    for (size_t idx = 0u; idx < spanCount; ) {
        ThreadLocalScratch::CoalescedBufferSpan merged = tls.tableSpans[idx++];
        while (idx < spanCount &&
               tls.tableSpans[idx].res == merged.res &&
               tls.tableSpans[idx].begin <= merged.end) {
            if (tls.tableSpans[idx].end > merged.end) {
                merged.end = tls.tableSpans[idx].end;
            }
            ++idx;
        }
        if (merged.end <= merged.begin) {
            continue;
        }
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
