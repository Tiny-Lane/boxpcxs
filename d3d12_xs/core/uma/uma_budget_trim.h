#pragma once

#include "uma_sync_shared.h"

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {

void NoteTextureTrueUsed(const ID3D12Resource* res, UINT64 frame) noexcept;
bool IsTextureTrueWithinAge(
    const ID3D12Resource* res,
    UINT64 curFrame,
    UINT64 maxAgeFrames) noexcept;
UINT64 QueryTextureLastUsedFrame(
    const ID3D12Resource* res,
    UINT64 curFrameHint = 0ull) noexcept;

struct BindlessSlotLruSnapshot {
    UINT64 trackedSlots = 0ull;
    UINT64 sampleHits = 0ull;
    UINT64 coldEvictions = 0ull;
    UINT64 coldEvictedBytes = 0ull;
    UINT64 lazyRematerializations = 0ull;
    UINT64 activeEvictedSlots = 0ull;
};

struct BindlessColdEvictionCandidate {
    UINT64 slotKey = 0ull;
    ID3D12Resource* resource = nullptr;
    UINT64 estimatedBytes = 0ull;
    UINT64 lastSampledFrame = 0ull;
    UINT64 ageFrames = 0ull;
};

// Lightweight bindless/SRV descriptor-slot LRU frame-stamp feedback helpers.
// Safe to call from any recording thread; hot same-frame hits are lock-free.
void NoteBindlessSlotSampled(
    UINT64 slotKey,
    ID3D12Resource* resource,
    UINT64 frame,
    UINT64 estimatedBytes = 0ull) noexcept;
bool IsBindlessSlotEvictedForLazyRemat(UINT64 slotKey) noexcept;
void MarkBindlessSlotEvictedForLazyRemat(UINT64 slotKey) noexcept;
size_t MarkBindlessResourceEvictedForLazyRemat(const ID3D12Resource* resource) noexcept;
size_t EvictColdBindlessSlots(
    UINT64 curFrame,
    UINT64 minAgeFrames,
    UINT64 hotProtectFrames,
    size_t maxCandidates,
    std::vector<BindlessColdEvictionCandidate>* outEvicted = nullptr) noexcept;
BindlessSlotLruSnapshot SnapshotBindlessLruStats() noexcept;

UmaUpgradeState* GetUmaUpgradeState(const std::shared_ptr<ActivePassSharedState>& shared) noexcept;

void MaybeRunSmoothVramMaintenance(
    ScarlettCommandList* self,
    UmaUpgradeState* upgrades,
    UINT64 curFrameIndex) noexcept;

struct UmaMemoryDomainSummary {
    UINT64 gpuPrivBytes = 0ull;
    UINT64 cpuPrivBytes = 0ull;
    UINT64 sharedUmaBytes = 0ull;
    pc_compat::MemoryPressure pressure = pc_compat::MemoryPressure::None;
    UINT64 wwSkip = 0ull;
    UINT64 wwDirty = 0ull;
    UINT64 gpuOnlySkip = 0ull;
    UINT64 roGuardCleanSkip = 0ull;
    UINT64 roGuardFaults = 0ull;
    bool hasDomains = false;
};

pc_compat::ScarlettMemoryDomains* GetOrInitMemoryDomains(
    UmaUpgradeState* state,
    ID3D12Device* device) noexcept;

pc_compat::ScarlettMemoryDomains* GetOrInitMemoryDomainsFromList(
    UmaUpgradeState* state,
    ID3D12GraphicsCommandList* desktopList) noexcept;

pc_compat::ScarlettMemoryDomains* GetOrInitMemoryDomainsFromResource(
    UmaUpgradeState* state,
    ID3D12Resource* res) noexcept;

void NoteUmaDomainAllocationHint(
    UmaUpgradeState* state,
    pc_compat::MemoryDomain domain,
    UINT64 liveBytes) noexcept;

void RefreshUmaMemoryDomains(
    ScarlettCommandList* self,
    UmaUpgradeState* upgrades,
    UINT64 curFrameIndex) noexcept;

UmaMemoryDomainSummary SnapshotUmaMemoryDomainSummary() noexcept;

pc_compat::ScarlettWriteWatchJournal* GetOrInitWriteWatchJournal(
    UmaUpgradeState* state) noexcept;

enum class UmaWriteWatchQueryResult : uint8_t {
    Unavailable = 0u,
    Unchanged = 1u,
    Dirty = 2u,
};

bool SampleUmaWriteWatchEpoch(
    UmaUpgradeState* state,
    const void* cpuAddr,
    SIZE_T bytes,
    UINT64& outObservedEpoch) noexcept;

UmaWriteWatchQueryResult QueryUmaWriteWatchStatus(
    UmaUpgradeState* state,
    const void* cpuAddr,
    SIZE_T bytes,
    UINT64 prevEpoch,
    UINT64& outObservedEpoch) noexcept;

bool QueryUmaWriteWatchUnchanged(
    UmaUpgradeState* state,
    const void* cpuAddr,
    SIZE_T bytes,
    UINT64 prevEpoch,
    UINT64& outObservedEpoch) noexcept;

void UpdateUploadedL2WriteWatch(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 cpuBase,
    UINT64 bytes,
    UINT64 xmemMapGen,
    UINT64 observedEpoch) noexcept;

void ClearUploadedL2WriteWatch(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch) noexcept;

std::atomic<UINT64>& GlobalTargetedInvalidationGeneration() noexcept;

bool IsTlsEntryTargetedStale(
    ID3D12Resource* tex,
    UINT64 cachedTargetedGen,
    UINT64 curTargetedGen) noexcept;

void QueryTargetedDirtyState(
    ID3D12Resource* tex,
    UINT64& outInvalidatedGen,
    UINT64& outPriorityGen) noexcept;

void ConsumeTargetedPriority(ID3D12Resource* tex, UINT64 expectedPriorityGen) noexcept;

bool HasProbeBudget(
    const std::atomic<UINT64>& packedBudget,
    UINT64 curFrame,
    UINT limit,
    bool rejectOlderFrame) noexcept;

bool TryConsumeProbeBudget(
    std::atomic<UINT64>& packedBudget,
    UINT64 curFrame,
    UINT limit,
    bool rejectOlderFrame) noexcept;

void EnsureUploadedL2Capacity(
    UmaUpgradeState::UploadedL2Shard& shard,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch) noexcept;

bool LookupUploadedL2Entry(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UmaUpgradeState::UploadedL2Entry& outEntry) noexcept;

void StoreUploadedL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT mip,
    UINT count,
    UINT usableMipCount = 0u) noexcept;

void StoreNonUmaL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrameIndex) noexcept;

void RecordNewTextureBudgetDeferred(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrameIndex) noexcept;

bool TryClaimAsyncInFlightL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrameIndex) noexcept;

bool AllowInlineTextureUpload(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 evictionEpoch) noexcept;

void SetAsyncInFlightFenceL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 fenceValue) noexcept;

void ClearAsyncInFlightL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 expectedEvictionEpoch) noexcept;

bool IsUploadByteBudgetExhausted(
    const UmaUpgradeState* state,
    UINT64 curFrameIndex,
    UINT64 maxUploadBytesPerFrame) noexcept;

void RefundUploadByteBudget(
    UmaUpgradeState* state,
    UINT64 curFrameIndex,
    UINT64 refundBytes) noexcept;

bool TrimMipRangeToBudget(
    UINT mipStart,
    UINT mipCount,
    const UINT64* prefixBytes,
    size_t prefixLen,
    UINT64 remainingBytes,
    bool hasExisting,
    UINT existingMip,
    UINT& outTrimStart,
    UINT& outTrimCount,
    UINT64& outTrimBytes,
    bool isLowerMipFill = false) noexcept;

bool TryReserveUploadByteBudget(
    UmaUpgradeState* state,
    UINT64 curFrameIndex,
    UINT64 maxUploadBytesPerFrame,
    UINT mipStart,
    UINT mipCount,
    const UINT64* prefixBytes,
    size_t prefixLen,
    bool hasExisting,
    UINT existingMip,
    bool isLowerMipFill,
    UINT64 requestedBytes,
    UINT& outMipStart,
    UINT& outMipCount,
    UINT64& outReservedBytes,
    bool& outWasBudgetTrimmed) noexcept;

UINT64 GetBatchUmaFrameTimeBudgetUs(bool isWarmupFrame, bool hasHighEnvUploadOverride) noexcept;
UINT64 QueryUploadTimeBudgetUs(const UmaUpgradeState* state, UINT64 curFrameIndex) noexcept;
void AddUploadTimeBudgetUs(UmaUpgradeState* state, UINT64 curFrameIndex, UINT64 deltaUs) noexcept;
UINT64 AddUploadTimeBudgetSpanQpc(
    UmaUpgradeState* state,
    UINT64 curFrameIndex,
    UINT64 startQpc,
    UINT64 endQpc) noexcept;

bool IsTailMipBudgetExhausted(
    const UmaUpgradeState* upgrades,
    UINT64 curFrameIndex,
    bool prioritizeCutout) noexcept;

bool TryReserveTailMipBudget(
    UmaUpgradeState* upgrades,
    UINT64 curFrameIndex,
    UINT64 tailBytes,
    bool prioritizeCutout) noexcept;

void RefundTailMipBudget(
    UmaUpgradeState* upgrades,
    UINT64 curFrameIndex,
    UINT64 tailBytes,
    bool refundUploadCount = true) noexcept;

UINT64 ComputeUpgradeRetryDelay(UINT existingMip, UINT8 shift, bool inTargetedGrace) noexcept;

UpgradeProbeLane SelectUpgradeProbeLane(
    const UmaUpgradeState* state,
    ID3D12Resource* tex,
    const UmaUpgradeState::UploadedL2Entry* entry,
    UINT64 curFrame,
    UINT64 curEvictionEpoch,
    UINT64 curXmemMapGen,
    UINT minAllowedMip,
    bool isTargetedDirty) noexcept;

bool TryConsumeUpgradeProbeLane(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UpgradeProbeLane preferredLane,
    UINT64 curFrame) noexcept;

void RecordUpgradeBudgetDeferred(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrame,
    UINT64 curXmemMapGen,
    UINT existingMip,
    UINT existingCount,
    UINT minAllowedMip,
    UINT usableMipCount = 0u) noexcept;

void RecordUpgradeProbeFailed(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrame,
    UINT64 curXmemMapGen,
    UINT existingMip,
    UINT existingCount,
    UINT minAllowedMip,
    UINT8 upgradeFailShift,
    bool requireReservedMatch,
    UINT64 targetedPriorityGen,
    UINT usableMipCount = 0u) noexcept;

L2PublishResult PublishUploadedTextureToL2Only(
    ActivePassSharedState* shared,
    UmaUpgradeState* upgrades,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrame,
    UINT64 curXmemMapGen,
    UINT m,
    UINT uploadedCount,
    UINT usableMipCount,
    UINT minAllowedMip,
    bool isTargetedDirty,
    UINT64 targetedPriorityGen,
    bool wasBudgetTrimmed,
    bool isTailFallback = false,
    const ScarlettCommandList* tailFallbackList = nullptr,
    UINT64 tailFallbackFrameIndex = UINT64_MAX,
    bool cutoutProbeDeferred = false) noexcept;

bool RecordZeroRetryL2Only(
    ActivePassSharedState* shared,
    UmaUpgradeState* upgrades,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curCombinedEpoch,
    UINT64 curXmemMapGen,
    UINT64 curFrame,
    bool isTargetedDirty,
    bool sawZeroTailRejection,
    UINT64& outNextZeroRetryFrame,
    bool* outIsNewZeroMiss = nullptr) noexcept;

void MirrorPublishedBatchToShared(
    ActivePassSharedState* shared,
    UmaUpgradeState* upgrades,
    UINT64 curEvictionEpoch,
    UINT64 curCombinedEpoch,
    std::span<SharedMirrorItem> items,
    std::span<const ZeroRetryMirrorItem> zeroRetries = {}) noexcept;

PublishedMipSpan PublishUploadedTextureToL2AndShared(
    ActivePassSharedState* shared,
    UmaUpgradeState* upgrades,
    ID3D12Resource* tex,
    UINT64 umaBaseAddress,
    UINT64 umaBackingBytes,
    UINT64 curEvictionEpoch,
    UINT64 curCombinedEpoch,
    UINT64 curFrame,
    UINT64 curXmemMapGen,
    UINT m,
    UINT uploadedCount,
    UINT usableMipCount,
    UINT minAllowedMip,
    bool isTargetedDirty,
    UINT64 targetedPriorityGen,
    bool wasBudgetTrimmed,
    bool isTailFallback = false,
    const ScarlettCommandList* tailFallbackList = nullptr,
    UINT64 tailFallbackFrameIndex = UINT64_MAX,
    bool cutoutProbeDeferred = false) noexcept;

bool TryProbeCutoutAlphaBudgeted(
    UmaUpgradeState* upgrades,
    UINT64 curFrame,
    bool isWarmupFrame,
    ID3D12Resource* tex,
    const D3D12_RESOURCE_DESC& texDesc,
    const pc_compat::ScarlettTextureLayout& texLayout,
    DXGI_FORMAT scarlettFmt,
    UINT64 syntheticBase,
    UINT firstUploadedMip,
    UINT uploadedCount,
    UINT64 curEpoch,
    bool& outProbed) noexcept;

bool TryCompleteDeferredCutoutProbe(
    ScarlettCommandList* self,
    UmaUpgradeState* upgrades,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrame,
    UINT64 curFrameIndex,
    UINT uploadedMip,
    UINT uploadedCount,
    bool& outHasCutout,
    UINT64& outWidth,
    UINT& outHeight,
    UINT& outFormat) noexcept;

bool TryUploadSingleTailMipFallback(
    ScarlettCommandList* self,
    ActivePassSharedState* shared,
    UmaUpgradeState* upgrades,
    ID3D12Resource* tex,
    const D3D12_RESOURCE_DESC& texDesc,
    const pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry& umaSource,
    const pc_compat::ScarlettTextureLayout& texLayout,
    UINT usableMipCount,
    UINT minAllowedMip,
    UINT startMip,
    UINT64 curEvictionEpoch,
    UINT64 curCombinedEpoch,
    UINT64 curFrame,
    UINT64 curXmemMapGen,
    UINT64 curTargetedGen,
    UINT64 curFrameIndex,
    bool isTargetedDirty,
    UINT64 targetedPriorityGen,
    bool probeCutoutAlpha,
    bool wantCutoutAlpha,
    UINT& outMip,
    UINT& outPublishedCount,
    bool& outHasCutout,
    bool isWarmupFrame = false) noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
