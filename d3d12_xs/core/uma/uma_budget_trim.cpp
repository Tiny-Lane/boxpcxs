#include "uma_budget_trim.h"
#include "uma_sync_shared.h"
#include "../d3d12_xs_internal.h"
#include "../../hwrt/scarlett_hwrt.h"
#include "../../memory/resource_alias_manager.h"
#include "../../memory/scarlett_alias_pool_heap.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "uma_buffer_refresh.h"
#include "uma_texture_ahead.h"
#include "../../srv_backing/srv_backing_texture_store.h"
#include "../../srv_backing/srv_backing_uma_texture.h"

#include <psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace pc_compat::scarlett_compute {
UINT64 SweepIdleUmaRootPoolsToBudget(bool trimActiveToBudget, UINT64 pressureTargetBytes = 0ull) noexcept;
} // namespace pc_compat::scarlett_compute

namespace pc_compat::d3d12_internal {

namespace cmdlist3d::uma_internal {

namespace {

constexpr UINT64 kLoadingMaintFallbackIntervalMs = 150ull;
constexpr UINT64 kSoftPrivateCommitTrimTriggerBytes = 9728ull * 1024ull * 1024ull;
constexpr UINT64 kInternalL1IdleTrimFloorBytes = 192ull * 1024ull * 1024ull;

UINT64 QueryCurrentProcessPrivateCommitBytes() noexcept
{
    using PfnK32GetProcessMemoryInfo = BOOL(WINAPI*)(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
    static const PfnK32GetProcessMemoryInfo s_fn = []() noexcept -> PfnK32GetProcessMemoryInfo {
        if (HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll")) {
            return reinterpret_cast<PfnK32GetProcessMemoryInfo>(
                ::GetProcAddress(k32, "K32GetProcessMemoryInfo"));
        }
        return nullptr;
    }();
    if (!s_fn) {
        return 0ull;
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (!s_fn(::GetCurrentProcess(), reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmc), sizeof(pmc))) {
        return 0ull;
    }
    return static_cast<UINT64>(pmc.PrivateUsage);
}

struct UmaUpgradeState {
    std::atomic<UINT64> lastSmoothVramMaintFrame{UINT64_MAX};
    std::atomic<UINT64> lastSmoothVramMaintMs{0ull};
    std::atomic<UINT64> monotonicMaintTick{0ull};
    std::atomic<UINT64> firstPendingRetiredFrame{0ull};
    std::atomic<UINT64> firstPendingRetiredMs{0ull};
    std::atomic<bool> hasPendingRetiredDrain{false};
    std::atomic<UINT64> lastStagingGrowthFrame{0ull};
    std::atomic<UINT64> lastObservedStagingBytes{0ull};
    std::atomic<UINT64> lastIdleStagingAgeTrimFrame{0ull};
};

std::atomic<UINT64>& GlobalMipUpgradesOk() noexcept
{
    static std::atomic<UINT64> s_count{0ull};
    return s_count;
}

std::atomic<UINT64>& GlobalReservedStreamRechecks() noexcept
{
    static std::atomic<UINT64> s_count{0ull};
    return s_count;
}

// Phase-1 A05 instrumentation: latest registry snapshots refreshed on the
// maintenance tick and formatted by AppendUmaMaterialTelemetryFields.
struct StreamingRecheckStatsCache {
    std::mutex mutex;
    pc_compat::srv_backing::StreamingRecheckRegistryStats uma{};
    pc_compat::srv_backing::StreamingRecheckRegistryStats placed{};
};

StreamingRecheckStatsCache& GlobalStreamingRecheckStatsCache() noexcept
{
    static StreamingRecheckStatsCache cache{};
    return cache;
}

struct UmaUpgradeStateRegistry {
    std::mutex mutex;
    std::map<std::weak_ptr<ActivePassSharedState>, UmaUpgradeState, std::owner_less<>> states;
};

UmaUpgradeStateRegistry& GlobalUmaUpgradeStateRegistry() noexcept
{
    static UmaUpgradeStateRegistry registry{};
    return registry;
}

bool IsWriteWatchEnvEnabled() noexcept
{
    static const bool kEnabled = []() noexcept -> bool {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_WRITE_WATCH",
            buf,
            static_cast<DWORD>(std::size(buf)));
        if (len == 1u && buf[0] == L'0') {
            return false;
        }
        return true;
    }();
    return kEnabled;
}

UINT64 QueryMaintQpcTicks() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return (li.QuadPart > 0) ? static_cast<UINT64>(li.QuadPart) : 0ull;
}

UINT64 MaintQpcTicksToUs(UINT64 ticks) noexcept
{
    static const UINT64 kFreq = []() noexcept -> UINT64 {
        LARGE_INTEGER freq{};
        if (::QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            return static_cast<UINT64>(freq.QuadPart);
        }
        return 1000000ull;
    }();
    return (ticks / kFreq) * 1000000ull + ((ticks % kFreq) * 1000000ull) / kFreq;
}

void MaintAtomicMaxU64(std::atomic<UINT64>& dst, UINT64 candidate) noexcept
{
    UINT64 cur = dst.load(std::memory_order_relaxed);
    while (candidate > cur &&
           !dst.compare_exchange_weak(
               cur, candidate, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

struct UmaMaintenancePassCounters {
    std::atomic<UINT64> passesRun{0ull};
    std::atomic<UINT64> passWallQpcTicks{0ull};
    std::atomic<UINT64> passMaxWallQpcTicks{0ull};
    std::array<std::atomic<UINT64>, 6u> phaseLedgerReads{};
    std::atomic<UINT64> asyncPollTrimPasses{0ull};
    std::atomic<UINT64> asyncPollReleasedBytes{0ull};
    std::atomic<UINT64> keptTrimPasses{0ull};
    std::atomic<UINT64> keptTrimReleasedBytes{0ull};
    std::atomic<UINT64> retiredDrainPasses{0ull};
    std::atomic<UINT64> retiredDrainedBytes{0ull};
    std::atomic<UINT64> stagingTrimPasses{0ull};
    std::atomic<UINT64> stagingTrimReleasedBytes{0ull};
    std::atomic<UINT64> internalL1TrimPasses{0ull};
    std::atomic<UINT64> internalL1ReleasedBytes{0ull};
    std::atomic<UINT64> globalVsOwnerFreeMismatches{0ull};
    std::atomic<UINT64> lastGlobalFreeHeapBytes{0ull};
    std::atomic<UINT64> lastOwnerStreamedFreeBytes{0ull};
};

UmaMaintenancePassCounters& GlobalUmaMaintPassCounters() noexcept
{
    static UmaMaintenancePassCounters s_counters{};
    return s_counters;
}

} // namespace

UmaDetileTelemetry& GlobalUmaDetileTelemetry() noexcept
{
    static UmaDetileTelemetry stats{};
    return stats;
}

UmaMaterialTelemetry& GlobalUmaMaterialTelemetry() noexcept
{
    static UmaMaterialTelemetry stats{};
    return stats;
}

UmaMaintenancePassTelemetry SnapshotUmaMaintenancePassTelemetry(bool resetCounters) noexcept
{
    auto& c = GlobalUmaMaintPassCounters();
    const auto readOrSwap = [resetCounters](std::atomic<UINT64>& v) noexcept -> UINT64 {
        return resetCounters ? v.exchange(0ull, std::memory_order_relaxed)
                             : v.load(std::memory_order_relaxed);
    };
    UmaMaintenancePassTelemetry out{};
    out.passesRun = readOrSwap(c.passesRun);
    out.passWallUs = MaintQpcTicksToUs(readOrSwap(c.passWallQpcTicks));
    out.passMaxWallUs = MaintQpcTicksToUs(readOrSwap(c.passMaxWallQpcTicks));
    for (size_t i = 0u; i < out.phaseLedgerReads.size(); ++i) {
        out.phaseLedgerReads[i] = readOrSwap(c.phaseLedgerReads[i]);
    }
    out.asyncPollTrimPasses = readOrSwap(c.asyncPollTrimPasses);
    out.asyncPollReleasedBytes = readOrSwap(c.asyncPollReleasedBytes);
    out.keptTrimPasses = readOrSwap(c.keptTrimPasses);
    out.keptTrimReleasedBytes = readOrSwap(c.keptTrimReleasedBytes);
    out.retiredDrainPasses = readOrSwap(c.retiredDrainPasses);
    out.retiredDrainedBytes = readOrSwap(c.retiredDrainedBytes);
    out.stagingTrimPasses = readOrSwap(c.stagingTrimPasses);
    out.stagingTrimReleasedBytes = readOrSwap(c.stagingTrimReleasedBytes);
    out.internalL1TrimPasses = readOrSwap(c.internalL1TrimPasses);
    out.internalL1ReleasedBytes = readOrSwap(c.internalL1ReleasedBytes);
    out.globalVsOwnerFreeMismatches = readOrSwap(c.globalVsOwnerFreeMismatches);
    out.lastGlobalFreeHeapBytes = c.lastGlobalFreeHeapBytes.load(std::memory_order_relaxed);
    out.lastOwnerStreamedFreeBytes = c.lastOwnerStreamedFreeBytes.load(std::memory_order_relaxed);
    return out;
}

UINT64 QueryXMemMappingGeneration() noexcept
{
    return pc_compat::mapped_identity::MappingGeneration();
}

void NoteTextureTrueUsed(const ID3D12Resource* res, UINT64 frame) noexcept
{
    pc_compat::srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(res, frame);
}

UmaUpgradeState* GetUmaUpgradeState(const std::shared_ptr<ActivePassSharedState>& shared) noexcept
{
    if (!shared) {
        return nullptr;
    }
    static thread_local std::weak_ptr<ActivePassSharedState> tlShared;
    static thread_local UmaUpgradeState* tlState = nullptr;
    if (tlState && !tlShared.owner_before(shared) && !shared.owner_before(tlShared)) {
        return tlState;
    }
    auto& registry = GlobalUmaUpgradeStateRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    UmaUpgradeState* result = nullptr;
    if (const auto it = registry.states.find(shared); it != registry.states.end()) {
        result = &it->second;
    } else {
        std::erase_if(registry.states, [](const auto& entry) { return entry.first.expired(); });
        try {
            result = &registry.states.try_emplace(shared).first->second;
        } catch (...) {
            return nullptr;
        }
    }
    tlShared = shared;
    tlState = result;
    return result;
}

void MaybeRunPresentSmoothVramMaintenance(
    const std::shared_ptr<ActivePassSharedState>& activePassShared,
    pc_compat::ScarlettSrvBackingResolver* srvBacking,
    pc_compat::ScarlettDescriptorBridge* descriptors,
    pc_compat::ScarlettVramBudget* budget,
    UINT64 curFrameIndex) noexcept
{
    if (!budget || curFrameIndex == 0ull) {
        return;
    }
    UmaUpgradeState* const upgrades = GetUmaUpgradeState(activePassShared);
    if (!upgrades) {
        return;
    }

    const UINT64 nowMs = ::GetTickCount64();
    UINT64 prevFrame = upgrades->lastSmoothVramMaintFrame.load(std::memory_order_relaxed);
    if (prevFrame == curFrameIndex) {
        // Loading/fade transitions can present dozens of times with a flat 3D frameIndex.
        // Fall back to a 150 ms cadence so sparse-geometry maintenance, kept-texture trim,
        // streaming rechecks, and retired drains never starve during scene transitions.
        UINT64 prevMs = upgrades->lastSmoothVramMaintMs.load(std::memory_order_relaxed);
        if (prevMs != 0ull && nowMs >= prevMs && (nowMs - prevMs) < kLoadingMaintFallbackIntervalMs) {
            return;
        }
        if (!upgrades->lastSmoothVramMaintMs.compare_exchange_strong(
                prevMs, nowMs, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    } else {
        if (!upgrades->lastSmoothVramMaintFrame.compare_exchange_strong(
                prevFrame, curFrameIndex, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
        upgrades->lastSmoothVramMaintMs.store(nowMs, std::memory_order_release);
    }

    const UINT64 maintTick = upgrades->monotonicMaintTick.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    const UINT64 effectiveFrame = (std::max)(curFrameIndex, maintTick);

    auto& a06Maint = GlobalUmaMaintPassCounters();
    a06Maint.passesRun.fetch_add(1ull, std::memory_order_relaxed);
    struct ScopedMaintPassTimer {
        UmaMaintenancePassCounters& counters;
        UINT64 startTicks;
        ~ScopedMaintPassTimer() noexcept
        {
            const UINT64 endTicks = QueryMaintQpcTicks();
            if (endTicks > startTicks) {
                const UINT64 dt = endTicks - startTicks;
                counters.passWallQpcTicks.fetch_add(dt, std::memory_order_relaxed);
                MaintAtomicMaxU64(counters.passMaxWallQpcTicks, dt);
            }
        }
    } maintTimer{a06Maint, QueryMaintQpcTicks()};

    // Unified P1-M5 once-per-frame (50 ms during flat-frame loads) DXGI budget refresh.
    budget->BeginFrame(curFrameIndex);

    // Phase P1 (AsyncUploadPoll): pre-poll and post-poll staging reads bracket PollTranslatedAsyncUploads.
    const UINT64 stagingBeforePoll = budget->StagingBytes();
    a06Maint.phaseLedgerReads[0u].fetch_add(1ull, std::memory_order_relaxed);
    PollTranslatedAsyncUploads();
    const UINT64 stagingAfterPoll = budget->StagingBytes();
    a06Maint.phaseLedgerReads[0u].fetch_add(1ull, std::memory_order_relaxed);
    if (stagingAfterPoll < stagingBeforePoll) {
        const UINT64 pollReleased = stagingBeforePoll - stagingAfterPoll;
        GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
            pollReleased, std::memory_order_relaxed);
        a06Maint.asyncPollTrimPasses.fetch_add(1ull, std::memory_order_relaxed);
        a06Maint.asyncPollReleasedBytes.fetch_add(pollReleased, std::memory_order_relaxed);
    }

    auto& recency = pc_compat::srv_backing::UmaTextureRecencyTracker::Instance();
    recency.UpdateCurrentFrame(effectiveFrame);

    const auto markRetiredPending = [&]() noexcept {
        UINT64 expectedFrame = 0ull;
        if (upgrades->firstPendingRetiredFrame.compare_exchange_strong(
                expectedFrame, effectiveFrame, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            upgrades->firstPendingRetiredMs.store(nowMs, std::memory_order_release);
        }
        upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
    };

    if (srvBacking) {
        // Phase P2 (StreamingRecheck): RunForOwner internally queries owner QueryCardFigures(false)
        // and PlacedUmaTextureRecheckRegistry queries primary SnapshotStats() + IsSrvCacheUnderPressure().
        a06Maint.phaseLedgerReads[1u].fetch_add(1ull, std::memory_order_relaxed);
        std::vector<UINT64> rebindTitleVas;
        pc_compat::srv_backing::StreamingRecheckTelemetry recheckTelemetry{};
        pc_compat::srv_backing::StreamingRecheckResolverRegistry::Instance().RunForOwner(
            srvBacking, effectiveFrame, QueryXMemMappingGeneration(), nowMs,
            rebindTitleVas, recheckTelemetry);
        pc_compat::srv_backing::UmaStreamingRecheckRegistry::Instance().DrainPendingRebindVas(
            srvBacking, rebindTitleVas);
        if (recheckTelemetry.checks > 0ull) {
            GlobalReservedStreamRechecks().fetch_add(
                recheckTelemetry.checks, std::memory_order_relaxed);
        }
        if (recheckTelemetry.upgrades > 0ull) {
            GlobalMipUpgradesOk().fetch_add(
                recheckTelemetry.upgrades, std::memory_order_relaxed);
        }
        {
            auto& statsCache = GlobalStreamingRecheckStatsCache();
            std::lock_guard<std::mutex> statsLock(statsCache.mutex);
            statsCache.uma = pc_compat::srv_backing::UmaStreamingRecheckRegistry::Instance().SnapshotStats();
            statsCache.placed = pc_compat::srv_backing::PlacedUmaTextureRecheckRegistry::Instance().SnapshotStats();
        }
        if (descriptors && !rebindTitleVas.empty()) {
            std::sort(rebindTitleVas.begin(), rebindTitleVas.end());
            rebindTitleVas.erase(
                std::unique(rebindTitleVas.begin(), rebindTitleVas.end()),
                rebindTitleVas.end());
            for (const UINT64 va : rebindTitleVas) {
                descriptors->NotifyTitleVaResourceCreated(va, 0ull);
            }
        }
        if (descriptors) {
            std::vector<std::pair<UINT64, UINT64>> retiredSlabRanges;
            std::vector<std::pair<UINT64, UINT64>> mutatedSlabRanges;
            const UINT64 purgeSeq =
                pc_compat::srv_backing::DrainUmaBufferSlabDescriptorPurgeRanges(
                    retiredSlabRanges, &mutatedSlabRanges);
            if (!retiredSlabRanges.empty()) {
                static_cast<void>(descriptors->PurgeUnmappedNativeViews(
                    retiredSlabRanges.data(), retiredSlabRanges.size()));
            }
            for (const auto& r : mutatedSlabRanges) {
                if (r.first < r.second) {
                    static_cast<void>(descriptors->NotifyTitleVaResourceCreated(
                        r.first, r.second - r.first));
                }
            }
            if (purgeSeq != 0ull) {
                pc_compat::srv_backing::AcknowledgeUmaBufferSlabDescriptorPurge(purgeSeq);
            }
        }

        // Phase P3 (PreKeptTrim): strictly pre-TrimKeptTexturesToBudget observation.
        // Lossless P0-M2 + P1-M5 Class::Cache maintenance: compute one unified budget
        // decision (including streamed free heap slack) and forward it to
        // TrimKeptTexturesToBudget so the decision is never evaluated twice (N09).
        const UINT64 keptBytes = srvBacking->KeptTextureBytes();
        const UINT64 freeHeapBytes =
            pc_compat::srv_backing::PlacedUmaTextureHeapPool::Instance().LiveHeapFreeBytesFor(
                nullptr, budget->Account());
        a06Maint.lastGlobalFreeHeapBytes.store(freeHeapBytes, std::memory_order_relaxed);
        if (const auto& ownerAcct = budget->Account()) {
            const UINT64 ownerFreeBytes = ownerAcct->PeekStreamedHeapFreeBytes();
            a06Maint.lastOwnerStreamedFreeBytes.store(ownerFreeBytes, std::memory_order_relaxed);
            if (freeHeapBytes != ownerFreeBytes) {
                a06Maint.globalVsOwnerFreeMismatches.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        const auto cacheDecision = budget->ComputeKeptCacheTrimDecision(
            keptBytes, freeHeapBytes);
        a06Maint.phaseLedgerReads[2u].fetch_add(3ull, std::memory_order_relaxed);
        const UINT64 keptCap = cacheDecision.shouldTrimKept
            ? cacheDecision.targetKeptBytes
            : cacheDecision.keptCapBytes;
        const UINT64 trimmedKept = srvBacking->TrimKeptTexturesToBudget(
            keptCap, effectiveFrame, &cacheDecision);
        if (trimmedKept > 0ull) {
            markRetiredPending();
            auto& matStats = GlobalUmaMaterialTelemetry();
            matStats.smoothColdTrims.fetch_add(1ull, std::memory_order_relaxed);
            matStats.smoothColdTrimEvictedBytes.fetch_add(trimmedKept, std::memory_order_relaxed);
            a06Maint.keptTrimPasses.fetch_add(1ull, std::memory_order_relaxed);
            a06Maint.keptTrimReleasedBytes.fetch_add(trimmedKept, std::memory_order_relaxed);
        }
    }

    // Phase P4 (PostKeptPreStaging): mutation-free assessment window after TrimKeptTexturesToBudget
    // and before DrainRetiredResources / staging trims. Mainline NEW-MEM-2/11 already
    // shares one CaptureTelemetry between figures and plan via the out-parameter;
    // keep that single capture and count only the one ledger read it performs.
    pc_compat::CardBudgetFigures figures{};
    const auto plan = budget->ComputeSmoothColdTrimPlan(figures);
    a06Maint.phaseLedgerReads[3u].fetch_add(1ull, std::memory_order_relaxed);
    const bool vramTight = figures.IsVramTight() || figures.IsOverTarget();

    // Host commit check: release idle transfer storage only (never live geometry or live textures).
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    constexpr UINT64 kCriticalHostCommitBytes = 1536ull * 1024ull * 1024ull;
    const bool haveMemStatus = GlobalMemoryStatusEx(&memory) != FALSE;
    const bool criticalHostCommit = haveMemStatus &&
        memory.ullAvailPageFile < kCriticalHostCommitBytes;
    const bool trimForHostCommit = haveMemStatus &&
        memory.ullAvailPageFile <= kHostCommitGrowthReserveBytes;
    const UINT64 processPrivateBytes = QueryCurrentProcessPrivateCommitBytes();
    const bool highPrivateCommit = processPrivateBytes >= kSoftPrivateCommitTrimTriggerBytes;

    const UINT64 retiredBefore = srvBacking ? srvBacking->RetiredTextureBytes() : 0ull;
    if (srvBacking) {
        a06Maint.phaseLedgerReads[3u].fetch_add(1ull, std::memory_order_relaxed);
    }
    const UINT64 liveStagingAtCheck = budget->StagingBytes();
    a06Maint.phaseLedgerReads[3u].fetch_add(1ull, std::memory_order_relaxed);
    const UINT64 prevStagingSeen =
        upgrades->lastObservedStagingBytes.exchange(liveStagingAtCheck, std::memory_order_relaxed);
    if (liveStagingAtCheck > prevStagingSeen ||
        upgrades->lastStagingGrowthFrame.load(std::memory_order_relaxed) == 0ull) {
        upgrades->lastStagingGrowthFrame.store(effectiveFrame, std::memory_order_relaxed);
    }
    const UINT64 lastIdleTrim = upgrades->lastIdleStagingAgeTrimFrame.load(std::memory_order_relaxed);
    const UINT64 lastStagingGrowth = upgrades->lastStagingGrowthFrame.load(std::memory_order_relaxed);
    const bool idleStagingAgeTrim =
        liveStagingAtCheck > pc_compat::ScarlettVramBudget::kStagingTrimTargetBytes &&
        effectiveFrame >= lastStagingGrowth + pc_compat::ScarlettVramBudget::kStagingIdleTrimFrames &&
        (lastIdleTrim == 0ull ||
         effectiveFrame >= lastIdleTrim + pc_compat::ScarlettVramBudget::kStagingIdleTrimFrames);
    const bool needInternalL1Read = !criticalHostCommit && !highPrivateCommit && !vramTight;
    if (needInternalL1Read) {
        a06Maint.phaseLedgerReads[3u].fetch_add(1ull, std::memory_order_relaxed);
    }
    const bool trimInternalL1 =
        criticalHostCommit ||
        highPrivateCommit ||
        vramTight ||
        budget->LiveInternalL1Bytes() > kInternalL1IdleTrimFloorBytes;

    if (!plan.shouldTrimIdleStaging &&
        !idleStagingAgeTrim &&
        !trimForHostCommit &&
        !highPrivateCommit &&
        !trimInternalL1 &&
        !plan.shouldDrainRetired &&
        !vramTight &&
        retiredBefore == 0ull &&
        !upgrades->hasPendingRetiredDrain.load(std::memory_order_relaxed)) {
        return;
    }

    if (descriptors) {
        descriptors->RetireCompletedDirectCbvBounds(/*allowFlip=*/false);
    }

    // Drain matured retired resources once GPU flight grace elapses.
    if (srvBacking) {
        const bool needDrainNow =
            retiredBefore > 0ull ||
            upgrades->hasPendingRetiredDrain.load(std::memory_order_acquire);
        if (needDrainNow) {
            const UINT64 firstPending = upgrades->firstPendingRetiredFrame.load(std::memory_order_acquire);
            const UINT64 firstPendingMs = upgrades->firstPendingRetiredMs.load(std::memory_order_acquire);
            constexpr UINT64 kNormalRetiredDrainDelayFrames = 4ull;
            constexpr UINT64 kLargeRetiredDrainDelayFrames = 3ull;
            constexpr UINT64 kLargeRetiredThresholdBytes = 128ull * 1024ull * 1024ull;
            constexpr UINT64 kEmergencyRetiredThresholdBytes = 256ull * 1024ull * 1024ull;
            constexpr UINT64 kNormalRetiredDrainDelayMs = 1000ull;
            constexpr UINT64 kHighPressureRetiredDrainDelayMs = 500ull;
            const bool highPressureDrain = vramTight || (retiredBefore >= kLargeRetiredThresholdBytes);
            const bool emergencyDrain = (retiredBefore >= kEmergencyRetiredThresholdBytes);
            const UINT64 delayFrames = highPressureDrain
                ? kLargeRetiredDrainDelayFrames
                : kNormalRetiredDrainDelayFrames;
            const UINT64 delayMs = highPressureDrain
                ? kHighPressureRetiredDrainDelayMs
                : kNormalRetiredDrainDelayMs;
            if (firstPending == 0ull) {
                markRetiredPending();
            } else if (effectiveFrame >= firstPending + delayFrames &&
                       (emergencyDrain ||
                        (firstPendingMs != 0ull && nowMs >= firstPendingMs + delayMs))) {
                PollTranslatedAsyncUploads();
                const UINT64 drained = srvBacking->DrainRetiredResources();
                if (drained > 0ull) {
                    GlobalUmaMaterialTelemetry().smoothRetiredDrainedBytes.fetch_add(
                        drained, std::memory_order_relaxed);
                    a06Maint.retiredDrainPasses.fetch_add(1ull, std::memory_order_relaxed);
                    a06Maint.retiredDrainedBytes.fetch_add(drained, std::memory_order_relaxed);
                }
                a06Maint.phaseLedgerReads[4u].fetch_add(1ull, std::memory_order_relaxed);
                if (srvBacking->RetiredTextureBytes() == 0ull) {
                    upgrades->hasPendingRetiredDrain.store(false, std::memory_order_release);
                    upgrades->firstPendingRetiredFrame.store(0ull, std::memory_order_release);
                    upgrades->firstPendingRetiredMs.store(0ull, std::memory_order_release);
                } else {
                    upgrades->firstPendingRetiredFrame.store(effectiveFrame, std::memory_order_release);
                    upgrades->firstPendingRetiredMs.store(nowMs, std::memory_order_release);
                }
            }
        }
    }

    const bool didTrimStaging =
        trimForHostCommit || highPrivateCommit || plan.shouldTrimIdleStaging ||
        idleStagingAgeTrim || plan.nonLocalSpillActive || vramTight;
    if (didTrimStaging) {
        UINT64 passStagingReleasedBytes = 0ull;
        if (idleStagingAgeTrim) {
            upgrades->lastIdleStagingAgeTrimFrame.store(effectiveFrame, std::memory_order_relaxed);
        }
        const bool tightStagingFloors =
            vramTight || highPrivateCommit || plan.nonLocalSpillActive ||
            liveStagingAtCheck >= pc_compat::ScarlettVramBudget::kStagingTrimThresholdBytes;
        const UINT64 stagingHotFloorBytes = criticalHostCommit ? 0ull
            : ((tightStagingFloors || (idleStagingAgeTrim && !plan.shouldTrimIdleStaging))
                   ? (8ull * 1024ull * 1024ull)
                   : (16ull * 1024ull * 1024ull));
        const UINT64 trimmedTranslated = TrimIdleTranslatedAsyncStaging(stagingHotFloorBytes);
        if (trimmedTranslated > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedTranslated, std::memory_order_relaxed);
            passStagingReleasedBytes += trimmedTranslated;
        }
        const UINT64 trimmedImmediate = pc_compat::uma_upload::TrimIdleImmediateUploaders(
            criticalHostCommit ? 0ull : 5000ull);
        if (trimmedImmediate > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedImmediate, std::memory_order_relaxed);
            passStagingReleasedBytes += trimmedImmediate;
        }
        const UINT64 copyUploadFloor = criticalHostCommit ? 0ull
            : (tightStagingFloors ? (4ull * 1024ull * 1024ull) : (8ull * 1024ull * 1024ull));
        const UINT64 copyReadbackFloor = criticalHostCommit ? 0ull : (512ull * 1024ull);
        const UINT64 trimmedCmdListPools =
            TrimIdleCmdListStagingPools(copyUploadFloor, copyReadbackFloor);
        if (trimmedCmdListPools > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedCmdListPools, std::memory_order_relaxed);
            passStagingReleasedBytes += trimmedCmdListPools;
        }
        if (descriptors) {
            const UINT64 shadowFloor = criticalHostCommit ? 0ull
                : (tightStagingFloors ? (8ull * 1024ull * 1024ull) : (16ull * 1024ull * 1024ull));
            const UINT64 trimmedShadows = descriptors->TrimUnalignedRawBufferShadows(shadowFloor);
            if (trimmedShadows > 0ull) {
                GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                    trimmedShadows, std::memory_order_relaxed);
                passStagingReleasedBytes += trimmedShadows;
            }
        }
        const UINT64 hwRtUploadFloor = criticalHostCommit ? 0ull
            : (tightStagingFloors ? (2ull * 1024ull * 1024ull) : (4ull * 1024ull * 1024ull));
        const UINT64 trimmedHwRtStaging = pc_compat::hwrt::TrimHwRtIdleStaging(hwRtUploadFloor);
        if (trimmedHwRtStaging > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedHwRtStaging, std::memory_order_relaxed);
            passStagingReleasedBytes += trimmedHwRtStaging;
        }
        const UINT64 nonLocalShadowTarget = criticalHostCommit ? 0ull
            : (tightStagingFloors ? (2ull * 1024ull * 1024ull) : (4ull * 1024ull * 1024ull));
        passStagingReleasedBytes +=
            pc_compat::memory::ResourceAliasManager::Instance().TrimIdleNonLocalShadows(
                nonLocalShadowTarget, /*onlyExclusive=*/!criticalHostCommit);
        if (srvBacking && (plan.shouldTrimIdleStaging || idleStagingAgeTrim || trimForHostCommit || plan.nonLocalSpillActive || vramTight)) {
            const UINT64 curBufBytes = srvBacking->LiveUmaBufferBytes();
            a06Maint.phaseLedgerReads[4u].fetch_add(1ull, std::memory_order_relaxed);
            UINT64 effectiveBufTarget = criticalHostCommit ? 0ull
                : (tightStagingFloors ? (24ull * 1024ull * 1024ull)
                                      : pc_compat::ScarlettVramBudget::kStagingTrimTargetBytes);
            if (plan.shouldTrimIdleStaging && plan.targetStagingBufferBytes < effectiveBufTarget) {
                effectiveBufTarget = plan.targetStagingBufferBytes;
            }
            if (curBufBytes > effectiveBufTarget || tightStagingFloors) {
                const UINT64 trimmedBuf = srvBacking->TrimUmaBuffersTo(effectiveBufTarget);
                if (trimmedBuf > 0ull) {
                    if (curBufBytes <= effectiveBufTarget) {
                        a06Maint.phaseLedgerReads[4u].fetch_add(1ull, std::memory_order_relaxed);
                    }
                    if (curBufBytes > effectiveBufTarget || srvBacking->RetiredTextureBytes() > 0ull) {
                        markRetiredPending();
                    }
                    GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                        trimmedBuf, std::memory_order_relaxed);
                    passStagingReleasedBytes += trimmedBuf;
                }
            }
        }
        a06Maint.stagingTrimPasses.fetch_add(1ull, std::memory_order_relaxed);
        if (passStagingReleasedBytes > 0ull) {
            a06Maint.stagingTrimReleasedBytes.fetch_add(
                passStagingReleasedBytes, std::memory_order_relaxed);
        }
    }

    if (trimInternalL1) {
        // Phase P6 (PostStagingInternalL1): must remain a distinct post-staging read because
        // TrimIdleTranslatedAsyncStaging and TrimIdleCmdListStagingPools release Bind/Card bytes.
        const UINT64 liveInternalNow = budget->LiveInternalL1Bytes();
        a06Maint.phaseLedgerReads[5u].fetch_add(1ull, std::memory_order_relaxed);
        const bool tightInternalL1 =
            highPrivateCommit || vramTight || liveInternalNow >= (256ull * 1024ull * 1024ull);
        const bool trimActiveRootPool =
            criticalHostCommit || liveInternalNow > (320ull * 1024ull * 1024ull);
        const UINT64 rootPoolTarget = criticalHostCommit
            ? (64ull * 1024ull * 1024ull)
            : (128ull * 1024ull * 1024ull);
        static_cast<void>(
            pc_compat::scarlett_compute::SweepIdleUmaRootPoolsToBudget(
                trimActiveRootPool, rootPoolTarget));
        const UINT64 aliasTarget = criticalHostCommit ? 0ull
            : (tightInternalL1 ? (4ull * 1024ull * 1024ull) : (8ull * 1024ull * 1024ull));
        static_cast<void>(
            pc_compat::memory::ResourceAliasManager::Instance().TrimIdleInternalL1(
                aliasTarget, /*onlyExclusive=*/!criticalHostCommit));
        if (!didTrimStaging) {
            const UINT64 asyncDetileFloor = criticalHostCommit ? 0ull
                : (tightInternalL1 ? (4ull * 1024ull * 1024ull) : (8ull * 1024ull * 1024ull));
            const UINT64 trimmedDetile = TrimIdleTranslatedAsyncStaging(asyncDetileFloor);
            if (trimmedDetile > 0ull) {
                GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                    trimmedDetile, std::memory_order_relaxed);
            }
            if (descriptors) {
                const UINT64 shadowTarget = criticalHostCommit ? 0ull
                    : (tightInternalL1 ? (16ull * 1024ull * 1024ull) : (32ull * 1024ull * 1024ull));
                static_cast<void>(descriptors->TrimUnalignedRawBufferShadows(shadowTarget));
            }
        }
        a06Maint.internalL1TrimPasses.fetch_add(1ull, std::memory_order_relaxed);
        if (const auto& ownerAcct = budget->Account()) {
            const UINT64 liveInternalAfter = ownerAcct->PeekPoolBytes(
                pc_compat::PhysicalMemoryPool::Bind,
                pc_compat::PhysicalMemoryPlace::Card);
            if (liveInternalNow > liveInternalAfter) {
                a06Maint.internalL1ReleasedBytes.fetch_add(
                    liveInternalNow - liveInternalAfter, std::memory_order_relaxed);
            }
        }
    }
}

struct UmaMemoryDomainSummary {
    UINT64 gpuPrivBytes = 0ull;
    UINT64 cpuPrivBytes = 0ull;
    UINT64 sharedUmaBytes = 0ull;
    pc_compat::MemoryPressure pressure = pc_compat::MemoryPressure::None;
    UINT64 wwSkip = 0ull;
    UINT64 wwDirty = 0ull;
};

UmaMemoryDomainSummary SnapshotUmaMemoryDomainSummary() noexcept
{
    UmaMemoryDomainSummary summary{};
    const auto bufStats = SnapshotUmaBufferRefreshStats();
    summary.wwSkip = bufStats.writeWatchSkips;
    summary.wwDirty = bufStats.writeWatchDirty;

    if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
        const auto stats = budget->SnapshotStats();
        summary.gpuPrivBytes = stats.totalCardTrackedBytes;
        summary.sharedUmaBytes = stats.totalPcTrackedBytes;
    }
    if (summary.cpuPrivBytes == 0ull && IsWriteWatchEnvEnabled()) {
        summary.cpuPrivBytes = static_cast<UINT64>(
            pc_compat::ScarlettWriteWatchJournal::SharedInstance().EstimatedMemoryBytes());
    }
    return summary;
}

} // namespace cmdlist3d::uma_internal

namespace cmdlist3d {

bool FormatUmaMemoryDomainTelemetry(char* outBuf, size_t outBufBytes) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return false;
    }
    const auto summary = uma_internal::SnapshotUmaMemoryDomainSummary();
    constexpr double kBytesPerMiB = 1024.0 * 1024.0;
    const int length = std::snprintf(
        outBuf, outBufBytes,
        "gpuPrivMB=%.1f cpuPrivMB=%.1f sharedUmaMB=%.1f wwSkip=%llu wwDirty=%llu",
        static_cast<double>(summary.gpuPrivBytes) / kBytesPerMiB,
        static_cast<double>(summary.cpuPrivBytes) / kBytesPerMiB,
        static_cast<double>(summary.sharedUmaBytes) / kBytesPerMiB,
        static_cast<unsigned long long>(summary.wwSkip),
        static_cast<unsigned long long>(summary.wwDirty));
    if (length < 0 || static_cast<size_t>(length) >= outBufBytes) {
        outBuf[0] = 0;
        return false;
    }
    return true;
}

void AppendUmaMaterialTelemetryFields(std::string& out) noexcept
{
    const auto& stats = uma_internal::GlobalUmaMaterialTelemetry();
    const auto dedupStats = uma_internal::SnapshotSubresourceDedupStats();
    const auto ts = pc_compat::srv_backing::SnapshotGlobalTextureContentStoreStats();
    constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
    char buf[1408]{};
    const int n = std::snprintf(
        buf, sizeof(buf),
        "[pc_compat][uma_material_telemetry] lazyMaterialized=%llu "
        "asyncDetileSubmitted=%llu asyncDetileCompleted=%llu "
        "asyncCopySubmitted=%llu asyncCopyCompleted=%llu "
        "deltaSubSkipped=%llu deltaSubUploaded=%llu deltaWholeSkipped=%llu deltaSkippedMB=%.1f "
        "smoothColdTrims=%llu smoothColdTrimEvictedMB=%.1f "
        "smoothStagingTrimMB=%.1f smoothRetiredDrainedMB=%.1f "
        "mipUpgradesOk=%llu reservedStreamRechecks=%llu "
        "texStore(live=%llu/%llu shr=%llu liveMB=%.1f kept=%llu/%.1fMB "
        "hit=%llu/%llu saveMB=%.1f mipCp=%llu det=%llu trim=%llu p4k=%.1f p64k=%.1f) "
        "partialTexturesTrimmed=%llu queueWaitCrossLinks=%llu "
        "guardAbortsMidFlight=%llu invalidations=%llu\n",
        static_cast<unsigned long long>(stats.lazyMaterialized.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.asyncDetileSubmitted.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.asyncDetileCompleted.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.asyncCopySubmitted.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.asyncCopyCompleted.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(dedupStats.subresourcesSkipped),
        static_cast<unsigned long long>(dedupStats.subresourcesUploaded),
        static_cast<unsigned long long>(dedupStats.wholeTexturesSkipped),
        static_cast<double>(dedupStats.bytesSkipped) * kInvMiB,
        static_cast<unsigned long long>(stats.smoothColdTrims.load(std::memory_order_relaxed) +
            pc_compat::srv_backing::g_allocationSmoothTrimCount.load(std::memory_order_relaxed)),
        static_cast<double>(stats.smoothColdTrimEvictedBytes.load(std::memory_order_relaxed) +
            pc_compat::srv_backing::g_allocationSmoothTrimBytes.load(std::memory_order_relaxed)) * kInvMiB,
        static_cast<double>(stats.smoothStagingTrimBytes.load(std::memory_order_relaxed)) * kInvMiB,
        static_cast<double>(stats.smoothRetiredDrainedBytes.load(std::memory_order_relaxed)) * kInvMiB,
        static_cast<unsigned long long>(
            uma_internal::GlobalMipUpgradesOk().load(std::memory_order_relaxed) +
            pc_compat::srv_backing::g_umaInlineMipUpgradesOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(uma_internal::GlobalReservedStreamRechecks().load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(ts.liveHostedCount),
        static_cast<unsigned long long>(ts.liveBindingCount),
        static_cast<unsigned long long>(ts.sharedBindingCount),
        static_cast<double>(ts.liveBytes) * kInvMiB,
        static_cast<unsigned long long>(ts.keptCount),
        static_cast<double>(ts.keptBytes) * kInvMiB,
        static_cast<unsigned long long>(ts.dedupHitsLive),
        static_cast<unsigned long long>(ts.dedupHitsKept),
        static_cast<double>(ts.dedupBytesSaved) * kInvMiB,
        static_cast<unsigned long long>(ts.mipCopyTransitions),
        static_cast<unsigned long long>(ts.deadVaDetaches),
        static_cast<unsigned long long>(ts.keptTrims),
        static_cast<double>(ts.pool4kHeapBytes) * kInvMiB,
        static_cast<double>(ts.pool64kHeapBytes) * kInvMiB,
        static_cast<unsigned long long>(dedupStats.partialTexturesTrimmed),
        static_cast<unsigned long long>(dedupStats.queueWaitCrossLinks),
        static_cast<unsigned long long>(dedupStats.guardAbortsMidFlight),
        static_cast<unsigned long long>(dedupStats.invalidations));
    if (n > 0) {
        try {
            const size_t len = (std::min)(static_cast<size_t>(n), sizeof(buf) - 1u);
            out.append(buf, len);
        } catch (...) {
        }
    }

    {
        pc_compat::srv_backing::StreamingRecheckRegistryStats umaStats{};
        pc_compat::srv_backing::StreamingRecheckRegistryStats placedStats{};
        {
            auto& statsCache = uma_internal::GlobalStreamingRecheckStatsCache();
            std::lock_guard<std::mutex> statsLock(statsCache.mutex);
            umaStats = statsCache.uma;
            placedStats = statsCache.placed;
        }
        char recheckBuf[2048]{};
        const int rn = std::snprintf(
            recheckBuf, sizeof(recheckBuf),
            "[pc_compat][streaming_recheck_telemetry] "
            "uma(collect=%llu scanned=%llu matched=%llu zeroMatch=%llu emptySkip=%llu aborted=%llu resume=%llu resumeOk=%llu "
            "scanHold(n=%llu ms=%.3f p50us=%llu p95us=%llu p99us=%llu maxUs=%llu) "
            "mutationHold(n=%llu ms=%.3f p50us=%llu p95us=%llu p99us=%llu maxUs=%llu)) "
            "placed(collect=%llu scanned=%llu matched=%llu zeroMatch=%llu emptySkip=%llu aborted=%llu resume=%llu resumeOk=%llu "
            "scanHold(n=%llu ms=%.3f p50us=%llu p95us=%llu p99us=%llu maxUs=%llu) "
            "mutationHold(n=%llu ms=%.3f p50us=%llu p95us=%llu p99us=%llu maxUs=%llu))\n",
            static_cast<unsigned long long>(umaStats.collectCalls),
            static_cast<unsigned long long>(umaStats.scannedItems),
            static_cast<unsigned long long>(umaStats.matchedItems),
            static_cast<unsigned long long>(umaStats.zeroMatchCalls),
            static_cast<unsigned long long>(umaStats.emptyFastSkips),
            static_cast<unsigned long long>(umaStats.abortedBatches),
            static_cast<unsigned long long>(umaStats.resumeCalls),
            static_cast<unsigned long long>(umaStats.resumeRepositions),
            static_cast<unsigned long long>(umaStats.scanHoldSamples),
            umaStats.scanHoldTotalMs,
            static_cast<unsigned long long>(umaStats.scanHoldP50Us),
            static_cast<unsigned long long>(umaStats.scanHoldP95Us),
            static_cast<unsigned long long>(umaStats.scanHoldP99Us),
            static_cast<unsigned long long>(umaStats.scanHoldMaxUs),
            static_cast<unsigned long long>(umaStats.mutationHoldSamples),
            umaStats.mutationHoldTotalMs,
            static_cast<unsigned long long>(umaStats.mutationHoldP50Us),
            static_cast<unsigned long long>(umaStats.mutationHoldP95Us),
            static_cast<unsigned long long>(umaStats.mutationHoldP99Us),
            static_cast<unsigned long long>(umaStats.mutationHoldMaxUs),
            static_cast<unsigned long long>(placedStats.collectCalls),
            static_cast<unsigned long long>(placedStats.scannedItems),
            static_cast<unsigned long long>(placedStats.matchedItems),
            static_cast<unsigned long long>(placedStats.zeroMatchCalls),
            static_cast<unsigned long long>(placedStats.emptyFastSkips),
            static_cast<unsigned long long>(placedStats.abortedBatches),
            static_cast<unsigned long long>(placedStats.resumeCalls),
            static_cast<unsigned long long>(placedStats.resumeRepositions),
            static_cast<unsigned long long>(placedStats.scanHoldSamples),
            placedStats.scanHoldTotalMs,
            static_cast<unsigned long long>(placedStats.scanHoldP50Us),
            static_cast<unsigned long long>(placedStats.scanHoldP95Us),
            static_cast<unsigned long long>(placedStats.scanHoldP99Us),
            static_cast<unsigned long long>(placedStats.scanHoldMaxUs),
            static_cast<unsigned long long>(placedStats.mutationHoldSamples),
            placedStats.mutationHoldTotalMs,
            static_cast<unsigned long long>(placedStats.mutationHoldP50Us),
            static_cast<unsigned long long>(placedStats.mutationHoldP95Us),
            static_cast<unsigned long long>(placedStats.mutationHoldP99Us),
            static_cast<unsigned long long>(placedStats.mutationHoldMaxUs));
        if (rn > 0) {
            try {
                const size_t len = (std::min)(static_cast<size_t>(rn), sizeof(recheckBuf) - 1u);
                out.append(recheckBuf, len);
            } catch (...) {
            }
        }
    }

    const auto slabStats = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
    char slabBuf[768]{};
    const int sn = std::snprintf(
        slabBuf, sizeof(slabBuf),
        "[pc_compat][buf_slab_telemetry] arenas=%llu mapChunks=%llu/%llu "
        "mapMB=%.1f usedMB=%.1f freeMB=%.1f heapMB=%.1f ringMB=%.1f "
        "pcs=%llu rest=%llu unmap=%llu defU=%llu rmW=%llu xmemRecl=%llu mutRet=%llu hwFb=%llu "
        "dynSlabs=%llu detNow=%llu detTot=%llu "
        "exHit=%llu covHit=%llu lCovHit=%llu mStat=%llu mDyn=%llu prom=%llu sMB=%.1f dMB=%.1f\n",
        static_cast<unsigned long long>(slabStats.sparseArenas),
        static_cast<unsigned long long>(slabStats.sparseMappedChunks),
        static_cast<unsigned long long>(slabStats.sparsePeakMappedChunks),
        static_cast<double>(slabStats.sparseMappedBytes) * kInvMiB,
        static_cast<double>(slabStats.sparseUsedBytes) * kInvMiB,
        static_cast<double>(slabStats.sparseFreeBytes) * kInvMiB,
        static_cast<double>(slabStats.sparseHeapBytes) * kInvMiB,
        static_cast<double>(slabStats.sparseUploadRingBytes) * kInvMiB,
        static_cast<unsigned long long>(slabStats.sparseLivePieces),
        static_cast<unsigned long long>(slabStats.sparseRestingPieces),
        static_cast<unsigned long long>(slabStats.sparseChunksUnmapped),
        static_cast<unsigned long long>(slabStats.sparseDeferredUnmapsPending),
        static_cast<unsigned long long>(slabStats.sparseImmediateRemapWaits),
        static_cast<unsigned long long>(slabStats.sparseXmemReclaimed),
        static_cast<unsigned long long>(slabStats.sparseMutatedRetired),
        static_cast<unsigned long long>(slabStats.sparseHwFallback),
        static_cast<unsigned long long>(slabStats.liveDynamicSlabs),
        static_cast<unsigned long long>(slabStats.detachedSlabs),
        static_cast<unsigned long long>(slabStats.totalDynDetached),
        static_cast<unsigned long long>(slabStats.exactHits),
        static_cast<unsigned long long>(slabStats.coverHits),
        static_cast<unsigned long long>(slabStats.largeCoverHits),
        static_cast<unsigned long long>(slabStats.missStatic),
        static_cast<unsigned long long>(slabStats.missDynamic),
        static_cast<unsigned long long>(slabStats.promotedPages),
        static_cast<double>(slabStats.staticCopiedBytes) * kInvMiB,
        static_cast<double>(slabStats.dynamicCopiedBytes) * kInvMiB);
    if (sn > 0) {
        try {
            const size_t slen = (std::min)(static_cast<size_t>(sn), sizeof(slabBuf) - 1u);
            out.append(slabBuf, slen);
        } catch (...) {
        }
    }

    if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
        char budgetBuf[1536]{};
        if (budget->FormatTelemetrySummary(budgetBuf, sizeof(budgetBuf), /*resetCounters=*/false,
                /*allowRefresh=*/false)) {
            try {
                out.append(budgetBuf);
                // Same-window copy traffic and WriteWatch drain calls since the previous
                // periodic report, appended to the budget line in the same window.
                static std::atomic<UINT64> s_lastCopyBytes{0ull};
                static std::atomic<UINT64> s_lastWwDrainCalls{0ull};
                const auto bufStats = SnapshotUmaBufferRefreshStats();
                const UINT64 copyNow = bufStats.uploadHeapBytes + bufStats.defaultHeapBytes;
                const UINT64 copyPrev = s_lastCopyBytes.exchange(copyNow, std::memory_order_relaxed);
                const UINT64 wwPrev = s_lastWwDrainCalls.exchange(bufStats.wwDrainCalls, std::memory_order_relaxed);
                char winBuf[96]{};
                const int wn = std::snprintf(winBuf, sizeof(winBuf), " win(copyMB=%.1f ww=%llu)",
                    static_cast<double>(copyNow >= copyPrev ? copyNow - copyPrev : 0ull) * kInvMiB,
                    static_cast<unsigned long long>(
                        bufStats.wwDrainCalls >= wwPrev ? bufStats.wwDrainCalls - wwPrev : 0ull));
                if (wn > 0) {
                    out.append(winBuf, static_cast<size_t>(wn));
                }
                if (!out.empty() && out.back() != '\n') {
                    out.push_back('\n');
                }
            } catch (...) {
            }
        }
        char a06Buf[1024]{};
        if (budget->FormatA06LedgerTelemetrySummary(a06Buf, sizeof(a06Buf), /*resetCallCounters=*/false)) {
            try {
                out.append(a06Buf);
                if (!out.empty() && out.back() != '\n') {
                    out.push_back('\n');
                }
            } catch (...) {
            }
        }
    }
    {
        const auto mp = uma_internal::SnapshotUmaMaintenancePassTelemetry(/*resetCounters=*/false);
        char maintBuf[768]{};
        const int mn = std::snprintf(
            maintBuf, sizeof(maintBuf),
            "[pc_compat][a06_maint_pass] passes=%llu wallUs=%llu maxUs=%llu "
            "phaseReads(p1=%llu p2=%llu p3=%llu p4=%llu p5=%llu p6=%llu) "
            "pollTrim=%llu/%.1fMB keptTrim=%llu/%.1fMB retDrain=%llu/%.1fMB "
            "stgTrim=%llu/%.1fMB intL1Trim=%llu/%.1fMB "
            "freeScopeMismatch=%llu(globMB=%.1f ownMB=%.1f)\n",
            static_cast<unsigned long long>(mp.passesRun),
            static_cast<unsigned long long>(mp.passWallUs),
            static_cast<unsigned long long>(mp.passMaxWallUs),
            static_cast<unsigned long long>(mp.phaseLedgerReads[0u]),
            static_cast<unsigned long long>(mp.phaseLedgerReads[1u]),
            static_cast<unsigned long long>(mp.phaseLedgerReads[2u]),
            static_cast<unsigned long long>(mp.phaseLedgerReads[3u]),
            static_cast<unsigned long long>(mp.phaseLedgerReads[4u]),
            static_cast<unsigned long long>(mp.phaseLedgerReads[5u]),
            static_cast<unsigned long long>(mp.asyncPollTrimPasses),
            static_cast<double>(mp.asyncPollReleasedBytes) * kInvMiB,
            static_cast<unsigned long long>(mp.keptTrimPasses),
            static_cast<double>(mp.keptTrimReleasedBytes) * kInvMiB,
            static_cast<unsigned long long>(mp.retiredDrainPasses),
            static_cast<double>(mp.retiredDrainedBytes) * kInvMiB,
            static_cast<unsigned long long>(mp.stagingTrimPasses),
            static_cast<double>(mp.stagingTrimReleasedBytes) * kInvMiB,
            static_cast<unsigned long long>(mp.internalL1TrimPasses),
            static_cast<double>(mp.internalL1ReleasedBytes) * kInvMiB,
            static_cast<unsigned long long>(mp.globalVsOwnerFreeMismatches),
            static_cast<double>(mp.lastGlobalFreeHeapBytes) * kInvMiB,
            static_cast<double>(mp.lastOwnerStreamedFreeBytes) * kInvMiB);
        if (mn > 0) {
            try {
                const size_t mlen = (std::min)(static_cast<size_t>(mn), sizeof(maintBuf) - 1u);
                out.append(maintBuf, mlen);
            } catch (...) {
            }
        }
    }
    pc_compat::ScarlettAliasPoolHeap::AppendAliasPoolTelemetryLine(out);
    pc_compat::srv_backing::AppendTex1dTelemetrySummary(out);
    {
        const auto placed = pc_compat::srv_backing::PlacedUmaTextureHeapPool::Instance().SnapshotPlacementCounters();
        char placedBuf[160]{};
        const int pn = std::snprintf(
            placedBuf, sizeof(placedBuf),
            "[pc_compat][placed_pool] placements=%llu newHeaps=%llu\n",
            static_cast<unsigned long long>(placed.placements),
            static_cast<unsigned long long>(placed.newHeaps));
        if (pn > 0) {
            try {
                const size_t plen = (std::min)(static_cast<size_t>(pn), sizeof(placedBuf) - 1u);
                out.append(placedBuf, plen);
            } catch (...) {
            }
        }
    }
    pc_compat::AppendMappedTextureReadbackLayoutDiag(out);
}

} // namespace cmdlist3d

} // namespace pc_compat::d3d12_internal
