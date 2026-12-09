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
using physical_budget::ClassifyHeapBackingKind;
using physical_budget::ClassifyHeapPlace;
using physical_budget::ClassifyPoolBudgetClass;
using physical_budget::DriverVsInternalDelta;
using physical_budget::IsLiveResourceEvictionAllowed;
using physical_budget::MaintenanceReadPhase;
using physical_budget::PhysicalAccountMetrics;
using physical_budget::PhysicalAllocationLeaseTag;
using physical_budget::PhysicalBackingConsumer;
using physical_budget::PhysicalBackingConsumerName;
using physical_budget::PhysicalHeapBackingKind;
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

struct ScarlettVramBudgetTestAccess;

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
    static constexpr UINT64 kUmaSrvMaxTargetPercent = 35ull;

    static constexpr UINT64 kStagingTrimThresholdBytes = 128ull * kMiB;
    static constexpr UINT64 kStagingTrimTargetBytes = 48ull * kMiB;
    static constexpr UINT64 kStagingIdleTrimFrames = 8ull;
    static constexpr UINT64 kUmaStagingTrimThresholdBytes = 96ull * kMiB;
    static constexpr UINT64 kUmaStagingTrimTargetBytes = 24ull * kMiB;

    static constexpr UINT64 kDiscretePressuredStagingCapBytes = 32ull * kMiB;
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
        // Per-device feature captured at budget initialization so snapshots
        // report this budget's device, not the process-wide last query.
        bool gpuUploadHeapSupported = false;
    };

    // Actionable Cache-class trim plan (strictly kept mip/texture caches + idle staging;
    // NEVER triggers forced live-resource eviction).
    struct SmoothColdTrimPlan {
        bool shouldDrainRetired = false;
        bool shouldTrimIdleStaging = false;
        bool nonLocalSpillActive = false;
        UINT64 targetStagingBufferBytes = 0ull;
    };

    struct DynamicBudgetThresholds {
        bool isUma = false;
        bool isCacheCoherentUma = false;
        bool hasLocalBudget = false;
        bool hasNonLocalBudget = false;
        bool localUnderPressure = false;
        bool nonLocalUnderPressure = false;
        UINT64 localPressurePercent = 0ull;
        UINT64 availableLocalHeadroomBytes = 0ull;
        UINT64 availableLocalUploadHeadroomBytes = 0ull;
        UINT64 directUploadMaxBytes = 0ull;
        UINT64 barStagingBudgetBytes = 0ull;
        UINT64 barCopyMaxBytes = 0ull;
        UINT64 largeBufferSpillBytes = 0ull;
    };

    struct Stats {
        bool isUma = false;
        bool isCacheCoherentUma = false;
        UINT64 dedicatedBytes = 0ull;
        UINT64 targetL1Bytes = 0ull;
        UINT64 liveUmaL1Bytes = 0ull;
        UINT64 liveUmaL0Bytes = 0ull;
        UINT64 liveLazyDeferredUmaBytes = 0ull;
        UINT64 liveSrvTexL1Bytes = 0ull; // Logical SRV cache bytes across native heap locations.
        UINT64 liveInternalL1Bytes = 0ull;
        UINT64 livePooledGpuUploadBytes = 0ull;
        UINT64 liveGeometryCardBytes = 0ull;
        UINT64 liveStagingL0Bytes = 0ull;
        UINT64 liveInPlaceHeapBytes = 0ull;
        UINT64 liveHwRtL1Bytes = 0ull;
        UINT64 totalCardTrackedBytes = 0ull;
        UINT64 totalPcTrackedBytes = 0ull;
        UINT64 dxgiLocalBudgetBytes = 0ull;
        UINT64 dxgiLocalUsageBytes = 0ull;
        UINT64 dxgiNonLocalBudgetBytes = 0ull;
        UINT64 dxgiNonLocalUsageBytes = 0ull;
        UINT64 reclaimTriggers = 0ull;
        // Tagged placed-texture parent heaps for this budget, through native release.
        UINT64 budgetPlacedTexHeapBytes = 0ull;
        bool gpuUploadHeapSupported = false;
    };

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

    // -----------------------------------------------------------------------
    // Unified Physical Budget & 4-Class Policy API (P1-M5)
    // -----------------------------------------------------------------------

    [[nodiscard]] CardBudgetFigures QueryCardFigures(bool forceDxgiRefresh = false) const;

    // Class 1 (Cache): unreferenced kept mip/texture caches + excess empty sub-heaps.
    [[nodiscard]] UINT64 ComputeKeptCacheLimitBytes() const;
    [[nodiscard]] CacheTrimDecision ComputeKeptCacheTrimDecision(
        UINT64 currentKeptBytes,
        UINT64 currentStreamedFreeBytes = 0ull) const;
    [[nodiscard]] bool MayGrowStreamedHeaps(UINT64 upcomingHeapBytes) const;
    [[nodiscard]] static constexpr bool ShouldKeepSpareEmptySubHeap(
        size_t totalEmptyHeaps) noexcept
    {
        return !ShouldReleaseEmptySubHeap(totalEmptyHeaps);
    }

    enum class BufferL1Admission { Placeable, GpuOptimal };
    // Ordinary placeable buffers use the 80% ceiling. GPU-optimal title buffers use the
    // unified target, sharing the same per-poll reservation counter with ordinary grants.
    [[nodiscard]] bool MayPlaceInL1(
        UINT64 bytes, BufferL1Admission admission = BufferL1Admission::Placeable) const;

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
    // Charges the whole placed-texture parent heap to its native COM lease.
    // Snapshot attributes its occupied spans and unused capacity separately.
    HRESULT TagStreamedSubHeap(
        ID3D12Heap* heap,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::StreamedTexture) const noexcept;

    // Tiered WDDM residency priority helpers (P08). Controlled only by the
    // startup-latched PC_COMPAT_D3D12_RESIDENCY_PRIORITY environment variable
    // (default enabled; set 0 to disable); there is no runtime override.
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

    // Event telemetry for kept-cache drops.
    void RecordKeptCacheDropped(UINT64 count, UINT64 bytes) noexcept;

    // A06 non-invasive ledger call, mutex hold-time, entity-peak, and driver-delta
    // instrumentation. Querying this snapshot does not perturb the observed counters.
    // SnapshotPhysicalAccount and SnapshotEventCounters stay private on mainline
    // (see ScarlettVramBudgetTestAccess); only this observer is public.
    struct LedgerInstrumentationMetrics {
        UINT64 captureTelemetryCalls = 0ull;
        UINT64 dxgiRefreshCalls = 0ull;
        UINT64 dxgiDriverPollCalls = 0ull;
        UINT64 dxgiFastPathSkips = 0ull;
        UINT64 budgetMutexLocks = 0ull;
        UINT64 budgetMutexHoldUs = 0ull;
        UINT64 budgetMutexMaxHoldUs = 0ull;
        UINT64 peakUnattributedCardBytes = 0ull;
        UINT64 peakDemotedOrLagCardBytes = 0ull;
        UINT64 explicitZeroKeptDivergenceChecks = 0ull;
        bool explicitZeroKeptOverrideActive = false;
        DriverVsInternalDelta driverDelta{};
        PhysicalAccountMetrics account{};
    };

    [[nodiscard]] LedgerInstrumentationMetrics SnapshotLedgerInstrumentation(
        bool resetCallCounters = false) const noexcept;
    bool FormatA06LedgerTelemetrySummary(
        char* outBuf,
        size_t outBufBytes,
        bool resetCallCounters = false) const noexcept;

    // Clean, concise telemetry line for telemetry.txt (reports unified target,
    // dxgiLocal, 4-class breakdown, and Card vs Pc pool totals).
    bool FormatTelemetrySummary(
        char* outBuf,
        size_t outBufBytes,
        bool resetCounters = false,
        bool allowRefresh = true) const noexcept;
    [[nodiscard]] std::string FormatTelemetrySummary(bool resetCounters = false, bool allowRefresh = true) const;

    // -----------------------------------------------------------------------
    // Unified-target dynamic policy helpers (zero hardcoded XSS ceilings)
    // -----------------------------------------------------------------------

    bool IsL1UnderPressure() const;
    bool HasLocalUploadRoom(UINT64 allocationBytes) const;

    DynamicBudgetThresholds ComputeDynamicBudgetThresholds(UINT64 barSlabBytes = 8ull * kMiB) const;

    bool IsSrvCacheUnderPressure() const;
    bool IsNonLocalUnderPressure(UINT64 upcomingL0Bytes = 0ull) const;
    SmoothColdTrimPlan ComputeSmoothColdTrimPlan() const;
    SmoothColdTrimPlan ComputeSmoothColdTrimPlan(CardBudgetFigures& outFigures) const;

    // Pool-accounting adapters wired into PhysicalMemoryAccount. Charge a native
    // allocation through either its lease or its physical Record* callbacks.
    void RecordUmaAlloc(UINT64 bytes, bool isL1) noexcept;
    void RecordUmaFree(UINT64 bytes, bool isL1) noexcept;
    void RecordLazyUmaAlloc(uint64_t bytes) noexcept;
    void RecordLazyUmaFree(uint64_t bytes) noexcept;
    // Logical unique hosted SRV usage for the resolver cache cap.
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

private:
    friend struct ScarlettVramBudgetTestAccess;

    HRESULT SetNativeResidencyPriority(
        ID3D12Device* device,
        ID3D12Pageable* pageable,
        D3D12_RESIDENCY_PRIORITY priority) const noexcept;

    struct TelemetrySnapshot;

    static constexpr UINT64 ScalePercent(UINT64 value, UINT64 percent) noexcept
    {
        return (value / 100ull) * percent + ((value % 100ull) * percent) / 100ull;
    }

    bool RefreshMemoryInfoImpl(bool force) const;
    [[nodiscard]] bool IsResidencyPriorityActive() const noexcept;
    [[nodiscard]] PhysicalMemorySnapshot SnapshotPhysicalAccount() const noexcept;
    [[nodiscard]] BudgetEventCounters SnapshotEventCounters(bool reset = false) const noexcept;
    TelemetrySnapshot CaptureTelemetry(bool countInstrumentation = true) const;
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
    static UINT64 AvailableLocalHeadroomFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 AvailableNonLocalHeadroomFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeLocalPressurePercent(const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeNonLocalPressurePercentFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 AvailableLocalUploadHeadroomFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeDynamicDirectUploadMaxFromSnapshot(
        const CardBudgetFigures& fig,
        UINT64 uploadHeadroomBytes,
        UINT64 localPressurePercent) noexcept;
    static UINT64 ComputeDynamicBarStagingBudgetFromSnapshot(
        const CardBudgetFigures& fig,
        UINT64 uploadHeadroomBytes,
        bool nonLocalPressured) noexcept;
    static UINT64 ComputeDynamicBarCopyMaxFromSnapshot(
        const CardBudgetFigures& fig,
        UINT64 uploadHeadroomBytes,
        bool nonLocalPressured,
        UINT64 slabBytes) noexcept;
    static UINT64 ComputeDynamicLargeBufferSpillFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig,
        UINT64 availableLocalHeadroomBytes) noexcept;
    static UINT64 ComputeDynamicStagingTrimThresholdFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) noexcept;
    static UINT64 ComputeDynamicStagingTrimTargetFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig,
        UINT64 stagingTrimThresholdBytes,
        bool l0Pressured) noexcept;
    static DynamicBudgetThresholds ComputeDynamicBudgetThresholdsFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig,
        UINT64 barSlabBytes) noexcept;
    SmoothColdTrimPlan ComputeSmoothColdTrimPlanFromSnapshot(
        const TelemetrySnapshot& snap,
        const CardBudgetFigures& fig) const;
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
    mutable UINT64 localStreamedAtPollBytes_ = 0ull;
    mutable bool dxgiNonLocalBudgetKnown_ = false;
    mutable UINT64 dxgiNonLocalBudgetBytes_ = 0ull;
    mutable UINT64 dxgiNonLocalUsageBytes_ = 0ull;
    mutable bool hasPolledDxgi_ = false;
    // Under mutex_; Initialize invalidates the active ticket but never reuses it.
    mutable UINT64 nextDxgiPollTicket_ = 0ull;
    mutable UINT64 inFlightDxgiPollTicket_ = 0ull;
    mutable std::atomic<bool> hasLooked_{false};
    mutable std::atomic<UINT64> lastLookFrame_{0ull};
    mutable UINT64 streamedHeapsAtLookBytes_ = 0ull;
    mutable std::atomic<INT64> lastPollMs_{0};
    std::atomic<bool> canPollDxgi_{false};
    std::atomic<UINT64> currentFrameIndex_{0ull};

    // Placeable bytes granted in L1 since the last DXGI look.
    mutable std::atomic<UINT64> placedSinceLookBytes_{0ull};

    // Per-instance latched alias-pool sharing decision (once valid budget is observed).
    mutable std::atomic<int8_t> aliasShareDecision_{-1};

    // Event telemetry counters (DXGI looks, over-target/over-budget duration,
    // kept-cache drops, WDDM residency priorities).
    mutable std::atomic<UINT64> looksCount_{0ull};
    mutable std::atomic<UINT64> looksOverTargetCount_{0ull};
    mutable std::atomic<UINT64> looksOverBudgetCount_{0ull};
    mutable std::atomic<UINT64> overTargetMs_{0ull};
    mutable std::atomic<UINT64> overBudgetMs_{0ull};
    mutable INT64 lastPressureSampleMs_ = -1;
    mutable bool wasOverTarget_ = false;
    mutable bool wasOverBudget_ = false;
    mutable std::atomic<UINT64> residencyPriorityApplied_{0ull};
    mutable std::atomic<UINT64> residencyPriorityFailed_{0ull};
    mutable std::atomic<UINT64> keptDroppedCount_{0ull};
    mutable std::atomic<UINT64> keptDroppedBytes_{0ull};

    // A06 ledger call, lock-hold, and driver-delta high-water counters.
    mutable std::atomic<UINT64> captureTelemetryCalls_{0ull};
    mutable std::atomic<UINT64> dxgiRefreshCalls_{0ull};
    mutable std::atomic<UINT64> dxgiDriverPollCalls_{0ull};
    mutable std::atomic<UINT64> dxgiFastPathSkips_{0ull};
    mutable std::atomic<UINT64> budgetMutexLocks_{0ull};
    mutable std::atomic<UINT64> budgetMutexHoldQpcTicks_{0ull};
    mutable std::atomic<UINT64> budgetMutexMaxHoldQpcTicks_{0ull};
    mutable std::atomic<UINT64> peakUnattributedCardBytes_{0ull};
    mutable std::atomic<UINT64> peakDemotedOrLagCardBytes_{0ull};
    mutable std::atomic<UINT64> explicitZeroKeptDivergenceChecks_{0ull};
    mutable std::atomic<UINT64> streamGrowthRejections_{0ull};
    mutable std::atomic<bool> explicitStreamRejectWarned_{false};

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

// Test-only access to the budget snapshots and predicate that have no
// production readers outside ScarlettVramBudget itself.
struct ScarlettVramBudgetTestAccess {
    [[nodiscard]] static bool IsResidencyPriorityActive(const ScarlettVramBudget& budget) noexcept
    {
        return budget.IsResidencyPriorityActive();
    }

    [[nodiscard]] static PhysicalMemorySnapshot SnapshotPhysicalAccount(
        const ScarlettVramBudget& budget) noexcept
    {
        return budget.SnapshotPhysicalAccount();
    }

    [[nodiscard]] static BudgetEventCounters SnapshotEventCounters(
        const ScarlettVramBudget& budget, bool reset = false) noexcept
    {
        return budget.SnapshotEventCounters(reset);
    }
};

}  // namespace pc_compat
