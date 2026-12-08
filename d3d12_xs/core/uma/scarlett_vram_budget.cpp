#include "../../scarlett_vram_budget.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>

namespace pc_compat {

namespace {

// Process-wide primary budget slot and low-level arithmetic/timing helpers live
// in a single translation unit so static storage is never duplicated across TUs.
struct PrimaryInstanceStorage {
    std::mutex mutex;
    std::weak_ptr<ScarlettVramBudget> instance;
};

PrimaryInstanceStorage& PrimaryInstanceSlot() noexcept
{
    static PrimaryInstanceStorage storage;
    return storage;
}

UINT64 QueryHostTotalPhysicalMemoryBytes() noexcept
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

constexpr UINT64 SatSub(UINT64 a, UINT64 b) noexcept
{
    return (a > b) ? (a - b) : 0ull;
}

constexpr UINT64 SatAdd(UINT64 a, UINT64 b) noexcept
{
    return (a > (UINT64_MAX - b)) ? UINT64_MAX : (a + b);
}

constexpr UINT64 ClampU64(UINT64 v, UINT64 lo, UINT64 hi) noexcept
{
    if (lo > hi) {
        return hi;
    }
    return (std::max)(lo, (std::min)(v, hi));
}

void AtomicSatAdd(std::atomic<UINT64>& counter, UINT64 delta) noexcept
{
    UINT64 cur = counter.load(std::memory_order_relaxed);
    for (;;) {
        const UINT64 next = SatAdd(cur, delta);
        if (counter.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

void AtomicSatSub(std::atomic<UINT64>& counter, UINT64 delta) noexcept
{
    UINT64 cur = counter.load(std::memory_order_relaxed);
    for (;;) {
        const UINT64 next = SatSub(cur, delta);
        if (counter.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

INT64 NowMs() noexcept
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

}  // namespace

// ---------------------------------------------------------------------------
// ScarlettVramBudget::TelemetrySnapshot
// ---------------------------------------------------------------------------

struct ScarlettVramBudget::TelemetrySnapshot {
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
    UINT64 liveStaticGeoGpuUpload = 0;
    UINT64 liveStagingL0 = 0;
    UINT64 liveInPlaceHeap = 0;
    UINT64 liveHwRtL1 = 0;

    bool ShouldEnforceXssPartitionCeilings() const noexcept
    {
        static const bool s_envXss = []() noexcept -> bool {
            char buf[32]{};
            const DWORD len = GetEnvironmentVariableA(
                "PC_COMPAT_CONSOLE_PROFILE", buf, static_cast<DWORD>(sizeof(buf)));
            if (len > 0u && len < sizeof(buf)) {
                return _stricmp(buf, "XSS") == 0 || _stricmp(buf, "Lockhart") == 0;
            }
            return false;
        }();
        if (s_envXss || isUma) {
            return true;
        }
        return dedicatedBytes == 0ull || dedicatedBytes <= 8704ull * kMiB;
    }

    UINT64 LiveUmaNonSrvTotal() const noexcept
    {
        return SatAdd(
            SatAdd(SatAdd(SatAdd(SatAdd(liveUmaL1, liveUmaL0), liveStagingL0), liveInternalL1), liveHwRtL1),
            liveStaticGeoGpuUpload);
    }

    UINT64 EstimatedLocalNonSrv() const noexcept
    {
        const UINT64 tracked = isUma
            ? LiveUmaNonSrvTotal()
            : SatAdd(SatAdd(SatAdd(liveUmaL1, liveInternalL1), liveHwRtL1), liveStaticGeoGpuUpload);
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

// ---------------------------------------------------------------------------
// Lifecycle and primary instance registry
// ---------------------------------------------------------------------------

ScarlettVramBudget::ScarlettVramBudget() noexcept = default;
ScarlettVramBudget::~ScarlettVramBudget() noexcept = default;

void ScarlettVramBudget::SetPrimaryInstance(
    const std::shared_ptr<ScarlettVramBudget>& budget) noexcept
{
    auto& slot = PrimaryInstanceSlot();
    std::lock_guard<std::mutex> lock(slot.mutex);
    slot.instance = budget;
}

std::shared_ptr<ScarlettVramBudget> ScarlettVramBudget::GetPrimaryInstance() noexcept
{
    auto& slot = PrimaryInstanceSlot();
    std::lock_guard<std::mutex> lock(slot.mutex);
    return slot.instance.lock();
}

// ---------------------------------------------------------------------------
// Initialization, DXGI refresh, and public budget queries
// ---------------------------------------------------------------------------

void ScarlettVramBudget::Initialize(const AdapterMemoryConfig& config)
{
    bool hasAdapter = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = config;
        config_.isCacheCoherentUma = config.isUma && config.isCacheCoherentUma;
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
        lastReclaimNoProgress_.store(false, std::memory_order_relaxed);
        hasAdapter = (config_.adapter3 != nullptr);
        canPollDxgi_.store(hasAdapter, std::memory_order_release);
    }
    if (hasAdapter) {
        RefreshMemoryInfo(true);
    }
}

bool ScarlettVramBudget::RefreshMemoryInfo(bool force)
{
    return RefreshMemoryInfoImpl(force);
}

UINT64 ScarlettVramBudget::ComputeDynamicSrvTextureCapBytes(bool forceDxgiRefresh) const
{
    RefreshMemoryInfoImpl(forceDxgiRefresh);
    const TelemetrySnapshot snap = CaptureTelemetry();
    return ComputeSrvCapFromSnapshot(snap, 0ull);
}

UINT64 ScarlettVramBudget::ComputeSrvWorkingSetFloorBytes() const noexcept
{
    const TelemetrySnapshot snap = CaptureTelemetry();
    if (snap.isUma) {
        return kUmaSrvMinCapBytes;
    }
    const UINT64 target = ComputeSrvTargetL1FromSnapshot(snap);
    return ComputeDiscreteSrvFloorFromSnapshot(snap, target);
}

bool ScarlettVramBudget::IsL1UnderPressure() const
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    return IsL1UnderPressureFromSnapshot(snap);
}

bool ScarlettVramBudget::HasLocalUploadRoom(UINT64 allocationBytes) const
{
    RefreshMemoryInfoImpl(false);
    const auto snap = CaptureTelemetry();
    const UINT64 uploadHeadroom = AvailableLocalUploadHeadroomFromSnapshot(snap);
    return !snap.isUma && uploadHeadroom > 0ull && allocationBytes <= uploadHeadroom;
}

ScarlettVramBudget::DynamicBudgetThresholds ScarlettVramBudget::ComputeDynamicBudgetThresholds(
    UINT64 barSlabBytes,
    UINT64 hostPhysicalRamBytes,
    bool forceDxgiRefresh) const
{
    RefreshMemoryInfoImpl(forceDxgiRefresh);
    const auto snap = CaptureTelemetry();
    return ComputeDynamicBudgetThresholdsFromSnapshot(snap, barSlabBytes, hostPhysicalRamBytes);
}

bool ScarlettVramBudget::IsSrvCacheUnderPressure() const
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    return IsSrvCacheUnderPressureFromSnapshot(snap);
}

ScarlettVramBudget::SmoothColdTrimPlan ScarlettVramBudget::ComputeSmoothColdTrimPlan(
    bool forceDxgiRefresh) const
{
    RefreshMemoryInfoImpl(forceDxgiRefresh);
    const TelemetrySnapshot snap = CaptureTelemetry();
    return ComputeSmoothColdTrimPlanFromSnapshot(snap);
}

// ---------------------------------------------------------------------------
// Live resource accounting
// ---------------------------------------------------------------------------

void ScarlettVramBudget::RecordUmaAlloc(UINT64 bytes, bool isL1) noexcept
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

void ScarlettVramBudget::RecordUmaFree(UINT64 bytes, bool isL1) noexcept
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

void ScarlettVramBudget::RecordLazyUmaAlloc(uint64_t bytes) noexcept
{
    if (bytes == 0u) {
        return;
    }
    AtomicSatAdd(liveLazyDeferredUmaBytes_, bytes);
}

void ScarlettVramBudget::RecordLazyUmaFree(uint64_t bytes) noexcept
{
    if (bytes == 0u) {
        return;
    }
    AtomicSatSub(liveLazyDeferredUmaBytes_, bytes);
}

void ScarlettVramBudget::RecordSrvTextureAlloc(uint64_t bytes) noexcept
{
    if (bytes == 0u) {
        return;
    }
    AtomicSatAdd(liveSrvTexL1Bytes_, static_cast<UINT64>(bytes));
}

void ScarlettVramBudget::RecordSrvTextureFree(uint64_t bytes) noexcept
{
    if (bytes == 0u) {
        return;
    }
    AtomicSatSub(liveSrvTexL1Bytes_, static_cast<UINT64>(bytes));
}

void ScarlettVramBudget::RecordInternalL1Alloc(uint64_t bytes) noexcept
{
    if (bytes == 0u) {
        return;
    }
    AtomicSatAdd(liveInternalL1Bytes_, static_cast<UINT64>(bytes));
}

void ScarlettVramBudget::RecordInternalL1Free(uint64_t bytes) noexcept
{
    if (bytes == 0u) {
        return;
    }
    AtomicSatSub(liveInternalL1Bytes_, static_cast<UINT64>(bytes));
}

void ScarlettVramBudget::RecordStagingAlloc(UINT64 bytes) noexcept
{
    if (bytes == 0) {
        return;
    }
    AtomicSatAdd(liveStagingL0Bytes_, bytes);
}

void ScarlettVramBudget::RecordPooledGpuUploadAlloc(UINT64 bytes) noexcept
{
    RecordInternalL1Alloc(bytes);
    AtomicSatAdd(livePooledGpuUploadBytes_, bytes);
}

void ScarlettVramBudget::RecordPooledGpuUploadFree(UINT64 bytes) noexcept
{
    AtomicSatSub(livePooledGpuUploadBytes_, bytes);
    RecordInternalL1Free(bytes);
}

void ScarlettVramBudget::RecordStaticGeoGpuUploadAlloc(UINT64 bytes) noexcept
{
    if (bytes == 0ull) {
        return;
    }
    AtomicSatAdd(liveStaticGeoGpuUploadBytes_, bytes);
    AtomicSatAdd(livePooledGpuUploadBytes_, bytes);
}

void ScarlettVramBudget::RecordStaticGeoGpuUploadFree(UINT64 bytes) noexcept
{
    if (bytes == 0ull) {
        return;
    }
    AtomicSatSub(liveStaticGeoGpuUploadBytes_, bytes);
    AtomicSatSub(livePooledGpuUploadBytes_, bytes);
}

void ScarlettVramBudget::RecordStagingFree(UINT64 bytes) noexcept
{
    if (bytes == 0) {
        return;
    }
    AtomicSatSub(liveStagingL0Bytes_, bytes);
}

void ScarlettVramBudget::RecordInPlaceHeapAlloc(UINT64 bytes) noexcept
{
    if (bytes == 0) {
        return;
    }
    AtomicSatAdd(liveInPlaceHeapBytes_, bytes);
}

void ScarlettVramBudget::RecordInPlaceHeapFree(UINT64 bytes) noexcept
{
    if (bytes == 0) {
        return;
    }
    AtomicSatSub(liveInPlaceHeapBytes_, bytes);
}

void ScarlettVramBudget::RecordHwRtAlloc(UINT64 bytes) noexcept
{
    if (bytes == 0) {
        return;
    }
    AtomicSatAdd(liveHwRtL1Bytes_, bytes);
}

void ScarlettVramBudget::RecordHwRtFree(UINT64 bytes) noexcept
{
    if (bytes == 0) {
        return;
    }
    AtomicSatSub(liveHwRtL1Bytes_, bytes);
}

UINT64 ScarlettVramBudget::UmaL1CeilingBytes() const noexcept
{
    const auto snap = CaptureTelemetry();
    if (snap.ShouldEnforceXssPartitionCeilings()) {
        return kXssUmaL1CeilingBytes;
    }
    const UINT64 target = ComputeTargetL1FromSnapshot(snap);
    return target > 0ull ? (std::max)(kXssUmaL1CeilingBytes, ScalePercent(target, 35ull)) : kXssUmaL1CeilingBytes;
}

UINT64 ScarlettVramBudget::UmaL1NonRtDsCeilingBytes() const noexcept
{
    const UINT64 full = UmaL1CeilingBytes();
    return (full > kXssUmaL1RtDsReserveBytes) ? (full - kXssUmaL1RtDsReserveBytes) : full;
}

UINT64 ScarlettVramBudget::SrvTexCeilingBytes() const noexcept
{
    const auto snap = CaptureTelemetry();
    if (snap.ShouldEnforceXssPartitionCeilings()) {
        return kXssSrvTexCeilingBytes;
    }
    const UINT64 target = ComputeSrvTargetL1FromSnapshot(snap);
    return target > 0ull ? (std::max)(kXssSrvTexCeilingBytes, ScalePercent(target, 45ull)) : kXssSrvTexCeilingBytes;
}

UINT64 ScarlettVramBudget::HwRtCeilingBytes() const noexcept
{
    const auto snap = CaptureTelemetry();
    if (snap.ShouldEnforceXssPartitionCeilings()) {
        return kXssHwRtCeilingBytes;
    }
    const UINT64 target = ComputeTargetL1FromSnapshot(snap);
    return target > 0ull ? (std::max)(kXssHwRtCeilingBytes, ScalePercent(target, 15ull)) : kXssHwRtCeilingBytes;
}

UINT64 ScarlettVramBudget::InternalL1CeilingBytes() const noexcept
{
    const auto snap = CaptureTelemetry();
    return snap.ShouldEnforceXssPartitionCeilings()
        ? kXssInternalL1CeilingBytes
        : (512ull * kMiB);
}

UINT64 ScarlettVramBudget::StagingCeilingBytes() const noexcept
{
    const auto snap = CaptureTelemetry();
    return snap.ShouldEnforceXssPartitionCeilings()
        ? kXssStagingCeilingBytes
        : (512ull * kMiB);
}

bool ScarlettVramBudget::CanAllocateHwRt(UINT64 upcomingBytes) const noexcept
{
    const UINT64 ceiling = HwRtCeilingBytes();
    const UINT64 live = liveHwRtL1Bytes_.load(std::memory_order_acquire);
    return SatAdd(live, upcomingBytes) <= ceiling;
}

bool ScarlettVramBudget::IsUmaL1OverCeiling() const noexcept
{
    return liveUmaL1Bytes_.load(std::memory_order_acquire) >= UmaL1CeilingBytes();
}

bool ScarlettVramBudget::WouldExceedUmaL1Ceiling(UINT64 upcomingBytes, bool isRtOrDs) const noexcept
{
    const UINT64 ceiling = isRtOrDs ? UmaL1CeilingBytes() : UmaL1NonRtDsCeilingBytes();
    const UINT64 live = liveUmaL1Bytes_.load(std::memory_order_acquire);
    return live >= ceiling || SatAdd(live, upcomingBytes) > ceiling;
}

bool ScarlettVramBudget::IsNonLocalUnderPressure(UINT64 upcomingL0Bytes) const
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
    return IsL0UnderPressureFromSnapshot(snap, upcomingL0Bytes);
}

// ---------------------------------------------------------------------------
// Reclaim coordination, telemetry snapshot, and heap translation
// ---------------------------------------------------------------------------

void ScarlettVramBudget::RegisterReclaimCallback(ReclaimCallback fn, void* ctx)
{
    std::lock_guard<std::mutex> lock(mutex_);
    reclaimCallback_ = fn;
    reclaimCtx_ = (fn != nullptr) ? ctx : nullptr;
}

bool ScarlettVramBudget::TriggerReclaimIfNeeded(UINT64 upcomingL1Bytes)
{
    RefreshMemoryInfoImpl(false);
    const TelemetrySnapshot snap = CaptureTelemetry();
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
    // On discrete GPUs, pure L0 (non-local) pressure cannot be relieved by evicting
    // L1 SRV textures and is already handled by Present-boundary staging/buffer trims.
    // On UMA, L0 and L1 share the same physical pool, which needsL1Reclaim already tracks.
    if (!needsL1Reclaim) {
        return false;
    }
    if (reclaimInProgress_.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    struct Guard {
        std::atomic<bool>& flag;
        ~Guard() noexcept { flag.store(false, std::memory_order_release); }
    } guard{reclaimInProgress_};

    const bool prevNoProgress = !dxgiCritical && lastReclaimNoProgress_.load(std::memory_order_acquire);
    const UINT64 cooldownMs = prevNoProgress
        ? (kDefaultReclaimCooldownMs * 10ull)
        : kDefaultReclaimCooldownMs;
    const INT64 lastMs = lastReclaimMs_.load(std::memory_order_acquire);
    const INT64 nowMs = NowMs();
    if (cooldownMs > 0ull && lastMs >= 0 && nowMs >= lastMs &&
        static_cast<UINT64>(nowMs - lastMs) < cooldownMs) {
        // A trim may leave committed bytes in the fence-retired list, or Phase 0+1
        // may already be at its lossless floor under healthy (< 95%) Local VRAM.
        // Back off repeated no-op reclaims unless VRAM becomes critical or excess
        // grows by at least kReclaimSrvHysteresisBytes (64 MiB).
        const UINT64 previousExcess = lastReclaimSrvExcessBytes_.load(std::memory_order_relaxed);
        const UINT64 currentExcess = (std::min)(srvExcess, SatSub(SrvTextureBytes(), srvCapForUpcoming));
        const bool newlyCritical = dxgiCritical &&
            !lastReclaimWasDxgiCritical_.load(std::memory_order_relaxed);
        const bool largerExcess = currentExcess > SatAdd(previousExcess, kReclaimSrvHysteresisBytes);
        const bool urgentUpcomingAlloc =
            !prevNoProgress && upcomingL1Bytes > 0 && projectedExceedsTargetL1 && currentExcess > previousExcess;
        if (!newlyCritical && !largerExcess && !urgentUpcomingAlloc) {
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

    const UINT64 srvBeforeReclaim = SrvTextureBytes();
    if (fn != nullptr) {
        fn(ctx, srvCapForUpcoming, l0Press);
    }
    const UINT64 srvAfterReclaim = SrvTextureBytes();
    lastReclaimNoProgress_.store(
        !dxgiCritical && (srvAfterReclaim >= srvBeforeReclaim),
        std::memory_order_release);
    lastReclaimSrvExcessBytes_.store(srvExcess, std::memory_order_relaxed);
    lastReclaimWasDxgiCritical_.store(dxgiCritical, std::memory_order_relaxed);
    lastReclaimMs_.store(NowMs(), std::memory_order_release);
    return true;
}

ScarlettVramBudget::Stats ScarlettVramBudget::SnapshotStats() const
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
    out.liveStaticGeoGpuUploadBytes = snap.liveStaticGeoGpuUpload;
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
    out.liveHwRtL1Bytes = snap.liveHwRtL1;
    out.hwRtCeilingBytes = snap.ShouldEnforceXssPartitionCeilings()
        ? kXssHwRtCeilingBytes
        : (ComputeTargetL1FromSnapshot(snap) > 0ull
               ? (std::max)(kXssHwRtCeilingBytes, ScalePercent(ComputeTargetL1FromSnapshot(snap), 15ull))
               : kXssHwRtCeilingBytes);
    out.umaL1CeilingBytes = snap.ShouldEnforceXssPartitionCeilings()
        ? kXssUmaL1CeilingBytes
        : (ComputeTargetL1FromSnapshot(snap) > 0ull
               ? (std::max)(kXssUmaL1CeilingBytes, ScalePercent(ComputeTargetL1FromSnapshot(snap), 35ull))
               : kXssUmaL1CeilingBytes);
    out.srvTexCeilingBytes = snap.ShouldEnforceXssPartitionCeilings()
        ? kXssSrvTexCeilingBytes
        : (ComputeSrvTargetL1FromSnapshot(snap) > 0ull
               ? (std::max)(kXssSrvTexCeilingBytes, ScalePercent(ComputeSrvTargetL1FromSnapshot(snap), 45ull))
               : kXssSrvTexCeilingBytes);
    out.stagingCeilingBytes = snap.ShouldEnforceXssPartitionCeilings()
        ? kXssStagingCeilingBytes
        : (512ull * kMiB);
    return out;
}

ScarlettVramBudget::VramBudgetSnapshot ScarlettVramBudget::GetSnapshot() const
{
    return SnapshotStats();
}

// ---------------------------------------------------------------------------
// Internal DXGI polling and snapshot policy computations
// ---------------------------------------------------------------------------

bool ScarlettVramBudget::RefreshMemoryInfoImpl(bool force) const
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
        if (!config_.adapter3) {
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
        if (config_.adapter3.Get() != adapter.Get()) {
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

ScarlettVramBudget::TelemetrySnapshot ScarlettVramBudget::CaptureTelemetry() const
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
    snap.liveStaticGeoGpuUpload = liveStaticGeoGpuUploadBytes_.load(std::memory_order_acquire);
    snap.liveStagingL0 = liveStagingL0Bytes_.load(std::memory_order_acquire);
    snap.liveInPlaceHeap = liveInPlaceHeapBytes_.load(std::memory_order_acquire);
    snap.liveHwRtL1 = liveHwRtL1Bytes_.load(std::memory_order_acquire);
    return snap;
}

UINT64 ScarlettVramBudget::ComputeTargetL1FromSnapshot(const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::ComputeSrvTargetL1FromSnapshot(const TelemetrySnapshot& snap) noexcept
{
    if (snap.isUma) {
        return ComputeTargetL1FromSnapshot(snap);
    }
    if (snap.dxgiLocalBudgetKnown) {
        return ScalePercent(snap.dxgiLocalBudget, kDiscreteSrvLocalTargetPercent);
    }
    return ScalePercent(snap.dedicatedBytes, 84ull);
}

UINT64 ScarlettVramBudget::ComputeDiscreteSrvFloorFromSnapshot(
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

UINT64 ScarlettVramBudget::ComputeSrvCapFromSnapshot(
    const TelemetrySnapshot& snap,
    UINT64 upcomingUmaBytes) noexcept
{
    const UINT64 target = ComputeSrvTargetL1FromSnapshot(snap);
    const UINT64 nonSrvLocal = SatAdd(snap.EstimatedLocalNonSrv(), upcomingUmaBytes);
    const bool enforceXss = snap.ShouldEnforceXssPartitionCeilings();
    if (snap.isUma) {
        // D3D12 shares physical RAM with the title's CPU-side backing.
        UINT64 cap = (std::min)(SatSub(SatSub(target, nonSrvLocal), kUmaSrvHeadroomBytes),
                                ScalePercent(target, kUmaSrvMaxTargetPercent));
        if (enforceXss) {
            cap = (std::min)(cap, kXssSrvTexCeilingBytes);
        }
        return cap;
    }
    // Keep a healthy working set through soft pressure to avoid evicting
    // recently streamed textures only to upload them again next frame.
    const UINT64 floor = ComputeDiscreteSrvFloorFromSnapshot(snap, target);
    UINT64 cap = (std::max)(floor, SatSub(target, nonSrvLocal));
    if (enforceXss) {
        cap = (std::min)(cap, kXssSrvTexCeilingBytes);
    }
    return cap;
}

UINT64 ScarlettVramBudget::ComputeAdaptiveAvailableSrvCapFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::ComputeAheadUploadBudgetFromSnapshot(
    const TelemetrySnapshot& snap,
    UINT64 hostPhysicalRamBytes) noexcept
{
    const UINT64 physRam = (hostPhysicalRamBytes > 0ull)
        ? hostPhysicalRamBytes
        : QueryHostTotalPhysicalMemoryBytes();
    const bool highRam = (physRam >= kHostHighRamThresholdBytes) ||
        (physRam == 0ull && snap.sharedBytes >= 12ull * kGiB);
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

UINT64 ScarlettVramBudget::ComputeTightStagingPoolCapFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

bool ScarlettVramBudget::IsL1UnderPressureFromSnapshot(const TelemetrySnapshot& snap) noexcept
{
    const UINT64 target = ComputeTargetL1FromSnapshot(snap);
    if ((snap.dxgiLocalBudgetKnown || target > 0ull) && snap.EstimatedLocalUsage() > target) {
        return true;
    }
    if (snap.ShouldEnforceXssPartitionCeilings()) {
        if (snap.liveUmaL1 > kXssUmaL1CeilingBytes ||
            snap.liveSrvTexL1 > kXssSrvTexCeilingBytes ||
            snap.liveHwRtL1 > kXssHwRtCeilingBytes) {
            return true;
        }
    }
    return false;
}

UINT64 ScarlettVramBudget::AvailableLocalHeadroomFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::AvailableUmaHeadroomFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::AvailableNonLocalHeadroomFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
{
    if (snap.isUma) {
        return AvailableUmaHeadroomFromSnapshot(snap);
    }
    const UINT64 trackedL0 = SatAdd(snap.liveUmaL0, snap.liveStagingL0);
    const UINT64 effectiveUsage = snap.dxgiNonLocalBudgetKnown
        ? (std::max)(snap.dxgiNonLocalUsage, trackedL0)
        : trackedL0;
    UINT64 targetL0 = 0ull;
    if (snap.dxgiNonLocalBudgetKnown) {
        targetL0 = ScalePercent(snap.dxgiNonLocalBudget, kDxgiNonLocalTargetPercent);
    } else if (snap.sharedBytes > 0ull) {
        targetL0 = ScalePercent(snap.sharedBytes, 65ull);
    }
    if (snap.ShouldEnforceXssPartitionCeilings()) {
        targetL0 = (targetL0 > 0ull)
            ? (std::min)(targetL0, kXssNonLocalTotalCeilingBytes)
            : kXssNonLocalTotalCeilingBytes;
    }
    return (targetL0 > 0ull) ? SatSub(targetL0, effectiveUsage) : 0ull;
}

UINT64 ScarlettVramBudget::ComputeLocalPressurePercentFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::ComputeNonLocalPressurePercentFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::AvailableLocalUploadHeadroomFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::ComputeDynamicDirectUploadMaxFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::ComputeDynamicBarStagingBudgetFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::ComputeDynamicBarCopyMaxFromSnapshot(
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

UINT64 ScarlettVramBudget::ComputeDynamicLargeBufferSpillFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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
        const bool xssNonLocalTight =
            snap.ShouldEnforceXssPartitionCeilings() &&
            snap.dxgiNonLocalUsage >= kXssNonLocalSoftTrimBytes;
        if (xssNonLocalTight && localRem >= 768ull * kMiB) {
            spillBytes = kDiscreteLargeBufferSpillMaxBytes;
        } else if (nonLocalRem < 512ull * kMiB && localRem >= 1024ull * kMiB) {
            spillBytes = (std::min)(kDiscreteLargeBufferSpillMaxBytes, spillBytes * 2ull);
        }
    }
    return spillBytes;
}

UINT64 ScarlettVramBudget::ComputeDynamicStagingTrimThresholdFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

UINT64 ScarlettVramBudget::ComputeDynamicStagingTrimTargetFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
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

ScarlettVramBudget::DynamicBudgetThresholds
ScarlettVramBudget::ComputeDynamicBudgetThresholdsFromSnapshot(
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

bool ScarlettVramBudget::IsSrvCacheUnderPressureFromSnapshot(
    const TelemetrySnapshot& snap) noexcept
{
    const UINT64 srvTarget = ComputeSrvTargetL1FromSnapshot(snap);
    if ((snap.dxgiLocalBudgetKnown || srvTarget > 0ull) &&
        snap.EstimatedLocalUsage() > srvTarget) {
        return true;
    }
    const UINT64 srvCap = ComputeSrvCapFromSnapshot(snap, 0ull);
    if (srvCap > 0ull && snap.liveSrvTexL1 >= ScalePercent(srvCap, kSrvCachePressurePercent)) {
        return true;
    }
    return false;
}

bool ScarlettVramBudget::IsL0UnderPressureFromSnapshot(
    const TelemetrySnapshot& snap, UINT64 upcomingL0Bytes) noexcept
{
    if (snap.isUma) {
        return IsL1UnderPressureFromSnapshot(snap);
    }

    const UINT64 trackedL0 = SatAdd(SatAdd(snap.liveUmaL0, snap.liveStagingL0), upcomingL0Bytes);
    if (snap.ShouldEnforceXssPartitionCeilings()) {
        const UINT64 projectedDxgiL0 = snap.dxgiNonLocalBudgetKnown
            ? SatAdd(snap.dxgiNonLocalUsage, upcomingL0Bytes)
            : 0ull;
        if (projectedDxgiL0 > kXssNonLocalTotalCeilingBytes ||
            trackedL0 > kXssNonLocalTotalCeilingBytes) {
            return true;
        }
    }
    if (snap.dxgiNonLocalBudgetKnown) {
        return SatAdd(snap.dxgiNonLocalUsage, upcomingL0Bytes) >
                   ScalePercent(snap.dxgiNonLocalBudget, 80ull) ||
               trackedL0 > ScalePercent(snap.dxgiNonLocalBudget, 75ull);
    }
    return snap.sharedBytes > 0ull && trackedL0 > ScalePercent(snap.sharedBytes, 65ull);
}

ScarlettVramBudget::SmoothColdTrimPlan
ScarlettVramBudget::ComputeSmoothColdTrimPlanFromSnapshot(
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

    const UINT64 nonLocalSoftThreshold = (std::max)(
        kNonLocalSpillSoftMinBytes,
        ScalePercent(snap.dxgiNonLocalBudget, kNonLocalSpillSoftPercent));
    const UINT64 nonLocalHardThreshold = (std::max)(
        kNonLocalSpillHardMinBytes,
        ScalePercent(snap.dxgiNonLocalBudget, kNonLocalSpillHardPercent));
    const bool nonLocalSpillByBudget =
        !snap.isUma && snap.dxgiNonLocalBudgetKnown &&
        ((snap.dxgiNonLocalUsage >= nonLocalSoftThreshold &&
          plan.actualLocalPercent >= kColdSlotEvictNonLocalSpillMinLocalPercent) ||
         snap.dxgiNonLocalUsage >= nonLocalHardThreshold);
    const bool nonLocalSpillByPct =
        !snap.isUma && plan.nonLocalPressurePercent >= kColdSlotEvictNonLocalTriggerPercent;
    const UINT64 trackedL0Now = SatAdd(snap.liveUmaL0, snap.liveStagingL0);
    const bool xssNonLocalSoftTrim =
        !snap.isUma && snap.ShouldEnforceXssPartitionCeilings() &&
        ((snap.dxgiNonLocalBudgetKnown && snap.dxgiNonLocalUsage >= kXssNonLocalSoftTrimBytes) ||
         trackedL0Now >= kXssNonLocalSoftTrimBytes);
    plan.nonLocalSpillActive = nonLocalSpillByBudget || nonLocalSpillByPct || xssNonLocalSoftTrim;

    const bool local82Trigger =
        (snap.dxgiLocalBudgetKnown || targetL1 > 0ull) &&
        (plan.actualLocalPercent >= kColdSlotEvictLocalTriggerPercent ||
         plan.pressurePercent >= kColdSlotEvictLocalTriggerPercent);
    const bool localHighTrigger =
        (snap.dxgiLocalBudgetKnown || srvTargetL1 > 0ull) &&
        (plan.actualLocalPercent >= kColdSlotEvictHighLocalPercent ||
         plan.pressurePercent >= kColdSlotEvictHighLocalPercent);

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
    const bool enforceXssCeilings = snap.ShouldEnforceXssPartitionCeilings();
    const UINT64 rawStagingTrimThreshold = ComputeDynamicStagingTrimThresholdFromSnapshot(snap);
    const UINT64 rawStagingTrimTarget = ComputeDynamicStagingTrimTargetFromSnapshot(snap);
    const UINT64 dynStagingTrimThreshold = (!snap.isUma && enforceXssCeilings)
        ? (std::min)(rawStagingTrimThreshold, kXssStagingSoftTrimThresholdBytes)
        : rawStagingTrimThreshold;
    const UINT64 dynStagingTrimTarget = (!snap.isUma && enforceXssCeilings)
        ? (std::min)(rawStagingTrimTarget, kXssStagingSoftTrimTargetBytes)
        : rawStagingTrimTarget;
    const UINT64 stagingCeiling = enforceXssCeilings
        ? kXssStagingCeilingBytes
        : (512ull * kMiB);
    if (snap.isUma) {
        if (snap.liveStagingL0 >= dynStagingTrimThreshold ||
            snap.liveStagingL0 >= stagingCeiling ||
            (l0Press && snap.liveStagingL0 > dynStagingTrimTarget)) {
            plan.shouldTrimIdleStaging = true;
            plan.shouldDrainRetired = true;
            plan.targetStagingBufferBytes = dynStagingTrimTarget;
        }
    } else if (snap.liveStagingL0 >= dynStagingTrimThreshold ||
               snap.liveStagingL0 >= stagingCeiling ||
               ((l0Press || plan.nonLocalSpillActive) && snap.liveStagingL0 > dynStagingTrimTarget)) {
        plan.shouldTrimIdleStaging = true;
        plan.shouldDrainRetired = true;
        plan.targetStagingBufferBytes = dynStagingTrimTarget;
    }
    return plan;
}

}  // namespace pc_compat
