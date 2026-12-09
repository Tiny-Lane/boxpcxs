#pragma once

#include "../uma/uma_buffer_refresh.h"

#include <cstdint>
#include <span>
#include <vector>

namespace pc_compat::d3d12_internal::cmdlist_binding_detail {

struct DescriptorTableScan {
    bool valid = false;
    bool viewsCollected = false;
    bool hasCbvToken = false;
    bool hasLazyToken = false;
    bool hasPendingRawToken = false;
    bool hasDeferredUmaTexToken = false;
    bool hasNonTokenNonZero = false;
    UINT scannedCount = 0u;
    UINT populatedEnd = 0u;
    UINT prefixTokenCount = 0u;
    UINT lastSrvOrLazySrvSlot = 0u;
    UINT lastAnySrvSlot = 0u;
    UINT lastUavSlot = 0u;
    UINT umaSrvLastSlot64 = 0u;
    UINT umaSrvLastSlot128 = 0u;
    UINT umaHintScanLimit = 0u;
    UINT umaHintSrvCount = 0u;
    uint64_t umaHintDigestLo = 0ull;
    uint64_t umaHintDigestHi = 0ull;
    std::vector<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> uavTokens;
    std::vector<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> srvTokens;
    std::vector<uint16_t> umaSrvIndices;

    // Resolving a table can replace lazy or deferred descriptors in the guest mirror.
    bool NeedsPostResolveScan() const noexcept
    {
        return hasLazyToken || hasPendingRawToken || hasDeferredUmaTexToken || hasNonTokenNonZero;
    }

    void ResetPreservingCapacity() noexcept
    {
        valid = false;
        viewsCollected = false;
        hasCbvToken = false;
        hasLazyToken = false;
        hasPendingRawToken = false;
        hasDeferredUmaTexToken = false;
        hasNonTokenNonZero = false;
        scannedCount = 0u;
        populatedEnd = 0u;
        prefixTokenCount = 0u;
        lastSrvOrLazySrvSlot = 0u;
        lastAnySrvSlot = 0u;
        lastUavSlot = 0u;
        umaSrvLastSlot64 = 0u;
        umaSrvLastSlot128 = 0u;
        umaHintScanLimit = 0u;
        umaHintSrvCount = 0u;
        umaHintDigestLo = 0ull;
        umaHintDigestHi = 0ull;
        uavTokens.clear();
        srvTokens.clear();
        umaSrvIndices.clear();
    }
};

void ScanDescriptorTableTokensInto(
    UINT64 titleHandle,
    UINT tableCount,
    bool collectViewTokens,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> prefixOut,
    DescriptorTableScan& outScan) noexcept;

DescriptorTableScan ScanDescriptorTableTokens(
    UINT64 titleHandle,
    UINT tableCount,
    bool collectViewTokens = true,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> prefixOut = {}) noexcept;

// Compute the narrowed slot span that RefreshTranslatedTableUmaBuffers needs to
// inspect using a prior table scan. Returns 0 when the scan proves no SRV or
// LazySrv tokens exist in the UMA refresh window.
UINT ComputeTableUmaBufferRefreshCount(
    const DescriptorTableScan* scan,
    UINT resolvedCount) noexcept;

// Consume the bound span of an existing table scan, falling back to the token
// prefix if that scan cannot describe the full refresh window.
// When accessSummary is supplied and valid, uses O(1) P02 summary dedup + direct
// bufferEntries consumption before falling back to token scanning.
UINT RefreshScannedTableUmaBuffers(
    const UmaBufferRefreshContext& context,
    const ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT refreshCount,
    const DescriptorTableScan* scan,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const TableResourceAccessSummary* accessSummary = nullptr,
    const ScarlettDescriptorBridge::DynamicTableLease* lease = nullptr,
    const ScarlettDescriptorBridge::MirrorMetadataVersion* initialMirrorProof = nullptr) noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist_binding_detail
