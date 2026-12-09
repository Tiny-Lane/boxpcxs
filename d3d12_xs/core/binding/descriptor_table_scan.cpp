#include "descriptor_table_scan.h"
#include "binding_internal.h"
#include "../../translated/compute_resource_access.h"

#include <algorithm>
#include <cstring>

namespace pc_compat::d3d12_internal::cmdlist_binding_detail {

void ScanDescriptorTableTokensInto(
    UINT64 titleHandle,
    UINT tableCount,
    bool collectViewTokens,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> prefixOut,
    DescriptorTableScan& res) noexcept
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
    constexpr UINT kChunkTokens = 256u;
    constexpr size_t kQwordsPerToken = sizeof(Bridge::CpuMirrorToken) / sizeof(uint64_t);
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));

    const UINT umaCap = UmaTableScanLimit(tableCount);
    UINT64 umaH0 = 0ull;
    UINT64 umaH1 = 0ull;
    InitUmaSrvTokenDigest(umaCap, umaCap, umaH0, umaH1);

    for (UINT offset = 0u; offset < tableCount; offset += (std::min)(kChunkTokens, tableCount - offset)) {
        const UINT chunkCount = (std::min)(kChunkTokens, tableCount - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!binding_detail::CopyTitleTableBytes(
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
            if (anyBits == 0ull) {
                continue;
            }
            res.populatedEnd = slotIdx + 1u;
            if (pc_compat::scarlett_compute::ClassifyTableAliasToken(tok).complete) {
                const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                if (Bridge::IsPendingRawToken(tok)) {
                    res.hasPendingRawToken = true;
                }
                if (kind == Bridge::kCpuMirrorKindLazySrv ||
                    kind == Bridge::kCpuMirrorKindLazyUav) {
                    res.hasLazyToken = true;
                }
                if (kind == Bridge::kCpuMirrorKindCbv && tok.cbv.titleAddr != 0ull) {
                    res.hasCbvToken = true;
                } else if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav) {
                    res.lastUavSlot = slotIdx + 1u;
                    if (collectViewTokens) {
                        res.uavTokens.push_back(tok);
                    }
                } else if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) {
                    res.lastSrvOrLazySrvSlot = slotIdx + 1u;
                    res.lastAnySrvSlot = slotIdx + 1u;
                    if (collectViewTokens) {
                        res.srvTokens.push_back(tok);
                    }
                    if (slotIdx < 128u) {
                        res.umaSrvLastSlot128 = slotIdx + 1u;
                        if (slotIdx < 64u) {
                            res.umaSrvLastSlot64 = slotIdx + 1u;
                        }
                    }
                    // Resolving an unbounded table to a smaller span can expand
                    // the UMA window from 256 to as many as 512 slots.
                    if (slotIdx < kMaxTableScanSlots) {
                        res.umaSrvIndices.push_back(static_cast<uint16_t>(slotIdx));
                        if (slotIdx < umaCap) {
                            AccumulateUmaSrvTokenDigest(slotIdx, tok, umaH0, umaH1);
                            ++res.umaHintSrvCount;
                        }
                    }
                } else if (kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
                    res.hasDeferredUmaTexToken = true;
                    res.lastAnySrvSlot = slotIdx + 1u;
                    if (collectViewTokens) {
                        res.srvTokens.push_back(tok);
                    }
                }
            } else {
                res.hasNonTokenNonZero = true;
            }
        }
    }

    res.valid = true;
    res.viewsCollected = collectViewTokens;
    res.scannedCount = tableCount;
    if (!res.hasNonTokenNonZero) {
        FinalizeUmaSrvTokenDigest(umaH0, umaH1);
        res.umaHintScanLimit = umaCap;
        res.umaHintDigestLo = umaH0;
        res.umaHintDigestHi = umaH1;
    }
}
catch (...) {
    res.ResetPreservingCapacity();
}

DescriptorTableScan ScanDescriptorTableTokens(
    UINT64 titleHandle,
    UINT tableCount,
    bool collectViewTokens,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> prefixOut) noexcept
{
    DescriptorTableScan res{};
    ScanDescriptorTableTokensInto(titleHandle, tableCount, collectViewTokens, prefixOut, res);
    return res;
}

static bool BuildOptTableUmaHint(
    const DescriptorTableScan* scan,
    UINT refreshCount,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    PreScannedTableUmaHint& outHint) noexcept
{
    outHint = {};
    if (!scan || !scan->valid || scan->hasNonTokenNonZero || refreshCount == 0u) {
        return false;
    }
    const UINT scanLimit = UmaTableScanLimit(refreshCount);
    // Same-source proof: the prefix span and this scan must come from the
    // same ScanDescriptorTableTokensInto pass (callers slice the prefix to
    // prefixTokenCount). A mismatched pair falls back to the tables path,
    // which re-reads only the suffix it still needs.
    if (scan->scannedCount < scanLimit || preScannedTokens.size() < scanLimit ||
        scan->prefixTokenCount < scanLimit) {
        return false;
    }
    outHint.scanLimit = scanLimit;
    const std::span<const uint16_t> srvIndices(scan->umaSrvIndices);
    if (scan->umaHintScanLimit == scanLimit) {
        outHint.tokenDigestLo = scan->umaHintDigestLo;
        outHint.tokenDigestHi = scan->umaHintDigestHi;
        outHint.srvTokenIndices = srvIndices.first(scan->umaHintSrvCount);
        return true;
    }
    if (srvIndices.empty()) {
        return true;
    }
    // Different limit than the scan digest: recompute from the same prefix
    // snapshot (no second title read). The limit seed is part of the digest
    // input range, so the scan digest cannot be truncated to this limit.
    UINT64 hLo = 0ull;
    UINT64 hHi = 0ull;
    InitUmaSrvTokenDigest(scanLimit, scanLimit, hLo, hHi);
    UINT count = 0u;
    for (const uint16_t idx : srvIndices) {
        if (idx >= scanLimit) {
            break;
        }
        AccumulateUmaSrvTokenDigest(idx, preScannedTokens[idx], hLo, hHi);
        ++count;
    }
    if (count > 0u) {
        FinalizeUmaSrvTokenDigest(hLo, hHi);
    }
    outHint.tokenDigestLo = hLo;
    outHint.tokenDigestHi = hHi;
    outHint.srvTokenIndices = srvIndices.first(count);
    return true;
}

UINT RefreshScannedTableUmaBuffers(
    const UmaBufferRefreshContext& context,
    const ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT refreshCount,
    const DescriptorTableScan* scan,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const TableResourceAccessSummary* accessSummary,
    const ScarlettDescriptorBridge::DynamicTableLease* lease,
    const ScarlettDescriptorBridge::MirrorMetadataVersion* initialMirrorProof) noexcept
{
    // Reuse only the lease's own immutable publication summary. A mismatched
    // or uncovered pair falls through to the token/hint refresh below.
    if (accessSummary != nullptr && lease != nullptr &&
        lease->ResourceAccessSummary().get() == accessSummary &&
        accessSummary->summaryId != 0ull &&
        !accessSummary->hasUnresolvedBufferSrv &&
        accessSummary->coveredSlotCount >= UmaTableScanLimit(refreshCount)) {
        UINT syncedCount = 0u;
        if (TryRefreshTableUmaBuffersFromSummary(
                context, descriptors, accessSummary, refreshCount, &syncedCount, lease, initialMirrorProof)) {
            return syncedCount;
        }
    }
    PreScannedTableUmaHint hint{};
    const bool hasHint = BuildOptTableUmaHint(scan, refreshCount, preScannedTokens, hint);
    return RefreshTranslatedTableUmaBuffers(
        context, descriptors, titleHandle, refreshCount, preScannedTokens, hasHint ? &hint : nullptr, nullptr, nullptr);
}

UINT ComputeTableUmaBufferRefreshCount(
    const DescriptorTableScan* scan,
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
    const UINT umaWindow = UmaTableScanLimit(scanCount);
    if (umaWindow <= 64u && scan->scannedCount >= umaWindow) {
        if (umaWindow >= scan->umaSrvLastSlot64) {
            return scan->umaSrvLastSlot64;
        }
    } else if (umaWindow <= 128u && scan->scannedCount >= umaWindow) {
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

} // namespace pc_compat::d3d12_internal::cmdlist_binding_detail
