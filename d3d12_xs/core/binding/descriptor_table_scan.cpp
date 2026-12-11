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
                    if (slotIdx < res.prefixTokenCount && slotIdx < kTableScanBatchSlots) {
                        res.umaSrvIndices.push_back(static_cast<uint16_t>(slotIdx));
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
    // Same-source proof: the prefix span and this scan must come from the
    // same ScanDescriptorTableTokensInto pass (callers slice the prefix to
    // prefixTokenCount). The remainder of a wide table still needs scanning.
    const auto coveredSlots = (std::min)({size_t{refreshCount}, size_t{scan->prefixTokenCount},
        preScannedTokens.size(), size_t{kTableScanBatchSlots}});
    if (coveredSlots == 0u) {
        return false;
    }
    outHint.coveredSlots = static_cast<UINT>(coveredSlots);
    const std::span<const uint16_t> srvIndices(scan->umaSrvIndices);
    // A narrower snapshot only needs the corresponding prefix of sorted indices.
    const auto end = std::lower_bound(srvIndices.begin(), srvIndices.end(), coveredSlots);
    outHint.srvTokenIndices = srvIndices.first(static_cast<size_t>(end - srvIndices.begin()));
    return true;
}

HRESULT RefreshScannedTableUmaBuffers(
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
    // Reuse only the lease's own immutable publication summary. Let
    // TryRefreshTableUmaBuffersFromSummary attribute invalid/unresolved/short
    // fallbacks before falling through to the token/hint refresh below.
    if (accessSummary != nullptr && lease != nullptr &&
        lease->ResourceAccessSummary().get() == accessSummary) {
        const HRESULT hr = TryRefreshTableUmaBuffersFromSummary(
            context, descriptors, accessSummary, refreshCount, nullptr, lease, 0u, titleHandle, initialMirrorProof);
        if (hr != S_FALSE) return hr;
    }
    PreScannedTableUmaHint hint{};
    const bool hasHint = BuildOptTableUmaHint(scan, refreshCount, preScannedTokens, hint);
    (void)RefreshTranslatedTableUmaBuffers(
        context, descriptors, titleHandle, refreshCount, preScannedTokens, hasHint ? &hint : nullptr);
    return S_OK;
}

UINT ComputeTableUmaBufferRefreshCount(
    const DescriptorTableScan* scan,
    UINT resolvedCount) noexcept
{
    if (!scan || !scan->valid || scan->scannedCount < resolvedCount || scan->hasNonTokenNonZero) {
        // A partial or opaque scan has no proof about the omitted suffix.
        return resolvedCount;
    }
    if (scan->lastSrvOrLazySrvSlot <= resolvedCount) {
        return scan->lastSrvOrLazySrvSlot;
    }
    if (resolvedCount <= scan->prefixTokenCount && resolvedCount <= kTableScanBatchSlots) {
        // A narrower resolved range can exclude the last classified SRV.
        const auto end = std::lower_bound(
            scan->umaSrvIndices.begin(), scan->umaSrvIndices.end(), resolvedCount);
        return end == scan->umaSrvIndices.begin() ? 0u : static_cast<UINT>(*(end - 1)) + 1u;
    }
    return resolvedCount;
}

} // namespace pc_compat::d3d12_internal::cmdlist_binding_detail
