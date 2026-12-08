#include "uma_budget_trim.h"
#include "uma_sync_shared.h"
#include "../d3d12_xs_internal.h"
#include "../../hwrt/scarlett_hwrt.h"
#include "../../memory/resource_alias_manager.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "uma_buffer_refresh.h"
#include "uma_texture_ahead.h"
#include "../../srv_backing/srv_backing_uma_texture.h"
#include "../../srv_backing/uma_reserved_tile_pool.h"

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
    std::atomic<UINT64> lastSmoothEvictFrame{0ull};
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
    UINT64 prevFrame = upgrades->lastSmoothVramMaintFrame.load(std::memory_order_relaxed);
    if (prevFrame == curFrameIndex) {
        return;
    }
    if (!upgrades->lastSmoothVramMaintFrame.compare_exchange_strong(
            prevFrame, curFrameIndex, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        return;
    }

    const UINT64 stagingBeforePoll = budget->StagingBytes();
    PollTranslatedAsyncUploads();
    const UINT64 stagingAfterPoll = budget->StagingBytes();
    if (stagingAfterPoll < stagingBeforePoll) {
        GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
            stagingBeforePoll - stagingAfterPoll, std::memory_order_relaxed);
    }

    auto& recency = pc_compat::srv_backing::UmaTextureRecencyTracker::Instance();
    recency.UpdateCurrentFrame(curFrameIndex);
    const UINT64 nowMs = ::GetTickCount64();

    if (srvBacking) {
        const UINT64 unmappedReserved = srvBacking->DrainPendingReservedUnmaps(curFrameIndex);
        if (unmappedReserved > 0ull) {
            GlobalUmaMaterialTelemetry().smoothRetiredDrainedBytes.fetch_add(
                unmappedReserved, std::memory_order_relaxed);
        }
        std::vector<UINT64> rebindTitleVas;
        pc_compat::srv_backing::StreamingRecheckTelemetry recheckTelemetry{};
        pc_compat::srv_backing::StreamingRecheckResolverRegistry::Instance().RunForOwner(
            srvBacking, curFrameIndex, QueryXMemMappingGeneration(), nowMs,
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
            std::sort(rebindTitleVas.begin(), rebindTitleVas.end());
            rebindTitleVas.erase(
                std::unique(rebindTitleVas.begin(), rebindTitleVas.end()),
                rebindTitleVas.end());
            for (const UINT64 va : rebindTitleVas) {
                descriptors->NotifyTitleVaResourceCreated(va, 0ull);
            }
        }
    }

    const auto plan = budget->ComputeSmoothColdTrimPlan(false);
    // Host commit can be exhausted while both DXGI segments still have room.
    // In that case release idle transfer storage, not live texture backing.
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    constexpr UINT64 kCriticalHostCommitBytes = 1536ull * 1024ull * 1024ull;
    const bool haveMemStatus = GlobalMemoryStatusEx(&memory) != FALSE;
    const bool criticalHostCommit = haveMemStatus &&
        memory.ullAvailPageFile < kCriticalHostCommitBytes;
    const bool trimForHostCommit = haveMemStatus &&
        memory.ullAvailPageFile <= kHostCommitGrowthReserveBytes;
    const UINT64 processPrivateBytes = QueryCurrentProcessPrivateCommitBytes();
    const bool highPrivateCommit =
        processPrivateBytes >= pc_compat::ScarlettVramBudget::kXssHighCommitPrivateTriggerBytes;
    const UINT64 retiredBefore = srvBacking ? srvBacking->RetiredTextureBytes() : 0ull;
    const UINT64 liveStagingAtCheck = budget->StagingBytes();
    const UINT64 prevStagingSeen =
        upgrades->lastObservedStagingBytes.exchange(liveStagingAtCheck, std::memory_order_relaxed);
    if (liveStagingAtCheck > prevStagingSeen ||
        upgrades->lastStagingGrowthFrame.load(std::memory_order_relaxed) == 0ull) {
        upgrades->lastStagingGrowthFrame.store(curFrameIndex, std::memory_order_relaxed);
    }
    const UINT64 lastIdleTrim = upgrades->lastIdleStagingAgeTrimFrame.load(std::memory_order_relaxed);
    const UINT64 lastStagingGrowth = upgrades->lastStagingGrowthFrame.load(std::memory_order_relaxed);
    const bool idleStagingAgeTrim =
        liveStagingAtCheck > pc_compat::ScarlettVramBudget::kStagingTrimTargetBytes &&
        curFrameIndex >= lastStagingGrowth + pc_compat::ScarlettVramBudget::kStagingIdleTrimFrames &&
        (lastIdleTrim == 0ull ||
         curFrameIndex >= lastIdleTrim + pc_compat::ScarlettVramBudget::kStagingIdleTrimFrames);
    const UINT64 internalCeiling = budget->InternalL1CeilingBytes();
    const bool trimInternalL1 =
        criticalHostCommit ||
        highPrivateCommit ||
        budget->LiveInternalL1Bytes() > (internalCeiling / 2ull);
    // Gentle Phase-0 (unmapped XMem sectors) + Phase-1 (Reserved mip-tail demotion)
    // ONLY soft trim at 1,550 MiB keeps srvTex below the 1,800 MiB wall while
    // TrimUmaTexturesTo forbids destructive Phase-2 bindless eviction below 95% Local.
    constexpr UINT64 kXssSoftPhase01SrvTargetBytes = 1550ull * 1024ull * 1024ull;
    const UINT64 trackedSrvForSoft = srvBacking
        ? (std::max)(srvBacking->LiveUmaTextureBytes(), budget->LiveSrvTextureBytes())
        : 0ull;
    const bool softPhase01SrvTrim =
        srvBacking && trackedSrvForSoft > kXssSoftPhase01SrvTargetBytes;
    if (!plan.shouldTrimColdSrv &&
        !softPhase01SrvTrim &&
        !plan.shouldTrimIdleStaging &&
        !idleStagingAgeTrim &&
        !trimForHostCommit &&
        !highPrivateCommit &&
        !trimInternalL1 &&
        !plan.shouldDrainRetired &&
        retiredBefore == 0ull &&
        !upgrades->hasPendingRetiredDrain.load(std::memory_order_relaxed)) {
        return;
    }

    if (descriptors) {
        descriptors->RetireCompletedDirectCbvBounds(/*allowFlip=*/false);
    }

    const bool localHighPressure =
        (plan.actualLocalPercent >= pc_compat::ScarlettVramBudget::kColdSlotEvictHighLocalPercent) ||
        (plan.pressurePercent >= pc_compat::ScarlettVramBudget::kColdSlotEvictHighLocalPercent);

    const auto markRetiredPending = [&]() noexcept {
        upgrades->lastSmoothEvictFrame.store(curFrameIndex, std::memory_order_release);
        UINT64 expectedFrame = 0ull;
        if (upgrades->firstPendingRetiredFrame.compare_exchange_strong(
                expectedFrame, curFrameIndex, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            upgrades->firstPendingRetiredMs.store(nowMs, std::memory_order_release);
        }
        upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
    };

    // Drain matured retired resources FIRST before evicting more live textures;
    // using firstPendingRetiredFrame prevents consecutive-frame evictions from
    // resetting the delay timer and starving DrainRetiredResources() forever.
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
            const bool highPressureDrain =
                localHighPressure || (retiredBefore >= kLargeRetiredThresholdBytes);
            const bool emergencyDrain = (retiredBefore >= kEmergencyRetiredThresholdBytes);
            const UINT64 delayFrames = highPressureDrain
                ? kLargeRetiredDrainDelayFrames
                : kNormalRetiredDrainDelayFrames;
            const UINT64 delayMs = highPressureDrain
                ? kHighPressureRetiredDrainDelayMs
                : kNormalRetiredDrainDelayMs;
            if (firstPending == 0ull) {
                markRetiredPending();
            } else if (curFrameIndex >= firstPending + delayFrames &&
                       (emergencyDrain ||
                        (firstPendingMs != 0ull && nowMs >= firstPendingMs + delayMs))) {
                PollTranslatedAsyncUploads();
                const UINT64 drained = srvBacking->DrainRetiredResources();
                if (drained > 0ull) {
                    GlobalUmaMaterialTelemetry().smoothRetiredDrainedBytes.fetch_add(
                        drained, std::memory_order_relaxed);
                }
                if (srvBacking->RetiredTextureBytes() == 0ull) {
                    upgrades->hasPendingRetiredDrain.store(false, std::memory_order_release);
                    upgrades->firstPendingRetiredFrame.store(0ull, std::memory_order_release);
                    upgrades->firstPendingRetiredMs.store(0ull, std::memory_order_release);
                } else {
                    upgrades->firstPendingRetiredFrame.store(curFrameIndex, std::memory_order_release);
                    upgrades->firstPendingRetiredMs.store(nowMs, std::memory_order_release);
                }
            }
        }
    }

    // Pace gentle non-local-only trimming to at most once every 4 frames so cold caches
    // bleed down smoothly without inducing re-upload thrashing.
    constexpr UINT64 kGentleNonLocalTrimIntervalFrames = 4ull;
    constexpr UINT64 kHighPressurePendingIntervalFrames = 2ull;
    const UINT64 lastEvictFrame = upgrades->lastSmoothEvictFrame.load(std::memory_order_acquire);
    const UINT64 retiredAfterPreDrain = srvBacking ? srvBacking->RetiredTextureBytes() : 0ull;
    const bool allowGentleEvictThisFrame =
        lastEvictFrame == 0ull ||
        (localHighPressure
            ? (retiredAfterPreDrain == 0ull ||
               curFrameIndex >= lastEvictFrame + kHighPressurePendingIntervalFrames)
            : (curFrameIndex >= lastEvictFrame + kGentleNonLocalTrimIntervalFrames));

    if (allowGentleEvictThisFrame && (plan.shouldTrimColdSrv || softPhase01SrvTrim) && srvBacking) {
        const UINT64 curLiveSrv = srvBacking->LiveUmaTextureBytes();
        const UINT64 curTrackedSrv = (std::max)(curLiveSrv, budget->LiveSrvTextureBytes());
        UINT64 effectiveSrvTarget = plan.shouldTrimColdSrv
            ? plan.targetSrvTexBytes
            : kXssSoftPhase01SrvTargetBytes;
        if (softPhase01SrvTrim) {
            effectiveSrvTarget = (std::min)(effectiveSrvTarget, kXssSoftPhase01SrvTargetBytes);
        }
        if (curTrackedSrv > effectiveSrvTarget) {
            // Account for any pending/pool delta between ScarlettVramBudget and live map
            // so lossless Phase 0 + Phase 1 still demote Reserved top mips cleanly.
            const UINT64 budgetDelta = (curTrackedSrv > curLiveSrv) ? (curTrackedSrv - curLiveSrv) : 0ull;
            const UINT64 trimTarget = (effectiveSrvTarget > budgetDelta)
                ? (effectiveSrvTarget - budgetDelta)
                : 1ull;
            const UINT64 evicted = srvBacking->TrimUmaTexturesTo(trimTarget, /*hardCeiling=*/false);
            if (evicted > 0ull) {
                markRetiredPending();
                auto& matStats = GlobalUmaMaterialTelemetry();
                matStats.smoothColdTrims.fetch_add(1ull, std::memory_order_relaxed);
                matStats.smoothColdTrimEvictedBytes.fetch_add(evicted, std::memory_order_relaxed);
            }
        }
    }

    const bool didTrimStaging =
        trimForHostCommit || highPrivateCommit || plan.shouldTrimIdleStaging ||
        idleStagingAgeTrim || plan.nonLocalSpillActive;
    if (didTrimStaging) {
        if (idleStagingAgeTrim) {
            upgrades->lastIdleStagingAgeTrimFrame.store(curFrameIndex, std::memory_order_relaxed);
        }
        const UINT64 stagingCeiling = budget->StagingCeilingBytes();
        const UINT64 softStagingTrigger =
            (stagingCeiling > 128ull * 1024ull * 1024ull)
                ? (stagingCeiling - 128ull * 1024ull * 1024ull)
                : (stagingCeiling / 2ull);
        const UINT64 urgentStagingTrigger =
            (stagingCeiling > 64ull * 1024ull * 1024ull)
                ? (stagingCeiling - 64ull * 1024ull * 1024ull)
                : (stagingCeiling / 2ull);
        const UINT64 hardStagingTrigger =
            (stagingCeiling > 16ull * 1024ull * 1024ull)
                ? (stagingCeiling - 16ull * 1024ull * 1024ull)
                : (stagingCeiling / 2ull);
        const bool tightStagingFloors =
            liveStagingAtCheck >= softStagingTrigger || plan.nonLocalSpillActive;
        // Retain one hot staging chunk under mild pressure so AcquireStagingSlice
        // can still reuse committed memory while growth allocations are gated.
        const UINT64 stagingHotFloorBytes = criticalHostCommit ? 0ull
            : ((tightStagingFloors || (idleStagingAgeTrim && !plan.shouldTrimIdleStaging))
                   ? (8ull * 1024ull * 1024ull)
                   : (16ull * 1024ull * 1024ull));
        const UINT64 trimmedTranslated = TrimIdleTranslatedAsyncStaging(stagingHotFloorBytes);
        if (trimmedTranslated > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedTranslated, std::memory_order_relaxed);
        }
        const UINT64 copyUploadFloor = criticalHostCommit ? 0ull
            : (tightStagingFloors ? (4ull * 1024ull * 1024ull) : (8ull * 1024ull * 1024ull));
        const UINT64 copyReadbackFloor = criticalHostCommit ? 0ull : (512ull * 1024ull);
        const UINT64 trimmedCmdListPools =
            TrimIdleCmdListStagingPools(copyUploadFloor, copyReadbackFloor);
        if (trimmedCmdListPools > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedCmdListPools, std::memory_order_relaxed);
        }
        if (descriptors) {
            const UINT64 shadowFloor = criticalHostCommit ? 0ull
                : (tightStagingFloors ? (8ull * 1024ull * 1024ull) : (16ull * 1024ull * 1024ull));
            const UINT64 trimmedShadows = descriptors->TrimUnalignedRawBufferShadows(shadowFloor);
            if (trimmedShadows > 0ull) {
                GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                    trimmedShadows, std::memory_order_relaxed);
            }
        }
        const UINT64 hwRtUploadFloor = criticalHostCommit ? 0ull
            : (tightStagingFloors ? (2ull * 1024ull * 1024ull) : (4ull * 1024ull * 1024ull));
        const UINT64 trimmedHwRtStaging = pc_compat::hwrt::TrimHwRtIdleStaging(hwRtUploadFloor);
        if (trimmedHwRtStaging > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedHwRtStaging, std::memory_order_relaxed);
        }
        const UINT64 nonLocalShadowTarget = criticalHostCommit ? 0ull
            : (tightStagingFloors ? (2ull * 1024ull * 1024ull) : (4ull * 1024ull * 1024ull));
        static_cast<void>(
            pc_compat::memory::ResourceAliasManager::Instance().TrimIdleNonLocalShadows(
                nonLocalShadowTarget, /*onlyExclusive=*/!criticalHostCommit));
        if (srvBacking && (plan.shouldTrimIdleStaging || idleStagingAgeTrim || trimForHostCommit || plan.nonLocalSpillActive)) {
            const UINT64 liveStagingNow = budget->StagingBytes();
            const UINT64 curBufBytes = srvBacking->LiveUmaBufferBytes();
            UINT64 effectiveBufTarget = plan.shouldTrimIdleStaging
                ? plan.targetStagingBufferBytes
                : (plan.nonLocalSpillActive
                       ? pc_compat::ScarlettVramBudget::kXssStagingSoftTrimTargetBytes
                       : pc_compat::ScarlettVramBudget::kStagingTrimTargetBytes);
            if (liveStagingNow >= hardStagingTrigger ||
                (criticalHostCommit && liveStagingNow >= urgentStagingTrigger)) {
                effectiveBufTarget = 0ull;
            } else if (liveStagingNow >= urgentStagingTrigger) {
                effectiveBufTarget = (std::min)(effectiveBufTarget, 16ull * 1024ull * 1024ull);
            } else if (!plan.nonLocalSpillActive &&
                       effectiveBufTarget < pc_compat::ScarlettVramBudget::kXssStagingSoftTrimTargetBytes) {
                // Keep soft trims non-aggressive until live staging approaches the ceiling
                // so warm UmaBufferSlabPool static/recycled slabs do not churn unnecessarily.
                effectiveBufTarget = pc_compat::ScarlettVramBudget::kXssStagingSoftTrimTargetBytes;
            }
            if (curBufBytes > effectiveBufTarget || liveStagingNow >= softStagingTrigger || plan.nonLocalSpillActive) {
                const UINT64 trimmedBuf = srvBacking->TrimUmaBuffersTo(effectiveBufTarget);
                if (trimmedBuf > 0ull) {
                    if (curBufBytes > effectiveBufTarget || srvBacking->RetiredTextureBytes() > 0ull) {
                        markRetiredPending();
                    }
                    GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                        trimmedBuf, std::memory_order_relaxed);
                }
            }
        }
    }
    if (trimInternalL1) {
        const UINT64 liveInternalNow = budget->LiveInternalL1Bytes();
        const bool tightInternalL1 =
            highPrivateCommit || liveInternalNow >= ((internalCeiling * 3ull) / 4ull);
        const bool trimActiveRootPool =
            criticalHostCommit || liveInternalNow > ((internalCeiling * 5ull) / 6ull);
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
    }
}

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

UmaMemoryDomainSummary SnapshotUmaMemoryDomainSummary() noexcept
{
    UmaMemoryDomainSummary summary{};
    const auto& matStats = GlobalUmaMaterialTelemetry();
    const auto bufStats = SnapshotUmaBufferRefreshStats();
    // All write-watch, GpuOnly, and RO-guard counters are aligned to page-level counts.
    summary.wwSkip =
        matStats.writeWatchSkipped.load(std::memory_order_relaxed) + bufStats.writeWatchSkips;
    summary.wwDirty =
        matStats.writeWatchDirty.load(std::memory_order_relaxed) + bufStats.writeWatchDirty;
    summary.gpuOnlySkip = bufStats.gpuOnlySkips;
    summary.roGuardCleanSkip = bufStats.roGuardCleanSkips;
    summary.roGuardFaults = bufStats.roGuardFaults;

    if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
        const auto stats = budget->SnapshotStats();
        const UINT64 budgetGpuPriv =
            stats.liveSrvTexL1Bytes + stats.liveUmaL1Bytes + stats.liveInternalL1Bytes +
            stats.liveHwRtL1Bytes + stats.liveStaticGeoGpuUploadBytes;
        const UINT64 budgetSharedUma =
            stats.liveUmaL0Bytes + stats.liveStagingL0Bytes;
        summary.gpuPrivBytes = (std::max)(summary.gpuPrivBytes, budgetGpuPriv);
        summary.sharedUmaBytes = (std::max)(summary.sharedUmaBytes, budgetSharedUma);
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
    const auto rtStats = pc_compat::srv_backing::UmaReservedTilePool::Instance().SnapshotStats();
    constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
    char buf[1280]{};
    const int n = std::snprintf(
        buf, sizeof(buf),
        "[pc_compat][uma_material_telemetry] lazyMaterialized=%llu "
        "asyncDetileSubmitted=%llu asyncDetileCompleted=%llu "
        "asyncCopySubmitted=%llu asyncCopyCompleted=%llu "
        "deltaSubSkipped=%llu deltaSubUploaded=%llu deltaWholeSkipped=%llu deltaSkippedMB=%.1f "
        "smoothColdTrims=%llu smoothColdTrimEvictedMB=%.1f "
        "smoothStagingTrimMB=%.1f smoothRetiredDrainedMB=%.1f "
        "mipUpgradesOk=%llu reservedStreamRechecks=%llu "
        "resTile(cnt=%llu up=%llu dem=%llu mapMB=%.1f heapMB=%.1f demMB=%.1f unmapMB=%.1f)\n",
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
        static_cast<unsigned long long>(rtStats.reservedCreated),
        static_cast<unsigned long long>(rtStats.mipUpgrades),
        static_cast<unsigned long long>(rtStats.topMipDemotions),
        static_cast<double>(rtStats.liveMappedBytes) * kInvMiB,
        static_cast<double>(rtStats.liveHeapBytes) * kInvMiB,
        static_cast<double>(rtStats.demotedBytesQueued) * kInvMiB,
        static_cast<double>(rtStats.unmappedBytesFreed) * kInvMiB);
    if (n > 0) {
        try {
            const size_t len = (std::min)(static_cast<size_t>(n), sizeof(buf) - 1u);
            out.append(buf, len);
        } catch (...) {
        }
    }
    const auto slabStats = pc_compat::srv_backing::SnapshotUmaBufferSlabPoolStats();
    char slabBuf[512]{};
    const int sn = std::snprintf(
        slabBuf, sizeof(slabBuf),
        "[pc_compat][buf_slab_telemetry] statSlabs=%llu/%llu cap=%llu barMB=%.1f l0MB=%.1f "
        "dynSlabs=%llu detNow=%llu detTot=%llu sDet=%llu sRot=%llu sRotLive=%llu spills=%llu nlRej=%llu "
        "exHit=%llu covHit=%llu lCovHit=%llu mStat=%llu mDyn=%llu prom=%llu recl=%llu sMB=%.1f dMB=%.1f\n",
        static_cast<unsigned long long>(slabStats.liveStaticSlabs),
        static_cast<unsigned long long>(slabStats.peakStaticSlabs),
        static_cast<unsigned long long>(slabStats.maxStaticSlabs),
        static_cast<double>(slabStats.liveStaticBarBytes) * kInvMiB,
        static_cast<double>(slabStats.liveStaticL0Bytes) * kInvMiB,
        static_cast<unsigned long long>(slabStats.liveDynamicSlabs),
        static_cast<unsigned long long>(slabStats.detachedSlabs),
        static_cast<unsigned long long>(slabStats.totalDynDetached),
        static_cast<unsigned long long>(slabStats.detachedStaticSlabs),
        static_cast<unsigned long long>(slabStats.staticRotated),
        static_cast<unsigned long long>(slabStats.staticRotatedLiveDirect),
        static_cast<unsigned long long>(slabStats.staticCapSpills),
        static_cast<unsigned long long>(slabStats.staticNonLocalRejects),
        static_cast<unsigned long long>(slabStats.exactHits),
        static_cast<unsigned long long>(slabStats.coverHits),
        static_cast<unsigned long long>(slabStats.largeCoverHits),
        static_cast<unsigned long long>(slabStats.missStatic),
        static_cast<unsigned long long>(slabStats.missDynamic),
        static_cast<unsigned long long>(slabStats.promotedPages),
        static_cast<unsigned long long>(slabStats.staticReclaimed),
        static_cast<double>(slabStats.staticCopiedBytes) * kInvMiB,
        static_cast<double>(slabStats.dynamicCopiedBytes) * kInvMiB);
    if (sn > 0) {
        try {
            const size_t slen = (std::min)(static_cast<size_t>(sn), sizeof(slabBuf) - 1u);
            out.append(slabBuf, slen);
        } catch (...) {
        }
    }
    pc_compat::srv_backing::AppendTex1dTelemetrySummary(out);
    pc_compat::AppendMappedTextureReadbackLayoutDiag(out);
}

} // namespace cmdlist3d

} // namespace pc_compat::d3d12_internal
