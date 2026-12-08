#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace pc_compat {

// Standalone, thread-safe GPU memory budget & placement coordinator for
// Scarlett-to-PC D3D12 translation.
//
// Supports both:
//   1. Windows UMA / integrated GPUs (including CacheCoherentUMA):
//      Single shared physical pool with OS + game CPU xmem headroom, optional
//      write-back L0 heap for non-RT CPU-written buffers, and elastic SRV cache.
//   2. Discrete GPUs (any VRAM size: 4 GB .. 24+ GB):
//      One local budget shared by native resources and the SRV texture cache.
//      RT/DS and GPU buffers prefer L1, and large CPU-written buffers prefer
//      L0 when non-local memory has room.
class ScarlettVramBudget {
public:
    static constexpr UINT64 kKiB = 1024ull;
    static constexpr UINT64 kMiB = 1024ull * 1024ull;
    static constexpr UINT64 kGiB = 1024ull * 1024ull * 1024ull;

    static constexpr UINT64 kDxgiPollIntervalMs = 100ull;
    static constexpr UINT64 kLargeBufferThresholdBytes = 16ull * kMiB;
    static constexpr UINT64 kDefaultReclaimCooldownMs = 2000ull;
    static constexpr UINT64 kReclaimSrvHysteresisBytes = 64ull * kMiB;

    static constexpr UINT64 kDxgiLocalTargetPercent = 82ull;
    static constexpr UINT64 kDiscreteSrvLocalTargetPercent = 85ull;
    static constexpr UINT64 kDiscreteSrvMinCapBytes = 256ull * kMiB;
    static constexpr UINT64 kDiscreteSrvFloorMaxBytes = 512ull * kMiB;
    static constexpr UINT64 kDxgiPressurePercent = 85ull;
    static constexpr UINT64 kDxgiCriticalPressurePercent = 95ull;
    static constexpr UINT64 kSrvReclaimTrimTargetPercent = 90ull;
    static constexpr UINT64 kSrvCachePressurePercent = 88ull;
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

    // Smooth incremental cold-LRU trim policy (prevents emergency VRAM reclaim spikes
    // and protects hot active scene textures from popping out).
    static constexpr UINT64 kColdTrimHysteresisPercent = 4ull;
    static constexpr UINT64 kColdTrimMaxStepBytes = 64ull * kMiB;
    static constexpr UINT64 kColdTrimNonLocalGentleStepBytes = 32ull * kMiB;
    static constexpr UINT64 kColdTrimHighPressureStepBytes = 128ull * kMiB;
    static constexpr UINT64 kColdTrimMinStepBytes = 16ull * kMiB;
    static constexpr UINT64 kStagingTrimThresholdBytes = 128ull * kMiB;
    static constexpr UINT64 kStagingTrimTargetBytes = 48ull * kMiB;
    static constexpr UINT64 kStagingIdleTrimFrames = 8ull;
    static constexpr UINT64 kUmaStagingTrimThresholdBytes = 96ull * kMiB;
    static constexpr UINT64 kUmaStagingTrimTargetBytes = 24ull * kMiB;

    // Partitioned XSS 8 GiB / 8 GiB discrete GPU domain ceilings (R1).
    static constexpr UINT64 kXssUmaL1CeilingBytes = 1400ull * kMiB;
    static constexpr UINT64 kXssUmaL1RtDsReserveBytes = 500ull * kMiB;
    static constexpr UINT64 kXssSrvTexCeilingBytes = 1800ull * kMiB;
    static constexpr UINT64 kXssHwRtCeilingBytes = 700ull * kMiB;
    static constexpr UINT64 kXssInternalL1CeilingBytes = 300ull * kMiB;
    static constexpr UINT64 kXssStagingCeilingBytes = 384ull * kMiB;
    static constexpr UINT64 kXssNonLocalTotalCeilingBytes = 1800ull * kMiB;
    static constexpr UINT64 kXssNonLocalSoftTrimBytes = 1152ull * kMiB;
    static constexpr UINT64 kXssStagingSoftTrimThresholdBytes = 80ull * kMiB;
    static constexpr UINT64 kXssStagingSoftTrimTargetBytes = 24ull * kMiB;
    static constexpr UINT64 kXssHighCommitPrivateTriggerBytes = 9728ull * kMiB;
    static constexpr UINT64 kXssHighCommitSrvSoftTargetBytes = 1450ull * kMiB;

    // Local / non-local trim pressure thresholds (budget-proportional non-local spill).
    static constexpr UINT64 kColdSlotEvictLocalTriggerPercent = 82ull;
    static constexpr UINT64 kColdSlotEvictHighLocalPercent = 88ull;
    static constexpr UINT64 kColdSlotEvictNonLocalTriggerPercent = 65ull;
    static constexpr UINT64 kColdSlotEvictNonLocalSpillMinLocalPercent = 60ull;
    static constexpr UINT64 kNonLocalSpillSoftPercent = 50ull;
    static constexpr UINT64 kNonLocalSpillHardPercent = 70ull;
    static constexpr UINT64 kNonLocalSpillSoftMinBytes = 2048ull * kMiB;
    static constexpr UINT64 kNonLocalSpillHardMinBytes = 3072ull * kMiB;

    // Adaptive available-VRAM SRV ceiling & Copy-Queue pre-upload / staging pool caps.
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

    struct AdapterMemoryConfig {
        bool isUma = false;
        bool isCacheCoherentUma = false;
        UINT64 dedicatedVideoMemoryBytes = 0;
        UINT64 sharedSystemMemoryBytes = 0;
        Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
    };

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
        UINT64 dedicatedBytes = 0;
        UINT64 targetL1Bytes = 0;
        UINT64 liveUmaL1Bytes = 0;
        UINT64 liveUmaL0Bytes = 0;
        UINT64 liveLazyDeferredUmaBytes = 0;
        UINT64 liveSrvTexL1Bytes = 0;
        UINT64 liveInternalL1Bytes = 0;
        UINT64 livePooledGpuUploadBytes = 0;
        UINT64 liveStaticGeoGpuUploadBytes = 0;
        UINT64 liveStagingL0Bytes = 0;
        UINT64 liveInPlaceHeapBytes = 0;
        UINT64 dxgiLocalBudgetBytes = 0;
        UINT64 dxgiLocalUsageBytes = 0;
        UINT64 dxgiNonLocalBudgetBytes = 0;
        UINT64 dxgiNonLocalUsageBytes = 0;
        UINT64 availableLocalHeadroomBytes = 0;
        UINT64 availableNonLocalHeadroomBytes = 0;
        UINT64 recommendedSrvTexCapBytes = 0;
        UINT64 adaptiveAvailableSrvCapBytes = 0;
        UINT64 aheadUploadBudgetBytes = 0;
        UINT64 tightStagingPoolCapBytes = 0;
        UINT64 dynamicLargeBufferSpillBytes = 0;
        UINT64 dynamicStagingTrimThresholdBytes = 0;
        UINT64 dynamicStagingTrimTargetBytes = 0;
        UINT64 reclaimTriggers = 0;
        UINT64 liveHwRtL1Bytes = 0;
        UINT64 hwRtCeilingBytes = 0;
        UINT64 umaL1CeilingBytes = 0;
        UINT64 srvTexCeilingBytes = 0;
        UINT64 stagingCeilingBytes = 0;
    };
    using VramBudgetSnapshot = Stats;

    using ReclaimCallback = void (*)(void* ctx, UINT64 targetSrvTexBytes, bool l0Pressure);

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

    // Adapter setup and throttled DXGI memory info refresh.
    void Initialize(const AdapterMemoryConfig& config);
    bool RefreshMemoryInfo(bool force = false);

    // Dynamic cap, pressure, and smooth trim policy queries.
    UINT64 ComputeDynamicSrvTextureCapBytes(bool forceDxgiRefresh = false) const;
    UINT64 ComputeSrvWorkingSetFloorBytes() const noexcept;
    bool IsL1UnderPressure() const;
    bool HasLocalUploadRoom(UINT64 allocationBytes) const;

    DynamicBudgetThresholds ComputeDynamicBudgetThresholds(
        UINT64 barSlabBytes = 8ull * kMiB,
        UINT64 hostPhysicalRamBytes = 0ull,
        bool forceDxgiRefresh = false) const;

    bool IsSrvCacheUnderPressure() const;
    SmoothColdTrimPlan ComputeSmoothColdTrimPlan(bool forceDxgiRefresh = false) const;

    // Live allocation and deallocation accounting across L1 / L0 pools.
    void RecordUmaAlloc(UINT64 bytes, bool isL1) noexcept;
    void RecordUmaFree(UINT64 bytes, bool isL1) noexcept;
    void RecordLazyUmaAlloc(uint64_t bytes) noexcept;
    void RecordLazyUmaFree(uint64_t bytes) noexcept;
    void RecordSrvTextureAlloc(uint64_t bytes) noexcept;
    void RecordSrvTextureFree(uint64_t bytes) noexcept;
    void RecordInternalL1Alloc(uint64_t bytes) noexcept;
    void RecordInternalL1Free(uint64_t bytes) noexcept;
    void RecordStagingAlloc(UINT64 bytes) noexcept;
    void RecordPooledGpuUploadAlloc(UINT64 bytes) noexcept;
    void RecordPooledGpuUploadFree(UINT64 bytes) noexcept;
    void RecordStaticGeoGpuUploadAlloc(UINT64 bytes) noexcept;
    void RecordStaticGeoGpuUploadFree(UINT64 bytes) noexcept;
    void RecordStagingFree(UINT64 bytes) noexcept;
    void RecordInPlaceHeapAlloc(UINT64 bytes) noexcept;
    void RecordInPlaceHeapFree(UINT64 bytes) noexcept;
    void RecordHwRtAlloc(UINT64 bytes) noexcept;
    void RecordHwRtFree(UINT64 bytes) noexcept;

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
        StaticSlabL0 = 4u,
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
        UINT64 stgStaticSlabL0Bytes = 0ull;
    };

    [[nodiscard]] UINT64 LiveHwRtBytes() const noexcept
    {
        return liveHwRtL1Bytes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] UINT64 LiveUmaL1Bytes() const noexcept
    {
        return liveUmaL1Bytes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] UINT64 LiveInternalL1Bytes() const noexcept
    {
        return liveInternalL1Bytes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] UINT64 LivePooledGpuUploadBytes() const noexcept
    {
        return livePooledGpuUploadBytes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] UINT64 LiveStaticGeoGpuUploadBytes() const noexcept
    {
        return liveStaticGeoGpuUploadBytes_.load(std::memory_order_acquire);
    }
    void RecordInternalL1SubAlloc(InternalL1Sub sub, UINT64 bytes) noexcept
    {
        if (bytes == 0ull || sub == InternalL1Sub::Other) return;
        AtomicSatAddSub(InternalL1SubCounter(sub), bytes);
        if (sub == InternalL1Sub::RootPool) {
            AtomicSatAddSub(RootPoolBucketCounter(bytes), bytes);
            rootPoolLiveCount_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    void RecordInternalL1SubFree(InternalL1Sub sub, UINT64 bytes) noexcept
    {
        if (bytes == 0ull || sub == InternalL1Sub::Other) return;
        AtomicSatSubSub(InternalL1SubCounter(sub), bytes);
        if (sub == InternalL1Sub::RootPool) {
            AtomicSatSubSub(RootPoolBucketCounter(bytes), bytes);
            AtomicSatSubSub(rootPoolLiveCount_, 1ull);
        }
    }
    void RecordStagingSubAlloc(StagingSub sub, UINT64 bytes) noexcept
    {
        if (bytes == 0ull || sub == StagingSub::Other) return;
        AtomicSatAddSub(StagingSubCounter(sub), bytes);
    }
    void RecordStagingSubFree(StagingSub sub, UINT64 bytes) noexcept
    {
        if (bytes == 0ull || sub == StagingSub::Other) return;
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
            stgStaticSlabL0Bytes_.load(std::memory_order_relaxed),
        };
    }
    [[nodiscard]] UINT64 UmaL1CeilingBytes() const noexcept;
    [[nodiscard]] UINT64 UmaL1NonRtDsCeilingBytes() const noexcept;
    [[nodiscard]] UINT64 SrvTexCeilingBytes() const noexcept;
    [[nodiscard]] UINT64 HwRtCeilingBytes() const noexcept;
    [[nodiscard]] UINT64 InternalL1CeilingBytes() const noexcept;
    [[nodiscard]] UINT64 StagingCeilingBytes() const noexcept;
    [[nodiscard]] bool CanAllocateHwRt(UINT64 upcomingBytes) const noexcept;
    [[nodiscard]] bool IsUmaL1OverCeiling() const noexcept;
    [[nodiscard]] bool WouldExceedUmaL1Ceiling(UINT64 upcomingBytes, bool isRtOrDs = true) const noexcept;
    [[nodiscard]] bool IsNonLocalUnderPressure(UINT64 upcomingL0Bytes = 0ull) const;

    // Reclaim callback registration and pressure-driven reclaim trigger.
    void RegisterReclaimCallback(ReclaimCallback fn, void* ctx);
    bool TriggerReclaimIfNeeded(UINT64 upcomingL1Bytes = 0);

    // Telemetry snapshots and heap property translation.
    Stats SnapshotStats() const;
    VramBudgetSnapshot GetSnapshot() const;

    UINT64 StagingBytes() const noexcept
    {
        return liveStagingL0Bytes_.load(std::memory_order_acquire);
    }

    UINT64 LiveSrvTextureBytes() const noexcept
    {
        return liveSrvTexL1Bytes_.load(std::memory_order_acquire);
    }

private:
    struct TelemetrySnapshot;

    UINT64 SrvTextureBytes() const noexcept
    {
        return liveSrvTexL1Bytes_.load(std::memory_order_acquire);
    }

    static constexpr UINT64 ScalePercent(UINT64 value, UINT64 percent) noexcept
    {
        return (value / 100ull) * percent + ((value % 100ull) * percent) / 100ull;
    }

    // Internal DXGI refresh and point-in-time telemetry snapshot calculations.
    bool RefreshMemoryInfoImpl(bool force) const;
    TelemetrySnapshot CaptureTelemetry() const;

    static UINT64 ComputeTargetL1FromSnapshot(const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeSrvTargetL1FromSnapshot(const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeDiscreteSrvFloorFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 target) noexcept;
    static UINT64 ComputeSrvCapFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 upcomingUmaBytes) noexcept;
    static UINT64 ComputeAdaptiveAvailableSrvCapFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeAheadUploadBudgetFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 hostPhysicalRamBytes) noexcept;
    static UINT64 ComputeTightStagingPoolCapFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static bool IsL1UnderPressureFromSnapshot(const TelemetrySnapshot& snap) noexcept;
    static UINT64 AvailableLocalHeadroomFromSnapshot(const TelemetrySnapshot& snap) noexcept;
    static UINT64 AvailableUmaHeadroomFromSnapshot(const TelemetrySnapshot& snap) noexcept;
    static UINT64 AvailableNonLocalHeadroomFromSnapshot(const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeLocalPressurePercentFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeNonLocalPressurePercentFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 AvailableLocalUploadHeadroomFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeDynamicDirectUploadMaxFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeDynamicBarStagingBudgetFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeDynamicBarCopyMaxFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 slabBytes) noexcept;
    static UINT64 ComputeDynamicLargeBufferSpillFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeDynamicStagingTrimThresholdFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static UINT64 ComputeDynamicStagingTrimTargetFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;
    static DynamicBudgetThresholds ComputeDynamicBudgetThresholdsFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 barSlabBytes,
        UINT64 hostPhysicalRamBytes) noexcept;
    static bool IsSrvCacheUnderPressureFromSnapshot(const TelemetrySnapshot& snap) noexcept;
    static bool IsL0UnderPressureFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 upcomingL0Bytes = 0ull) noexcept;
    static SmoothColdTrimPlan ComputeSmoothColdTrimPlanFromSnapshot(
        const TelemetrySnapshot& snap) noexcept;

    mutable std::mutex mutex_;
    AdapterMemoryConfig config_{};
    mutable bool dxgiLocalBudgetKnown_ = false;
    mutable UINT64 dxgiLocalBudgetBytes_ = 0;
    mutable UINT64 dxgiLocalUsageBytes_ = 0;
    mutable UINT64 liveSrvAtLocalPollBytes_ = 0;
    mutable bool dxgiNonLocalBudgetKnown_ = false;
    mutable UINT64 dxgiNonLocalBudgetBytes_ = 0;
    mutable UINT64 dxgiNonLocalUsageBytes_ = 0;
    mutable bool hasPolledDxgi_ = false;
    mutable std::atomic<INT64> lastPollMs_{0};
    std::atomic<bool> canPollDxgi_{false};

    static void AtomicSatAddSub(std::atomic<UINT64>& c, UINT64 delta) noexcept
    {
        UINT64 cur = c.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = (cur > (UINT64_MAX - delta)) ? UINT64_MAX : (cur + delta);
            if (c.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) return;
        }
    }
    static void AtomicSatSubSub(std::atomic<UINT64>& c, UINT64 delta) noexcept
    {
        UINT64 cur = c.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = (cur > delta) ? (cur - delta) : 0ull;
            if (c.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) return;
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
        case StagingSub::StaticSlabL0: return stgStaticSlabL0Bytes_;
        default: return stgSlabPoolBytes_;
        }
    }

    std::atomic<UINT64> liveUmaL1Bytes_{0};
    std::atomic<UINT64> liveUmaL0Bytes_{0};
    std::atomic<uint64_t> liveLazyDeferredUmaBytes_{0u};
    std::atomic<UINT64> liveSrvTexL1Bytes_{0};
    std::atomic<UINT64> liveInternalL1Bytes_{0};
    std::atomic<UINT64> livePooledGpuUploadBytes_{0};
    std::atomic<UINT64> liveStaticGeoGpuUploadBytes_{0};
    std::atomic<UINT64> liveStagingL0Bytes_{0};
    std::atomic<UINT64> liveInPlaceHeapBytes_{0};
    std::atomic<UINT64> liveHwRtL1Bytes_{0};
    std::atomic<UINT64> intL1ShadowHeapBytes_{0};
    std::atomic<UINT64> intL1AliasMgrBytes_{0};
    std::atomic<UINT64> intL1PageDirBytes_{0};
    std::atomic<UINT64> intL1RootPoolBytes_{0};
    std::atomic<UINT64> intL1DetileUavBytes_{0};
    std::atomic<UINT64> rootPoolSmallBytes_{0};
    std::atomic<UINT64> rootPoolMedBytes_{0};
    std::atomic<UINT64> rootPoolLargeBytes_{0};
    std::atomic<UINT64> rootPoolXLargeBytes_{0};
    std::atomic<UINT64> rootPoolLiveCount_{0};
    std::atomic<UINT64> stgSlabPoolBytes_{0};
    std::atomic<UINT64> stgTexAheadBytes_{0};
    std::atomic<UINT64> stgHwRtBytes_{0};
    std::atomic<UINT64> stgStaticSlabL0Bytes_{0};
    std::atomic<UINT64> reclaimTriggers_{0};
    std::atomic<INT64> lastReclaimMs_{-1};
    std::atomic<UINT64> lastReclaimSrvExcessBytes_{0};
    std::atomic<bool> lastReclaimWasDxgiCritical_{false};
    std::atomic<bool> lastReclaimNoProgress_{false};
    std::atomic<bool> reclaimInProgress_{false};

    ReclaimCallback reclaimCallback_ = nullptr;
    void* reclaimCtx_ = nullptr;
};

using AdapterMemoryConfig = ScarlettVramBudget::AdapterMemoryConfig;
using VramBudgetSnapshot = ScarlettVramBudget::VramBudgetSnapshot;

}  // namespace pc_compat
