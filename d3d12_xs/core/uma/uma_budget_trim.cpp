#include "uma_budget_trim.h"
#include "uma_sync_shared.h"
#include "../d3d12_xs_internal.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "uma_buffer_refresh.h"
#include "uma_texture_ahead.h"
#include "../../srv_backing/srv_backing_uma_texture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <vector>

namespace pc_compat::d3d12_internal {

namespace cmdlist3d::uma_internal {

namespace {

struct BindlessSlotLruSnapshot {
    UINT64 trackedSlots = 0ull;
    UINT64 sampleHits = 0ull;
    UINT64 coldEvictions = 0ull;
    UINT64 coldEvictedBytes = 0ull;
    UINT64 lazyRematerializations = 0ull;
    UINT64 directPurges = 0ull;
    UINT64 directRestores = 0ull;
};

// CPU table feedback for diagnostics only. Resource trims own slot invalidation.
class BindlessLruFeedbackTracker final {
public:
    static constexpr size_t kFastSets = 32768u;
    static constexpr size_t kShards = 64u;
    static constexpr size_t kMaxEntriesPerShard = 1024u;

    static BindlessLruFeedbackTracker& Instance() noexcept
    {
        static BindlessLruFeedbackTracker tracker{};
        return tracker;
    }

    void NoteSampled(
        UINT64 slotKey,
        ID3D12Resource* resource,
        UINT64 frame,
        UINT64 estimatedBytes) noexcept
    {
        if (slotKey == 0ull || frame == 0ull) {
            return;
        }
        const UINT64 fastHash = FastHash(slotKey, resource);
        const size_t fastIdx = static_cast<size_t>(fastHash & (kFastSets - 1u));
        const UINT64 packed = (fastHash & 0xFFFFFFFFFF000000ull) | (frame & 0xFFFFFFull);
        if (fastStamps_[fastIdx].load(std::memory_order_relaxed) == packed) {
            NoteFastSampleHit();
            return;
        }

        auto& shard = shards_[ShardIndex(slotKey)];
        {
            std::shared_lock<std::shared_mutex> slock(shard.mutex);
            if (const auto it = shard.map.find(slotKey); it != shard.map.end()) {
                auto& entry = it->second;
                if (entry.resource == resource &&
                    !entry.evictedForLazyRemat.load(std::memory_order_acquire) &&
                    (estimatedBytes == 0ull || entry.estimatedBytes == estimatedBytes)) {
                    AtomicMaxU64Release(entry.lastSampledFrame, frame);
                    fastStamps_[fastIdx].store(packed, std::memory_order_relaxed);
                    NoteFastSampleHit();
                    return;
                }
            }
        }

        std::unique_lock<std::shared_mutex> ulock(shard.mutex);
        auto it = shard.map.find(slotKey);
        if (it == shard.map.end()) {
            if (shard.map.size() >= kMaxEntriesPerShard) {
                EvictOldestShardEntryLocked(shard);
            }
            try {
                auto [insIt, inserted] = shard.map.try_emplace(slotKey);
                it = insIt;
                if (inserted) {
                    trackedSlots_.fetch_add(1ull, std::memory_order_relaxed);
                }
            } catch (...) {
                return;
            }
        }
        auto& entry = it->second;
        const bool wasEvicted = entry.evictedForLazyRemat.exchange(false, std::memory_order_acq_rel);
        if (wasEvicted) {
            lazyRematerializations_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (entry.resource != resource) {
            if (entry.resource != nullptr) {
                ClearFastStamp(slotKey, entry.resource);
            }
            entry.resource = resource;
            entry.estimatedBytes = estimatedBytes;
        } else if (estimatedBytes > 0ull) {
            entry.estimatedBytes = estimatedBytes;
        }
        AtomicMaxU64Release(entry.lastSampledFrame, frame);
        fastStamps_[fastIdx].store(packed, std::memory_order_relaxed);
        NoteFastSampleHit();
    }

    void NoteDirectPurge(UINT64 slotKey, const ID3D12Resource* resource) noexcept
    {
        directPurges_.fetch_add(1ull, std::memory_order_relaxed);
        if (slotKey == 0ull) {
            return;
        }
        auto& shard = shards_[ShardIndex(slotKey)];
        std::unique_lock<std::shared_mutex> ulock(shard.mutex);
        const auto it = shard.map.find(slotKey);
        if (it == shard.map.end()) {
            return;
        }
        auto& entry = it->second;
        if (entry.resource == resource &&
            !entry.evictedForLazyRemat.exchange(true, std::memory_order_acq_rel)) {
            ClearFastStamp(slotKey, entry.resource);
            coldEvictions_.fetch_add(1ull, std::memory_order_relaxed);
            if (entry.estimatedBytes > 0ull) {
                coldEvictedBytes_.fetch_add(entry.estimatedBytes, std::memory_order_relaxed);
            }
        }
    }

    void NoteDirectRestore() noexcept
    {
        directRestores_.fetch_add(1ull, std::memory_order_relaxed);
    }

    BindlessSlotLruSnapshot SnapshotStats() const noexcept
    {
        BindlessSlotLruSnapshot snap{};
        snap.trackedSlots = trackedSlots_.load(std::memory_order_relaxed);
        snap.sampleHits = sampleHits_.load(std::memory_order_relaxed);
        snap.coldEvictions = coldEvictions_.load(std::memory_order_relaxed);
        snap.coldEvictedBytes = coldEvictedBytes_.load(std::memory_order_relaxed);
        snap.lazyRematerializations = lazyRematerializations_.load(std::memory_order_relaxed);
        snap.directPurges = directPurges_.load(std::memory_order_relaxed);
        snap.directRestores = directRestores_.load(std::memory_order_relaxed);
        return snap;
    }

private:
    struct SlotEntry {
        ID3D12Resource* resource = nullptr;
        UINT64 estimatedBytes = 0ull;
        std::atomic<UINT64> lastSampledFrame{0ull};
        std::atomic<bool> evictedForLazyRemat{false};

        SlotEntry() noexcept = default;
        SlotEntry(const SlotEntry& other) noexcept
            : resource(other.resource),
              estimatedBytes(other.estimatedBytes),
              lastSampledFrame(other.lastSampledFrame.load(std::memory_order_relaxed)),
              evictedForLazyRemat(other.evictedForLazyRemat.load(std::memory_order_relaxed))
        {
        }
        SlotEntry& operator=(const SlotEntry& other) noexcept
        {
            if (this != &other) {
                resource = other.resource;
                estimatedBytes = other.estimatedBytes;
                lastSampledFrame.store(
                    other.lastSampledFrame.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
                evictedForLazyRemat.store(
                    other.evictedForLazyRemat.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            }
            return *this;
        }
    };

    struct Shard {
        mutable std::shared_mutex mutex;
        std::unordered_map<UINT64, SlotEntry> map;
        uint64_t cacheLinePad[8]{};
    };

    BindlessLruFeedbackTracker() noexcept = default;

    static size_t ShardIndex(UINT64 slotKey) noexcept
    {
        return static_cast<size_t>(SplitMix64(slotKey) & (kShards - 1u));
    }

    static UINT64 FastHash(UINT64 slotKey, const ID3D12Resource* resource) noexcept
    {
        return SplitMix64(slotKey ^ SplitMix64(reinterpret_cast<uintptr_t>(resource)));
    }

    void ClearFastStamp(UINT64 slotKey, const ID3D12Resource* resource) noexcept
    {
        const UINT64 fastHash = FastHash(slotKey, resource);
        const size_t fastIdx = static_cast<size_t>(fastHash & (kFastSets - 1u));
        fastStamps_[fastIdx].store(0ull, std::memory_order_release);
    }

    void NoteFastSampleHit() noexcept
    {
        static thread_local UINT64 tlHits = 0ull;
        if (++tlHits >= 64ull) {
            sampleHits_.fetch_add(tlHits, std::memory_order_relaxed);
            tlHits = 0ull;
        }
    }

    void EvictOldestShardEntryLocked(Shard& shard) noexcept
    {
        auto oldestIt = shard.map.end();
        UINT64 oldestFrame = UINT64_MAX;
        for (auto it = shard.map.begin(); it != shard.map.end(); ++it) {
            const UINT64 f = it->second.lastSampledFrame.load(std::memory_order_relaxed);
            const bool evicted = it->second.evictedForLazyRemat.load(std::memory_order_relaxed);
            if (evicted || f < oldestFrame) {
                oldestFrame = evicted ? 0ull : f;
                oldestIt = it;
                if (evicted) {
                    break;
                }
            }
        }
        if (oldestIt != shard.map.end()) {
            ClearFastStamp(oldestIt->first, oldestIt->second.resource);
            shard.map.erase(oldestIt);
            DecrementAtomicU64Saturating(trackedSlots_);
        }
    }

    std::array<std::atomic<UINT64>, kFastSets> fastStamps_{};
    std::array<Shard, kShards> shards_{};
    std::atomic<UINT64> trackedSlots_{0ull};
    std::atomic<UINT64> sampleHits_{0ull};
    std::atomic<UINT64> coldEvictions_{0ull};
    std::atomic<UINT64> coldEvictedBytes_{0ull};
    std::atomic<UINT64> lazyRematerializations_{0ull};
    std::atomic<UINT64> directPurges_{0ull};
    std::atomic<UINT64> directRestores_{0ull};
};

struct UmaUpgradeState {
    std::atomic<UINT64> lastSmoothVramMaintFrame{UINT64_MAX};
    std::atomic<UINT64> lastSmoothEvictFrame{0ull};
    std::atomic<UINT64> lastSmoothEvictMs{0ull};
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

constexpr size_t kTargetedSlotFilterSize = 4096u;

std::array<std::atomic<UINT64>, kTargetedSlotFilterSize>& GlobalTargetedSlotFilter() noexcept
{
    static std::array<std::atomic<UINT64>, kTargetedSlotFilterSize> s_filter{};
    return s_filter;
}

inline size_t TargetedSlotIndex(ID3D12Resource* tex) noexcept
{
    return static_cast<size_t>(SplitMix64(reinterpret_cast<uintptr_t>(tex)) &
                               (kTargetedSlotFilterSize - 1u));
}

struct TargetedDirtyEntry {
    UINT64 invalidatedGen = 0ull;
};

struct TargetedDirtyShard {
    mutable std::shared_mutex mutex;
    std::unordered_map<ID3D12Resource*, TargetedDirtyEntry> map;
    std::atomic<UINT64> evictedUpToGen{0ull};
    uint64_t cacheLinePad[8]{};
};

struct TargetedDirtyTable {
    static constexpr size_t kShards = 64u;
    static constexpr size_t kMaxPerShard = 512u;
    std::array<TargetedDirtyShard, kShards> shards;
};

TargetedDirtyTable& GlobalTargetedDirtyTable() noexcept
{
    static TargetedDirtyTable s_table{};
    return s_table;
}

inline size_t TargetedDirtyShardIndex(ID3D12Resource* tex) noexcept
{
    return static_cast<size_t>(SplitMix64(reinterpret_cast<uintptr_t>(tex)) &
                               (TargetedDirtyTable::kShards - 1u));
}

void EnsureTargetedDirtyCapacity(TargetedDirtyShard& shard) noexcept
{
    if (shard.map.size() < TargetedDirtyTable::kMaxPerShard) {
        return;
    }
    UINT64 maxEvictedGen = shard.evictedUpToGen.load(std::memory_order_relaxed);
    for (const auto& entry : shard.map) {
        maxEvictedGen = (std::max)(maxEvictedGen, entry.second.invalidatedGen);
    }
    shard.map.clear();
    AtomicMaxU64Release(shard.evictedUpToGen, maxEvictedGen);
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

void NoteBindlessSlotSampled(
    UINT64 slotKey,
    ID3D12Resource* resource,
    UINT64 frame,
    UINT64 estimatedBytes) noexcept
{
    BindlessLruFeedbackTracker::Instance().NoteSampled(slotKey, resource, frame, estimatedBytes);
}

void NoteColdBindlessSlotPurged(UINT64 slotKey, const ID3D12Resource* resource) noexcept
{
    BindlessLruFeedbackTracker::Instance().NoteDirectPurge(slotKey, resource);
}

void NoteColdBindlessSlotRestored() noexcept
{
    BindlessLruFeedbackTracker::Instance().NoteDirectRestore();
}

BindlessSlotLruSnapshot SnapshotBindlessLruStats() noexcept
{
    return BindlessLruFeedbackTracker::Instance().SnapshotStats();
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
    const UINT64 retiredBefore = srvBacking ? srvBacking->RetiredTextureBytes() : 0ull;
    if (!plan.shouldTrimColdSrv &&
        !plan.shouldTrimIdleStaging &&
        !trimForHostCommit &&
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
        upgrades->lastSmoothEvictMs.store(nowMs, std::memory_order_release);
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

    if (allowGentleEvictThisFrame && plan.shouldTrimColdSrv && srvBacking) {
        const UINT64 curLiveSrv = srvBacking->LiveUmaTextureBytes();
        if (curLiveSrv > plan.targetSrvTexBytes) {
            // The backing resolver owns residency. Let its eviction callback clear
            // views only for resources actually removed from the cache. CPU table
            // feedback cannot prove that a shader stopped indexing a bindless slot.
            const UINT64 evicted = srvBacking->TrimUmaTexturesTo(plan.targetSrvTexBytes);
            if (evicted > 0ull) {
                markRetiredPending();
                auto& matStats = GlobalUmaMaterialTelemetry();
                matStats.smoothColdTrims.fetch_add(1ull, std::memory_order_relaxed);
                matStats.smoothColdTrimEvictedBytes.fetch_add(evicted, std::memory_order_relaxed);
            }
        }
    }

    if (trimForHostCommit || plan.shouldTrimIdleStaging || plan.nonLocalSpillActive) {
        // Retain one 16 MiB hot staging chunk under mild pressure so AcquireStagingSlice
        // can still reuse committed memory while growth allocations are gated.
        const UINT64 stagingHotFloorBytes = criticalHostCommit ? 0ull : (16ull * 1024ull * 1024ull);
        const UINT64 trimmedTranslated = TrimIdleTranslatedAsyncStaging(stagingHotFloorBytes);
        if (trimmedTranslated > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedTranslated, std::memory_order_relaxed);
        }
        const UINT64 copyUploadFloor = criticalHostCommit ? 0ull : (8ull * 1024ull * 1024ull);
        const UINT64 copyReadbackFloor = criticalHostCommit ? 0ull : (512ull * 1024ull);
        const UINT64 trimmedCmdListPools =
            TrimIdleCmdListStagingPools(copyUploadFloor, copyReadbackFloor);
        if (trimmedCmdListPools > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedCmdListPools, std::memory_order_relaxed);
        }
        if (descriptors) {
            const UINT64 shadowFloor = criticalHostCommit ? 0ull : (16ull * 1024ull * 1024ull);
            const UINT64 trimmedShadows = descriptors->TrimUnalignedRawBufferShadows(shadowFloor);
            if (trimmedShadows > 0ull) {
                GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                    trimmedShadows, std::memory_order_relaxed);
            }
        }
        if (srvBacking && plan.shouldTrimIdleStaging) {
            const UINT64 liveStagingNow = budget->StagingBytes();
            const UINT64 curBufBytes = srvBacking->LiveUmaBufferBytes();
            UINT64 effectiveBufTarget = plan.targetStagingBufferBytes;
            if (criticalHostCommit && liveStagingNow >= 384ull * 1024ull * 1024ull) {
                effectiveBufTarget = 0ull;
            } else if (liveStagingNow >= pc_compat::ScarlettVramBudget::kStagingTrimThresholdBytes) {
                effectiveBufTarget = (std::min)(effectiveBufTarget, 16ull * 1024ull * 1024ull);
            }
            if (curBufBytes > effectiveBufTarget) {
                const UINT64 trimmedBuf = srvBacking->TrimUmaBuffersTo(effectiveBufTarget);
                if (trimmedBuf > 0ull) {
                    markRetiredPending();
                    GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                        trimmedBuf, std::memory_order_relaxed);
                }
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
            stats.liveSrvTexL1Bytes + stats.liveUmaL1Bytes + stats.liveInternalL1Bytes;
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

std::atomic<UINT64>& GlobalTargetedInvalidationGeneration() noexcept
{
    static std::atomic<UINT64> s_gen{1ull};
    return s_gen;
}

void QueryTargetedDirtyState(
    ID3D12Resource* tex,
    UINT64& outInvalidatedGen) noexcept
{
    outInvalidatedGen = 0ull;
    if (!tex) {
        return;
    }
    const auto& shard = GlobalTargetedDirtyTable().shards[TargetedDirtyShardIndex(tex)];
    const UINT64 evictedGen = shard.evictedUpToGen.load(std::memory_order_acquire);
    const UINT64 slotGen =
        GlobalTargetedSlotFilter()[TargetedSlotIndex(tex)].load(std::memory_order_acquire);
    if (slotGen == 0ull) {
        outInvalidatedGen = evictedGen;
        return;
    }
    std::shared_lock<std::shared_mutex> lock(shard.mutex);
    const auto it = shard.map.find(tex);
    if (it != shard.map.end()) {
        outInvalidatedGen = (std::max)(it->second.invalidatedGen, evictedGen);
    } else {
        outInvalidatedGen = evictedGen;
    }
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
    const auto bindlessStats = uma_internal::SnapshotBindlessLruStats();
    const auto dedupStats = uma_internal::SnapshotSubresourceDedupStats();
    constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
    char buf[1024]{};
    const int n = std::snprintf(
        buf, sizeof(buf),
        "[pc_compat][uma_material_telemetry] lazyMaterialized=%llu "
        "asyncDetileSubmitted=%llu asyncDetileCompleted=%llu "
        "asyncCopySubmitted=%llu asyncCopyCompleted=%llu "
        "deltaSubSkipped=%llu deltaSubUploaded=%llu deltaWholeSkipped=%llu deltaSkippedMB=%.1f "
        "smoothColdTrims=%llu smoothColdTrimEvictedMB=%.1f "
        "smoothStagingTrimMB=%.1f smoothRetiredDrainedMB=%.1f "
        "coldSlotEvicts=%llu coldSlotEvictedMB=%.1f lazyRemat=%llu "
        "coldSlotPurges=%llu coldSlotDirectRestores=%llu "
        "mipUpgradesOk=%llu reservedStreamRechecks=%llu\n",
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
        static_cast<unsigned long long>(bindlessStats.coldEvictions),
        static_cast<double>(bindlessStats.coldEvictedBytes) * kInvMiB,
        static_cast<unsigned long long>(bindlessStats.lazyRematerializations),
        static_cast<unsigned long long>(bindlessStats.directPurges),
        static_cast<unsigned long long>(bindlessStats.directRestores),
        static_cast<unsigned long long>(
            uma_internal::GlobalMipUpgradesOk().load(std::memory_order_relaxed) +
            pc_compat::srv_backing::g_umaInlineMipUpgradesOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(uma_internal::GlobalReservedStreamRechecks().load(std::memory_order_relaxed)));
    if (n > 0) {
        try {
            const size_t len = (std::min)(static_cast<size_t>(n), sizeof(buf) - 1u);
            out.append(buf, len);
        } catch (...) {
        }
    }
}

} // namespace cmdlist3d

void NotifyTargetedUmaTexturesInvalidated(std::span<ID3D12Resource* const> textures) noexcept
{
    if (textures.empty()) {
        return;
    }
    static std::atomic<UINT64> s_nextDirtyGen{2ull};
    const UINT64 dirtyGen = s_nextDirtyGen.fetch_add(1ull, std::memory_order_relaxed);
    bool anyValid = false;

    auto& dirtyTable = cmdlist3d::uma_internal::GlobalTargetedDirtyTable();
    auto& slotFilter = cmdlist3d::uma_internal::GlobalTargetedSlotFilter();
    for (ID3D12Resource* tex : textures) {
        if (!tex) {
            continue;
        }
        anyValid = true;
        auto& shard = dirtyTable.shards[cmdlist3d::uma_internal::TargetedDirtyShardIndex(tex)];
        {
            std::unique_lock<std::shared_mutex> lock(shard.mutex);
            cmdlist3d::uma_internal::EnsureTargetedDirtyCapacity(shard);
            try {
                shard.map[tex] = cmdlist3d::uma_internal::TargetedDirtyEntry{dirtyGen};
            } catch (...) {
                cmdlist3d::uma_internal::AtomicMaxU64Release(shard.evictedUpToGen, dirtyGen);
            }
        }
        cmdlist3d::uma_internal::AtomicMaxU64Release(
            slotFilter[cmdlist3d::uma_internal::TargetedSlotIndex(tex)], dirtyGen);
    }

    if (anyValid) {
        cmdlist3d::uma_internal::AtomicMaxU64Release(
            cmdlist3d::uma_internal::GlobalTargetedInvalidationGeneration(), dirtyGen);
    }
}

} // namespace pc_compat::d3d12_internal
