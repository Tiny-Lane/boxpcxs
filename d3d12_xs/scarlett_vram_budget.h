#pragma once

#include "memory/scarlett_physical_budget.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace pc_compat {

using physical_budget::BudgetEventCounters;
using physical_budget::CacheTrimDecision;
using physical_budget::CardBudgetFigures;
using physical_budget::ClassifyHeapPlace;
using physical_budget::ClassifyPoolBudgetClass;
using physical_budget::IsLiveResourceEvictionAllowed;
using physical_budget::PhysicalAllocationLeaseTag;
using physical_budget::PhysicalBackingConsumer;
using physical_budget::PhysicalBackingConsumerName;
using physical_budget::PhysicalMemoryAccount;
using physical_budget::PhysicalMemoryPlace;
using physical_budget::PhysicalMemoryPool;
using physical_budget::PhysicalMemoryPoolName;
using physical_budget::PhysicalMemorySnapshot;
using physical_budget::ResidencyPriorityForClass;
using physical_budget::ResidencyPriorityForPool;
using physical_budget::ResourceBudgetClass;
using physical_budget::ResourceBudgetClassName;
using physical_budget::ResourceClassBreakdown;
using physical_budget::ShouldReleaseEmptySubHeap;

// Unified Physical Heap Budget Manager for Scarlett-to-PC D3D12 translation.
//
// Combines true-physical accounting (COM SetPrivateDataInterface leases +
// sub-allocated heap/piece tracking) with a single unified card-memory target
// and 4-class policy (Cache -> Placeable -> TitleDemand -> Required):
//   - Unified target: target = budget - max(budget / 16, 256 MiB) (env overrideable)
//   - Class 1 (Cache): unreferenced kept mip/texture caches (clamp(target/24, 128..512 MiB)
//     and sat_sub(used + reserve, target)) + excess empty sub-allocator heaps (keep 1 spare).
//   - Class 2 (Placeable: Copies, Bind): L1 while used + placedSince + bytes <= 80% * budget,
//     otherwise L0 (MayPlaceInL1).
//   - Class 3 (TitleDemand: Streamed, Geometry): bounded by title streaming; ZERO forced
//     eviction of live resources.
//   - Class 4 (Required: Textures, AliasPool, RayTracing, FedHeap, Upload, ReadBack,
//     Upscaler, Diagnostics): NEVER refused.
class ScarlettVramBudget {
public:
    static constexpr UINT64 kKiB = physical_budget::kKiB;
    static constexpr UINT64 kMiB = physical_budget::kMiB;
    static constexpr UINT64 kGiB = physical_budget::kGiB;

    // DXGI polling interval during loading screens when frame index does not advance.
    static constexpr UINT64 kDxgiPollIntervalMs = 50ull;
    static constexpr UINT64 kLargeBufferThresholdBytes = 16ull * kMiB;
    static constexpr UINT64 kDefaultReclaimCooldownMs = 2000ull;
    static constexpr UINT64 kReclaimSrvHysteresisBytes = 64ull * kMiB;
    static constexpr UINT64 kSrvReclaimTrimTargetPercent = 90ull;

    // General non-XSS staging / upload sizing bounds.
    static constexpr UINT64 kDiscreteSrvMinCapBytes = 256ull * kMiB;
    static constexpr UINT64 kDiscreteSrvFloorMaxBytes = 512ull * kMiB;
    static constexpr UINT64 kDiscreteLocalUploadSafetyReserveBytes = 256ull * kMiB;
    static constexpr UINT64 kDiscreteLocalUploadSafetyReserveMaxPercent = 10ull;
    static constexpr UINT64 kDiscreteDirectUploadMaxHeadroomPercent = 25ull;
    static constexpr UINT64 kDiscreteDirectUploadPressuredHeadroomPercent = 10ull;
    static constexpr UINT64 kDiscreteBarStagingBudgetHeadroomPercent = 12ull;
    static constexpr UINT64 kDiscreteBarStagingNonLocalReliefPercent = 16ull;
    static constexpr UINT64 kDiscreteBarStagingBudgetLocalBudgetPercent = 8ull;
    static constexpr UINT64 kDiscreteBarStagingMaxBudgetBytes = 256ull * kMiB;
    static constexpr UINT64 kDiscreteBarCopyMaxHeadroomPercent = 2ull;
    static constexpr UINT64 kDiscreteBarCopyNonLocalReliefPercent = 4ull;
    static constexpr UINT64 kDiscreteBarCopyMinHeadroomBytes = 128ull * kMiB;
    static constexpr UINT64 kDiscreteLargeBufferSpillMinBytes = 4ull * kMiB;
    static constexpr UINT64 kDiscreteLargeBufferSpillMaxBytes = 64ull * kMiB;
    static constexpr UINT64 kDxgiNonLocalTargetPercent = 75ull;
    static constexpr UINT64 kDxgiNonLocalPressurePercent = 80ull;
    static constexpr UINT64 kMinDynamicStagingCapBytes = 16ull * kMiB;
    static constexpr UINT64 kMinDynamicStagingTrimThresholdBytes = 32ull * kMiB;

    static constexpr UINT64 kUmaSrvHeadroomBytes = 384ull * kMiB;
    static constexpr UINT64 kUmaSrvMinCapBytes = 192ull * kMiB;
    static constexpr UINT64 kUmaSrvMaxTargetPercent = 35ull;

    static constexpr UINT64 kStagingTrimThresholdBytes = 128ull * kMiB;
    static constexpr UINT64 kStagingTrimTargetBytes = 48ull * kMiB;
    static constexpr UINT64 kStagingIdleTrimFrames = 8ull;
    static constexpr UINT64 kUmaStagingTrimThresholdBytes = 96ull * kMiB;
    static constexpr UINT64 kUmaStagingTrimTargetBytes = 24ull * kMiB;

    // 16 GiB hosts are not high-RAM; require 24 GiB+ (with 512 MiB firmware margin).
    static constexpr UINT64 kHostHighRamThresholdBytes = 24ull * kGiB - 512ull * kMiB;
    static constexpr UINT64 kAdaptiveAvailableVramSmallPercent = 55ull;
    static constexpr UINT64 kDiscreteAheadHighRamBudgetBytes = 96ull * kMiB;
    static constexpr UINT64 kDiscreteAheadLowRamBudgetBytes = 48ull * kMiB;
    static constexpr UINT64 kDiscreteAheadPressuredBudgetBytes = 32ull * kMiB;
    static constexpr UINT64 kUmaAheadHighRamBudgetBytes = 48ull * kMiB;
    static constexpr UINT64 kUmaAheadLowRamBudgetBytes = 32ull * kMiB;
    static constexpr UINT64 kUmaAheadPressuredBudgetBytes = 16ull * kMiB;
    static constexpr UINT64 kDiscreteTightStagingCapBytes = 96ull * kMiB;
    static constexpr UINT64 kDiscretePressuredStagingCapBytes = 32ull * kMiB;
    static constexpr UINT64 kUmaTightStagingCapBytes = 48ull * kMiB;
    static constexpr UINT64 kUmaPressuredStagingCapBytes = 16ull * kMiB;

    struct DxgiVideoMemorySample {
        bool localValid = false;
        UINT64 localBudgetBytes = 0ull;
        UINT64 localUsageBytes = 0ull;
        bool nonLocalValid = false;
        UINT64 nonLocalBudgetBytes = 0ull;
        UINT64 nonLocalUsageBytes = 0ull;
    };

    using DxgiMemoryQueryFn = bool (*)(
        void* ctx,
        bool isUma,
        DxgiVideoMemorySample& outSample) noexcept;

    struct DxgiMemoryInfoProvider {
        DxgiMemoryQueryFn queryFn = nullptr;
        void* ctx = nullptr;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return queryFn != nullptr;
        }
    };

    struct AdapterMemoryConfig {
        bool isUma = false;
        bool isCacheCoherentUma = false;
        UINT64 dedicatedVideoMemoryBytes = 0ull;
        UINT64 sharedSystemMemoryBytes = 0ull;
        Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
        DxgiMemoryInfoProvider memoryProvider{};
    };

    // Actionable Cache-class trim plan (strictly kept mip/texture caches + idle staging;
    // NEVER triggers forced live-resource eviction).
    struct SmoothColdTrimPlan {
        bool shouldTrimColdSrv = false;
        bool shouldDrainRetired = false;
        bool shouldTrimIdleStaging = false;
        UINT64 targetSrvTexBytes = 0ull;
        UINT64 maxTrimStepBytes = 0ull;
        UINT64 targetStagingBufferBytes = 0ull;
        UINT64 pressurePercent = 0ull;
        bool nonLocalSpillActive = false;
        UINT64 actualLocalPercent = 0ull;
        UINT64 nonLocalPressurePercent = 0ull;
        CacheTrimDecision cacheTrim{};
    };

    struct DynamicBudgetThresholds {
        bool isUma = false;
        bool isCacheCoherentUma = false;
        bool hasLocalBudget = false;
        bool hasNonLocalBudget = false;
        bool localUnderPressure = false;
        bool nonLocalUnderPressure = false;
        UINT64 localPressurePercent = 0ull;
        UINT64 nonLocalPressurePercent = 0ull;
        UINT64 availableLocalHeadroomBytes = 0ull;
        UINT64 availableLocalUploadHeadroomBytes = 0ull;
        UINT64 availableNonLocalHeadroomBytes = 0ull;
        UINT64 directUploadMaxBytes = 0ull;
        UINT64 barStagingBudgetBytes = 0ull;
        UINT64 barCopyMaxBytes = 0ull;
        UINT64 largeBufferSpillBytes = 0ull;
        UINT64 aheadUploadBudgetBytes = 0ull;
        UINT64 tightStagingPoolCapBytes = 0ull;
        UINT64 stagingTrimThresholdBytes = 0ull;
        UINT64 stagingTrimTargetBytes = 0ull;
    };

    struct Stats {
        bool isUma = false;
        bool isCacheCoherentUma = false;
        UINT64 dedicatedBytes = 0ull;
        UINT64 targetL1Bytes = 0ull;
        UINT64 unifiedTargetBytes = 0ull;
        UINT64 unifiedReserveBytes = 0ull;
        UINT64 keptCacheLimitBytes = 0ull;
        UINT64 liveUmaL1Bytes = 0ull;
        UINT64 liveUmaL0Bytes = 0ull;
        UINT64 liveLazyDeferredUmaBytes = 0ull;
        UINT64 liveSrvTexL1Bytes = 0ull;
        UINT64 liveInternalL1Bytes = 0ull;
        UINT64 livePooledGpuUploadBytes = 0ull;
        UINT64 liveGeometryCardBytes = 0ull;
        UINT64 liveStagingL0Bytes = 0ull;
        UINT64 liveInPlaceHeapBytes = 0ull;
        UINT64 liveHwRtL1Bytes = 0ull;
        UINT64 liveAliasPoolCardBytes = 0ull;
        UINT64 totalCardTrackedBytes = 0ull;
        UINT64 totalPcTrackedBytes = 0ull;
        UINT64 dxgiLocalBudgetBytes = 0ull;
        UINT64 dxgiLocalUsageBytes = 0ull;
        UINT64 dxgiNonLocalBudgetBytes = 0ull;
        UINT64 dxgiNonLocalUsageBytes = 0ull;
        UINT64 availableLocalHeadroomBytes = 0ull;
        UINT64 availableNonLocalHeadroomBytes = 0ull;
        UINT64 recommendedSrvTexCapBytes = 0ull;
        UINT64 adaptiveAvailableSrvCapBytes = 0ull;
        UINT64 aheadUploadBudgetBytes = 0ull;
        UINT64 tightStagingPoolCapBytes = 0ull;
        UINT64 dynamicLargeBufferSpillBytes = 0ull;
        UINT64 dynamicStagingTrimThresholdBytes = 0ull;
        UINT64 dynamicStagingTrimTargetBytes = 0ull;
        UINT64 reclaimTriggers = 0ull;
        CardBudgetFigures figures{};
        PhysicalMemorySnapshot physical{};
        ResourceClassBreakdown cardClasses{};
    };
    using VramBudgetSnapshot = Stats;

    using ReclaimCallback = void (*)(void* ctx, UINT64 targetKeptCacheBytes, bool l0Pressure);

    ScarlettVramBudget() noexcept;
    ~ScarlettVramBudget() noexcept;

    ScarlettVramBudget(const ScarlettVramBudget&) = delete;
    ScarlettVramBudget& operator=(const ScarlettVramBudget&) = delete;

    // Process-wide primary instance registration (weakly held).
    static void SetPrimaryInstance(const std::shared_ptr<ScarlettVramBudget>& budget) noexcept;
    static std::shared_ptr<ScarlettVramBudget> GetPrimaryInstance() noexcept;

    static constexpr UINT64 ComputeReclaimTrimTargetBytes(UINT64 srvCapBytes) noexcept
    {
        return ScalePercent(srvCapBytes, kSrvReclaimTrimTargetPercent);
    }

    // Adapter setup, frame boundary, and once-per-frame (50 ms during loads) DXGI refresh.
    void Initialize(const AdapterMemoryConfig& config);
    void BeginFrame(UINT64 frameIndex) noexcept;
    bool RefreshMemoryInfo(bool force = false);

    // Optional runtime overrides (0 reverts to system/env defaults).
    void SetCardBudgetOverrideBytes(UINT64 budgetBytes) noexcept;
    void SetTargetOverrideBytes(UINT64 targetBytes) noexcept;
    void SetKeptCacheLimitOverrideBytes(UINT64 limitBytes) noexcept;

    // Injectable DXGI video memory provider (overrides IDXGIAdapter3 polling when valid;
    // used for custom host telemetry sources and deterministic OOM/budget simulation).
    void SetMemoryInfoProvider(DxgiMemoryInfoProvider provider);

    // -----------------------------------------------------------------------
    // Unified Physical Budget & 4-Class Policy API (P1-M5)
    // -----------------------------------------------------------------------

    [[nodiscard]] CardBudgetFigures QueryCardFigures(bool forceDxgiRefresh = false) const;
    [[nodiscard]] UINT64 UnifiedTargetBytes(bool forceDxgiRefresh = false) const;
    [[nodiscard]] UINT64 UnifiedReserveBytes(bool forceDxgiRefresh = false) const;

    // Class 1 (Cache): unreferenced kept mip/texture caches + excess empty sub-heaps.
    [[nodiscard]] UINT64 ComputeKeptCacheLimitBytes(bool forceDxgiRefresh = false) const;
    [[nodiscard]] CacheTrimDecision ComputeKeptCacheTrimDecision(
        UINT64 currentKeptBytes,
        UINT64 currentStreamedFreeBytes = 0ull,
        UINT64 goingBytes = 0ull,
        bool forceDxgiRefresh = false) const;
    [[nodiscard]] bool MayGrowStreamedHeaps(UINT64 upcomingHeapBytes) const;
    [[nodiscard]] static constexpr bool ShouldKeepSpareEmptySubHeap(
        size_t totalEmptyHeaps) noexcept
    {
        return !ShouldReleaseEmptySubHeap(totalEmptyHeaps);
    }

    // Class 2 (Placeable: Copies, Bind): place in L1 while used + placedSince + bytes <= 80% * budget.
    [[nodiscard]] bool MayPlaceInL1(UINT64 bytes) const;
    [[nodiscard]] bool CanPlaceInL1Peek(UINT64 bytes) const;

    // Unified pool allocation policy:
    //   - Required / TitleDemand: ALWAYS true (NEVER refused, ZERO live eviction).
    //   - Placeable: delegates to MayPlaceInL1(bytes) (L1 vs L0 placement choice).
    [[nodiscard]] bool MayAllocatePool(PhysicalMemoryPool pool, UINT64 bytes) const;

    // Whether the title's alias pool shares physical PFN heaps (budget < 10 GiB or
    // PC_COMPAT_ALIAS_SHARE=1/0 override, latched on first valid observation).
    [[nodiscard]] bool ShouldShareAliasPool() const;

    // Single True-Physical Accounting (lock-free atomics + COM private-data leases).
    [[nodiscard]] const std::shared_ptr<PhysicalMemoryAccount>& Account() const noexcept
    {
        return account_;
    }

    HRESULT TagCommittedResource(
        ID3D12Device* device,
        ID3D12Resource* resource,
        const D3D12_HEAP_PROPERTIES& heapProps,
        PhysicalMemoryPool pool,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified) const noexcept;
    HRESULT TagCommittedResource(
        ID3D12Device* device,
        ID3D12Resource* resource,
        PhysicalMemoryPool pool,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified) const noexcept;
    HRESULT TagWholeHeap(
        ID3D12Heap* heap,
        PhysicalMemoryPool pool,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified) const noexcept;
    HRESULT TagSubHeap(
        ID3D12Heap* heap,
        PhysicalMemoryPlace place,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified) const noexcept;
    // Tags a whole physical placed-texture ID3D12Heap backing allocation (COM
    // lease on streamedHeapTotal_). Distinct from logical RecordSrvTextureAlloc/Free;
    // PhysicalMemoryAccount::Snapshot() reconciles the two scopes with zero double-count.
    HRESULT TagStreamedSubHeap(
        ID3D12Heap* heap,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::StreamedTexture) const noexcept;

    // Convenience one-line R08/P08 helpers targeting the primary budget instance
    // (safe no-op returning S_FALSE when no primary budget instance is active).
    static HRESULT TagPrimaryCommittedResource(
        ID3D12Device* device,
        ID3D12Resource* resource,
        const D3D12_HEAP_PROPERTIES& heapProps,
        PhysicalMemoryPool pool,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified,
        UINT64 knownBytes = 0ull) noexcept;
    static HRESULT TagPrimaryWholeHeap(
        ID3D12Heap* heap,
        PhysicalMemoryPool pool,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified) noexcept;
    static HRESULT TagPrimarySubHeap(
        ID3D12Heap* heap,
        PhysicalMemoryPlace place,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified,
        ResourceBudgetClass residencyClass = ResourceBudgetClass::TitleDemand) noexcept;

    // Tiered WDDM residency priority helpers (P08). Controlled by
    // PC_COMPAT_D3D12_RESIDENCY_PRIORITY (default enabled; set 0 to disable)
    // and per-instance SetResidencyPriorityOverride (-1=env, 0=off, 1=on).
    [[nodiscard]] static bool IsResidencyPriorityEnvEnabled() noexcept;
    void SetResidencyPriorityOverride(int8_t mode) noexcept;
    [[nodiscard]] bool IsResidencyPriorityActive() const noexcept;
    HRESULT ApplyResidencyPriority(
        ID3D12Device* device,
        ID3D12Pageable* pageable,
        ResourceBudgetClass cls) const noexcept;
    HRESULT ApplyResidencyPriority(
        ID3D12Device* device,
        ID3D12Pageable* pageable,
        PhysicalMemoryPool pool) const noexcept;
    HRESULT ApplyResidencyPriority(
        ID3D12Pageable* pageable,
        ResourceBudgetClass cls) const noexcept;
    HRESULT ApplyResidencyPriority(
        ID3D12Pageable* pageable,
        PhysicalMemoryPool pool) const noexcept;

    void RecordConsumerAlloc(
        PhysicalBackingConsumer consumer,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept;
    void RecordConsumerFree(
        PhysicalBackingConsumer consumer,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept;

    void RecordSubHeapPieceAlloc(
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept;
    void RecordSubHeapPieceFree(
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept;
    void SetKeptCacheBytes(UINT64 bytes) noexcept;

    // Event telemetry counters (kept drops, streamed placements, past-target heaps).
    void RecordKeptCacheDropped(UINT64 count, UINT64 bytes) noexcept;
    void RecordStreamedPlacement(
        bool small4k,
        UINT64 savedBytes = 0ull,
        bool pastTarget = false,
        bool ownHeap = false) noexcept;

    [[nodiscard]] PhysicalMemorySnapshot SnapshotPhysicalAccount() const noexcept;
    [[nodiscard]] BudgetEventCounters SnapshotEventCounters(bool reset = false) const noexcept;

    // Clean, concise telemetry line for telemetry.txt (reports unified target,
    // dxgiLocal, 4-class breakdown, and Card vs Pc pool totals).
    bool FormatTelemetrySummary(
        char* outBuf,
        size_t outBufBytes,
        bool resetCounters = false) const noexcept;
    [[nodiscard]] std::string FormatTelemetrySummary(bool resetCounters = false) const;

    // -----------------------------------------------------------------------
    // Unified-target dynamic policy helpers (zero hardcoded XSS ceilings)
    // -----------------------------------------------------------------------

    UINT64 ComputeDynamicSrvTextureCapBytes(bool forceDxgiRefresh = false) const;
    bool IsL1UnderPressure() const;
    bool HasLocalUploadRoom(UINT64 allocationBytes) const;

    DynamicBudgetThresholds ComputeDynamicBudgetThresholds(
        UINT64 barSlabBytes = 8ull * kMiB,
        UINT64 hostPhysicalRamBytes = 0ull,
        bool forceDxgiRefresh = false) const;

    bool IsSrvCacheUnderPressure() const;
    bool IsNonLocalUnderPressure(UINT64 upcomingL0Bytes = 0ull) const;
    SmoothColdTrimPlan ComputeSmoothColdTrimPlan(bool forceDxgiRefresh = false) const;

    // Pool-accounting adapters wired into PhysicalMemoryAccount.
    // For committed resources/whole heaps, do not call both Tag* and Record* for
    // the same allocation. Exception (H04): TagStreamedSubHeap tags whole physical
    // placed-texture heaps (streamedHeapTotal_), while RecordSrvTextureAlloc/Free
    // tracks logical unique resident SRV texture bytes (Pool::Streamed/Card);
    // PhysicalMemoryAccount::Snapshot() reconciles them without double-counting.
    void RecordUmaAlloc(UINT64 bytes, bool isL1) noexcept;
    void RecordUmaFree(UINT64 bytes, bool isL1) noexcept;
    void RecordLazyUmaAlloc(uint64_t bytes) noexcept;
    void RecordLazyUmaFree(uint64_t bytes) noexcept;
    void RecordSrvTextureAlloc(uint64_t bytes) noexcept;
    void RecordSrvTextureFree(uint64_t bytes) noexcept;
    void RecordInternalL1Alloc(uint64_t bytes) noexcept;
    void RecordInternalL1Free(uint64_t bytes) noexcept;
    void RecordStagingAlloc(UINT64 bytes) noexcept;
    void RecordStagingFree(UINT64 bytes) noexcept;
    void RecordPooledGpuUploadAlloc(UINT64 bytes) noexcept;
    void RecordPooledGpuUploadFree(UINT64 bytes) noexcept;
    void RecordInPlaceHeapAlloc(UINT64 bytes) noexcept;
    void RecordInPlaceHeapFree(UINT64 bytes) noexcept;

    enum class InternalL1Sub : uint8_t {
        Other = 0u,
        ShadowHeap = 1u,
        AliasMgr = 2u,
        PageDir = 3u,
        RootPool = 4u,
        DetileUav = 5u,
    };

    enum class StagingSub : uint8_t {
        Other = 0u,
        SlabPool = 1u,
        TexAhead = 2u,
        HwRt = 3u,
    };

    struct LiveSubBreakdown {
        UINT64 intL1ShadowHeapBytes = 0ull;
        UINT64 intL1AliasMgrBytes = 0ull;
        UINT64 intL1PageDirBytes = 0ull;
        UINT64 intL1RootPoolBytes = 0ull;
        UINT64 intL1DetileUavBytes = 0ull;
        UINT64 rootPoolSmallBytes = 0ull;
        UINT64 rootPoolMedBytes = 0ull;
        UINT64 rootPoolLargeBytes = 0ull;
        UINT64 rootPoolXLargeBytes = 0ull;
        UINT64 rootPoolLiveCount = 0ull;
        UINT64 stgSlabPoolBytes = 0ull;
        UINT64 stgTexAheadBytes = 0ull;
        UINT64 stgHwRtBytes = 0ull;
    };

    [[nodiscard]] UINT64 LiveHwRtBytes() const noexcept;
    [[nodiscard]] UINT64 LiveInternalL1Bytes() const noexcept;
    [[nodiscard]] UINT64 LivePooledGpuUploadBytes() const noexcept
    {
        return livePooledGpuUploadBytes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] UINT64 LiveGeometryCardBytes() const noexcept;
    [[nodiscard]] UINT64 StagingBytes() const noexcept;
    [[nodiscard]] UINT64 LiveSrvTextureBytes() const noexcept;

    void RecordInternalL1SubAlloc(InternalL1Sub sub, UINT64 bytes) noexcept
    {
        if (bytes == 0ull || sub == InternalL1Sub::Other) {
            return;
        }
        AtomicSatAddSub(InternalL1SubCounter(sub), bytes);
        if (sub == InternalL1Sub::RootPool) {
            AtomicSatAddSub(RootPoolBucketCounter(bytes), bytes);
            rootPoolLiveCount_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    void RecordInternalL1SubFree(InternalL1Sub sub, UINT64 bytes) noexcept
    {
        if (bytes == 0ull || sub == InternalL1Sub::Other) {
            return;
        }
        AtomicSatSubSub(InternalL1SubCounter(sub), bytes);
        if (sub == InternalL1Sub::RootPool) {
            AtomicSatSubSub(RootPoolBucketCounter(bytes), bytes);
            AtomicSatSubSub(rootPoolLiveCount_, 1ull);
        }
    }

    void RecordStagingSubAlloc(StagingSub sub, UINT64 bytes) noexcept
    {
        if (bytes == 0ull || sub == StagingSub::Other) {
            return;
        }
        AtomicSatAddSub(StagingSubCounter(sub), bytes);
    }

    void RecordStagingSubFree(StagingSub sub, UINT64 bytes) noexcept
    {
        if (bytes == 0ull || sub == StagingSub::Other) {
            return;
        }
        AtomicSatSubSub(StagingSubCounter(sub), bytes);
    }

    [[nodiscard]] LiveSubBreakdown SnapshotLiveSubBreakdown() const noexcept
    {
        return LiveSubBreakdown{
            intL1ShadowHeapBytes_.load(std::memory_order_relaxed),
            intL1AliasMgrBytes_.load(std::memory_order_relaxed),
            intL1PageDirBytes_.load(std::memory_order_relaxed),
            intL1RootPoolBytes_.load(std::memory_order_relaxed),
            intL1DetileUavBytes_.load(std::memory_order_relaxed),
            rootPoolSmallBytes_.load(std::memory_order_relaxed),
            rootPoolMedBytes_.load(std::memory_order_relaxed),
            rootPoolLargeBytes_.load(std::memory_order_relaxed),
            rootPoolXLargeBytes_.load(std::memory_order_relaxed),
            rootPoolLiveCount_.load(std::memory_order_relaxed),
            stgSlabPoolBytes_.load(std::memory_order_relaxed),
            stgTexAheadBytes_.load(std::memory_order_relaxed),
            stgHwRtBytes_.load(std::memory_order_relaxed),
        };
    }

    // Reclaim callback registration and Cache-class pressure reclaim trigger.
    void RegisterReclaimCallback(ReclaimCallback fn, void* ctx);
    bool TriggerReclaimIfNeeded(UINT64 upcomingL1Bytes = 0ull);

    // Telemetry snapshots.
    Stats SnapshotStats() const;
    VramBudgetSnapshot GetSnapshot() const;

private:
    struct TelemetrySnapshot;

    static constexpr UINT64 ScalePercent(UINT64 value, UINT64 percent) noexcept
    {
        return (value / 100ull) * percent + ((value % 100ull) * percent) / 100ull;
    }

    bool RefreshMemoryInfoImpl(bool force) const;
    TelemetrySnapshot CaptureTelemetry() const;
    CardBudgetFigures BuildFiguresFromSnapshot(const TelemetrySnapshot& snap) const noexcept;
    UINT64 EffectiveKeptLimitOverrideBytes() const noexcept;
    UINT64 ComputeKeptCacheLimitFromFigures(const CardBudgetFigures& fig) const noexcept;

    static UINT64 ComputeDiscreteSrvFloorFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeSrvCapFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig,
        UINT64 upcomingUmaBytes) noexcept;
    static UINT64 ComputeAdaptiveAvailableSrvCapFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeAheadUploadBudgetFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig,
        UINT64 hostPhysicalRamBytes) noexcept;
    static UINT64 ComputeTightStagingPoolCapFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 AvailableLocalHeadroomFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 AvailableNonLocalHeadroomFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeLocalPressurePercentFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeNonLocalPressurePercentFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 AvailableLocalUploadHeadroomFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeDynamicDirectUploadMaxFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeDynamicBarStagingBudgetFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeDynamicBarCopyMaxFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig,
        UINT64 slabBytes) noexcept;
    static UINT64 ComputeDynamicLargeBufferSpillFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeDynamicStagingTrimThresholdFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeDynamicStagingTrimTargetFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static DynamicBudgetThresholds ComputeDynamicBudgetThresholdsFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig,
        UINT64 barSlabBytes,
        UINT64 hostPhysicalRamBytes) noexcept;
    static bool IsL0UnderPressureFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig,
        UINT64 upcomingL0Bytes = 0ull) noexcept;
    static CacheTrimDecision ComputeCacheTrimFromFigures(
        const CardBudgetFigures& fig,
        UINT64 explicitKeptOverrideBytes,
        UINT64 currentKeptBytes,
        UINT64 currentStreamedFreeBytes,
        UINT64 goingBytes) noexcept;

    static void AtomicSatAddSub(std::atomic<UINT64>& c, UINT64 delta) noexcept
    {
        UINT64 cur = c.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = physical_budget::SatAddU64(cur, delta);
            if (c.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    static void AtomicSatSubSub(std::atomic<UINT64>& c, UINT64 delta) noexcept
    {
        UINT64 cur = c.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = physical_budget::SatSubU64(cur, delta);
            if (c.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    std::atomic<UINT64>& InternalL1SubCounter(InternalL1Sub sub) noexcept
    {
        switch (sub) {
        case InternalL1Sub::ShadowHeap: return intL1ShadowHeapBytes_;
        case InternalL1Sub::AliasMgr: return intL1AliasMgrBytes_;
        case InternalL1Sub::PageDir: return intL1PageDirBytes_;
        case InternalL1Sub::RootPool: return intL1RootPoolBytes_;
        case InternalL1Sub::DetileUav: return intL1DetileUavBytes_;
        default: return intL1ShadowHeapBytes_;
        }
    }

    std::atomic<UINT64>& RootPoolBucketCounter(UINT64 bytes) noexcept
    {
        if (bytes < kMiB) return rootPoolSmallBytes_;
        if (bytes < 4ull * kMiB) return rootPoolMedBytes_;
        if (bytes < 16ull * kMiB) return rootPoolLargeBytes_;
        return rootPoolXLargeBytes_;
    }

    std::atomic<UINT64>& StagingSubCounter(StagingSub sub) noexcept
    {
        switch (sub) {
        case StagingSub::SlabPool: return stgSlabPoolBytes_;
        case StagingSub::TexAhead: return stgTexAheadBytes_;
        case StagingSub::HwRt: return stgHwRtBytes_;
        default: return stgSlabPoolBytes_;
        }
    }

    std::shared_ptr<PhysicalMemoryAccount> account_;

    mutable std::mutex mutex_;
    AdapterMemoryConfig config_{};
    mutable bool dxgiLocalBudgetKnown_ = false;
    mutable UINT64 dxgiLocalBudgetBytes_ = 0ull;
    mutable UINT64 dxgiLocalUsageBytes_ = 0ull;
    mutable UINT64 liveSrvAtLocalPollBytes_ = 0ull;
    mutable bool dxgiNonLocalBudgetKnown_ = false;
    mutable UINT64 dxgiNonLocalBudgetBytes_ = 0ull;
    mutable UINT64 dxgiNonLocalUsageBytes_ = 0ull;
    mutable bool hasPolledDxgi_ = false;
    mutable std::atomic<bool> hasLooked_{false};
    mutable std::atomic<UINT64> lastLookFrame_{0ull};
    mutable UINT64 streamedHeapsAtLookBytes_ = 0ull;
    mutable std::atomic<INT64> lastPollMs_{0};
    std::atomic<bool> canPollDxgi_{false};
    std::atomic<UINT64> currentFrameIndex_{0ull};

    // Runtime overrides (0 = fallback to env / derived defaults).
    std::atomic<UINT64> cardBudgetOverrideBytes_{0ull};
    std::atomic<UINT64> targetOverrideBytes_{0ull};
    std::atomic<UINT64> keptCacheLimitOverrideBytes_{0ull};

    // Placeable bytes granted in L1 since the last DXGI look.
    mutable std::atomic<UINT64> placedSinceLookBytes_{0ull};

    // Per-instance latched alias-pool sharing decision (once valid budget is observed).
    mutable std::atomic<int8_t> aliasShareDecision_{-1};

    // Event telemetry counters (DXGI looks, over-target/over-budget duration,
    // kept-cache drops, streamed placements, WDDM residency priorities).
    mutable std::atomic<UINT64> looksCount_{0ull};
    mutable std::atomic<UINT64> looksOverTargetCount_{0ull};
    mutable std::atomic<UINT64> looksOverBudgetCount_{0ull};
    mutable std::atomic<UINT64> overTargetMs_{0ull};
    mutable std::atomic<UINT64> overBudgetMs_{0ull};
    mutable INT64 lastPressureSampleMs_ = -1;
    mutable bool wasOverTarget_ = false;
    mutable bool wasOverBudget_ = false;
    std::atomic<int8_t> residencyPriorityOverride_{-1};
    mutable std::atomic<UINT64> residencyPriorityApplied_{0ull};
    mutable std::atomic<UINT64> residencyPriorityFailed_{0ull};
    mutable std::atomic<UINT64> keptDroppedCount_{0ull};
    mutable std::atomic<UINT64> keptDroppedBytes_{0ull};
    mutable std::atomic<UINT64> streamedPastTargetCount_{0ull};
    mutable std::atomic<UINT64> streamedOwnHeapCount_{0ull};
    mutable std::atomic<UINT64> streamedPlacedCount_{0ull};
    mutable std::atomic<UINT64> streamedPlacedSmall4kCount_{0ull};
    mutable std::atomic<UINT64> streamedPlacedSmallSavedBytes_{0ull};

    // Auxiliary telemetry counters not represented as physical pools.
    std::atomic<uint64_t> liveLazyDeferredUmaBytes_{0u};
    std::atomic<UINT64> livePooledGpuUploadBytes_{0ull};
    std::atomic<UINT64> intL1ShadowHeapBytes_{0ull};
    std::atomic<UINT64> intL1AliasMgrBytes_{0ull};
    std::atomic<UINT64> intL1PageDirBytes_{0ull};
    std::atomic<UINT64> intL1RootPoolBytes_{0ull};
    std::atomic<UINT64> intL1DetileUavBytes_{0ull};
    std::atomic<UINT64> rootPoolSmallBytes_{0ull};
    std::atomic<UINT64> rootPoolMedBytes_{0ull};
    std::atomic<UINT64> rootPoolLargeBytes_{0ull};
    std::atomic<UINT64> rootPoolXLargeBytes_{0ull};
    std::atomic<UINT64> rootPoolLiveCount_{0ull};
    std::atomic<UINT64> stgSlabPoolBytes_{0ull};
    std::atomic<UINT64> stgTexAheadBytes_{0ull};
    std::atomic<UINT64> stgHwRtBytes_{0ull};

    std::atomic<UINT64> reclaimTriggers_{0ull};
    std::atomic<INT64> lastReclaimMs_{-1};
    std::atomic<UINT64> lastReclaimExcessBytes_{0ull};
    std::atomic<bool> lastReclaimNoProgress_{false};
    std::atomic<bool> reclaimInProgress_{false};

    ReclaimCallback reclaimCallback_ = nullptr;
    void* reclaimCtx_ = nullptr;
};

using AdapterMemoryConfig = ScarlettVramBudget::AdapterMemoryConfig;
using VramBudgetSnapshot = ScarlettVramBudget::VramBudgetSnapshot;

}  // namespace pc_compat
