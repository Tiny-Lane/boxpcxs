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
        std::sort(
            spans.begin(), spans.end(),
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
    if (preScannedHint != nullptr && preScannedHint->valid && preScannedHint->srvTokenCount == 0u) {
        return 0u;
    }
    EnsureDirectStorageNotifyConnected();
    const bool profEnabled = IsUmaPhaseProfileEnabled();
    const UINT64 profTblStart = profEnabled ? UmaQpcNow() : 0ull;
    g_stats.tableScans.fetch_add(1ull, std::memory_order_relaxed);

    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const UINT scanLimit = (tableCount > kGlobalBindlessTableThreshold)
        ? kGlobalBindlessFallbackScanSlots
        : (std::min)(tableCount, kMaxTableScanSlots);
    ThreadLocalScratch* const tlsPtr = TryGetTlsScratch();
    if (!tlsPtr) {
        return 0u;
    }
    auto& tls = *tlsPtr;

    // Step 1: Snapshot tokens (prefer caller-supplied preScannedTokens prefix).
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

    // Step 2: Check lean 64-entry per-thread SimpleTableCache (keyed by tokens + bridge + registry epoch).
    struct BridgeEpochTracker {
        const Bridge* bridge = nullptr;
        const ScarlettResourceAddressRegistry* registry = nullptr;
        Bridge::MirrorMetadataVersion mirror{};
        std::weak_ptr<const ScarlettResourceAddressRegistry> registryLifetime;
        UINT64 bridgeGen = 0ull;
    };
    static thread_local BridgeEpochTracker s_bridgeTracker{};
    const auto curMirrorVer = descriptors->ReadMirrorMetadataVersion();
    const UINT64 curRegistryEpoch = ctx.resourceRegistry->BufferMutationEpoch();
    const bool versionQuiescent = ((curRegistryEpoch & 1ull) == 0ull);
    if (s_bridgeTracker.bridge != descriptors ||
        s_bridgeTracker.registry != ctx.resourceRegistry ||
        s_bridgeTracker.mirror != curMirrorVer ||
        s_bridgeTracker.registryLifetime.expired()) {
        s_bridgeTracker.bridge = descriptors;
        s_bridgeTracker.registry = ctx.resourceRegistry;
        s_bridgeTracker.mirror = curMirrorVer;
        s_bridgeTracker.registryLifetime = ctx.resourceRegistry->weak_from_this();
        ++s_bridgeTracker.bridgeGen;
    }
    const UINT64 curBridgeGen = s_bridgeTracker.bridgeGen;
    const UINT64 curResetEpoch = g_resetEpoch.load(std::memory_order_acquire);

    uint64_t cacheHash = tokenDigestLo ^ tokenDigestHi ^ (titleHandle >> 4u) ^ static_cast<uint64_t>(scanLimit);
    cacheHash ^= cacheHash >> 33u;
    cacheHash *= 0xFF51AFD7ED558CCDull;
    cacheHash ^= cacheHash >> 33u;
    const size_t cacheSetBase =
        (static_cast<size_t>(cacheHash) & (ThreadLocalScratch::kSimpleTableCacheSets - 1u)) *
        ThreadLocalScratch::kSimpleTableCacheWays;

    if (!ctx.forceRescan && versionQuiescent) {
        size_t hitWay = ThreadLocalScratch::kSimpleTableCacheWays;
        for (size_t way = 0u; way < ThreadLocalScratch::kSimpleTableCacheWays; ++way) {
            const auto& cand = tls.tableCache[cacheSetBase + way];
            if (cand.valid &&
                cand.resetEpoch == curResetEpoch &&
                cand.titleHandle == titleHandle &&
                cand.scanLimit == scanLimit &&
                cand.srvTokenCount == srvTokenCount &&
                cand.tokenDigestLo == tokenDigestLo &&
                cand.tokenDigestHi == tokenDigestHi &&
                cand.bridgeGeneration == curBridgeGen &&
                cand.registryMutationEpoch == curRegistryEpoch) {
                hitWay = way;
                break;
            }
        }
        if (hitWay < ThreadLocalScratch::kSimpleTableCacheWays) {
            if (hitWay != 0u) {
                std::swap(tls.tableCache[cacheSetBase], tls.tableCache[cacheSetBase + hitWay]);
            }
            auto& cacheEntry = tls.tableCache[cacheSetBase];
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
                descriptors->ReadMirrorMetadataVersion() == curMirrorVer &&
                ctx.resourceRegistry->BufferMutationEpoch() == curRegistryEpoch) {
                g_stats.tableMemoHits.fetch_add(1ull, std::memory_order_relaxed);
                if (profEnabled) {
                    g_stats.profTblScanTicks.fetch_add(UmaQpcNow() - profTblStart, std::memory_order_relaxed);
                }
                UINT syncedCount = 0u;
                for (const auto& sp : cacheEntry.spans) {
                    const auto r = RefreshUmaBufferRange(
                        ctx, sp.res, sp.baseAddress, sp.backingBytes, sp.begin, sp.end - sp.begin);
                    if (r.DidSync()) {
                        ++syncedCount;
                    }
                }
                return syncedCount;
            }
            cacheEntry.valid = false;
        }
    }

    // Step 3: Cache miss -> resolve buffer SRVs & coalesce spans.
    if (!srvIndicesPopulated) {
        if (!ensureTokensCopied()) {
            return 0u;
        }
        fullCopyOk = (copiedCount == scanLimit);
        bool usedHintIndices = false;
        if (preScannedHint != nullptr && preScannedHint->srvTokenIndices.size() == srvTokenCount) {
            usedHintIndices = true;
            for (UINT si = 0u; si < srvTokenCount; ++si) {
                const uint16_t idx = preScannedHint->srvTokenIndices[si];
                if (idx >= copiedCount) {
                    usedHintIndices = false;
                    break;
                }
                tls.tableSrvIndices[si] = idx;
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
        }
    }

    tls.tableSpans.clear();
    tls.tableHeldResources.clear();
    tls.tablePlanLifetimes.clear();
    struct TableMissScratchGuard {
        ThreadLocalScratch& s;
        ~TableMissScratchGuard() noexcept
        {
            s.tableHeldResources.clear();
            s.tablePlanLifetimes.clear();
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
    bool cacheable = versionQuiescent && fullCopyOk && !ctx.forceRescan;
    UINT64 localBufSrvs = 0ull;
    UINT64 localDedup = 0ull;

    try {
        for (UINT si = 0u; si < srvTokenCount; ++si) {
            const uint16_t tokIdx = tls.tableSrvIndices[si];
            const auto& token = tokens[tokIdx];
            size_t bucket = 0u;
            if (useDedup) {
                const bool isPending = Bridge::IsPendingRawToken(token);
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

            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            ComPtr<ID3D12Resource> res;
            std::weak_ptr<const void> lifetime;
            const auto inspectStatus = descriptors->InspectCpuMirrorBufferSrvEx(
                token, srvDesc, res, cacheable ? &lifetime : nullptr);
            if (inspectStatus == Bridge::BufferSrvInspectStatus::UnresolvedLazy) {
                cacheable = false;
                continue;
            }
            if (inspectStatus != Bridge::BufferSrvInspectStatus::ResolvedBuffer || !res) {
                if (useDedup) {
                    tls.inspectedSrvGen[bucket] = dedupGen;
                    tls.inspectedSrvIndices[bucket] = static_cast<uint16_t>(tokIdx + 1u);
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
            auto* slot = tls.FindOrInsertFastResSlot(rawRes, mapGen, inserted);
            UINT64 baseAddr = 0ull;
            UINT64 backingBytesVal = 0ull;
            UINT64 widthVal = 0ull;
            if (slot != nullptr && !inserted) {
                if (slot->coversFullBuffer != 0u) {
                    continue;
                }
                baseAddr = slot->baseAddress;
                backingBytesVal = slot->backingBytes;
                widthVal = slot->width;
            } else {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                const bool found = ctx.resourceRegistry->TryPeekByNativeMetadata(rawRes, spanMeta) &&
                                   spanMeta.baseAddress != 0ull && spanMeta.backingBytes != 0ull;
                if (found) {
                    baseAddr = spanMeta.baseAddress;
                    backingBytesVal = spanMeta.backingBytes;
                    widthVal = (spanMeta.desc.Width > 0ull) ? spanMeta.desc.Width : spanMeta.backingBytes;
                    heldResources.push_back(std::move(res));
                }
                if (slot != nullptr) {
                    slot->baseAddress = baseAddr;
                    slot->backingBytes = backingBytesVal;
                    slot->width = widthVal;
                    slot->valid = found ? uint8_t{1u} : uint8_t{0u};
                    slot->registryMiss = !found;
                }
            }
            if (baseAddr == 0ull) {
                if (cacheable && !lifetime.expired()) {
                    planLifetimes.push_back(std::move(lifetime));
                } else {
                    cacheable = false;
                }
                continue;
            }

            UINT64 byteOffset = 0ull;
            UINT64 byteLen = 0ull;
            if (!ComputeBufferSrvByteRange(srvDesc, widthVal, byteOffset, byteLen)) {
                continue;
            }
            if (cacheable) {
                if (!lifetime.expired()) {
                    planLifetimes.push_back(std::move(lifetime));
                } else {
                    cacheable = false;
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
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        cacheable = false;
    }

    if (localBufSrvs != 0ull) {
        g_stats.tableBufferSrvsSeen.fetch_add(localBufSrvs, std::memory_order_relaxed);
    }
    if (localDedup != 0ull) {
        g_stats.tableSrvDedup.fetch_add(localDedup, std::memory_order_relaxed);
    }

    const size_t mergedSpanCount = CoalesceBufferSpansInPlace(tls.tableSpans, needsSpanSort);
    if (mergedSpanCount != 0u) {
        g_stats.tableRefreshSpans.fetch_add(static_cast<UINT64>(mergedSpanCount), std::memory_order_relaxed);
    }

    if (cacheable &&
        descriptors->ReadMirrorMetadataVersion() == curMirrorVer &&
        ctx.resourceRegistry->BufferMutationEpoch() == curRegistryEpoch) {
        uint64_t finalHash = tokenDigestLo ^ tokenDigestHi ^ (titleHandle >> 4u) ^ static_cast<uint64_t>(scanLimit);
        finalHash ^= finalHash >> 33u;
        finalHash *= 0xFF51AFD7ED558CCDull;
        finalHash ^= finalHash >> 33u;
        const size_t dstSetBase =
            (static_cast<size_t>(finalHash) & (ThreadLocalScratch::kSimpleTableCacheSets - 1u)) *
            ThreadLocalScratch::kSimpleTableCacheWays;
        // LRU insert into way 0 (shifting previous MRU way 0 into way 1).
        if (tls.tableCache[dstSetBase].valid) {
            std::swap(tls.tableCache[dstSetBase], tls.tableCache[dstSetBase + 1u]);
        }
        auto& dstEntry = tls.tableCache[dstSetBase];
        try {
            dstEntry.spans = tls.tableSpans;
            dstEntry.lifetimes = planLifetimes;
            dstEntry.resetEpoch = curResetEpoch;
            dstEntry.titleHandle = titleHandle;
            dstEntry.scanLimit = scanLimit;
            dstEntry.srvTokenCount = srvTokenCount;
            dstEntry.tokenDigestLo = tokenDigestLo;
            dstEntry.tokenDigestHi = tokenDigestHi;
            dstEntry.bridgeGeneration = curBridgeGen;
            dstEntry.registryMutationEpoch = curRegistryEpoch;
            dstEntry.valid = true;
        } catch (...) {
            dstEntry.valid = false;
        }
    }

    if (profEnabled) {
        g_stats.profTblScanTicks.fetch_add(UmaQpcNow() - profTblStart, std::memory_order_relaxed);
    }

    UINT syncedCount = 0u;
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        const auto r = RefreshUmaBufferRange(
            ctx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin);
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
    UINT syncedCount = 0u;
    for (size_t idx = 0u; idx < mergedSpanCount; ++idx) {
        const auto& merged = tls.tableSpans[idx];
        const UmaBufferRefreshResult r = RefreshUmaBufferRange(
            localCtx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin);
        if (r.DidSync()) {
            ++syncedCount;
        }
    }
    return syncedCount;
}

} // namespace pc_compat::d3d12_internal
