#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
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

    static constexpr UINT64 kDxgiLocalTargetPercent = 80ull;
    static constexpr UINT64 kDiscreteSrvLocalTargetPercent = 92ull;
    static constexpr UINT64 kDiscreteSrvHeadroomBytes = 256ull * kMiB;
    static constexpr UINT64 kDiscreteDriverOverheadBytes = 256ull * kMiB;
    static constexpr UINT64 kDiscreteSrvMinCapBytes = 256ull * kMiB;
    static constexpr UINT64 kDiscreteSrvFloorMaxBytes = 512ull * kMiB;
    static constexpr UINT64 kDiscreteSrvMaxTargetPercent = 74ull;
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
    static constexpr UINT64 kColdTrimMinAgeFrames = 120ull;
    static constexpr UINT64 kColdTrimHotProtectFrames = 8ull;
    static constexpr UINT64 kStagingTrimThresholdBytes = 256ull * kMiB;
    static constexpr UINT64 kStagingTrimTargetBytes = 64ull * kMiB;
    static constexpr UINT64 kUmaStagingTrimThresholdBytes = 96ull * kMiB;
    static constexpr UINT64 kUmaStagingTrimTargetBytes = 24ull * kMiB;

    // Bindless / cold-slot LRU eviction policy (8 GB VRAM guard).
    static constexpr UINT64 kColdSlotEvictLocalTriggerPercent = 82ull;
    static constexpr UINT64 kColdSlotEvictHighLocalPercent = 88ull;
    static constexpr UINT64 kColdSlotEvictNonLocalTriggerPercent = 65ull;
    static constexpr UINT64 kColdSlotEvictNonLocalSpillBytes = 2048ull * kMiB;
    static constexpr UINT64 kColdSlotEvictNonLocalHardSpillBytes = 3072ull * kMiB;
    static constexpr UINT64 kColdSlotEvictNonLocalSpillMinLocalPercent = 60ull;
    static constexpr UINT64 kColdSlotMinAgeFrames = 90ull;
    static constexpr UINT64 kColdSlotHighPressureMinAgeFrames = 30ull;
    static constexpr UINT64 kColdSlotNonLocalGentleMaxEvictPerFrame = 32ull;
    static constexpr UINT64 kColdSlotMaxEvictPerFrame = 64ull;
    static constexpr UINT64 kColdSlotHighPressureMaxEvictPerFrame = 192ull;

    // Adaptive available-VRAM SRV ceiling & Copy-Queue pre-upload / staging pool caps.
    static constexpr UINT64 kHostHighRamThresholdBytes = 16ull * kGiB - 512ull * kMiB;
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

    enum class PlacementHeap : uint8_t {
        DefaultL1 = 0,
        SharedL0 = 1,
        UmaCacheCoherentL0 = 2
    };

    struct PlacementDecision {
        PlacementHeap heap = PlacementHeap::DefaultL1;
        bool shouldReclaimL1 = false;
        bool l0Pressure = false;
        UINT64 recommendedSrvTexCapBytes = 0;
    };

    struct SmoothColdTrimPlan {
        bool shouldTrimColdSrv = false;
        bool shouldDrainRetired = false;
        bool shouldTrimIdleStaging = false;
        UINT64 targetSrvTexBytes = 0ull;
        UINT64 maxTrimStepBytes = 0ull;
        UINT64 targetStagingBufferBytes = 0ull;
        UINT64 pressurePercent = 0ull;
        bool shouldEvictColdBindlessSlots = false;
        bool nonLocalSpillActive = false;
        UINT64 actualLocalPercent = 0ull;
        UINT64 nonLocalPressurePercent = 0ull;
        UINT64 coldSlotTargetEvictCount = 0ull;
        UINT64 coldSlotMinAgeFrames = kColdSlotMinAgeFrames;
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
    };
    using VramBudgetSnapshot = Stats;

    using ReclaimCallback = void (*)(void* ctx, UINT64 targetSrvTexBytes, bool l0Pressure);

    ScarlettVramBudget() noexcept = default;
    ~ScarlettVramBudget() noexcept = default;

    ScarlettVramBudget(const ScarlettVramBudget&) = delete;
    ScarlettVramBudget& operator=(const ScarlettVramBudget&) = delete;

    static void SetPrimaryInstance(const std::shared_ptr<ScarlettVramBudget>& budget) noexcept
    {
        auto& slot = PrimaryInstanceSlot();
        std::lock_guard<std::mutex> lock(slot.mutex);
        slot.instance = budget;
    }

    static std::shared_ptr<ScarlettVramBudget> GetPrimaryInstance() noexcept
    {
        auto& slot = PrimaryInstanceSlot();
        std::lock_guard<std::mutex> lock(slot.mutex);
        return slot.instance.lock();
    }

    static constexpr UINT64 ComputeReclaimTrimTargetBytes(UINT64 srvCapBytes) noexcept
    {
        return ScalePercent(srvCapBytes, kSrvReclaimTrimTargetPercent);
    }

    static UINT64 QueryHostTotalPhysicalMemoryBytes() noexcept
    {
        static const UINT64 kTotalPhys = []() noexcept -> UINT64 {
            MEMORYSTATUSEX memStatus{};
            memStatus.dwLength = sizeof(memStatus);
            if (GlobalMemoryStatusEx(&memStatus) != 0 && memStatus.ullTotalPhys > 0ull) {
                return static_cast<UINT64>(memStatus.ullTotalPhys);
            }
            return 0ull;
        }();
        return kTotalPhys;
    }

    static UINT64 DefaultCopyAheadInFlightBudgetBytes(UINT64 hostPhysicalRamBytes = 0ull) noexcept
    {
        const UINT64 physRam = (hostPhysicalRamBytes > 0ull)
            ? hostPhysicalRamBytes
            : QueryHostTotalPhysicalMemoryBytes();
        return (physRam >= kHostHighRamThresholdBytes)
            ? kDiscreteAheadHighRamBudgetBytes
            : kDiscreteAheadLowRamBudgetBytes;
    }

    void Initialize(const AdapterMemoryConfig& config)
    {
        bool hasAdapter = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            config_ = config;
            config_.isCacheCoherentUma = config.isUma && config.isCacheCoherentUma;
            useMockMemoryInfo_ = false;
            dxgiLocalBudgetKnown_ = false;
            dxgiLocalBudgetBytes_ = 0;
            dxgiLocalUsageBytes_ = 0;
            liveSrvAtLocalPollBytes_ = 0;
            dxgiNonLocalBudgetKnown_ = false;
            dxgiNonLocalBudgetBytes_ = 0;
            dxgiNonLocalUsageBytes_ = 0;
            hasPolledDxgi_ = false;
            lastPollMs_.store(0, std::memory_order_relaxed);
            lastReclaimMs_.store(-1, std::memory_order_relaxed);
            lastReclaimSrvExcessBytes_.store(0ull, std::memory_order_relaxed);
            lastReclaimWasDxgiCritical_.store(false, std::memory_order_relaxed);
            reclaimSuppressed_.store(0ull, std::memory_order_relaxed);
            coldSlotEvictions_.store(0ull, std::memory_order_relaxed);
            coldSlotEvictedBytes_.store(0ull, std::memory_order_relaxed);
            hasAdapter = (config_.adapter3 != nullptr);
            canPollDxgi_.store(hasAdapter, std::memory_order_release);
        }
        if (hasAdapter) {
            RefreshMemoryInfo(true);
        }
    }

    bool RefreshMemoryInfo(bool force = false)
    {
        return RefreshMemoryInfoImpl(force);
    }

    void SetMockMemoryInfoForTest(
        UINT64 localBudget,
        UINT64 localUsage,
        UINT64 nonLocalBudget,
        UINT64 nonLocalUsage)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        useMockMemoryInfo_ = true;
        canPollDxgi_.store(false, std::memory_order_release);
        dxgiLocalBudgetKnown_ = localBudget > 0ull;
        dxgiLocalBudgetBytes_ = localBudget;
        dxgiLocalUsageBytes_ = localUsage;
        liveSrvAtLocalPollBytes_ = SrvTextureBytes();
        dxgiNonLocalBudgetKnown_ = nonLocalBudget > 0ull;
        dxgiNonLocalBudgetBytes_ = nonLocalBudget;
        dxgiNonLocalUsageBytes_ = nonLocalUsage;
        hasPolledDxgi_ = true;
        lastPollMs_.store(NowMs(), std::memory_order_relaxed);
    }

    PlacementDecision DecideUmaResourcePlacement(
        UINT64 estBytes,
        bool isRtOrDs,
        bool isBuffer,
        bool isCpuWritten) const
    {
        RefreshMemoryInfoImpl(false);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return DecideFromSnapshot(snap, estBytes, isRtOrDs, isBuffer, isCpuWritten);
    }

    UINT64 ComputeDynamicSrvTextureCapBytes(bool forceDxgiRefresh = false) const
    {
        RefreshMemoryInfoImpl(forceDxgiRefresh);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return ComputeSrvCapFromSnapshot(snap, 0ull);
    }

    UINT64 ComputeSrvWorkingSetFloorBytes() const noexcept
    {
        const TelemetrySnapshot snap = CaptureTelemetry();
        if (snap.isUma) {
            return kUmaSrvMinCapBytes;
        }
        const UINT64 target = ComputeSrvTargetL1FromSnapshot(snap);
        return ComputeDiscreteSrvFloorFromSnapshot(snap, target);
    }

    // Available SRV capacity within the local target. UMA also reserves room
    // for the title's CPU allocations in the shared physical pool.
    UINT64 ComputeAdaptiveAvailableVramSrvCapBytes(bool forceDxgiRefresh = false) const
    {
        RefreshMemoryInfoImpl(forceDxgiRefresh);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return ComputeAdaptiveAvailableSrvCapFromSnapshot(snap);
    }

    UINT64 ComputeAheadUploadBudgetBytes(UINT64 hostPhysicalRamBytes = 0ull) const noexcept
    {
        RefreshMemoryInfoImpl(false);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return ComputeAheadUploadBudgetFromSnapshot(snap, hostPhysicalRamBytes);
    }

    UINT64 ComputeTightStagingPoolCapBytes() const noexcept
    {
        RefreshMemoryInfoImpl(false);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return ComputeTightStagingPoolCapFromSnapshot(snap);
    }

    bool IsL1UnderPressure() const
    {
        RefreshMemoryInfoImpl(false);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return IsL1UnderPressureFromSnapshot(snap);
    }

    bool HasLocalBudgetInfo() const noexcept
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return snap.dxgiLocalBudgetKnown || ComputeTargetL1FromSnapshot(snap) > 0ull;
    }

    UINT64 AvailableLocalHeadroomBytes() const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return AvailableLocalHeadroomFromSnapshot(snap);
    }

    UINT64 AvailableNonLocalHeadroomBytes() const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return AvailableNonLocalHeadroomFromSnapshot(snap);
    }

    // Remaining discrete local VRAM available for BAR / GPU_UPLOAD direct mapping
    // after holding back a safety reserve so RT/DS/UAV/textures do not OOM.
    UINT64 AvailableLocalUploadHeadroomBytes() const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return AvailableLocalUploadHeadroomFromSnapshot(snap);
    }

    bool HasLocalUploadRoom(UINT64 allocationBytes) const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        const UINT64 uploadHeadroom = AvailableLocalUploadHeadroomFromSnapshot(snap);
        return !snap.isUma && uploadHeadroom > 0ull && allocationBytes <= uploadHeadroom;
    }

    UINT64 ComputeDynamicDirectUploadMaxBytes() const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return ComputeDynamicDirectUploadMaxFromSnapshot(snap);
    }

    UINT64 ComputeDynamicBarStagingBudgetBytes() const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return ComputeDynamicBarStagingBudgetFromSnapshot(snap);
    }

    UINT64 ComputeDynamicBarCopyMaxBytes(UINT64 slabBytes = 8ull * kMiB) const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return ComputeDynamicBarCopyMaxFromSnapshot(snap, slabBytes);
    }

    UINT64 ComputeDynamicLargeBufferSpillBytes() const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return ComputeDynamicLargeBufferSpillFromSnapshot(snap);
    }

    UINT64 ComputeDynamicStagingTrimThresholdBytes() const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return ComputeDynamicStagingTrimThresholdFromSnapshot(snap);
    }

    UINT64 ComputeDynamicStagingTrimTargetBytes() const
    {
        RefreshMemoryInfoImpl(false);
        const auto snap = CaptureTelemetry();
        return ComputeDynamicStagingTrimTargetFromSnapshot(snap);
    }

    DynamicBudgetThresholds ComputeDynamicBudgetThresholds(
        UINT64 barSlabBytes = 8ull * kMiB,
        UINT64 hostPhysicalRamBytes = 0ull,
        bool forceDxgiRefresh = false) const
    {
        RefreshMemoryInfoImpl(forceDxgiRefresh);
        const auto snap = CaptureTelemetry();
        return ComputeDynamicBudgetThresholdsFromSnapshot(snap, barSlabBytes, hostPhysicalRamBytes);
    }

    bool IsSrvCacheUnderPressure() const
    {
        RefreshMemoryInfoImpl(false);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return IsSrvCacheUnderPressureFromSnapshot(snap);
    }

    bool IsL0UnderPressure() const
    {
        RefreshMemoryInfoImpl(false);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return IsL0UnderPressureFromSnapshot(snap);
    }

    SmoothColdTrimPlan ComputeSmoothColdTrimPlan(bool forceDxgiRefresh = false) const
    {
        RefreshMemoryInfoImpl(forceDxgiRefresh);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return ComputeSmoothColdTrimPlanFromSnapshot(snap);
    }

    bool ShouldEvictColdBindlessSlots(bool forceDxgiRefresh = false) const
    {
        RefreshMemoryInfoImpl(forceDxgiRefresh);
        const TelemetrySnapshot snap = CaptureTelemetry();
        return ComputeSmoothColdTrimPlanFromSnapshot(snap).shouldEvictColdBindlessSlots;
    }

    void RecordColdSlotEvictions(UINT64 slotCount, UINT64 estimatedBytes) noexcept
    {
        if (slotCount > 0ull) {
            AtomicSatAdd(coldSlotEvictions_, slotCount);
        }
        if (estimatedBytes > 0ull) {
            AtomicSatAdd(coldSlotEvictedBytes_, estimatedBytes);
        }
    }

    UINT64 ColdSlotEvictionCount() const noexcept
    {
        return coldSlotEvictions_.load(std::memory_order_relaxed);
    }

    UINT64 ColdSlotEvictedBytes() const noexcept
    {
        return coldSlotEvictedBytes_.load(std::memory_order_relaxed);
    }

    void RecordUmaAlloc(UINT64 bytes, bool isL1) noexcept
    {
        if (bytes == 0) {
            return;
        }
        if (isL1) {
            AtomicSatAdd(liveUmaL1Bytes_, bytes);
        } else {
            AtomicSatAdd(liveUmaL0Bytes_, bytes);
        }
    }

    void RecordUmaFree(UINT64 bytes, bool isL1) noexcept
    {
        if (bytes == 0) {
            return;
        }
        if (isL1) {
            AtomicSatSub(liveUmaL1Bytes_, bytes);
        } else {
            AtomicSatSub(liveUmaL0Bytes_, bytes);
        }
    }

    void RecordLazyUmaAlloc(uint64_t bytes) noexcept
    {
        if (bytes == 0u) {
            return;
        }
        AtomicSatAdd(liveLazyDeferredUmaBytes_, bytes);
    }

    void RecordLazyUmaFree(uint64_t bytes) noexcept
    {
        if (bytes == 0u) {
            return;
        }
        AtomicSatSub(liveLazyDeferredUmaBytes_, bytes);
    }

    void UpdateSrvTexBytes(UINT64 bytes) noexcept
    {
        liveSrvTexL1Bytes_.store(bytes, std::memory_order_release);
    }

    void RecordSrvTextureAlloc(uint64_t bytes) noexcept
    {
        if (bytes == 0u) {
            return;
        }
        AtomicSatAdd(liveSrvTexL1Bytes_, static_cast<UINT64>(bytes));
    }

    void RecordSrvTextureFree(uint64_t bytes) noexcept
    {
        if (bytes == 0u) {
            return;
        }
        AtomicSatSub(liveSrvTexL1Bytes_, static_cast<UINT64>(bytes));
    }

    void RecordInternalL1Alloc(uint64_t bytes) noexcept
    {
        if (bytes == 0u) {
            return;
        }
        AtomicSatAdd(liveInternalL1Bytes_, static_cast<UINT64>(bytes));
    }

    void RecordInternalL1Free(uint64_t bytes) noexcept
    {
        if (bytes == 0u) {
            return;
        }
        AtomicSatSub(liveInternalL1Bytes_, static_cast<UINT64>(bytes));
    }

    void RecordStagingAlloc(UINT64 bytes) noexcept
    {
        if (bytes == 0) {
            return;
        }
        AtomicSatAdd(liveStagingL0Bytes_, bytes);
    }

    void RecordPooledGpuUploadAlloc(UINT64 bytes) noexcept
    {
        RecordInternalL1Alloc(bytes);
        AtomicSatAdd(livePooledGpuUploadBytes_, bytes);
    }

    void RecordPooledGpuUploadFree(UINT64 bytes) noexcept
    {
        AtomicSatSub(livePooledGpuUploadBytes_, bytes);
        RecordInternalL1Free(bytes);
    }

    void RecordStagingFree(UINT64 bytes) noexcept
    {
        if (bytes == 0) {
            return;
        }
        AtomicSatSub(liveStagingL0Bytes_, bytes);
    }

    void RecordInPlaceHeapAlloc(UINT64 bytes) noexcept
    {
        if (bytes == 0) {
            return;
        }
        AtomicSatAdd(liveInPlaceHeapBytes_, bytes);
    }

    void RecordInPlaceHeapFree(UINT64 bytes) noexcept
    {
        if (bytes == 0) {
            return;
        }
        AtomicSatSub(liveInPlaceHeapBytes_, bytes);
    }

    void RegisterReclaimCallback(ReclaimCallback fn, void* ctx)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reclaimCallback_ = fn;
        reclaimCtx_ = (fn != nullptr) ? ctx : nullptr;
    }

    void SetReclaimCooldownMsForTesting(uint64_t ms) noexcept
    {
        reclaimCooldownMs_.store(ms, std::memory_order_release);
    }

    UINT64 ReclaimCooldownMs() const noexcept
    {
        return reclaimCooldownMs_.load(std::memory_order_acquire);
    }

    UINT64 ReclaimSuppressedCount() const noexcept
    {
        return reclaimSuppressed_.load(std::memory_order_relaxed);
    }

    bool TriggerReclaimIfNeeded(UINT64 upcomingL1Bytes = 0)
    {
        RefreshMemoryInfoImpl(false);
        const TelemetrySnapshot snap = CaptureTelemetry();
        const UINT64 targetL1 = ComputeTargetL1FromSnapshot(snap);
        const UINT64 srvTargetL1 = ComputeSrvTargetL1FromSnapshot(snap);
        const UINT64 srvCapForUpcoming = ComputeSrvCapFromSnapshot(snap, upcomingL1Bytes);
        const UINT64 srvFloor = snap.isUma
            ? (std::min)(kUmaSrvMinCapBytes, srvCapForUpcoming)
            : ComputeDiscreteSrvFloorFromSnapshot(snap, srvTargetL1);
        const bool l0Press = IsL0UnderPressureFromSnapshot(snap);
        const bool projectedExceedsTargetL1 =
            (snap.dxgiLocalBudgetKnown || srvTargetL1 > 0ull) &&
            SatAdd(snap.EstimatedLocalUsage(), upcomingL1Bytes) > srvTargetL1;
        const UINT64 srvExcess = SatSub(snap.liveSrvTexL1, srvCapForUpcoming);
        const bool dxgiCritical =
            (snap.dxgiLocalBudget > 0 &&
             snap.dxgiLocalUsage >= ScalePercent(snap.dxgiLocalBudget, kDxgiCriticalPressurePercent));
        const bool needsL1Reclaim =
            srvExcess > 0ull || (dxgiCritical && snap.liveSrvTexL1 > srvFloor);
        (void)targetL1;
        // A local placement warning can be driven by allocations that SRV trim
        // cannot free. UMA L0 pressure describes the same physical pool.
        if (!needsL1Reclaim && (snap.isUma || !l0Press)) {
            return false;
        }
        if (reclaimInProgress_.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }
        struct Guard {
            std::atomic<bool>& flag;
            ~Guard() noexcept { flag.store(false, std::memory_order_release); }
        } guard{reclaimInProgress_};

        const UINT64 cooldownMs = reclaimCooldownMs_.load(std::memory_order_acquire);
        const INT64 lastMs = lastReclaimMs_.load(std::memory_order_acquire);
        const INT64 nowMs = NowMs();
        if (cooldownMs > 0ull && lastMs >= 0 && nowMs >= lastMs &&
            static_cast<UINT64>(nowMs - lastMs) < cooldownMs) {
            // A trim may leave committed bytes in the fence-retired list. Another
            // request with the same outstanding deficit cannot free those bytes.
            const UINT64 previousExcess = lastReclaimSrvExcessBytes_.load(std::memory_order_relaxed);
            const UINT64 currentExcess = (std::min)(srvExcess, SatSub(SrvTextureBytes(), srvCapForUpcoming));
            const bool newlyCritical = dxgiCritical &&
                !lastReclaimWasDxgiCritical_.load(std::memory_order_relaxed);
            const bool largerExcess = currentExcess > SatAdd(previousExcess, kReclaimSrvHysteresisBytes);
            const bool urgentUpcomingAlloc =
                upcomingL1Bytes > 0 && projectedExceedsTargetL1 && currentExcess > previousExcess;
            if (!newlyCritical && !largerExcess && !urgentUpcomingAlloc) {
                reclaimSuppressed_.fetch_add(1ull, std::memory_order_relaxed);
                return false;
            }
        }

        ReclaimCallback fn = nullptr;
        void* ctx = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fn = reclaimCallback_;
            ctx = reclaimCtx_;
        }

        reclaimTriggers_.fetch_add(1ull, std::memory_order_relaxed);

        if (fn != nullptr) {
            fn(ctx, srvCapForUpcoming, l0Press);
        }
        lastReclaimSrvExcessBytes_.store(srvExcess, std::memory_order_relaxed);
        lastReclaimWasDxgiCritical_.store(dxgiCritical, std::memory_order_relaxed);
        lastReclaimMs_.store(NowMs(), std::memory_order_release);
        return true;
    }

    Stats SnapshotStats() const
    {
        RefreshMemoryInfoImpl(false);
        const TelemetrySnapshot snap = CaptureTelemetry();
        Stats out{};
        out.isUma = snap.isUma;
        out.isCacheCoherentUma = snap.isCacheCoherentUma;
        out.dedicatedBytes = snap.dedicatedBytes;
        out.targetL1Bytes = ComputeTargetL1FromSnapshot(snap);
        out.liveUmaL1Bytes = snap.liveUmaL1;
        out.liveUmaL0Bytes = snap.liveUmaL0;
        out.liveLazyDeferredUmaBytes = snap.liveLazyDeferredUma;
        out.liveSrvTexL1Bytes = snap.liveSrvTexL1;
        out.liveInternalL1Bytes = snap.liveInternalL1;
        out.livePooledGpuUploadBytes = livePooledGpuUploadBytes_.load(std::memory_order_relaxed);
        out.liveStagingL0Bytes = snap.liveStagingL0;
        out.liveInPlaceHeapBytes = snap.liveInPlaceHeap;
        out.dxgiLocalBudgetBytes = snap.dxgiLocalBudget;
        out.dxgiLocalUsageBytes = snap.dxgiLocalUsage;
        out.dxgiNonLocalBudgetBytes = snap.dxgiNonLocalBudget;
        out.dxgiNonLocalUsageBytes = snap.dxgiNonLocalUsage;
        out.availableLocalHeadroomBytes = AvailableLocalHeadroomFromSnapshot(snap);
        out.availableNonLocalHeadroomBytes = AvailableNonLocalHeadroomFromSnapshot(snap);
        out.recommendedSrvTexCapBytes = ComputeSrvCapFromSnapshot(snap, 0ull);
        out.adaptiveAvailableSrvCapBytes = ComputeAdaptiveAvailableSrvCapFromSnapshot(snap);
        out.aheadUploadBudgetBytes = ComputeAheadUploadBudgetFromSnapshot(snap, 0ull);
        out.tightStagingPoolCapBytes = ComputeTightStagingPoolCapFromSnapshot(snap);
        out.dynamicLargeBufferSpillBytes = ComputeDynamicLargeBufferSpillFromSnapshot(snap);
        out.dynamicStagingTrimThresholdBytes = ComputeDynamicStagingTrimThresholdFromSnapshot(snap);
        out.dynamicStagingTrimTargetBytes = ComputeDynamicStagingTrimTargetFromSnapshot(snap);
        out.reclaimTriggers = reclaimTriggers_.load(std::memory_order_relaxed);
        return out;
    }

    VramBudgetSnapshot GetSnapshot() const
    {
        return SnapshotStats();
    }

    UINT64 DxgiLocalUsageBytes() const noexcept
    {
        RefreshMemoryInfoImpl(false);
        std::lock_guard<std::mutex> lock(mutex_);
        return dxgiLocalUsageBytes_;
    }

    UINT64 DxgiLocalBudgetBytes() const noexcept
    {
        RefreshMemoryInfoImpl(false);
        std::lock_guard<std::mutex> lock(mutex_);
        return dxgiLocalBudgetBytes_;
    }

    UINT64 DxgiNonLocalUsageBytes() const noexcept
    {
        RefreshMemoryInfoImpl(false);
        std::lock_guard<std::mutex> lock(mutex_);
        return dxgiNonLocalUsageBytes_;
    }

    UINT64 DxgiNonLocalBudgetBytes() const noexcept
    {
        RefreshMemoryInfoImpl(false);
        std::lock_guard<std::mutex> lock(mutex_);
        return dxgiNonLocalBudgetBytes_;
    }

    bool IsUma() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return config_.isUma;
    }

    bool IsCacheCoherentUma() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return config_.isCacheCoherentUma;
    }

    UINT64 SrvTextureBytes() const noexcept
    {
        return liveSrvTexL1Bytes_.load(std::memory_order_acquire);
    }

    UINT64 UmaL1Bytes() const noexcept
    {
        return liveUmaL1Bytes_.load(std::memory_order_acquire);
    }

    UINT64 InternalL1Bytes() const noexcept
    {
        return liveInternalL1Bytes_.load(std::memory_order_acquire);
    }

    UINT64 StagingBytes() const noexcept
    {
        return liveStagingL0Bytes_.load(std::memory_order_acquire);
    }

    UINT64 InPlaceHeapBytes() const noexcept
    {
        return liveInPlaceHeapBytes_.load(std::memory_order_acquire);
    }

    UINT64 ReclaimCount() const noexcept
    {
        return reclaimTriggers_.load(std::memory_order_relaxed);
    }

    static D3D12_HEAP_PROPERTIES MakeHeapProperties(PlacementHeap heap) noexcept
    {
        D3D12_HEAP_PROPERTIES props{};
        props.CreationNodeMask = 1u;
        props.VisibleNodeMask = 1u;
        switch (heap) {
        case PlacementHeap::DefaultL1:
            props.Type = D3D12_HEAP_TYPE_DEFAULT;
            props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            break;
        case PlacementHeap::SharedL0:
            props.Type = D3D12_HEAP_TYPE_CUSTOM;
            props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
            props.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
            break;
        case PlacementHeap::UmaCacheCoherentL0:
            props.Type = D3D12_HEAP_TYPE_CUSTOM;
            props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
            props.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
            break;
        default:
            props.Type = D3D12_HEAP_TYPE_DEFAULT;
            props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            break;
        }
        return props;
    }

private:
    struct PrimaryInstanceStorage {
        std::mutex mutex;
        std::weak_ptr<ScarlettVramBudget> instance;
    };

    static PrimaryInstanceStorage& PrimaryInstanceSlot() noexcept
    {
        static PrimaryInstanceStorage storage;
        return storage;
    }

    struct TelemetrySnapshot {
        bool isUma = false;
        bool isCacheCoherentUma = false;
        UINT64 dedicatedBytes = 0;
        UINT64 sharedBytes = 0;
        bool dxgiLocalBudgetKnown = false;
        UINT64 dxgiLocalBudget = 0;
        UINT64 dxgiLocalUsage = 0;
        UINT64 liveSrvAtLocalPoll = 0;
        bool dxgiNonLocalBudgetKnown = false;
        UINT64 dxgiNonLocalBudget = 0;
        UINT64 dxgiNonLocalUsage = 0;
        UINT64 liveUmaL1 = 0;
        UINT64 liveUmaL0 = 0;
        UINT64 liveLazyDeferredUma = 0;
        UINT64 liveSrvTexL1 = 0;
        UINT64 liveInternalL1 = 0;
        UINT64 liveStagingL0 = 0;
        UINT64 liveInPlaceHeap = 0;

        UINT64 LiveUmaNonSrvTotal() const noexcept
        {
            return SatAdd(SatAdd(SatAdd(liveUmaL1, liveUmaL0), liveStagingL0), liveInternalL1);
        }

        UINT64 EstimatedLocalNonSrv() const noexcept
        {
            const UINT64 tracked = isUma ? LiveUmaNonSrvTotal() : SatAdd(liveUmaL1, liveInternalL1);
            // Use SRV bytes from the same poll. A free between polls must not
            // reclassify the released texture bytes as permanent non-SRV use.
            const UINT64 sampledNonSrv = SatSub(dxgiLocalUsage, liveSrvAtLocalPoll);
            return (std::max)(tracked, sampledNonSrv);
        }

        UINT64 EstimatedLocalUsage() const noexcept
        {
            return (std::max)(dxgiLocalUsage, SatAdd(EstimatedLocalNonSrv(), liveSrvTexL1));
        }
    };

    static constexpr UINT64 ScalePercent(UINT64 value, UINT64 percent) noexcept
    {
        return (value / 100ull) * percent + ((value % 100ull) * percent) / 100ull;
    }

    static constexpr UINT64 SatSub(UINT64 a, UINT64 b) noexcept
    {
        return (a > b) ? (a - b) : 0ull;
    }

    static constexpr UINT64 SatAdd(UINT64 a, UINT64 b) noexcept
    {
        return (a > (UINT64_MAX - b)) ? UINT64_MAX : (a + b);
    }

    static constexpr UINT64 ClampU64(UINT64 v, UINT64 lo, UINT64 hi) noexcept
    {
        if (lo > hi) {
            return hi;
        }
        return (std::max)(lo, (std::min)(v, hi));
    }

    static void AtomicSatAdd(std::atomic<UINT64>& counter, UINT64 delta) noexcept
    {
        UINT64 cur = counter.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = SatAdd(cur, delta);
            if (counter.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    static void AtomicSatSub(std::atomic<UINT64>& counter, UINT64 delta) noexcept
    {
        UINT64 cur = counter.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = SatSub(cur, delta);
            if (counter.compare_exchange_weak(cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    static INT64 NowMs() noexcept
    {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    }

    bool RefreshMemoryInfoImpl(bool force) const
    {
        if (!canPollDxgi_.load(std::memory_order_acquire)) {
            return false;
        }

        const INT64 nowMs = NowMs();
        if (!force) {
            const INT64 lastMs = lastPollMs_.load(std::memory_order_relaxed);
            if (lastMs > 0 && nowMs >= lastMs &&
                static_cast<UINT64>(nowMs - lastMs) < kDxgiPollIntervalMs) {
                return false;
            }
        }

        Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
        bool isUma = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (useMockMemoryInfo_ || !config_.adapter3) {
                return false;
            }
            if (!force && hasPolledDxgi_) {
                const INT64 lastMs = lastPollMs_.load(std::memory_order_relaxed);
                if (lastMs > 0 && nowMs >= lastMs &&
                    static_cast<UINT64>(nowMs - lastMs) < kDxgiPollIntervalMs) {
                    return false;
                }
            }
            adapter = config_.adapter3;
            isUma = config_.isUma;
        }

        const UINT64 srvAtLocalPoll = SrvTextureBytes();
        DXGI_QUERY_VIDEO_MEMORY_INFO localInfo{};
        const HRESULT hrLocal = adapter->QueryVideoMemoryInfo(
            0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &localInfo);

        DXGI_QUERY_VIDEO_MEMORY_INFO nonLocalInfo{};
        HRESULT hrNonLocal = E_FAIL;
        if (!isUma) {
            hrNonLocal = adapter->QueryVideoMemoryInfo(
                0u, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocalInfo);
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (useMockMemoryInfo_ || config_.adapter3.Get() != adapter.Get()) {
                return false;
            }
            if (SUCCEEDED(hrLocal)) {
                dxgiLocalBudgetKnown_ = true;
                dxgiLocalBudgetBytes_ = localInfo.Budget;
                dxgiLocalUsageBytes_ = localInfo.CurrentUsage;
                liveSrvAtLocalPollBytes_ = srvAtLocalPoll;
            }
            if (!isUma && SUCCEEDED(hrNonLocal)) {
                dxgiNonLocalBudgetKnown_ = true;
                dxgiNonLocalBudgetBytes_ = nonLocalInfo.Budget;
                dxgiNonLocalUsageBytes_ = nonLocalInfo.CurrentUsage;
            } else if (isUma) {
                dxgiNonLocalBudgetKnown_ = false;
                dxgiNonLocalBudgetBytes_ = 0;
                dxgiNonLocalUsageBytes_ = 0;
            }
            hasPolledDxgi_ = true;
            lastPollMs_.store(NowMs(), std::memory_order_release);
        }
        return SUCCEEDED(hrLocal) || (!isUma && SUCCEEDED(hrNonLocal));
    }

    TelemetrySnapshot CaptureTelemetry() const
    {
        TelemetrySnapshot snap{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            snap.isUma = config_.isUma;
            snap.isCacheCoherentUma = config_.isCacheCoherentUma;
            snap.dedicatedBytes = config_.dedicatedVideoMemoryBytes;
            snap.sharedBytes = config_.sharedSystemMemoryBytes;
            snap.dxgiLocalBudgetKnown = dxgiLocalBudgetKnown_;
            snap.dxgiLocalBudget = dxgiLocalBudgetBytes_;
            snap.dxgiLocalUsage = dxgiLocalUsageBytes_;
            snap.liveSrvAtLocalPoll = liveSrvAtLocalPollBytes_;
            snap.dxgiNonLocalBudgetKnown = dxgiNonLocalBudgetKnown_;
            snap.dxgiNonLocalBudget = dxgiNonLocalBudgetBytes_;
            snap.dxgiNonLocalUsage = dxgiNonLocalUsageBytes_;
        }
        snap.liveUmaL1 = liveUmaL1Bytes_.load(std::memory_order_acquire);
        snap.liveUmaL0 = liveUmaL0Bytes_.load(std::memory_order_acquire);
        snap.liveLazyDeferredUma = liveLazyDeferredUmaBytes_.load(std::memory_order_acquire);
        snap.liveSrvTexL1 = liveSrvTexL1Bytes_.load(std::memory_order_acquire);
        snap.liveInternalL1 = liveInternalL1Bytes_.load(std::memory_order_acquire);
        snap.liveStagingL0 = liveStagingL0Bytes_.load(std::memory_order_acquire);
        snap.liveInPlaceHeap = liveInPlaceHeapBytes_.load(std::memory_order_acquire);
        return snap;
    }

    static UINT64 ComputeTargetL1FromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        // DXGI Budget is already the OS-assigned limit for this process.
        if (snap.dxgiLocalBudgetKnown) {
            return ScalePercent(snap.dxgiLocalBudget, kDxgiLocalTargetPercent);
        }
        if (snap.isUma) {
            return ScalePercent(SatAdd(snap.dedicatedBytes, snap.sharedBytes), 60ull);
        }
        return ScalePercent(snap.dedicatedBytes, 72ull);
    }

    static UINT64 ComputeSrvTargetL1FromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (snap.isUma) {
            return ComputeTargetL1FromSnapshot(snap);
        }
        if (snap.dxgiLocalBudgetKnown) {
            return ScalePercent(snap.dxgiLocalBudget, kDiscreteSrvLocalTargetPercent);
        }
        return ScalePercent(snap.dedicatedBytes, 84ull);
    }

    static UINT64 ComputeDiscreteSrvFloorFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 target) noexcept
    {
        const UINT64 refBudget = snap.dxgiLocalBudgetKnown
            ? snap.dxgiLocalBudget
            : snap.dedicatedBytes;
        const UINT64 scaledFloor = (refBudget > 0ull)
            ? ClampU64(ScalePercent(refBudget, 10ull), kDiscreteSrvMinCapBytes, kDiscreteSrvFloorMaxBytes)
            : kDiscreteSrvMinCapBytes;
        return (target > 0ull) ? (std::min)(scaledFloor, target / 4ull) : scaledFloor;
    }

    static UINT64 ComputeSrvCapFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 upcomingUmaBytes) noexcept
    {
        const UINT64 target = ComputeSrvTargetL1FromSnapshot(snap);
        const UINT64 nonSrvLocal = SatAdd(snap.EstimatedLocalNonSrv(), upcomingUmaBytes);
        if (snap.isUma) {
            // D3D12 shares physical RAM with the title's CPU-side backing.
            return (std::min)(SatSub(SatSub(target, nonSrvLocal), kUmaSrvHeadroomBytes),
                              ScalePercent(target, kUmaSrvMaxTargetPercent));
        }
        // Keep a healthy working set through soft pressure to avoid evicting
        // recently streamed textures only to upload them again next frame.
        const UINT64 floor = ComputeDiscreteSrvFloorFromSnapshot(snap, target);
        return (std::max)(floor, SatSub(target, nonSrvLocal));
    }

    static UINT64 ComputeAdaptiveAvailableSrvCapFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        const UINT64 steadyCap = ComputeSrvCapFromSnapshot(snap, 0ull);
        if (!snap.isUma) {
            return steadyCap;
        }
        const UINT64 available = SatSub(
            SatSub(ComputeTargetL1FromSnapshot(snap), snap.EstimatedLocalNonSrv()), kUmaSrvHeadroomBytes);
        const UINT64 adaptive = ScalePercent(available, kAdaptiveAvailableVramSmallPercent);
        const UINT64 minFloor = (std::min)(kUmaSrvMinCapBytes, steadyCap);
        return ClampU64(adaptive, minFloor, steadyCap);
    }

    static UINT64 ComputeAheadUploadBudgetFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 hostPhysicalRamBytes) noexcept
    {
        const UINT64 physRam = (hostPhysicalRamBytes > 0ull)
            ? hostPhysicalRamBytes
            : QueryHostTotalPhysicalMemoryBytes();
        const bool highRam = (physRam >= kHostHighRamThresholdBytes) ||
            (physRam == 0ull && snap.sharedBytes >= 8ull * kGiB);
        if (snap.isUma) {
            // On UMA (iGPU), UPLOAD buffers share physical RAM with xmem and DEFAULT textures;
            // scale in-flight Copy-Queue staging dynamically from live DXGI remaining local headroom.
            const UINT64 maxCap = highRam ? kUmaAheadHighRamBudgetBytes : kUmaAheadLowRamBudgetBytes;
            if (IsL1UnderPressureFromSnapshot(snap)) {
                return kUmaAheadPressuredBudgetBytes;
            }
            if (snap.dxgiLocalBudgetKnown) {
                const UINT64 localRem = AvailableUmaHeadroomFromSnapshot(snap);
                return ClampU64(ScalePercent(localRem, 4ull), kUmaAheadPressuredBudgetBytes, maxCap);
            }
            return maxCap;
        }
        const UINT64 trimThreshold = ComputeDynamicStagingTrimThresholdFromSnapshot(snap);
        if (IsL0UnderPressureFromSnapshot(snap) || snap.liveStagingL0 >= trimThreshold) {
            return kDiscreteAheadPressuredBudgetBytes;
        }
        const UINT64 ramCeiling = highRam
            ? (128ull * kMiB)
            : kDiscreteAheadLowRamBudgetBytes;
        if (snap.dxgiLocalBudgetKnown || snap.dxgiNonLocalBudgetKnown) {
            UINT64 dynCap = ramCeiling;
            if (snap.dxgiLocalBudgetKnown) {
                const UINT64 localRem = AvailableLocalHeadroomFromSnapshot(snap);
                const UINT64 localBound = ScalePercent(localRem, 8ull);
                dynCap = (std::min)(dynCap, localBound);
            }
            if (snap.dxgiNonLocalBudgetKnown) {
                const UINT64 nonLocalRem = AvailableNonLocalHeadroomFromSnapshot(snap);
                const UINT64 nonLocalBound = ScalePercent(nonLocalRem, 6ull);
                dynCap = (std::min)(dynCap, nonLocalBound);
            }
            return ClampU64(dynCap, kMinDynamicStagingCapBytes, ramCeiling);
        }
        return highRam ? kDiscreteAheadHighRamBudgetBytes : kDiscreteAheadLowRamBudgetBytes;
    }

    static UINT64 ComputeTightStagingPoolCapFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (snap.isUma) {
            if (IsL1UnderPressureFromSnapshot(snap)) {
                return kUmaPressuredStagingCapBytes;
            }
            if (snap.dxgiLocalBudgetKnown) {
                const UINT64 localRem = AvailableUmaHeadroomFromSnapshot(snap);
                return ClampU64(ScalePercent(localRem, 4ull),
                                kUmaPressuredStagingCapBytes, kUmaTightStagingCapBytes);
            }
            return kUmaTightStagingCapBytes;
        }
        const UINT64 trimThreshold = ComputeDynamicStagingTrimThresholdFromSnapshot(snap);
        if (IsL0UnderPressureFromSnapshot(snap) || snap.liveStagingL0 >= trimThreshold) {
            return kDiscretePressuredStagingCapBytes;
        }
        if (snap.dxgiNonLocalBudgetKnown) {
            const UINT64 nonLocalRem = AvailableNonLocalHeadroomFromSnapshot(snap);
            const UINT64 maxCap = (std::max)(kDiscreteTightStagingCapBytes,
                                             ScalePercent(snap.dxgiNonLocalBudget, 2ull));
            const UINT64 boundedMax = (std::min)(maxCap, 160ull * kMiB);
            return ClampU64(ScalePercent(nonLocalRem, 5ull), kDiscretePressuredStagingCapBytes, boundedMax);
        }
        return kDiscreteTightStagingCapBytes;
    }

    static bool IsL1UnderPressureFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        const UINT64 target = ComputeTargetL1FromSnapshot(snap);
        return (snap.dxgiLocalBudgetKnown || target > 0ull) && snap.EstimatedLocalUsage() > target;
    }

    static UINT64 AvailableLocalHeadroomFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (snap.isUma) {
            return 0ull;
        }
        const UINT64 target = ComputeTargetL1FromSnapshot(snap);
        if (target == 0ull) {
            return 0ull;
        }
        return SatSub(target, snap.EstimatedLocalUsage());
    }

    static UINT64 AvailableUmaHeadroomFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (!snap.isUma) {
            return 0ull;
        }
        const UINT64 target = ComputeTargetL1FromSnapshot(snap);
        if (target == 0ull) {
            return 0ull;
        }
        return SatSub(target, snap.EstimatedLocalUsage());
    }

    static UINT64 AvailableNonLocalHeadroomFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (snap.isUma) {
            return AvailableUmaHeadroomFromSnapshot(snap);
        }
        const UINT64 trackedL0 = SatAdd(snap.liveUmaL0, snap.liveStagingL0);
        if (snap.dxgiNonLocalBudgetKnown) {
            const UINT64 targetL0 = ScalePercent(snap.dxgiNonLocalBudget, kDxgiNonLocalTargetPercent);
            const UINT64 effectiveUsage = (std::max)(snap.dxgiNonLocalUsage, trackedL0);
            return SatSub(targetL0, effectiveUsage);
        }
        if (snap.sharedBytes > 0ull) {
            const UINT64 targetL0 = ScalePercent(snap.sharedBytes, 65ull);
            return SatSub(targetL0, trackedL0);
        }
        return 0ull;
    }

    static UINT64 ComputeLocalPressurePercentFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        const UINT64 refBudget = snap.dxgiLocalBudgetKnown
            ? snap.dxgiLocalBudget
            : (snap.isUma ? ComputeTargetL1FromSnapshot(snap) : snap.dedicatedBytes);
        if (refBudget == 0ull) {
            return 0ull;
        }
        const UINT64 usageKiB = snap.EstimatedLocalUsage() / kKiB;
        const UINT64 budgetKiB = (std::max)(1ull, refBudget / kKiB);
        return (usageKiB >= budgetKiB) ? 100ull : ((usageKiB * 100ull) / budgetKiB);
    }

    static UINT64 ComputeNonLocalPressurePercentFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (snap.isUma) {
            return ComputeLocalPressurePercentFromSnapshot(snap);
        }
        const UINT64 trackedL0 = SatAdd(snap.liveUmaL0, snap.liveStagingL0);
        const UINT64 refBudget = snap.dxgiNonLocalBudgetKnown ? snap.dxgiNonLocalBudget : snap.sharedBytes;
        if (refBudget == 0ull) {
            return 0ull;
        }
        const UINT64 effectiveUsage = snap.dxgiNonLocalBudgetKnown
            ? (std::max)(snap.dxgiNonLocalUsage, trackedL0)
            : trackedL0;
        const UINT64 usageKiB = effectiveUsage / kKiB;
        const UINT64 budgetKiB = (std::max)(1ull, refBudget / kKiB);
        return (usageKiB >= budgetKiB) ? 100ull : ((usageKiB * 100ull) / budgetKiB);
    }

    static UINT64 AvailableLocalUploadHeadroomFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (snap.isUma) {
            return 0ull;
        }
        const UINT64 target = ComputeTargetL1FromSnapshot(snap);
        if (target == 0ull) {
            return 0ull;
        }
        const UINT64 rawHeadroom = SatSub(target, snap.EstimatedLocalUsage());
        const UINT64 safetyReserve = (std::min)(
            kDiscreteLocalUploadSafetyReserveBytes,
            ScalePercent(target, kDiscreteLocalUploadSafetyReserveMaxPercent));
        return SatSub(rawHeadroom, safetyReserve);
    }

    static UINT64 ComputeDynamicDirectUploadMaxFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        const UINT64 uploadHeadroom = AvailableLocalUploadHeadroomFromSnapshot(snap);
        if (uploadHeadroom == 0ull || IsL1UnderPressureFromSnapshot(snap)) {
            return 0ull;
        }
        const UINT64 localPct = ComputeLocalPressurePercentFromSnapshot(snap);
        const UINT64 pct = (localPct >= 70ull)
            ? kDiscreteDirectUploadPressuredHeadroomPercent
            : kDiscreteDirectUploadMaxHeadroomPercent;
        return ScalePercent(uploadHeadroom, pct);
    }

    static UINT64 ComputeDynamicBarStagingBudgetFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        const UINT64 uploadHeadroom = AvailableLocalUploadHeadroomFromSnapshot(snap);
        if (uploadHeadroom == 0ull || IsL1UnderPressureFromSnapshot(snap)) {
            return 0ull;
        }
        const bool nonLocalPressured = IsL0UnderPressureFromSnapshot(snap);
        const UINT64 headroomPct = (nonLocalPressured && uploadHeadroom >= 512ull * kMiB)
            ? kDiscreteBarStagingNonLocalReliefPercent
            : kDiscreteBarStagingBudgetHeadroomPercent;
        const UINT64 dynamicCeiling = snap.dxgiLocalBudgetKnown
            ? ClampU64(ScalePercent(snap.dxgiLocalBudget, kDiscreteBarStagingBudgetLocalBudgetPercent),
                       64ull * kMiB, 1024ull * kMiB)
            : kDiscreteBarStagingMaxBudgetBytes;
        return (std::min)(dynamicCeiling, ScalePercent(uploadHeadroom, headroomPct));
    }

    static UINT64 ComputeDynamicBarCopyMaxFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 slabBytes) noexcept
    {
        const UINT64 uploadHeadroom = AvailableLocalUploadHeadroomFromSnapshot(snap);
        if (uploadHeadroom < kDiscreteBarCopyMinHeadroomBytes || slabBytes == 0ull ||
            IsL1UnderPressureFromSnapshot(snap)) {
            return 0ull;
        }
        const bool nonLocalPressured = IsL0UnderPressureFromSnapshot(snap);
        const UINT64 pct = (nonLocalPressured && uploadHeadroom >= 1024ull * kMiB)
            ? kDiscreteBarCopyNonLocalReliefPercent
            : kDiscreteBarCopyMaxHeadroomPercent;
        return (std::min)(slabBytes, ScalePercent(uploadHeadroom, pct));
    }

    static UINT64 ComputeDynamicLargeBufferSpillFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (snap.isUma) {
            return kLargeBufferThresholdBytes;
        }
        if (!snap.dxgiLocalBudgetKnown) {
            return kLargeBufferThresholdBytes;
        }
        const UINT64 localRem = AvailableLocalHeadroomFromSnapshot(snap);
        UINT64 spillBytes = ClampU64(
            ScalePercent(localRem, 2ull),
            kDiscreteLargeBufferSpillMinBytes,
            kDiscreteLargeBufferSpillMaxBytes);
        if (snap.dxgiNonLocalBudgetKnown) {
            const UINT64 nonLocalRem = AvailableNonLocalHeadroomFromSnapshot(snap);
            if (nonLocalRem < 512ull * kMiB && localRem >= 1024ull * kMiB) {
                spillBytes = (std::min)(kDiscreteLargeBufferSpillMaxBytes, spillBytes * 2ull);
            }
        }
        return spillBytes;
    }

    static UINT64 ComputeDynamicStagingTrimThresholdFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (snap.isUma) {
            if (snap.dxgiLocalBudgetKnown) {
                const UINT64 localRem = AvailableUmaHeadroomFromSnapshot(snap);
                return ClampU64(
                    ScalePercent(localRem, 8ull),
                    kUmaStagingTrimTargetBytes,
                    kUmaStagingTrimThresholdBytes);
            }
            return kUmaStagingTrimThresholdBytes;
        }
        if (snap.dxgiNonLocalBudgetKnown) {
            const UINT64 nonLocalRem = AvailableNonLocalHeadroomFromSnapshot(snap);
            const UINT64 budgetCap = ClampU64(
                ScalePercent(snap.dxgiNonLocalBudget, 4ull),
                64ull * kMiB,
                kStagingTrimThresholdBytes);
            return ClampU64(
                ScalePercent(nonLocalRem, 12ull),
                kMinDynamicStagingTrimThresholdBytes,
                budgetCap);
        }
        return kStagingTrimThresholdBytes;
    }

    static UINT64 ComputeDynamicStagingTrimTargetFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        const UINT64 threshold = ComputeDynamicStagingTrimThresholdFromSnapshot(snap);
        if (snap.isUma) {
            const UINT64 target = ClampU64(
                threshold / 3ull,
                kUmaPressuredStagingCapBytes,
                kUmaStagingTrimTargetBytes);
            return IsL1UnderPressureFromSnapshot(snap) ? kUmaPressuredStagingCapBytes : target;
        }
        const UINT64 target = ClampU64(
            threshold / 3ull,
            kMinDynamicStagingCapBytes,
            kStagingTrimTargetBytes);
        return IsL0UnderPressureFromSnapshot(snap)
            ? (std::min)(target, kDiscretePressuredStagingCapBytes)
            : target;
    }

    static DynamicBudgetThresholds ComputeDynamicBudgetThresholdsFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 barSlabBytes,
        UINT64 hostPhysicalRamBytes) noexcept
    {
        DynamicBudgetThresholds t{};
        t.isUma = snap.isUma;
        t.isCacheCoherentUma = snap.isCacheCoherentUma;
        t.hasLocalBudget = snap.dxgiLocalBudgetKnown || ComputeTargetL1FromSnapshot(snap) > 0ull;
        t.hasNonLocalBudget = snap.isUma
            ? t.hasLocalBudget
            : (snap.dxgiNonLocalBudgetKnown || snap.sharedBytes > 0ull);
        t.localUnderPressure = IsL1UnderPressureFromSnapshot(snap);
        t.nonLocalUnderPressure = IsL0UnderPressureFromSnapshot(snap);
        t.localPressurePercent = ComputeLocalPressurePercentFromSnapshot(snap);
        t.nonLocalPressurePercent = ComputeNonLocalPressurePercentFromSnapshot(snap);
        t.availableLocalHeadroomBytes = snap.isUma
            ? AvailableUmaHeadroomFromSnapshot(snap)
            : AvailableLocalHeadroomFromSnapshot(snap);
        t.availableLocalUploadHeadroomBytes = AvailableLocalUploadHeadroomFromSnapshot(snap);
        t.availableNonLocalHeadroomBytes = AvailableNonLocalHeadroomFromSnapshot(snap);
        t.directUploadMaxBytes = ComputeDynamicDirectUploadMaxFromSnapshot(snap);
        t.barStagingBudgetBytes = ComputeDynamicBarStagingBudgetFromSnapshot(snap);
        t.barCopyMaxBytes = ComputeDynamicBarCopyMaxFromSnapshot(snap, barSlabBytes);
        t.largeBufferSpillBytes = ComputeDynamicLargeBufferSpillFromSnapshot(snap);
        t.aheadUploadBudgetBytes = ComputeAheadUploadBudgetFromSnapshot(snap, hostPhysicalRamBytes);
        t.tightStagingPoolCapBytes = ComputeTightStagingPoolCapFromSnapshot(snap);
        t.stagingTrimThresholdBytes = ComputeDynamicStagingTrimThresholdFromSnapshot(snap);
        t.stagingTrimTargetBytes = ComputeDynamicStagingTrimTargetFromSnapshot(snap);
        return t;
    }

    static bool IsSrvCacheUnderPressureFromSnapshot(const TelemetrySnapshot& snap) noexcept
    {
        if (IsL1UnderPressureFromSnapshot(snap)) {
            return true;
        }
        const UINT64 srvCap = ComputeSrvCapFromSnapshot(snap, 0ull);
        if (srvCap > 0ull && snap.liveSrvTexL1 >= ScalePercent(srvCap, kSrvCachePressurePercent)) {
            return true;
        }
        return false;
    }

    static bool IsL0UnderPressureFromSnapshot(
        const TelemetrySnapshot& snap, UINT64 upcomingL0Bytes = 0ull) noexcept
    {
        if (snap.isUma) {
            return IsL1UnderPressureFromSnapshot(snap);
        }

        const UINT64 trackedL0 = SatAdd(SatAdd(snap.liveUmaL0, snap.liveStagingL0), upcomingL0Bytes);
        if (snap.dxgiNonLocalBudgetKnown) {
            return SatAdd(snap.dxgiNonLocalUsage, upcomingL0Bytes) >
                       ScalePercent(snap.dxgiNonLocalBudget, 80ull) ||
                   trackedL0 > ScalePercent(snap.dxgiNonLocalBudget, 75ull);
        }
        return snap.sharedBytes > 0ull && trackedL0 > ScalePercent(snap.sharedBytes, 65ull);
    }

    static SmoothColdTrimPlan ComputeSmoothColdTrimPlanFromSnapshot(
        const TelemetrySnapshot& snap) noexcept
    {
        SmoothColdTrimPlan plan{};
        const UINT64 targetL1 = ComputeTargetL1FromSnapshot(snap);
        const UINT64 srvTargetL1 = ComputeSrvTargetL1FromSnapshot(snap);
        const UINT64 srvCap = ComputeSrvCapFromSnapshot(snap, 0ull);
        const UINT64 baseMinCap = snap.isUma
            ? kUmaSrvMinCapBytes
            : ComputeDiscreteSrvFloorFromSnapshot(snap, srvTargetL1);
        const UINT64 minCap = (std::min)(baseMinCap, srvCap);
        const UINT64 refBudget = snap.dxgiLocalBudgetKnown ? snap.dxgiLocalBudget
            : (snap.isUma ? targetL1 : snap.dedicatedBytes);
        const UINT64 effectiveUsage = snap.EstimatedLocalUsage();
        if (refBudget > 0ull) {
            const UINT64 usageKiB = effectiveUsage / kKiB;
            const UINT64 budgetKiB = (std::max)(1ull, refBudget / kKiB);
            plan.pressurePercent = (usageKiB >= budgetKiB)
                ? 100ull
                : ((usageKiB * 100ull) / budgetKiB);
        }
        if (snap.dxgiLocalBudgetKnown && snap.dxgiLocalBudget > 0ull) {
            const UINT64 dxgiUsageKiB = snap.dxgiLocalUsage / kKiB;
            const UINT64 dxgiBudgetKiB = (std::max)(1ull, snap.dxgiLocalBudget / kKiB);
            plan.actualLocalPercent = (dxgiUsageKiB >= dxgiBudgetKiB)
                ? 100ull
                : ((dxgiUsageKiB * 100ull) / dxgiBudgetKiB);
        } else {
            plan.actualLocalPercent = plan.pressurePercent;
        }
        plan.nonLocalPressurePercent = ComputeNonLocalPressurePercentFromSnapshot(snap);

        const bool nonLocalSpillByBytes =
            !snap.isUma && snap.dxgiNonLocalBudgetKnown &&
            ((snap.dxgiNonLocalUsage >= kColdSlotEvictNonLocalSpillBytes &&
              plan.actualLocalPercent >= kColdSlotEvictNonLocalSpillMinLocalPercent) ||
             snap.dxgiNonLocalUsage >= kColdSlotEvictNonLocalHardSpillBytes);
        const bool nonLocalSpillByPct =
            !snap.isUma && plan.nonLocalPressurePercent >= kColdSlotEvictNonLocalTriggerPercent;
        plan.nonLocalSpillActive = nonLocalSpillByBytes || nonLocalSpillByPct;

        const bool local82Trigger =
            (snap.dxgiLocalBudgetKnown || targetL1 > 0ull) &&
            (plan.actualLocalPercent >= kColdSlotEvictLocalTriggerPercent ||
             plan.pressurePercent >= kColdSlotEvictLocalTriggerPercent);
        const bool localHighTrigger =
            (snap.dxgiLocalBudgetKnown || srvTargetL1 > 0ull) &&
            (plan.actualLocalPercent >= kColdSlotEvictHighLocalPercent ||
             plan.pressurePercent >= kColdSlotEvictHighLocalPercent);
        if (local82Trigger || plan.nonLocalSpillActive) {
            plan.shouldEvictColdBindlessSlots = true;
            const bool highPressure =
                (plan.actualLocalPercent >= kColdSlotEvictHighLocalPercent) ||
                (plan.pressurePercent >= kColdSlotEvictHighLocalPercent) ||
                (plan.nonLocalPressurePercent >= kDxgiNonLocalPressurePercent);
            plan.coldSlotMinAgeFrames =
                highPressure ? kColdSlotHighPressureMinAgeFrames : kColdSlotMinAgeFrames;
            plan.coldSlotTargetEvictCount =
                highPressure
                    ? kColdSlotHighPressureMaxEvictPerFrame
                    : (local82Trigger ? kColdSlotMaxEvictPerFrame : kColdSlotNonLocalGentleMaxEvictPerFrame);
        }

        const bool budgetTrigger =
            (snap.dxgiLocalBudgetKnown || srvTargetL1 > 0ull) && effectiveUsage > srvTargetL1;
        const bool srvCapTrigger = snap.liveSrvTexL1 > srvCap;
        const bool localTrimTrigger = snap.isUma
            ? (budgetTrigger || srvCapTrigger || local82Trigger || plan.nonLocalSpillActive)
            : (budgetTrigger || srvCapTrigger || localHighTrigger);

        if (snap.liveSrvTexL1 > minCap && localTrimTrigger) {
            UINT64 desiredReduction = SatSub(snap.liveSrvTexL1, srvCap);
            if (budgetTrigger) {
                // Leave a four percentage point gap below the policy target.
                const UINT64 targetUsage = SatSub(srvTargetL1, ScalePercent(refBudget, kColdTrimHysteresisPercent));
                desiredReduction = (std::max)(desiredReduction, SatSub(effectiveUsage, targetUsage));
            }
            if (localHighTrigger || (snap.isUma && local82Trigger)) {
                desiredReduction = (std::max)(desiredReduction, ScalePercent(snap.liveSrvTexL1, 8ull));
            } else if (snap.isUma && plan.nonLocalSpillActive) {
                desiredReduction = (std::max)(desiredReduction, ScalePercent(snap.liveSrvTexL1, 4ull));
            }
            desiredReduction = (std::max)(desiredReduction, kColdTrimMinStepBytes);
            const bool localOrHardPressure =
                (plan.pressurePercent >= kDxgiPressurePercent ||
                 plan.actualLocalPercent >= kColdSlotEvictHighLocalPercent ||
                 plan.nonLocalPressurePercent >= kDxgiNonLocalPressurePercent);
            const bool gentleNonLocalOnly =
                plan.nonLocalSpillActive && !local82Trigger && !budgetTrigger && !srvCapTrigger &&
                !localOrHardPressure;
            const UINT64 stepCap = localOrHardPressure
                ? kColdTrimHighPressureStepBytes
                : (gentleNonLocalOnly ? kColdTrimNonLocalGentleStepBytes : kColdTrimMaxStepBytes);
            const UINT64 stepBytes = (std::min)(desiredReduction, stepCap);
            const UINT64 targetSrv = (std::max)(minCap, SatSub(snap.liveSrvTexL1, stepBytes));
            if (targetSrv < snap.liveSrvTexL1) {
                plan.shouldTrimColdSrv = true;
                plan.shouldDrainRetired = true;
                plan.maxTrimStepBytes = snap.liveSrvTexL1 - targetSrv;
                plan.targetSrvTexBytes = targetSrv;
            }
        }

        const bool l0Press = IsL0UnderPressureFromSnapshot(snap);
        const UINT64 dynStagingTrimThreshold = ComputeDynamicStagingTrimThresholdFromSnapshot(snap);
        const UINT64 dynStagingTrimTarget = ComputeDynamicStagingTrimTargetFromSnapshot(snap);
        if (snap.isUma) {
            if (snap.liveStagingL0 >= dynStagingTrimThreshold ||
                (l0Press && snap.liveStagingL0 > dynStagingTrimTarget)) {
                plan.shouldTrimIdleStaging = true;
                plan.shouldDrainRetired = true;
                plan.targetStagingBufferBytes = dynStagingTrimTarget;
            }
        } else if (snap.liveStagingL0 >= dynStagingTrimThreshold ||
                   ((l0Press || plan.nonLocalSpillActive) && snap.liveStagingL0 > dynStagingTrimTarget)) {
            plan.shouldTrimIdleStaging = true;
            plan.shouldDrainRetired = true;
            plan.targetStagingBufferBytes = dynStagingTrimTarget;
        }
        return plan;
    }

    static PlacementDecision DecideFromSnapshot(
        const TelemetrySnapshot& snap,
        UINT64 estBytes,
        bool isRtOrDs,
        bool isBuffer,
        bool isCpuWritten) noexcept
    {
        PlacementDecision decision{};
        const UINT64 targetL1 = ComputeTargetL1FromSnapshot(snap);
        decision.l0Pressure = IsL0UnderPressureFromSnapshot(snap);
        decision.recommendedSrvTexCapBytes = ComputeSrvCapFromSnapshot(snap, 0ull);

        if (snap.isUma) {
            // Single shared physical pool on UMA: no artificial L1 vs L0 split.
            // Prefer CacheCoherentUMA write-back L0 heap for non-RT CPU-written buffers.
            if (snap.isCacheCoherentUma && !isRtOrDs && isBuffer && isCpuWritten) {
                decision.heap = PlacementHeap::UmaCacheCoherentL0;
            } else {
                decision.heap = PlacementHeap::DefaultL1;
            }
            decision.shouldReclaimL1 = (snap.dxgiLocalBudgetKnown || targetL1 > 0ull) &&
                SatAdd(snap.EstimatedLocalUsage(), estBytes) > targetL1;
            return decision;
        }

        const bool localTargetKnown = snap.dxgiLocalBudgetKnown || targetL1 > 0ull;
        const UINT64 projectedLocal = SatAdd(snap.EstimatedLocalUsage(), estBytes);
        const bool fitsLocalTarget = !localTargetKnown || projectedLocal <= targetL1;
        const UINT64 localBudget = snap.dxgiLocalBudgetKnown ? snap.dxgiLocalBudget : snap.dedicatedBytes;
        const bool localBudgetKnown = snap.dxgiLocalBudgetKnown || localBudget > 0ull;
        const bool stressesNonLocal = IsL0UnderPressureFromSnapshot(snap, estBytes);

        if (isRtOrDs) {
            // RT/DS can reclaim texture cache space before creation.
            const UINT64 projectedNonSrv = SatAdd(snap.EstimatedLocalNonSrv(), estBytes);
            if (localBudgetKnown && projectedNonSrv > localBudget && !stressesNonLocal) {
                decision.heap = PlacementHeap::SharedL0;
            } else {
                decision.shouldReclaimL1 = !fitsLocalTarget;
            }
            return decision;
        }

        // Size is relevant for CPU-side duplicates. Large GPU buffers and
        // textures can use the same L1 headroom as smaller GPU assets.
        const UINT64 dynamicSpillBytes = ComputeDynamicLargeBufferSpillFromSnapshot(snap);
        const bool prefersNonLocal = isBuffer && isCpuWritten && estBytes >= dynamicSpillBytes;
        const bool fitsLocalBudget = !localBudgetKnown || projectedLocal <= localBudget;
        if ((!fitsLocalTarget || prefersNonLocal) && (!stressesNonLocal || !fitsLocalBudget)) {
            decision.heap = PlacementHeap::SharedL0;
        }
        return decision;
    }

    mutable std::mutex mutex_;
    AdapterMemoryConfig config_{};
    bool useMockMemoryInfo_ = false;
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

    std::atomic<UINT64> liveUmaL1Bytes_{0};
    std::atomic<UINT64> liveUmaL0Bytes_{0};
    std::atomic<uint64_t> liveLazyDeferredUmaBytes_{0u};
    std::atomic<UINT64> liveSrvTexL1Bytes_{0};
    std::atomic<UINT64> liveInternalL1Bytes_{0};
    std::atomic<UINT64> livePooledGpuUploadBytes_{0};
    std::atomic<UINT64> liveStagingL0Bytes_{0};
    std::atomic<UINT64> liveInPlaceHeapBytes_{0};
    std::atomic<UINT64> reclaimTriggers_{0};
    std::atomic<UINT64> reclaimSuppressed_{0};
    std::atomic<UINT64> coldSlotEvictions_{0};
    std::atomic<UINT64> coldSlotEvictedBytes_{0};
    std::atomic<UINT64> reclaimCooldownMs_{kDefaultReclaimCooldownMs};
    std::atomic<INT64> lastReclaimMs_{-1};
    std::atomic<UINT64> lastReclaimSrvExcessBytes_{0};
    std::atomic<bool> lastReclaimWasDxgiCritical_{false};
    std::atomic<bool> reclaimInProgress_{false};

    ReclaimCallback reclaimCallback_ = nullptr;
    void* reclaimCtx_ = nullptr;
};

using AdapterMemoryConfig = ScarlettVramBudget::AdapterMemoryConfig;
using PlacementHeap = ScarlettVramBudget::PlacementHeap;
using PlacementDecision = ScarlettVramBudget::PlacementDecision;
using VramBudgetSnapshot = ScarlettVramBudget::VramBudgetSnapshot;

}  // namespace pc_compat
