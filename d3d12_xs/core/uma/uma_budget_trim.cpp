#include "uma_budget_trim.h"
#include "uma_sync_shared.h"
#include "../d3d12_xs_internal.h"
#include "../../hwrt/scarlett_hwrt.h"
#include "../../memory/resource_alias_manager.h"
#include "../../memory/scarlett_alias_pool_heap.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_resource_pool_core.h"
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

namespace pc_compat::d3d12_internal {

namespace cmdlist3d::uma_internal {

namespace {

constexpr UINT64 kLoadingMaintFallbackIntervalMs = 150ull;

struct UmaUpgradeState {
    std::atomic<UINT64> lastSmoothVramMaintSceneFrame{UINT64_MAX};
    std::atomic<UINT64> lastSmoothVramMaintMs{0ull};
    std::atomic<UINT64> lastRecheckedMappingGen{0ull};
    std::atomic<UINT64> lastRecheckedWriteEpoch{0ull};
    std::atomic<UINT64> monotonicMaintTick{0ull};
    std::atomic<UINT64> firstPendingRetiredFrame{0ull};
    std::atomic<UINT64> firstPendingRetiredMs{0ull};
    std::atomic<bool> hasPendingRetiredDrain{false};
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
    std::atomic<UINT64> idleStagingTrimPasses{0ull};
    std::atomic<UINT64> idleStagingReleasedBytes{0ull};
    std::atomic<UINT64> keptTrimPasses{0ull};
    std::atomic<UINT64> keptTrimReleasedBytes{0ull};
    std::atomic<UINT64> retiredDrainPasses{0ull};
    std::atomic<UINT64> retiredDrainedBytes{0ull};
    // Per-step wall time (total and maximum), in QPC ticks.
    std::atomic<UINT64> pollQpcTicks{0ull};
    std::atomic<UINT64> pollMaxQpcTicks{0ull};
    std::atomic<UINT64> rootQpcTicks{0ull};
    std::atomic<UINT64> rootMaxQpcTicks{0ull};
    std::atomic<UINT64> slabQpcTicks{0ull};
    std::atomic<UINT64> slabMaxQpcTicks{0ull};
    std::atomic<UINT64> recheckOrdQpcTicks{0ull};
    std::atomic<UINT64> recheckOrdMaxQpcTicks{0ull};
    std::atomic<UINT64> recheckPlacedQpcTicks{0ull};
    std::atomic<UINT64> recheckPlacedMaxQpcTicks{0ull};
    std::atomic<UINT64> rebindQpcTicks{0ull};
    std::atomic<UINT64> rebindMaxQpcTicks{0ull};
    std::atomic<UINT64> slabPurgeQpcTicks{0ull};
    std::atomic<UINT64> slabPurgeMaxQpcTicks{0ull};
    std::atomic<UINT64> keptTrimQpcTicks{0ull};
    std::atomic<UINT64> keptTrimMaxQpcTicks{0ull};
    std::atomic<UINT64> deadVaQpcTicks{0ull};
    std::atomic<UINT64> deadVaMaxQpcTicks{0ull};
    std::atomic<UINT64> cbvQpcTicks{0ull};
    std::atomic<UINT64> cbvMaxQpcTicks{0ull};
    std::atomic<UINT64> retDrainQpcTicks{0ull};
    std::atomic<UINT64> retDrainMaxQpcTicks{0ull};
    std::atomic<UINT64> idleStagingTrimQpcTicks{0ull};
    std::atomic<UINT64> idleStagingTrimMaxQpcTicks{0ull};
    // Largest single-candidate / single-probe durations (non-interruptible).
    std::atomic<UINT64> candidateSingleMaxQpcTicks{0ull};
    std::atomic<UINT64> probeSingleMaxQpcTicks{0ull};
};

UmaMaintenancePassCounters& GlobalUmaMaintPassCounters() noexcept
{
    static UmaMaintenancePassCounters s_counters{};
    return s_counters;
}

// The existing uploader registry is process-wide. Use one clock for its
// ordinary idle check, with UINT64_MAX denoting a queued or running check.
std::atomic<UINT64> g_lastIdleStagingCheckMs{0ull};

void CALLBACK TrimIdleStagingWork(PTP_CALLBACK_INSTANCE instance, void* context) noexcept
{
    ::FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(context));
    const UINT64 nowMs = ::GetTickCount64();
    if (!pc_compat::pool_core::IsProcessShuttingDown()) {
        // VisitActive retains each uploader through the call. Its ring and
        // recycler prove that only idle staging can be released.
        const UINT64 trimStart = QueryMaintQpcTicks();
        const UINT64 released = TrimIdleTranslatedAsyncUploadStaging(nowMs);
        const UINT64 trimEnd = QueryMaintQpcTicks();
        auto& counters = GlobalUmaMaintPassCounters();
        if (trimEnd > trimStart) {
            const UINT64 dt = trimEnd - trimStart;
            counters.idleStagingTrimQpcTicks.fetch_add(dt, std::memory_order_relaxed);
            MaintAtomicMaxU64(counters.idleStagingTrimMaxQpcTicks, dt);
        }
        if (released != 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(released, std::memory_order_relaxed);
            counters.idleStagingTrimPasses.fetch_add(1ull, std::memory_order_relaxed);
            counters.idleStagingReleasedBytes.fetch_add(released, std::memory_order_relaxed);
        }
    }
    g_lastIdleStagingCheckMs.store(nowMs, std::memory_order_release);
}

void RequestIdleStagingTrim(UINT64 nowMs) noexcept
{
    UINT64 lastCheckMs = g_lastIdleStagingCheckMs.load(std::memory_order_relaxed);
    if (lastCheckMs == UINT64_MAX || nowMs < lastCheckMs + kLoadingMaintFallbackIntervalMs ||
        pc_compat::pool_core::IsProcessShuttingDown() ||
        !g_lastIdleStagingCheckMs.compare_exchange_strong(
            lastCheckMs, UINT64_MAX, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        return;
    }

    // A check may outlive the last device wrapper. Hold code lifetime only;
    // the callback acquires the current uploader snapshot when it starts.
    HMODULE module = nullptr;
    if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(&TrimIdleStagingWork), &module)) {
        if (::TrySubmitThreadpoolCallback(&TrimIdleStagingWork, module, nullptr)) return;
        ::FreeLibrary(module);
    }
    // Ordinary cleanup can retry on the next maintenance interval.
    g_lastIdleStagingCheckMs.store(nowMs, std::memory_order_release);
}

} // namespace

UINT64 UmaMaintQpcNow() noexcept
{
    return QueryMaintQpcTicks();
}

namespace {
void NoteMaintStep(std::atomic<UINT64>& total, std::atomic<UINT64>& max, UINT64 startTicks) noexcept
{
    const UINT64 endTicks = QueryMaintQpcTicks();
    if (endTicks > startTicks) {
        const UINT64 dt = endTicks - startTicks;
        total.fetch_add(dt, std::memory_order_relaxed);
        MaintAtomicMaxU64(max, dt);
    }
}
} // namespace

void UmaMaintStepSlab(UINT64 startTicks) noexcept
{
    auto& counters = GlobalUmaMaintPassCounters();
    NoteMaintStep(counters.slabQpcTicks, counters.slabMaxQpcTicks, startTicks);
}

void UmaMaintStepRecheckOrd(UINT64 startTicks) noexcept
{
    auto& counters = GlobalUmaMaintPassCounters();
    NoteMaintStep(counters.recheckOrdQpcTicks, counters.recheckOrdMaxQpcTicks, startTicks);
}

void UmaMaintStepRecheckPlaced(UINT64 startTicks) noexcept
{
    auto& counters = GlobalUmaMaintPassCounters();
    NoteMaintStep(counters.recheckPlacedQpcTicks, counters.recheckPlacedMaxQpcTicks, startTicks);
}

void UmaMaintStepDeadVa(UINT64 startTicks) noexcept
{
    auto& counters = GlobalUmaMaintPassCounters();
    NoteMaintStep(counters.deadVaQpcTicks, counters.deadVaMaxQpcTicks, startTicks);
}

void UmaMaintNoteCandidateTicks(UINT64 dtTicks) noexcept
{
    if (dtTicks) MaintAtomicMaxU64(GlobalUmaMaintPassCounters().candidateSingleMaxQpcTicks, dtTicks);
}

void UmaMaintNoteProbeTicks(UINT64 dtTicks) noexcept
{
    if (dtTicks) MaintAtomicMaxU64(GlobalUmaMaintPassCounters().probeSingleMaxQpcTicks, dtTicks);
}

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
    pc_compat::scarlett_compute::UmaRootBufferPool* rootBuffers,
    const std::shared_ptr<pc_compat::PhysicalMemoryAccount>& budget,
    UINT64 curFrameIndex) noexcept
{
    if (!budget || curFrameIndex == 0ull) {
        return;
    }
    UmaUpgradeState* const upgrades = GetUmaUpgradeState(activePassShared);
    if (!upgrades) {
        return;
    }

    auto& a06Maint = GlobalUmaMaintPassCounters();
    // Keep completion callbacks prompt even when the menu skips the maintenance pass.
    decltype(PollTranslatedAsyncUploads()) uploads;
    {
        const UINT64 pollStart = QueryMaintQpcTicks();
        uploads = PollTranslatedAsyncUploads();
        NoteMaintStep(a06Maint.pollQpcTicks, a06Maint.pollMaxQpcTicks, pollStart);
    }
    const UINT64 nowMs = ::GetTickCount64();
    const UINT64 mappingGen = srvBacking ? QueryXMemMappingGeneration() : 0ull;
    const UINT64 writeEpoch = srvBacking ? pc_compat::srv_backing::XcrdapiDirtyRangeTracker::Instance().CurrentEpoch() : 0ull;
    const UINT64 sceneFrame = activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed);
    UINT64 prevSceneFrame = upgrades->lastSmoothVramMaintSceneFrame.load(std::memory_order_relaxed);
    if (prevSceneFrame == sceneFrame) {
        // Ordinary UI presents advance the resource-age clock but do not warrant scanning
        // the full recheck registry again unless an upload completed or the texture source changed.
        UINT64 prevMs = upgrades->lastSmoothVramMaintMs.load(std::memory_order_relaxed);
        if (uploads.completed == 0u && prevMs != 0ull && nowMs < prevMs + kLoadingMaintFallbackIntervalMs &&
            mappingGen == upgrades->lastRecheckedMappingGen.load(std::memory_order_relaxed) &&
            writeEpoch == upgrades->lastRecheckedWriteEpoch.load(std::memory_order_relaxed)) {
            return;
        }
        if (!upgrades->lastSmoothVramMaintMs.compare_exchange_strong(
                prevMs, nowMs, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    } else {
        if (!upgrades->lastSmoothVramMaintSceneFrame.compare_exchange_strong(
                prevSceneFrame, sceneFrame, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
        upgrades->lastSmoothVramMaintMs.store(nowMs, std::memory_order_release);
    }

    const UINT64 maintTick = upgrades->monotonicMaintTick.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    const UINT64 effectiveFrame = (std::max)(curFrameIndex, maintTick);

    a06Maint.passesRun.fetch_add(1ull, std::memory_order_relaxed);
    struct ScopedMaintStepTimer {
        std::atomic<UINT64>& total;
        std::atomic<UINT64>& max;
        UINT64 startTicks;
        ~ScopedMaintStepTimer() noexcept { NoteMaintStep(total, max, startTicks); }
    };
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

    {
        ScopedMaintStepTimer rootTimer{a06Maint.rootQpcTicks, a06Maint.rootMaxQpcTicks, QueryMaintQpcTicks()};
        if (rootBuffers) {
            rootBuffers->TrimColdEntries(nowMs);
        }
        // Resource destruction can call the driver. Keep this ordinary idle
        // check off Present while publishing upload completions above as before.
        if (uploads.hasActiveUploaders) {
            RequestIdleStagingTrim(nowMs);
        }

        auto& recency = pc_compat::srv_backing::UmaTextureRecencyTracker::Instance();
        recency.UpdateCurrentFrame(effectiveFrame);
    }

    const auto markRetiredPending = [&]() noexcept {
        UINT64 expectedFrame = 0ull;
        if (upgrades->firstPendingRetiredFrame.compare_exchange_strong(
                expectedFrame, effectiveFrame, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            upgrades->firstPendingRetiredMs.store(nowMs, std::memory_order_release);
        }
        upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
    };

    if (srvBacking) {
        // Phase P2 (StreamingRecheck): RunForOwner and the placed recheck
        // registry run unconditionally on identity/recency facts; no budget
        // figures or pressure state is consulted.
        upgrades->lastRecheckedMappingGen.store(mappingGen, std::memory_order_relaxed);
        upgrades->lastRecheckedWriteEpoch.store(writeEpoch, std::memory_order_relaxed);
        std::vector<UINT64> rebindTitleVas;
        pc_compat::srv_backing::StreamingRecheckTelemetry recheckTelemetry{};
        pc_compat::srv_backing::StreamingRecheckResolverRegistry::Instance().RunForOwner(
            srvBacking, effectiveFrame, mappingGen, nowMs,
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
        if (descriptors && !rebindTitleVas.empty()) {
            ScopedMaintStepTimer rebindTimer{a06Maint.rebindQpcTicks, a06Maint.rebindMaxQpcTicks, QueryMaintQpcTicks()};
            std::sort(rebindTitleVas.begin(), rebindTitleVas.end());
            rebindTitleVas.erase(
                std::unique(rebindTitleVas.begin(), rebindTitleVas.end()),
                rebindTitleVas.end());
            // The recheck producers have already published this batch. Sweep
            // descriptor templates once, not once per changed texture VA.
            descriptors->NotifyTitleVaResourcesCreated(rebindTitleVas);
        }
        if (descriptors) {
            ScopedMaintStepTimer slabPurgeTimer{a06Maint.slabPurgeQpcTicks, a06Maint.slabPurgeMaxQpcTicks, QueryMaintQpcTicks()};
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

        // The unlimited kept trim only detaches dead or unmapped VA bindings.
        // Account reconciliation runs when telemetry is sampled.
        ScopedMaintStepTimer keptTrimTimer{a06Maint.keptTrimQpcTicks, a06Maint.keptTrimMaxQpcTicks, QueryMaintQpcTicks()};
        const UINT64 trimmedKept = srvBacking->TrimKeptTexturesToBudget(
            UINT64_MAX, effectiveFrame);
        if (trimmedKept > 0ull) {
            markRetiredPending();
            auto& matStats = GlobalUmaMaterialTelemetry();
            matStats.smoothColdTrims.fetch_add(1ull, std::memory_order_relaxed);
            matStats.smoothColdTrimEvictedBytes.fetch_add(trimmedKept, std::memory_order_relaxed);
            a06Maint.keptTrimPasses.fetch_add(1ull, std::memory_order_relaxed);
            a06Maint.keptTrimReleasedBytes.fetch_add(trimmedKept, std::memory_order_relaxed);
        }
    }

    // Phase P4 (PostKeptPreStaging): no budget figures or host-memory
    // pressure state is sampled here. Retired draining below is driven
    // only by fence-grace maturity of already-retired resources.
    const UINT64 retiredBefore = srvBacking ? srvBacking->RetiredTextureBytes() : 0ull;

    if (retiredBefore == 0ull &&
        !upgrades->hasPendingRetiredDrain.load(std::memory_order_relaxed)) {
        return;
    }

    if (descriptors) {
        ScopedMaintStepTimer cbvTimer{a06Maint.cbvQpcTicks, a06Maint.cbvMaxQpcTicks, QueryMaintQpcTicks()};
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
            const bool highPressureDrain = (retiredBefore >= kLargeRetiredThresholdBytes);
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
                UINT64 drained = 0ull;
                {
                    ScopedMaintStepTimer retDrainTimer{a06Maint.retDrainQpcTicks, a06Maint.retDrainMaxQpcTicks, QueryMaintQpcTicks()};
                    drained = srvBacking->DrainRetiredResources();
                }
                if (drained > 0ull) {
                    GlobalUmaMaterialTelemetry().smoothRetiredDrainedBytes.fetch_add(
                        drained, std::memory_order_relaxed);
                    a06Maint.retiredDrainPasses.fetch_add(1ull, std::memory_order_relaxed);
                    a06Maint.retiredDrainedBytes.fetch_add(drained, std::memory_order_relaxed);
                }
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

}

struct UmaMemoryDomainSummary {
    UINT64 gpuPrivBytes = 0ull;
    UINT64 cpuPrivBytes = 0ull;
    UINT64 sharedUmaBytes = 0ull;
    UINT64 wwSkip = 0ull;
    UINT64 wwDirty = 0ull;
};

UmaMemoryDomainSummary SnapshotUmaMemoryDomainSummary() noexcept
{
    UmaMemoryDomainSummary summary{};
    const auto bufStats = SnapshotUmaBufferRefreshStats();
    summary.wwSkip = bufStats.writeWatchSkips;
    summary.wwDirty = bufStats.writeWatchDirty;

    if (const auto budget = pc_compat::PhysicalMemoryAccount::GetPrimaryAccount()) {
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
        static_cast<unsigned long long>(stats.smoothColdTrims.load(std::memory_order_relaxed)),
        static_cast<double>(stats.smoothColdTrimEvictedBytes.load(std::memory_order_relaxed)) * kInvMiB,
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
        const auto umaStats = pc_compat::srv_backing::UmaStreamingRecheckRegistry::Instance().SnapshotStats();
        const auto placedStats = pc_compat::srv_backing::PlacedUmaTextureRecheckRegistry::Instance().SnapshotStats();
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

    if (const auto account = pc_compat::PhysicalMemoryAccount::GetPrimaryAccount()) {
        const auto snap = account->Snapshot(false);
        const auto metrics = account->SnapshotAccountMetrics(false);
        char acctBuf[640]{};
        const int an = std::snprintf(acctBuf, sizeof(acctBuf),
            "[pc_compat][physical_account] cardMB=%.1f pcMB=%.1f keptMB=%.1f streamedFreeMB=%.1f "
            "logicalSrvMB=%.1f keptDropped=%llu/%.1fMB peaks(cardMB=%.1f pcMB=%.1f keptMB=%.1f) "
            "barMB=%.1f\n",
            static_cast<double>(snap.TotalBytes(pc_compat::physical_budget::PhysicalMemoryPlace::Card)) * kInvMiB,
            static_cast<double>(snap.TotalBytes(pc_compat::physical_budget::PhysicalMemoryPlace::Pc)) * kInvMiB,
            static_cast<double>(snap.keptCacheBytes) * kInvMiB,
            static_cast<double>(snap.streamedHeapFreeBytes) * kInvMiB,
            static_cast<double>(snap.logicalSrvTextureBytes) * kInvMiB,
            static_cast<unsigned long long>(metrics.keptDroppedCount),
            static_cast<double>(metrics.keptDroppedBytes) * kInvMiB,
            static_cast<double>(metrics.peakCardTrackedBytes) * kInvMiB,
            static_cast<double>(metrics.peakPcTrackedBytes) * kInvMiB,
            static_cast<double>(metrics.peakKeptCacheBytes) * kInvMiB,
            static_cast<double>(metrics.barUploadTaggedBytes) * kInvMiB);
        if (an > 0) {
            try {
                out.append(acctBuf);
                // Same-window copy traffic and WriteWatch drain calls since the previous
                // periodic report, appended to the account line in the same window.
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
    }
    {
        const auto& mp = uma_internal::GlobalUmaMaintPassCounters();
        const auto read = [](const std::atomic<UINT64>& value) noexcept -> unsigned long long {
            return value.load(std::memory_order_relaxed);
        };
        const auto account = pc_compat::PhysicalMemoryAccount::GetPrimaryAccount();
        const UINT64 poolFreeBytes = account
            ? pc_compat::srv_backing::PlacedUmaTextureHeapPool::Instance().LiveHeapFreeBytesFor(nullptr, account)
            : 0ull;
        const UINT64 accountedFreeBytes = account ? account->PeekStreamedHeapFreeBytes() : 0ull;
        // The two snapshots can straddle a concurrent allocation or release.
        // Report the sample, without accumulating it as an accounting error.
        char maintBuf[2048]{};
        const int mn = std::snprintf(
            maintBuf, sizeof(maintBuf),
            "[pc_compat][a06_maint_pass] passes=%llu wallUs=%llu maxUs=%llu "
            "idleStagingTrim=%llu/%.1fMB keptTrim=%llu/%.1fMB retDrain=%llu/%.1fMB "
            "stepsUs(poll=%llu/%llu root=%llu/%llu slab=%llu/%llu recheck=%llu/%llu placed=%llu/%llu "
            "rebind=%llu/%llu slabPurge=%llu/%llu kept=%llu/%llu deadVa=%llu/%llu cbv=%llu/%llu "
            "retDrain=%llu/%llu idleTrim=%llu/%llu candSingle=%llu probeSingle=%llu) "
            "primaryHeapFree(sampleMismatch=%u poolMB=%.1f accountMB=%.1f)\n",
            read(mp.passesRun),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.passWallQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.passMaxWallQpcTicks))),
            read(mp.idleStagingTrimPasses),
            static_cast<double>(read(mp.idleStagingReleasedBytes)) * kInvMiB,
            read(mp.keptTrimPasses),
            static_cast<double>(read(mp.keptTrimReleasedBytes)) * kInvMiB,
            read(mp.retiredDrainPasses),
            static_cast<double>(read(mp.retiredDrainedBytes)) * kInvMiB,
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.pollQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.pollMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.rootQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.rootMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.slabQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.slabMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.recheckOrdQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.recheckOrdMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.recheckPlacedQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.recheckPlacedMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.rebindQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.rebindMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.slabPurgeQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.slabPurgeMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.keptTrimQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.keptTrimMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.deadVaQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.deadVaMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.cbvQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.cbvMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.retDrainQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.retDrainMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.idleStagingTrimQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.idleStagingTrimMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.candidateSingleMaxQpcTicks))),
            static_cast<unsigned long long>(uma_internal::MaintQpcTicksToUs(read(mp.probeSingleMaxQpcTicks))),
            static_cast<unsigned>(poolFreeBytes != accountedFreeBytes),
            static_cast<double>(poolFreeBytes) * kInvMiB,
            static_cast<double>(accountedFreeBytes) * kInvMiB);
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
