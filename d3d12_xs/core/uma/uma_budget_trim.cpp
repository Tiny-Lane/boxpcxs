#include "uma_budget_trim.h"
#include "uma_buffer_refresh.h"
#include "uma_texture_ahead.h"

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

class UmaTrueUsageAgeTracker final {
public:
    static constexpr size_t kSets = 32768u;
    static constexpr size_t kWays = 2u;

    static UmaTrueUsageAgeTracker& Instance() noexcept
    {
        static UmaTrueUsageAgeTracker tracker{};
        return tracker;
    }

    void NoteUsed(const ID3D12Resource* res, UINT64 frame) noexcept
    {
        if (!res || frame == 0ull) {
            return;
        }
        const UINT64 h = SplitMix64(reinterpret_cast<uintptr_t>(res));
        const size_t baseIdx = static_cast<size_t>(h & (kSets - 1u)) * kWays;
        const UINT64 tag = h >> 24u;
        const UINT64 frame24 = frame & 0xFFFFFFull;
        const UINT64 packed = (tag << 24u) | frame24;
        const UINT64 v0 = entries_[baseIdx].load(std::memory_order_relaxed);
        if (v0 == packed) {
            return;
        }
        const UINT64 v1 = entries_[baseIdx + 1u].load(std::memory_order_relaxed);
        if (v1 == packed) {
            return;
        }
        if ((v0 >> 24u) == tag || v0 == 0ull) {
            entries_[baseIdx].store(packed, std::memory_order_relaxed);
            return;
        }
        if ((v1 >> 24u) == tag || v1 == 0ull) {
            entries_[baseIdx + 1u].store(packed, std::memory_order_relaxed);
            return;
        }
        const UINT64 age0 = (frame24 - (v0 & 0xFFFFFFull)) & 0xFFFFFFull;
        const UINT64 age1 = (frame24 - (v1 & 0xFFFFFFull)) & 0xFFFFFFull;
        entries_[baseIdx + ((age0 >= age1) ? 0u : 1u)].store(packed, std::memory_order_relaxed);
    }

    bool IsWithinAge(
        const ID3D12Resource* res,
        UINT64 curFrame,
        UINT64 maxAgeFrames) const noexcept
    {
        if (!res || curFrame == 0ull) {
            return false;
        }
        const UINT64 h = SplitMix64(reinterpret_cast<uintptr_t>(res));
        const size_t baseIdx = static_cast<size_t>(h & (kSets - 1u)) * kWays;
        const UINT64 tag = h >> 24u;
        const UINT64 curFrame24 = curFrame & 0xFFFFFFull;
        for (size_t w = 0u; w < kWays; ++w) {
            const UINT64 val = entries_[baseIdx + w].load(std::memory_order_relaxed);
            if (val != 0ull && (val >> 24u) == tag) {
                const UINT64 age = (curFrame24 - (val & 0xFFFFFFull)) & 0xFFFFFFull;
                if (age <= maxAgeFrames) {
                    return true;
                }
            }
        }
        return false;
    }

    UINT64 QueryLastUsedFrame(
        const ID3D12Resource* res,
        UINT64 curFrameHint = 0ull) const noexcept
    {
        if (!res) {
            return 0ull;
        }
        const UINT64 h = SplitMix64(reinterpret_cast<uintptr_t>(res));
        const size_t baseIdx = static_cast<size_t>(h & (kSets - 1u)) * kWays;
        const UINT64 tag = h >> 24u;
        for (size_t w = 0u; w < kWays; ++w) {
            const UINT64 val = entries_[baseIdx + w].load(std::memory_order_relaxed);
            if (val != 0ull && (val >> 24u) == tag) {
                const UINT64 f24 = val & 0xFFFFFFull;
                if (curFrameHint != 0ull) {
                    const UINT64 age = (curFrameHint - f24) & 0xFFFFFFull;
                    return (curFrameHint >= age) ? (curFrameHint - age) : f24;
                }
                return f24;
            }
        }
        return 0ull;
    }

private:
    UmaTrueUsageAgeTracker() noexcept = default;
    std::array<std::atomic<UINT64>, kSets * kWays> entries_{};
};

// Lightweight sharded LRU frame-stamp tracker for bindless/SRV descriptor slots.
// Same-frame hits short-circuit via a lock-free atomic stamp table; cold slots
// evicted under >82% VRAM / non-local spill pressure are marked for safe lazy
// re-materialization on their next bindless access.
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

        if (resource != nullptr) {
            UmaTrueUsageAgeTracker::Instance().NoteUsed(resource, frame);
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
            DecrementAtomicU64Saturating(activeEvictedSlots_);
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

    bool IsEvictedForLazyRemat(UINT64 slotKey) const noexcept
    {
        if (slotKey == 0ull) {
            return false;
        }
        const auto& shard = shards_[ShardIndex(slotKey)];
        std::shared_lock<std::shared_mutex> slock(shard.mutex);
        const auto it = shard.map.find(slotKey);
        return (it != shard.map.end()) &&
               it->second.evictedForLazyRemat.load(std::memory_order_acquire);
    }

    void MarkSlotEvictedForLazyRemat(UINT64 slotKey) noexcept
    {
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
        if (!entry.evictedForLazyRemat.exchange(true, std::memory_order_acq_rel)) {
            ClearFastStamp(slotKey, entry.resource);
            activeEvictedSlots_.fetch_add(1ull, std::memory_order_relaxed);
            coldEvictions_.fetch_add(1ull, std::memory_order_relaxed);
            if (entry.estimatedBytes > 0ull) {
                coldEvictedBytes_.fetch_add(entry.estimatedBytes, std::memory_order_relaxed);
            }
        }
    }

    size_t MarkResourceEvictedForLazyRemat(const ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return 0u;
        }
        size_t marked = 0u;
        for (auto& shard : shards_) {
            bool shardHasMatch = false;
            {
                std::shared_lock<std::shared_mutex> slock(shard.mutex);
                for (const auto& kv : shard.map) {
                    if (kv.second.resource == resource &&
                        !kv.second.evictedForLazyRemat.load(std::memory_order_acquire)) {
                        shardHasMatch = true;
                        break;
                    }
                }
            }
            if (!shardHasMatch) {
                continue;
            }
            std::unique_lock<std::shared_mutex> ulock(shard.mutex);
            for (auto& kv : shard.map) {
                if (kv.second.resource == resource &&
                    !kv.second.evictedForLazyRemat.exchange(true, std::memory_order_acq_rel)) {
                    ClearFastStamp(kv.first, kv.second.resource);
                    activeEvictedSlots_.fetch_add(1ull, std::memory_order_relaxed);
                    coldEvictions_.fetch_add(1ull, std::memory_order_relaxed);
                    if (kv.second.estimatedBytes > 0ull) {
                        coldEvictedBytes_.fetch_add(kv.second.estimatedBytes, std::memory_order_relaxed);
                    }
                    ++marked;
                }
            }
        }
        return marked;
    }

    size_t EvictColdSlots(
        UINT64 curFrame,
        UINT64 minAgeFrames,
        UINT64 hotProtectFrames,
        size_t maxCandidates,
        std::vector<BindlessColdEvictionCandidate>* outEvicted) noexcept
    {
        if (curFrame == 0ull || maxCandidates == 0u) {
            return 0u;
        }
        if (trackedSlots_.load(std::memory_order_relaxed) == 0ull) {
            return 0u;
        }

        const auto& trueAge = UmaTrueUsageAgeTracker::Instance();
        std::vector<BindlessColdEvictionCandidate> candidates;
        try {
            candidates.reserve((std::min)(maxCandidates * 2u, size_t{512u}));
            for (const auto& shard : shards_) {
                std::shared_lock<std::shared_mutex> slock(shard.mutex);
                for (const auto& kv : shard.map) {
                    const auto& entry = kv.second;
                    if (entry.evictedForLazyRemat.load(std::memory_order_acquire)) {
                        continue;
                    }
                    const UINT64 lastFrame = entry.lastSampledFrame.load(std::memory_order_acquire);
                    if (lastFrame == 0ull || curFrame < lastFrame) {
                        continue;
                    }
                    const UINT64 age = curFrame - lastFrame;
                    if (age < minAgeFrames) {
                        continue;
                    }
                    if (entry.resource != nullptr &&
                        trueAge.IsWithinAge(entry.resource, curFrame, hotProtectFrames)) {
                        continue;
                    }
                    BindlessColdEvictionCandidate c{};
                    c.slotKey = kv.first;
                    c.resource = entry.resource;
                    c.estimatedBytes = entry.estimatedBytes;
                    c.lastSampledFrame = lastFrame;
                    c.ageFrames = age;
                    candidates.push_back(c);
                }
            }
        } catch (...) {
            return 0u;
        }

        if (candidates.empty()) {
            return 0u;
        }

        const UINT64 veryColdAge = (minAgeFrames > (UINT64_MAX / 2ull))
            ? minAgeFrames
            : (minAgeFrames * 2ull);
        const size_t keepCount = (std::min)(candidates.size(), maxCandidates);
        std::partial_sort(
            candidates.begin(),
            candidates.begin() + static_cast<std::ptrdiff_t>(keepCount),
            candidates.end(),
            [veryColdAge](
                const BindlessColdEvictionCandidate& a,
                const BindlessColdEvictionCandidate& b) noexcept {
                const bool aVeryCold = a.ageFrames >= veryColdAge;
                const bool bVeryCold = b.ageFrames >= veryColdAge;
                if (aVeryCold != bVeryCold) {
                    return aVeryCold;
                }
                if (a.estimatedBytes != b.estimatedBytes) {
                    return a.estimatedBytes > b.estimatedBytes;
                }
                return a.ageFrames > b.ageFrames;
            });
        candidates.resize(keepCount);

        size_t evictedCount = 0u;
        for (const auto& cand : candidates) {
            auto& shard = shards_[ShardIndex(cand.slotKey)];
            std::unique_lock<std::shared_mutex> ulock(shard.mutex);
            const auto it = shard.map.find(cand.slotKey);
            if (it == shard.map.end()) {
                continue;
            }
            auto& entry = it->second;
            if (entry.evictedForLazyRemat.load(std::memory_order_acquire)) {
                continue;
            }
            const UINT64 liveLast = entry.lastSampledFrame.load(std::memory_order_acquire);
            if (liveLast == 0ull || curFrame < liveLast || (curFrame - liveLast) < minAgeFrames) {
                continue;
            }
            if (entry.resource != nullptr &&
                trueAge.IsWithinAge(entry.resource, curFrame, hotProtectFrames)) {
                continue;
            }
            entry.evictedForLazyRemat.store(true, std::memory_order_release);
            ClearFastStamp(cand.slotKey, entry.resource);
            activeEvictedSlots_.fetch_add(1ull, std::memory_order_relaxed);
            coldEvictions_.fetch_add(1ull, std::memory_order_relaxed);
            if (entry.estimatedBytes > 0ull) {
                coldEvictedBytes_.fetch_add(entry.estimatedBytes, std::memory_order_relaxed);
            }
            ++evictedCount;
            if (outEvicted) {
                try {
                    BindlessColdEvictionCandidate actual = cand;
                    actual.resource = entry.resource;
                    actual.estimatedBytes = entry.estimatedBytes;
                    actual.lastSampledFrame = liveLast;
                    actual.ageFrames = curFrame - liveLast;
                    outEvicted->push_back(actual);
                } catch (...) {
                }
            }
        }
        return evictedCount;
    }

    BindlessSlotLruSnapshot SnapshotStats() const noexcept
    {
        BindlessSlotLruSnapshot snap{};
        snap.trackedSlots = trackedSlots_.load(std::memory_order_relaxed);
        snap.sampleHits = sampleHits_.load(std::memory_order_relaxed);
        snap.coldEvictions = coldEvictions_.load(std::memory_order_relaxed);
        snap.coldEvictedBytes = coldEvictedBytes_.load(std::memory_order_relaxed);
        snap.lazyRematerializations = lazyRematerializations_.load(std::memory_order_relaxed);
        snap.activeEvictedSlots = activeEvictedSlots_.load(std::memory_order_relaxed);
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
            if (oldestIt->second.evictedForLazyRemat.load(std::memory_order_relaxed)) {
                DecrementAtomicU64Saturating(activeEvictedSlots_);
            }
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
    std::atomic<UINT64> activeEvictedSlots_{0ull};
};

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
    UINT64 priorityGen = 0ull;
};

struct TargetedDirtyShard {
    mutable std::shared_mutex mutex;
    std::unordered_map<ID3D12Resource*, TargetedDirtyEntry> map;
    UINT64 evictedUpToGen = 0ull;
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
    UINT64 maxEvictedGen = shard.evictedUpToGen;
    for (auto it = shard.map.begin(); it != shard.map.end(); ) {
        if (it->second.priorityGen == 0ull) {
            if (it->second.invalidatedGen > maxEvictedGen) {
                maxEvictedGen = it->second.invalidatedGen;
            }
            it = shard.map.erase(it);
        } else {
            ++it;
        }
    }
    if (shard.map.size() >= TargetedDirtyTable::kMaxPerShard) {
        for (const auto& kv : shard.map) {
            if (kv.second.invalidatedGen > maxEvictedGen) {
                maxEvictedGen = kv.second.invalidatedGen;
            }
        }
        shard.map.clear();
    }
    shard.evictedUpToGen = maxEvictedGen;
}

inline bool IsInRotatingUpgradePhase(ID3D12Resource* tex, UINT64 curFrame) noexcept
{
    const uint64_t h = SplitMix64(reinterpret_cast<uintptr_t>(tex));
    return ((h + curFrame) % static_cast<uint64_t>(kUmaUpgradePhaseBuckets)) == 0ull;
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

void SyncDomainReservationLocked(
    pc_compat::ScarlettMemoryDomains& domains,
    std::optional<pc_compat::ScarlettMemoryDomains::Reservation>& slot,
    pc_compat::MemoryUse use,
    UINT64 targetBytes) noexcept
{
    slot.reset();
    if (targetBytes == 0ull) {
        return;
    }
    try {
        auto res = domains.TryReserve(use, targetBytes, 0ull, false);
        if (res.has_value()) {
            slot = std::move(res);
            return;
        }
        const auto snap = domains.Snapshot();
        const auto plan = domains.Plan(use, false);
        const size_t poolIdx = static_cast<size_t>(plan.primaryPool);
        if (poolIdx < snap.limits.size()) {
            const UINT64 hard = snap.limits[poolIdx].hardBytes;
            const UINT64 live = snap.pools[poolIdx].liveBytes;
            const UINT64 avail = (hard > live) ? (hard - live) : 0ull;
            const UINT64 clamped = (std::min)(targetBytes, avail);
            if (clamped > 0ull) {
                slot = domains.TryReserve(use, clamped, 0ull, false);
            }
        }
    } catch (...) {
    }
}

} // namespace

UmaUpgradeState::~UmaUpgradeState() noexcept
{
    if (aheadUploader) {
        aheadUploader->Shutdown();
    }
    if (asyncUploader) {
        asyncUploader->Shutdown();
    }
    {
        std::lock_guard<std::mutex> lock(memoryDomainsMutex);
        gpuPrivateReservation.reset();
        cpuPrivateReservation.reset();
        sharedUmaReservation.reset();
        memoryDomainsFast.store(nullptr, std::memory_order_release);
        memoryDomains.reset();
    }
    {
        std::lock_guard<std::mutex> lock(writeWatchMutex);
        writeWatchJournalFast.store(nullptr, std::memory_order_release);
        if (IsDllShutdownInProgress()) {
            // Avoid FreeLibrary(xmem.dll) inside DLL_PROCESS_DETACH loader lock.
            static_cast<void>(writeWatchJournal.release());
        } else {
            writeWatchJournal.reset();
        }
    }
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

double QpcTicksToMs(UINT64 ticks) noexcept
{
    static const double kMsPerTick = []() noexcept -> double {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            return 1000.0 / static_cast<double>(freq.QuadPart);
        }
        return 0.0;
    }();
    return static_cast<double>(ticks) * kMsPerTick;
}

UINT64 QpcTicksToUs(UINT64 ticks) noexcept
{
    static const UINT64 kFreq = []() noexcept -> UINT64 {
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            return static_cast<UINT64>(freq.QuadPart);
        }
        return 0ull;
    }();
    if (kFreq == 0ull || ticks == 0ull) {
        return 0ull;
    }
    if (ticks <= ((std::numeric_limits<UINT64>::max)() / 1000000ull)) {
        return (ticks * 1000000ull) / kFreq;
    }
    return static_cast<UINT64>((static_cast<double>(ticks) * 1000000.0) / static_cast<double>(kFreq));
}

UINT64 QueryXMemMappingGeneration() noexcept
{
    using GetMappingGenFn = UINT64(WINAPI*)();
    static std::atomic<GetMappingGenFn> s_fn{nullptr};
    static std::atomic<HMODULE> s_checkedModule{nullptr};

    GetMappingGenFn fn = s_fn.load(std::memory_order_acquire);
    if (!fn) {
        HMODULE hXmem = GetModuleHandleW(L"xmem.dll");
        if (hXmem && hXmem != s_checkedModule.load(std::memory_order_acquire)) {
            fn = reinterpret_cast<GetMappingGenFn>(
                GetProcAddress(hXmem, "XMemCompatGetMappingGeneration"));
            if (fn) {
                s_fn.store(fn, std::memory_order_release);
            }
            s_checkedModule.store(hXmem, std::memory_order_release);
        }
    }
    return fn ? fn() : 0ull;
}

void NoteTextureTrueUsed(const ID3D12Resource* res, UINT64 frame) noexcept
{
    UmaTrueUsageAgeTracker::Instance().NoteUsed(res, frame);
}

bool IsTextureTrueWithinAge(
    const ID3D12Resource* res,
    UINT64 curFrame,
    UINT64 maxAgeFrames) noexcept
{
    return UmaTrueUsageAgeTracker::Instance().IsWithinAge(res, curFrame, maxAgeFrames);
}

UINT64 QueryTextureLastUsedFrame(
    const ID3D12Resource* res,
    UINT64 curFrameHint) noexcept
{
    return UmaTrueUsageAgeTracker::Instance().QueryLastUsedFrame(res, curFrameHint);
}

void NoteBindlessSlotSampled(
    UINT64 slotKey,
    ID3D12Resource* resource,
    UINT64 frame,
    UINT64 estimatedBytes) noexcept
{
    BindlessLruFeedbackTracker::Instance().NoteSampled(slotKey, resource, frame, estimatedBytes);
}

bool IsBindlessSlotEvictedForLazyRemat(UINT64 slotKey) noexcept
{
    return BindlessLruFeedbackTracker::Instance().IsEvictedForLazyRemat(slotKey);
}

void MarkBindlessSlotEvictedForLazyRemat(UINT64 slotKey) noexcept
{
    BindlessLruFeedbackTracker::Instance().MarkSlotEvictedForLazyRemat(slotKey);
}

size_t MarkBindlessResourceEvictedForLazyRemat(const ID3D12Resource* resource) noexcept
{
    return BindlessLruFeedbackTracker::Instance().MarkResourceEvictedForLazyRemat(resource);
}

size_t EvictColdBindlessSlots(
    UINT64 curFrame,
    UINT64 minAgeFrames,
    UINT64 hotProtectFrames,
    size_t maxCandidates,
    std::vector<BindlessColdEvictionCandidate>* outEvicted) noexcept
{
    return BindlessLruFeedbackTracker::Instance().EvictColdSlots(
        curFrame, minAgeFrames, hotProtectFrames, maxCandidates, outEvicted);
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

void MaybeRunSmoothVramMaintenance(
    ScarlettCommandList* self,
    UmaUpgradeState* upgrades,
    UINT64 curFrameIndex) noexcept
{
    if (!self || !upgrades) {
        return;
    }
    if (curFrameIndex == 0ull) {
        RefreshUmaMemoryDomains(self, upgrades, curFrameIndex);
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

    const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance();
    const UINT64 stagingBeforePoll = budget ? budget->StagingBytes() : 0ull;
    PollAsyncAndAheadCompletions(upgrades, /*forcePoll=*/true);
    PollTranslatedAsyncUploads();
    RefreshUmaMemoryDomains(self, upgrades, curFrameIndex);
    if (budget) {
        const UINT64 stagingAfterPoll = budget->StagingBytes();
        if (stagingAfterPoll < stagingBeforePoll) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                stagingBeforePoll - stagingAfterPoll, std::memory_order_relaxed);
        }
    }

    constexpr UINT64 kDetilerRecycleDelayFrames = 6ull;
    bool hasRetiredDetilersOrAsync = false;
    {
        std::vector<std::shared_ptr<pc_compat::Rdna2DetileCs>> detilersToDrop;
        std::vector<std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader>> asyncToPoll;
        std::vector<std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader>> asyncToDrop;
        {
            std::lock_guard<std::mutex> lock(upgrades->smoothStagingMutex);
            if (!upgrades->retiredDetilers.empty()) {
                size_t writeIdx = 0u;
                for (size_t i = 0u; i < upgrades->retiredDetilers.size(); ++i) {
                    auto& entry = upgrades->retiredDetilers[i];
                    if (curFrameIndex >= entry.first + kDetilerRecycleDelayFrames) {
                        detilersToDrop.push_back(std::move(entry.second));
                    } else {
                        if (writeIdx != i) {
                            upgrades->retiredDetilers[writeIdx] = std::move(entry);
                        }
                        ++writeIdx;
                    }
                }
                upgrades->retiredDetilers.resize(writeIdx);
            }
            if (!upgrades->retiredAsyncUploaders.empty()) {
                for (const auto& entry : upgrades->retiredAsyncUploaders) {
                    if (entry.second) {
                        asyncToPoll.push_back(entry.second);
                    }
                }
            }
        }
        for (const auto& up : asyncToPoll) {
            (void)up->PollCompleted();
        }
        {
            std::lock_guard<std::mutex> lock(upgrades->smoothStagingMutex);
            if (!upgrades->retiredAsyncUploaders.empty()) {
                size_t writeIdx = 0u;
                for (size_t i = 0u; i < upgrades->retiredAsyncUploaders.size(); ++i) {
                    auto& entry = upgrades->retiredAsyncUploaders[i];
                    const bool readyToDrop =
                        !entry.second ||
                        (curFrameIndex >= entry.first + kDetilerRecycleDelayFrames &&
                         entry.second->GetCompletedFenceValue() >= entry.second->GetLastSubmittedFenceValue() &&
                         entry.second->PendingQueuedBatchCount() == 0u);
                    if (readyToDrop) {
                        asyncToDrop.push_back(std::move(entry.second));
                    } else {
                        if (writeIdx != i) {
                            upgrades->retiredAsyncUploaders[writeIdx] = std::move(entry);
                        }
                        ++writeIdx;
                    }
                }
                upgrades->retiredAsyncUploaders.resize(writeIdx);
            }
            hasRetiredDetilersOrAsync =
                !upgrades->retiredDetilers.empty() || !upgrades->retiredAsyncUploaders.empty();
        }
        if (!detilersToDrop.empty() || !asyncToDrop.empty()) {
            const UINT64 stagingBeforeDrop = budget ? budget->StagingBytes() : 0ull;
            detilersToDrop.clear();
            asyncToDrop.clear();
            if (budget) {
                const UINT64 stagingAfterDrop = budget->StagingBytes();
                if (stagingAfterDrop < stagingBeforeDrop) {
                    GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                        stagingBeforeDrop - stagingAfterDrop, std::memory_order_relaxed);
                }
            }
        }
    }

    if (!budget) {
        return;
    }
    const auto plan = budget->ComputeSmoothColdTrimPlan(false);
    const UINT64 retiredBefore = self->srvBacking ? self->srvBacking->RetiredTextureBytes() : 0ull;
    if (!plan.shouldTrimColdSrv &&
        !plan.shouldEvictColdBindlessSlots &&
        !plan.shouldTrimIdleStaging &&
        !plan.shouldDrainRetired &&
        retiredBefore == 0ull &&
        !upgrades->hasPendingRetiredDrain.load(std::memory_order_relaxed)) {
        return;
    }

    auto& recency = pc_compat::srv_backing::UmaTextureRecencyTracker::Instance();
    const auto& trueAge = UmaTrueUsageAgeTracker::Instance();
    recency.UpdateCurrentFrame(curFrameIndex);

    if (plan.shouldEvictColdBindlessSlots && plan.coldSlotTargetEvictCount > 0ull) {
        std::vector<BindlessColdEvictionCandidate> evictedColdSlots;
        const size_t coldEvicted = EvictColdBindlessSlots(
            curFrameIndex,
            plan.coldSlotMinAgeFrames,
            pc_compat::ScarlettVramBudget::kColdTrimHotProtectFrames,
            static_cast<size_t>(plan.coldSlotTargetEvictCount),
            &evictedColdSlots);
        if (coldEvicted > 0u) {
            UINT64 reclaimedSlotCount = 0ull;
            UINT64 reclaimedSlotBytes = 0ull;
            for (const auto& cand : evictedColdSlots) {
                ++reclaimedSlotCount;
                reclaimedSlotBytes += cand.estimatedBytes;
                ID3D12Resource* coldRes = cand.resource;
                if (!coldRes) {
                    continue;
                }
                bool inFlight = false;
                {
                    auto& shard = upgrades->uploadedL2[UploadedL2ShardIndex(coldRes)];
                    std::unique_lock<std::shared_mutex> ulock(shard.mutex);
                    if (const auto it = shard.map.find(coldRes); it != shard.map.end()) {
                        if (it->second.asyncInFlight) {
                            inFlight = true;
                        } else {
                            shard.map.erase(it);
                        }
                    }
                }
                if (!inFlight) {
                    if (self->descriptors) {
                        self->descriptors->ForgetMirroredResource(coldRes, /*allowComDeref=*/false);
                    }
                    if (self->activePassShared) {
                        self->activePassShared->PurgeResource(coldRes, /*allowComDeref=*/false);
                    }
                }
            }
            if (reclaimedSlotCount > 0ull) {
                budget->RecordColdSlotEvictions(reclaimedSlotCount, reclaimedSlotBytes);
                upgrades->lastSmoothEvictFrame.store(curFrameIndex, std::memory_order_release);
                upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
            }
        }
    }

    if (plan.shouldTrimColdSrv && self->srvBacking) {
        const UINT64 curLiveSrv = self->srvBacking->LiveUmaTextureBytes();
        if (curLiveSrv > plan.targetSrvTexBytes) {
            std::vector<ID3D12Resource*> hotAndInFlight;
            try {
                hotAndInFlight.reserve(256u);
            } catch (...) {
            }
            constexpr UINT64 kHotMaxAge =
                pc_compat::ScarlettVramBudget::kColdTrimHotProtectFrames;
            const bool highPressure =
                (plan.actualLocalPercent >= pc_compat::ScarlettVramBudget::kColdSlotEvictHighLocalPercent) ||
                (plan.pressurePercent >= pc_compat::ScarlettVramBudget::kColdSlotEvictHighLocalPercent) ||
                plan.nonLocalSpillActive;
            // Only stamp genuinely recent textures into UmaTextureRecencyTracker so cold
            // unreferenced textures (>32 frames at 82..87%, >8 frames under high/non-local
            // pressure) can actually be evicted by Pass 1 and lazily re-materialized later.
            const UINT64 warmProtectAge = highPressure ? kHotMaxAge : 32ull;
            for (const auto& shard : upgrades->uploadedL2) {
                std::shared_lock<std::shared_mutex> lock(shard.mutex);
                for (const auto& kv : shard.map) {
                    ID3D12Resource* tex = kv.first;
                    const auto& entry = kv.second;
                    if (!tex) {
                        continue;
                    }
                    const bool isInFlight = entry.asyncInFlight;
                    const bool isHot = isInFlight ||
                        trueAge.IsWithinAge(tex, curFrameIndex, kHotMaxAge) ||
                        (entry.lastUsedFrame != 0ull &&
                         curFrameIndex >= entry.lastUsedFrame &&
                         (curFrameIndex - entry.lastUsedFrame) <= kHotMaxAge);
                    if (isHot) {
                        try {
                            hotAndInFlight.push_back(tex);
                        } catch (...) {
                            recency.NoteTouched(tex, curFrameIndex);
                        }
                        continue;
                    }
                    if (!highPressure) {
                        const bool isWarm =
                            trueAge.IsWithinAge(tex, curFrameIndex, warmProtectAge) ||
                            (entry.lastUsedFrame != 0ull &&
                             curFrameIndex >= entry.lastUsedFrame &&
                             (curFrameIndex - entry.lastUsedFrame) <= warmProtectAge);
                        if (isWarm) {
                            recency.NoteTouched(tex, curFrameIndex);
                        }
                    }
                }
            }
            for (ID3D12Resource* tex : hotAndInFlight) {
                recency.NoteTouched(tex, curFrameIndex);
            }

            const UINT64 evicted = self->srvBacking->TrimUmaTexturesTo(plan.targetSrvTexBytes);
            if (evicted > 0ull) {
                upgrades->lastSmoothEvictFrame.store(curFrameIndex, std::memory_order_release);
                upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
                auto& matStats = GlobalUmaMaterialTelemetry();
                matStats.smoothColdTrims.fetch_add(1ull, std::memory_order_relaxed);
                matStats.smoothColdTrimEvictedBytes.fetch_add(evicted, std::memory_order_relaxed);
            }
        }
    }

    if (plan.shouldTrimIdleStaging) {
        if (auto* ahead = upgrades->aheadUploaderFast.load(std::memory_order_acquire)) {
            const UINT64 trimmedAhead = ahead->TrimIdleStaging();
            if (trimmedAhead > 0ull) {
                GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                    trimmedAhead, std::memory_order_relaxed);
            }
        }
        const UINT64 liveStagingNow = budget->StagingBytes();
        if (self->srvBacking) {
            const UINT64 curBufBytes = self->srvBacking->LiveUmaBufferBytes();
            UINT64 effectiveBufTarget = plan.targetStagingBufferBytes;
            if (liveStagingNow >= 384ull * 1024ull * 1024ull) {
                effectiveBufTarget = 0ull;
            } else if (liveStagingNow >= pc_compat::ScarlettVramBudget::kStagingTrimThresholdBytes) {
                effectiveBufTarget = (std::min)(effectiveBufTarget, 16ull * 1024ull * 1024ull);
            }
            if (curBufBytes > effectiveBufTarget) {
                const UINT64 trimmedBuf =
                    self->srvBacking->TrimUmaBuffersTo(effectiveBufTarget);
                if (trimmedBuf > 0ull) {
                    upgrades->lastSmoothEvictFrame.store(curFrameIndex, std::memory_order_release);
                    upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
                    GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                        trimmedBuf, std::memory_order_relaxed);
                }
            }
            upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
        }

        const UINT64 tightCap = budget->ComputeTightStagingPoolCapBytes();
        const UINT64 detilerTrimThreshold = (std::min)(
            pc_compat::ScarlettVramBudget::kStagingTrimThresholdBytes,
            (std::max)(tightCap * 2ull, pc_compat::ScarlettVramBudget::kUmaStagingTrimThresholdBytes));
        if (self->desktop && liveStagingNow >= detilerTrimThreshold && !hasRetiredDetilersOrAsync) {
            const UINT64 recycleCooldown =
                (liveStagingNow >= 384ull * 1024ull * 1024ull) ? 16ull : 60ull;
            ComPtr<ID3D12Device> dev;
            if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
                bool shouldRecycleDetiler = false;
                bool shouldRecycleAsync = false;
                {
                    std::lock_guard<std::mutex> lock(upgrades->smoothStagingMutex);
                    shouldRecycleDetiler =
                        (upgrades->lastDetilerRecycleFrame == 0ull ||
                         curFrameIndex >= upgrades->lastDetilerRecycleFrame + recycleCooldown);
                    shouldRecycleAsync =
                        (upgrades->lastAsyncRecycleFrame == 0ull ||
                         curFrameIndex >= upgrades->lastAsyncRecycleFrame + recycleCooldown);
                }
                if (shouldRecycleDetiler) {
                    std::shared_ptr<pc_compat::Rdna2DetileCs> oldDetiler;
                    bool needFreshDetiler = false;
                    {
                        std::lock_guard<std::mutex> detLock(upgrades->gpuDetilerMutex);
                        if (upgrades->gpuDetiler && upgrades->gpuDetiler->IsReady()) {
                            const auto dStats = upgrades->gpuDetiler->SnapshotStats();
                            needFreshDetiler = (dStats.uploadPoolMisses > 0ull || dStats.uavPoolMisses > 0ull);
                        }
                    }
                    if (needFreshDetiler) {
                        auto fresh = pc_compat::Rdna2DetileCs::Create(dev.Get());
                        if (fresh && fresh->IsReady()) {
                            std::lock_guard<std::mutex> detLock(upgrades->gpuDetilerMutex);
                            oldDetiler = std::move(upgrades->gpuDetiler);
                            upgrades->gpuDetiler = std::move(fresh);
                            upgrades->gpuDetilerFast.store(
                                upgrades->gpuDetiler.get(), std::memory_order_release);
                        }
                    }
                    if (oldDetiler) {
                        std::lock_guard<std::mutex> lock(upgrades->smoothStagingMutex);
                        upgrades->lastDetilerRecycleFrame = curFrameIndex;
                        try {
                            upgrades->retiredDetilers.emplace_back(curFrameIndex, std::move(oldDetiler));
                        } catch (...) {
                        }
                    }
                }
                if (shouldRecycleAsync) {
                    std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader> oldAsync;
                    bool needFreshAsync = false;
                    {
                        std::lock_guard<std::mutex> asyncLock(upgrades->asyncUploaderMutex);
                        if (upgrades->asyncUploader && upgrades->asyncUploader->IsReady() &&
                            upgrades->asyncUploader->GetCompletedFenceValue() >=
                                upgrades->asyncUploader->GetLastSubmittedFenceValue() &&
                            upgrades->asyncUploader->PendingQueuedBatchCount() == 0u) {
                            const auto aStats = upgrades->asyncUploader->SnapshotDetilerStats();
                            needFreshAsync = (aStats.uploadPoolMisses > 0ull || aStats.uavPoolMisses > 0ull);
                        }
                    }
                    if (needFreshAsync) {
                        pc_compat::Rdna2AsyncTextureUploader::Options opts{};
                        opts.preferredQueueType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
                        opts.allowDirectFallback = false;
                        opts.ringSize = 8u;
                        opts.queuePriority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
                        auto fresh = pc_compat::Rdna2AsyncTextureUploader::Create(dev.Get(), opts);
                        if (fresh && fresh->IsReady()) {
                            std::lock_guard<std::mutex> asyncLock(upgrades->asyncUploaderMutex);
                            if (upgrades->asyncUploader &&
                                upgrades->asyncUploader->GetCompletedFenceValue() >=
                                    upgrades->asyncUploader->GetLastSubmittedFenceValue() &&
                                upgrades->asyncUploader->PendingQueuedBatchCount() == 0u) {
                                oldAsync = std::move(upgrades->asyncUploader);
                                upgrades->asyncUploader = std::move(fresh);
                                upgrades->asyncUploaderFast.store(
                                    upgrades->asyncUploader.get(), std::memory_order_release);
                            }
                        }
                    }
                    if (oldAsync) {
                        std::lock_guard<std::mutex> lock(upgrades->smoothStagingMutex);
                        upgrades->lastAsyncRecycleFrame = curFrameIndex;
                        try {
                            upgrades->retiredAsyncUploaders.emplace_back(curFrameIndex, std::move(oldAsync));
                        } catch (...) {
                        }
                    }
                }
            }
        }
    }

    if (!self->srvBacking) {
        return;
    }
    const UINT64 retiredNow = self->srvBacking->RetiredTextureBytes();
    const bool needDrain =
        retiredNow > 0ull ||
        upgrades->hasPendingRetiredDrain.load(std::memory_order_acquire) ||
        plan.shouldDrainRetired;
    if (needDrain) {
        const UINT64 lastEvict = upgrades->lastSmoothEvictFrame.load(std::memory_order_acquire);
        constexpr UINT64 kNormalRetiredDrainDelayFrames = 4ull;
        constexpr UINT64 kLargeRetiredDrainDelayFrames = 3ull;
        constexpr UINT64 kLargeRetiredThresholdBytes = 128ull * 1024ull * 1024ull;
        const UINT64 delayFrames = (retiredNow >= kLargeRetiredThresholdBytes)
            ? kLargeRetiredDrainDelayFrames
            : kNormalRetiredDrainDelayFrames;
        if (lastEvict == 0ull) {
            upgrades->lastSmoothEvictFrame.store(curFrameIndex, std::memory_order_release);
            upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
        } else if (curFrameIndex >= lastEvict + delayFrames) {
            PollAsyncAndAheadCompletions(upgrades, /*forcePoll=*/true);
            const UINT64 drained = self->srvBacking->DrainRetiredResources();
            if (drained > 0ull) {
                GlobalUmaMaterialTelemetry().smoothRetiredDrainedBytes.fetch_add(
                    drained, std::memory_order_relaxed);
            }
            if (self->srvBacking->RetiredTextureBytes() == 0ull) {
                upgrades->hasPendingRetiredDrain.store(false, std::memory_order_release);
                upgrades->lastSmoothEvictFrame.store(0ull, std::memory_order_release);
            }
        }
    }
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
    PollAsyncAndAheadCompletions(upgrades, /*forcePoll=*/true);
    PollTranslatedAsyncUploads();
    const UINT64 stagingAfterPoll = budget->StagingBytes();
    if (stagingAfterPoll < stagingBeforePoll) {
        GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
            stagingBeforePoll - stagingAfterPoll, std::memory_order_relaxed);
    }

    const auto plan = budget->ComputeSmoothColdTrimPlan(false);
    const UINT64 retiredBefore = srvBacking ? srvBacking->RetiredTextureBytes() : 0ull;
    if (!plan.shouldTrimColdSrv &&
        !plan.shouldEvictColdBindlessSlots &&
        !plan.shouldTrimIdleStaging &&
        !plan.shouldDrainRetired &&
        retiredBefore == 0ull &&
        !upgrades->hasPendingRetiredDrain.load(std::memory_order_relaxed)) {
        return;
    }

    auto& recency = pc_compat::srv_backing::UmaTextureRecencyTracker::Instance();
    recency.UpdateCurrentFrame(curFrameIndex);

    const bool localHighPressure =
        (plan.actualLocalPercent >= pc_compat::ScarlettVramBudget::kColdSlotEvictLocalTriggerPercent) ||
        (plan.pressurePercent >= pc_compat::ScarlettVramBudget::kColdSlotEvictLocalTriggerPercent);
    // Pace gentle non-local-only trimming to at most once every 4 frames so cold caches
    // bleed down smoothly without inducing re-upload thrashing.
    constexpr UINT64 kGentleNonLocalTrimIntervalFrames = 4ull;
    const UINT64 lastEvictFrame = upgrades->lastSmoothEvictFrame.load(std::memory_order_acquire);
    const bool allowGentleEvictThisFrame =
        localHighPressure ||
        lastEvictFrame == 0ull ||
        (curFrameIndex >= lastEvictFrame + kGentleNonLocalTrimIntervalFrames);

    if (allowGentleEvictThisFrame &&
        plan.shouldEvictColdBindlessSlots &&
        plan.coldSlotTargetEvictCount > 0ull) {
        std::vector<BindlessColdEvictionCandidate> evictedColdSlots;
        const size_t coldEvicted = EvictColdBindlessSlots(
            curFrameIndex,
            plan.coldSlotMinAgeFrames,
            pc_compat::ScarlettVramBudget::kColdTrimHotProtectFrames,
            static_cast<size_t>(plan.coldSlotTargetEvictCount),
            &evictedColdSlots);
        if (coldEvicted > 0u) {
            UINT64 reclaimedSlotCount = 0ull;
            UINT64 reclaimedSlotBytes = 0ull;
            for (const auto& cand : evictedColdSlots) {
                ++reclaimedSlotCount;
                reclaimedSlotBytes += cand.estimatedBytes;
                ID3D12Resource* coldRes = cand.resource;
                if (!coldRes) {
                    continue;
                }
                bool inFlight = false;
                {
                    auto& shard = upgrades->uploadedL2[UploadedL2ShardIndex(coldRes)];
                    std::unique_lock<std::shared_mutex> ulock(shard.mutex);
                    if (const auto it = shard.map.find(coldRes); it != shard.map.end()) {
                        if (it->second.asyncInFlight) {
                            inFlight = true;
                        } else {
                            shard.map.erase(it);
                        }
                    }
                }
                if (!inFlight) {
                    if (descriptors) {
                        descriptors->ForgetMirroredResource(coldRes, /*allowComDeref=*/false);
                    }
                    if (activePassShared) {
                        activePassShared->PurgeResource(coldRes, /*allowComDeref=*/false);
                    }
                }
            }
            if (reclaimedSlotCount > 0ull) {
                budget->RecordColdSlotEvictions(reclaimedSlotCount, reclaimedSlotBytes);
                upgrades->lastSmoothEvictFrame.store(curFrameIndex, std::memory_order_release);
                upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
            }
        }
    }

    if (allowGentleEvictThisFrame && plan.shouldTrimColdSrv && srvBacking) {
        const UINT64 curLiveSrv = srvBacking->LiveUmaTextureBytes();
        if (curLiveSrv > plan.targetSrvTexBytes) {
            const UINT64 evicted = srvBacking->TrimUmaTexturesTo(plan.targetSrvTexBytes);
            if (evicted > 0ull) {
                upgrades->lastSmoothEvictFrame.store(curFrameIndex, std::memory_order_release);
                upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
                auto& matStats = GlobalUmaMaterialTelemetry();
                matStats.smoothColdTrims.fetch_add(1ull, std::memory_order_relaxed);
                matStats.smoothColdTrimEvictedBytes.fetch_add(evicted, std::memory_order_relaxed);
            }
        }
    }

    if (plan.shouldTrimIdleStaging || plan.nonLocalSpillActive) {
        const UINT64 trimmedTranslated = TrimIdleTranslatedAsyncStaging();
        if (trimmedTranslated > 0ull) {
            GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                trimmedTranslated, std::memory_order_relaxed);
        }
        if (auto* ahead = upgrades->aheadUploaderFast.load(std::memory_order_acquire)) {
            const UINT64 trimmedAhead = ahead->TrimIdleStaging();
            if (trimmedAhead > 0ull) {
                GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                    trimmedAhead, std::memory_order_relaxed);
            }
        }
        if (srvBacking && plan.shouldTrimIdleStaging) {
            const UINT64 liveStagingNow = budget->StagingBytes();
            const UINT64 curBufBytes = srvBacking->LiveUmaBufferBytes();
            UINT64 effectiveBufTarget = plan.targetStagingBufferBytes;
            if (liveStagingNow >= 384ull * 1024ull * 1024ull) {
                effectiveBufTarget = 0ull;
            } else if (liveStagingNow >= pc_compat::ScarlettVramBudget::kStagingTrimThresholdBytes) {
                effectiveBufTarget = (std::min)(effectiveBufTarget, 16ull * 1024ull * 1024ull);
            }
            if (curBufBytes > effectiveBufTarget) {
                const UINT64 trimmedBuf = srvBacking->TrimUmaBuffersTo(effectiveBufTarget);
                if (trimmedBuf > 0ull) {
                    upgrades->lastSmoothEvictFrame.store(curFrameIndex, std::memory_order_release);
                    upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
                    GlobalUmaMaterialTelemetry().smoothStagingTrimBytes.fetch_add(
                        trimmedBuf, std::memory_order_relaxed);
                }
            }
        }
    }

    if (srvBacking) {
        const UINT64 retiredNow = srvBacking->RetiredTextureBytes();
        const bool needDrain =
            retiredNow > 0ull ||
            upgrades->hasPendingRetiredDrain.load(std::memory_order_acquire) ||
            plan.shouldDrainRetired;
        if (needDrain) {
            const UINT64 lastEvict = upgrades->lastSmoothEvictFrame.load(std::memory_order_acquire);
            constexpr UINT64 kNormalRetiredDrainDelayFrames = 4ull;
            constexpr UINT64 kLargeRetiredDrainDelayFrames = 3ull;
            constexpr UINT64 kLargeRetiredThresholdBytes = 128ull * 1024ull * 1024ull;
            const UINT64 delayFrames = (retiredNow >= kLargeRetiredThresholdBytes)
                ? kLargeRetiredDrainDelayFrames
                : kNormalRetiredDrainDelayFrames;
            if (lastEvict == 0ull) {
                upgrades->lastSmoothEvictFrame.store(curFrameIndex, std::memory_order_release);
                upgrades->hasPendingRetiredDrain.store(true, std::memory_order_release);
            } else if (curFrameIndex >= lastEvict + delayFrames) {
                PollTranslatedAsyncUploads();
                const UINT64 drained = srvBacking->DrainRetiredResources();
                if (drained > 0ull) {
                    GlobalUmaMaterialTelemetry().smoothRetiredDrainedBytes.fetch_add(
                        drained, std::memory_order_relaxed);
                }
                if (srvBacking->RetiredTextureBytes() == 0ull) {
                    upgrades->hasPendingRetiredDrain.store(false, std::memory_order_release);
                    upgrades->lastSmoothEvictFrame.store(0ull, std::memory_order_release);
                }
            }
        }
    }
}

pc_compat::ScarlettMemoryDomains* GetOrInitMemoryDomains(
    UmaUpgradeState* state,
    ID3D12Device* device) noexcept
{
    if (!state || !device) {
        return nullptr;
    }
    if (auto* fast = state->memoryDomainsFast.load(std::memory_order_acquire)) {
        return fast;
    }
    if (state->memoryDomainsAttempted.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(state->memoryDomainsMutex);
    if (auto* fast = state->memoryDomainsFast.load(std::memory_order_relaxed)) {
        return fast;
    }
    if (state->memoryDomainsAttempted.load(std::memory_order_relaxed)) {
        return nullptr;
    }
    try {
        pc_compat::ScarlettMemoryDomains::Adapter adapter{};
        adapter.architecture = pc_compat::QueryMemoryArchitecture(device, 0u);
        const UINT64 hostRam = pc_compat::ScarlettVramBudget::QueryHostTotalPhysicalMemoryBytes();
        adapter.sharedBytes = hostRam;
        if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            const auto stats = budget->SnapshotStats();
            adapter.dedicatedBytes = stats.dedicatedBytes;
            if (stats.isUma) {
                adapter.architecture.uma = true;
                adapter.architecture.cacheCoherentUma = stats.isCacheCoherentUma;
            }
        }
        if (adapter.dedicatedBytes == 0ull && !adapter.architecture.uma) {
            constexpr UINT64 kFallbackMin = 2ull * 1024ull * 1024ull * 1024ull;
            constexpr UINT64 kFallbackDefault = 4ull * 1024ull * 1024ull * 1024ull;
            constexpr UINT64 kFallbackMax = 16ull * 1024ull * 1024ull * 1024ull;
            adapter.dedicatedBytes = (hostRam > 0ull)
                ? (std::clamp)(hostRam / 2ull, kFallbackMin, kFallbackMax)
                : kFallbackDefault;
        }
        adapter.query = nullptr;
        adapter.context = nullptr;
        auto created = std::make_unique<pc_compat::ScarlettMemoryDomains>(adapter);
        state->memoryDomains = std::move(created);
        state->memoryDomainsFast.store(state->memoryDomains.get(), std::memory_order_release);
    } catch (...) {
    }
    state->memoryDomainsAttempted.store(true, std::memory_order_release);
    return state->memoryDomainsFast.load(std::memory_order_acquire);
}

pc_compat::ScarlettMemoryDomains* GetOrInitMemoryDomainsFromList(
    UmaUpgradeState* state,
    ID3D12GraphicsCommandList* desktopList) noexcept
{
    if (!state || !desktopList) {
        return nullptr;
    }
    if (auto* fast = state->memoryDomainsFast.load(std::memory_order_acquire)) {
        return fast;
    }
    if (state->memoryDomainsAttempted.load(std::memory_order_acquire)) {
        return nullptr;
    }
    ComPtr<ID3D12Device> dev;
    if (SUCCEEDED(desktopList->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
        return GetOrInitMemoryDomains(state, dev.Get());
    }
    return nullptr;
}

void NoteUmaDomainAllocationHint(
    UmaUpgradeState* state,
    pc_compat::MemoryDomain domain,
    UINT64 liveBytes) noexcept
{
    if (!state) {
        return;
    }
    switch (domain) {
    case pc_compat::MemoryDomain::GpuPrivate:
        state->trackedGpuPrivateBytes.store(liveBytes, std::memory_order_relaxed);
        break;
    case pc_compat::MemoryDomain::CpuPrivate:
        state->trackedCpuPrivateBytes.store(liveBytes, std::memory_order_relaxed);
        break;
    case pc_compat::MemoryDomain::SharedUmaBridge:
        state->trackedSharedUmaBytes.store(liveBytes, std::memory_order_relaxed);
        break;
    default:
        break;
    }
}

void RefreshUmaMemoryDomains(
    ScarlettCommandList* self,
    UmaUpgradeState* upgrades,
    UINT64 curFrameIndex) noexcept
{
    if (!self || !upgrades) {
        return;
    }
    auto* domains = upgrades->memoryDomainsFast.load(std::memory_order_acquire);
    if (!domains && self->desktop) {
        domains = GetOrInitMemoryDomainsFromList(upgrades, self->desktop.Get());
    }
    if (!domains) {
        return;
    }
    UINT64 prevFrame = upgrades->lastMemoryDomainsRefreshFrame.load(std::memory_order_relaxed);
    if (prevFrame == curFrameIndex) {
        return;
    }
    if (!upgrades->lastMemoryDomainsRefreshFrame.compare_exchange_strong(
            prevFrame, curFrameIndex, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        return;
    }

    pc_compat::ScarlettMemorySample sample{};
    MEMORYSTATUSEX ram{};
    ram.dwLength = sizeof(ram);
    if (GlobalMemoryStatusEx(&ram) != 0) {
        sample.totalRamBytes = ram.ullTotalPhys;
        sample.availableRamBytes = ram.ullAvailPhys;
        sample.ramLoadPercent = ram.dwMemoryLoad;
    }

    UINT64 gpuPrivBytes = 0ull;
    UINT64 sharedUmaBytes = 0ull;
    if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
        const auto stats = budget->SnapshotStats();
        if (stats.dxgiLocalBudgetBytes > 0ull) {
            sample.local = pc_compat::VideoMemorySample{
                stats.dxgiLocalBudgetBytes, stats.dxgiLocalUsageBytes};
        }
        if (!stats.isUma && stats.dxgiNonLocalBudgetBytes > 0ull) {
            sample.nonLocal = pc_compat::VideoMemorySample{
                stats.dxgiNonLocalBudgetBytes, stats.dxgiNonLocalUsageBytes};
        }
        gpuPrivBytes = stats.liveSrvTexL1Bytes + stats.liveUmaL1Bytes + stats.liveInternalL1Bytes;
        sharedUmaBytes = stats.liveUmaL0Bytes + stats.liveStagingL0Bytes;
    }
    if (self->srvBacking) {
        const UINT64 srvLive = self->srvBacking->LiveUmaTextureBytes();
        if (srvLive > gpuPrivBytes) {
            gpuPrivBytes = srvLive;
        }
        const UINT64 bufLive = self->srvBacking->LiveUmaBufferBytes();
        if (bufLive > sharedUmaBytes) {
            sharedUmaBytes = bufLive;
        }
    }

    // Estimate CPU-private UMA metadata footprint from active sharded L2 entries + ahead tracker.
    size_t l2Entries = 0u;
    for (const auto& shard : upgrades->uploadedL2) {
        std::shared_lock<std::shared_mutex> slock(shard.mutex);
        l2Entries += shard.map.size();
    }
    UINT64 wwJournalBytes = 0ull;
    if (auto* ww = upgrades->writeWatchJournalFast.load(std::memory_order_acquire)) {
        wwJournalBytes = static_cast<UINT64>(ww->EstimatedMemoryBytes());
    }
    const UINT64 cpuPrivBytes =
        static_cast<UINT64>(l2Entries) *
            static_cast<UINT64>(sizeof(UmaUpgradeState::UploadedL2Entry) + 64u) +
        static_cast<UINT64>(UmaUpgradeState::kUploadedL2Shards) * 256ull +
        wwJournalBytes;

    upgrades->trackedGpuPrivateBytes.store(gpuPrivBytes, std::memory_order_relaxed);
    upgrades->trackedCpuPrivateBytes.store(cpuPrivBytes, std::memory_order_relaxed);
    upgrades->trackedSharedUmaBytes.store(sharedUmaBytes, std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(upgrades->memoryDomainsMutex);
    if (!upgrades->memoryDomains) {
        return;
    }
    upgrades->memoryDomains->UpdateSample(sample);
    SyncDomainReservationLocked(
        *upgrades->memoryDomains, upgrades->gpuPrivateReservation,
        pc_compat::MemoryUse::SrvTexture, gpuPrivBytes);
    SyncDomainReservationLocked(
        *upgrades->memoryDomains, upgrades->cpuPrivateReservation,
        pc_compat::MemoryUse::CpuMetadata, cpuPrivBytes);
    SyncDomainReservationLocked(
        *upgrades->memoryDomains, upgrades->sharedUmaReservation,
        pc_compat::MemoryUse::UploadRing, sharedUmaBytes);
}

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

    auto& registry = GlobalUmaUpgradeStateRegistry();
    std::lock_guard<std::mutex> regLock(registry.mutex);
    for (auto& [weakShared, state] : registry.states) {
        if (weakShared.expired()) {
            continue;
        }
        UINT64 gpuB = state.trackedGpuPrivateBytes.load(std::memory_order_relaxed);
        UINT64 cpuB = state.trackedCpuPrivateBytes.load(std::memory_order_relaxed);
        UINT64 sharedB = state.trackedSharedUmaBytes.load(std::memory_order_relaxed);
        if (cpuB == 0ull) {
            size_t l2Entries = 0u;
            for (const auto& shard : state.uploadedL2) {
                std::shared_lock<std::shared_mutex> slock(shard.mutex);
                l2Entries += shard.map.size();
            }
            UINT64 wwBytes = 0ull;
            if (auto* ww = state.writeWatchJournalFast.load(std::memory_order_acquire)) {
                wwBytes = static_cast<UINT64>(ww->EstimatedMemoryBytes());
            }
            if (l2Entries > 0u || wwBytes > 0ull) {
                cpuB =
                    static_cast<UINT64>(l2Entries) *
                        static_cast<UINT64>(sizeof(UmaUpgradeState::UploadedL2Entry) + 64u) +
                    static_cast<UINT64>(UmaUpgradeState::kUploadedL2Shards) * 256ull +
                    wwBytes;
            }
        }
        if (auto* domains = state.memoryDomainsFast.load(std::memory_order_acquire)) {
            summary.hasDomains = true;
            const auto snap = domains->Snapshot();
            const UINT64 dGpu = snap.domains[static_cast<size_t>(pc_compat::MemoryDomain::GpuPrivate)].liveBytes;
            const UINT64 dCpu = snap.domains[static_cast<size_t>(pc_compat::MemoryDomain::CpuPrivate)].liveBytes;
            const UINT64 dShd = snap.domains[static_cast<size_t>(pc_compat::MemoryDomain::SharedUmaBridge)].liveBytes;
            gpuB = (std::max)(gpuB, dGpu);
            cpuB = (std::max)(cpuB, dCpu);
            sharedB = (std::max)(sharedB, dShd);
            if (snap.pressure > summary.pressure) {
                summary.pressure = snap.pressure;
            }
        }
        summary.gpuPrivBytes += gpuB;
        summary.cpuPrivBytes += cpuB;
        summary.sharedUmaBytes += sharedB;
    }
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

pc_compat::ScarlettWriteWatchJournal* GetOrInitWriteWatchJournal(
    UmaUpgradeState* state) noexcept
{
    if (!state || !IsWriteWatchEnvEnabled()) {
        return nullptr;
    }
    if (auto* fast = state->writeWatchJournalFast.load(std::memory_order_acquire)) {
        return fast;
    }
    if (state->writeWatchAttempted.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(state->writeWatchMutex);
    if (auto* fast = state->writeWatchJournalFast.load(std::memory_order_relaxed)) {
        return fast;
    }
    if (state->writeWatchAttempted.load(std::memory_order_relaxed)) {
        return nullptr;
    }
    // Bind to the process-wide shared journal (non-owning fast pointer; unique_ptr stays null
    // so ~UmaUpgradeState never destroys the singleton) to prevent multiple journals from
    // stealing WRITE_WATCH_FLAG_RESET bits from each other.
    state->writeWatchJournalFast.store(
        &pc_compat::ScarlettWriteWatchJournal::SharedInstance(),
        std::memory_order_release);
    state->writeWatchAttempted.store(true, std::memory_order_release);
    return state->writeWatchJournalFast.load(std::memory_order_acquire);
}

bool SampleUmaWriteWatchEpoch(
    UmaUpgradeState* state,
    const void* cpuAddr,
    SIZE_T bytes,
    UINT64& outObservedEpoch) noexcept
{
    outObservedEpoch = 0ull;
    if (!state || !cpuAddr || bytes == 0u) {
        return false;
    }
    auto* journal = GetOrInitWriteWatchJournal(state);
    if (!journal) {
        return false;
    }
    static thread_local std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange> tlDirty;
    uint64_t observed = 0ull;
    if (!journal->QueryDirtySubPages(cpuAddr, static_cast<size_t>(bytes), 0ull, tlDirty, observed)) {
        return false;
    }
    if (tlDirty.capacity() > 512u) {
        std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange>().swap(tlDirty);
    }
    outObservedEpoch = observed;
    return true;
}

UmaWriteWatchQueryResult QueryUmaWriteWatchStatus(
    UmaUpgradeState* state,
    const void* cpuAddr,
    SIZE_T bytes,
    UINT64 prevEpoch,
    UINT64& outObservedEpoch) noexcept
{
    outObservedEpoch = prevEpoch;
    if (!state || !cpuAddr || bytes == 0u) {
        return UmaWriteWatchQueryResult::Unavailable;
    }
    auto* journal = GetOrInitWriteWatchJournal(state);
    if (!journal) {
        return UmaWriteWatchQueryResult::Unavailable;
    }
    static thread_local std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange> tlDirty;
    uint64_t observed = 0ull;
    if (!journal->QueryDirtySubPages(
            cpuAddr, static_cast<size_t>(bytes), prevEpoch, tlDirty, observed)) {
        return UmaWriteWatchQueryResult::Unavailable;
    }
    const bool unchanged = tlDirty.empty();
    UINT64 dirtyPages = 0ull;
    if (!unchanged) {
        for (const auto& range : tlDirty) {
            if (range.sizeBytes > 0u) {
                dirtyPages += (static_cast<UINT64>(range.sizeBytes) + 4095ull) >> 12u;
            }
        }
        if (dirtyPages == 0ull) {
            dirtyPages = 1ull;
        }
    }
    if (tlDirty.capacity() > 512u) {
        std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange>().swap(tlDirty);
    }
    outObservedEpoch = observed;
    auto& stats = GlobalUmaMaterialTelemetry();
    if (unchanged) {
        const UINT64 spanPages = (std::max)(1ull, (static_cast<UINT64>(bytes) + 4095ull) >> 12u);
        stats.writeWatchSkipped.fetch_add(spanPages, std::memory_order_relaxed);
        return UmaWriteWatchQueryResult::Unchanged;
    }
    stats.writeWatchDirty.fetch_add(dirtyPages, std::memory_order_relaxed);
    return UmaWriteWatchQueryResult::Dirty;
}

void UpdateUploadedL2WriteWatch(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 cpuBase,
    UINT64 bytes,
    UINT64 xmemMapGen,
    UINT64 observedEpoch) noexcept
{
    if (!state || !tex || cpuBase < 0x10000ull || bytes == 0ull) {
        return;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    const auto it = shard.map.find(tex);
    if (it != shard.map.end() && it->second.evictionEpoch == curEvictionEpoch) {
        it->second.writeWatchTracked = true;
        it->second.writeWatchCpuBase = cpuBase;
        it->second.writeWatchBytes = bytes;
        it->second.writeWatchXmemGen = xmemMapGen;
        it->second.writeWatchEpoch = observedEpoch;
    }
}

void ClearUploadedL2WriteWatch(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch) noexcept
{
    if (!state || !tex) {
        return;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    const auto it = shard.map.find(tex);
    if (it != shard.map.end() && it->second.evictionEpoch == curEvictionEpoch) {
        it->second.writeWatchTracked = false;
        it->second.writeWatchCpuBase = 0ull;
        it->second.writeWatchBytes = 0ull;
        it->second.writeWatchXmemGen = 0ull;
        it->second.writeWatchEpoch = 0ull;
    }
}

std::atomic<UINT64>& GlobalTargetedInvalidationGeneration() noexcept
{
    static std::atomic<UINT64> s_gen{1ull};
    return s_gen;
}

bool IsTlsEntryTargetedStale(
    ID3D12Resource* tex,
    UINT64 cachedTargetedGen,
    UINT64 curTargetedGen) noexcept
{
    if (!tex || cachedTargetedGen == curTargetedGen) {
        return false;
    }
    const UINT64 slotGen =
        GlobalTargetedSlotFilter()[TargetedSlotIndex(tex)].load(std::memory_order_acquire);
    if (slotGen <= cachedTargetedGen) {
        return false;
    }
    const auto& shard = GlobalTargetedDirtyTable().shards[TargetedDirtyShardIndex(tex)];
    std::shared_lock<std::shared_mutex> lock(shard.mutex);
    if (cachedTargetedGen < shard.evictedUpToGen) {
        return true;
    }
    const auto it = shard.map.find(tex);
    return it != shard.map.end() && it->second.invalidatedGen > cachedTargetedGen;
}

void QueryTargetedDirtyState(
    ID3D12Resource* tex,
    UINT64& outInvalidatedGen,
    UINT64& outPriorityGen) noexcept
{
    outInvalidatedGen = 0ull;
    outPriorityGen = 0ull;
    if (!tex) {
        return;
    }
    const UINT64 slotGen =
        GlobalTargetedSlotFilter()[TargetedSlotIndex(tex)].load(std::memory_order_acquire);
    if (slotGen == 0ull) {
        return;
    }
    const auto& shard = GlobalTargetedDirtyTable().shards[TargetedDirtyShardIndex(tex)];
    std::shared_lock<std::shared_mutex> lock(shard.mutex);
    const auto it = shard.map.find(tex);
    if (it != shard.map.end()) {
        outInvalidatedGen = it->second.invalidatedGen;
        outPriorityGen = it->second.priorityGen;
    }
}

void ConsumeTargetedPriority(ID3D12Resource* tex, UINT64 expectedPriorityGen) noexcept
{
    if (!tex || expectedPriorityGen == 0ull) {
        return;
    }
    auto& shard = GlobalTargetedDirtyTable().shards[TargetedDirtyShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    const auto it = shard.map.find(tex);
    if (it != shard.map.end() && it->second.priorityGen == expectedPriorityGen) {
        it->second.priorityGen = 0ull;
    }
}

bool HasProbeBudget(
    const std::atomic<UINT64>& packedBudget,
    UINT64 curFrame,
    UINT limit,
    bool rejectOlderFrame) noexcept
{
    const UINT64 v = packedBudget.load(std::memory_order_relaxed);
    const UINT64 maskedFrame = curFrame & 0x0000FFFFFFFFFFFFull;
    const UINT64 f = v >> 16u;
    const UINT c = static_cast<UINT>(v & 0xFFFFu);
    if (rejectOlderFrame && maskedFrame < f) {
        return false;
    }
    return (maskedFrame != f) || (c < limit);
}

bool TryConsumeProbeBudget(
    std::atomic<UINT64>& packedBudget,
    UINT64 curFrame,
    UINT limit,
    bool rejectOlderFrame) noexcept
{
    UINT64 cur = packedBudget.load(std::memory_order_relaxed);
    const UINT64 maskedFrame = curFrame & 0x0000FFFFFFFFFFFFull;
    for (;;) {
        const UINT64 f = cur >> 16u;
        const UINT c = static_cast<UINT>(cur & 0xFFFFu);
        if (rejectOlderFrame && maskedFrame < f) {
            return false;
        }
        UINT nextCount = 1u;
        if (maskedFrame == f) {
            if (c >= limit) {
                return false;
            }
            nextCount = c + 1u;
        }
        const UINT64 next = (maskedFrame << 16u) | static_cast<UINT64>(nextCount);
        if (packedBudget.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
}

void EnsureUploadedL2Capacity(
    UmaUpgradeState::UploadedL2Shard& shard,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch) noexcept
{
    if (shard.map.size() < UmaUpgradeState::kUploadedL2MaxPerShard ||
        shard.map.find(tex) != shard.map.end()) {
        return;
    }
    std::erase_if(shard.map, [curEvictionEpoch](const auto& kv) {
        return kv.second.evictionEpoch != curEvictionEpoch && !kv.second.asyncInFlight;
    });
    if (shard.map.size() >= UmaUpgradeState::kUploadedL2MaxPerShard) {
        std::erase_if(shard.map, [](const auto& kv) {
            return !kv.second.hasUploaded && !kv.second.asyncInFlight;
        });
    }
    if (shard.map.size() >= UmaUpgradeState::kUploadedL2MaxPerShard) {
        std::erase_if(shard.map, [](const auto& kv) {
            return !kv.second.asyncInFlight;
        });
    }
}

bool LookupUploadedL2Entry(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UmaUpgradeState::UploadedL2Entry& outEntry) noexcept
{
    outEntry = {};
    if (!state || !tex) {
        return false;
    }
    const auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::shared_lock<std::shared_mutex> lock(shard.mutex);
    const auto it = shard.map.find(tex);
    if (it == shard.map.end() ||
        (it->second.evictionEpoch != curEvictionEpoch && !it->second.asyncInFlight)) {
        return false;
    }
    outEntry = it->second;
    return true;
}

void StoreUploadedL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT mip,
    UINT count,
    UINT usableMipCount) noexcept
{
    if (!state || !tex || count == 0u) {
        return;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    EnsureUploadedL2Capacity(shard, tex, curEvictionEpoch);
    try {
        auto& entry = shard.map[tex];
        if (entry.evictionEpoch != curEvictionEpoch) {
            entry = UmaUpgradeState::UploadedL2Entry{};
            entry.evictionEpoch = curEvictionEpoch;
        }
        if (!entry.hasUploaded ||
            entry.count == 0u ||
            mip < entry.mip ||
            (mip == entry.mip && count > entry.count)) {
            entry.hasUploaded = true;
            entry.mip = mip;
            entry.count = count;
            if (usableMipCount > entry.usableMipCount) {
                entry.usableMipCount = usableMipCount;
            }
            entry.hasZeroRetry = false;
            entry.isNonUma = false;
            entry.tailFallbackPendingSameFrame = false;
            entry.tailFallbackFrameIndex = UINT64_MAX;
            entry.tailFallbackList = nullptr;
            entry.tailFallbackGeneration = 0ull;
            entry.budgetDeferFrameIndex = UINT64_MAX;
            entry.budgetDeferCount = 0u;
        }
    } catch (...) {}
}

void StoreNonUmaL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrameIndex) noexcept
{
    if (!state || !tex) {
        return;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    EnsureUploadedL2Capacity(shard, tex, curEvictionEpoch);
    try {
        auto& entry = shard.map[tex];
        if (entry.evictionEpoch != curEvictionEpoch) {
            entry = UmaUpgradeState::UploadedL2Entry{};
            entry.evictionEpoch = curEvictionEpoch;
        }
        if (!entry.hasUploaded && !entry.hasZeroRetry) {
            entry.isNonUma = true;
            entry.nonUmaFrameIndex = curFrameIndex;
            entry.budgetDeferFrameIndex = UINT64_MAX;
            entry.budgetDeferCount = 0u;
        }
    } catch (...) {}
}

void RecordNewTextureBudgetDeferred(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrameIndex) noexcept
{
    if (!state || !tex) {
        return;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    EnsureUploadedL2Capacity(shard, tex, curEvictionEpoch);
    try {
        auto& entry = shard.map[tex];
        if (entry.evictionEpoch != curEvictionEpoch) {
            entry = UmaUpgradeState::UploadedL2Entry{};
            entry.evictionEpoch = curEvictionEpoch;
        }
        if (!entry.hasUploaded && !entry.isNonUma && entry.budgetDeferFrameIndex != curFrameIndex) {
            entry.budgetDeferFrameIndex = curFrameIndex;
            if (entry.budgetDeferCount < 255u) {
                ++entry.budgetDeferCount;
            }
        }
    } catch (...) {}
}

bool TryClaimAsyncInFlightL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrameIndex) noexcept
{
    if (!state || !tex) {
        return false;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    EnsureUploadedL2Capacity(shard, tex, curEvictionEpoch);
    try {
        auto& entry = shard.map[tex];
        if (entry.evictionEpoch != curEvictionEpoch) {
            if (entry.asyncInFlight) {
                return false;
            }
            entry = UmaUpgradeState::UploadedL2Entry{};
            entry.evictionEpoch = curEvictionEpoch;
        }
        if (entry.hasUploaded || entry.asyncInFlight || entry.inlineUploadStarted) {
            return false;
        }
        entry.asyncInFlight = true;
        entry.asyncFenceValue = 0ull;
        entry.lastUsedFrame = curFrameIndex;
        return true;
    } catch (...) {
        return false;
    }
}

bool AllowInlineTextureUpload(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 evictionEpoch) noexcept
{
    if (!state || !tex) {
        return false;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock lock(shard.mutex);
    EnsureUploadedL2Capacity(shard, tex, evictionEpoch);
    try {
        auto& entry = shard.map[tex];
        if (entry.asyncInFlight) {
            return false;
        }
        if (entry.evictionEpoch != evictionEpoch) {
            entry = UmaUpgradeState::UploadedL2Entry{};
            entry.evictionEpoch = evictionEpoch;
        }
        // A competing deferred producer may discover this resource before the
        // Direct list submits. Once recording starts, it must use that path.
        entry.inlineUploadStarted = true;
        return true;
    } catch (...) {
        return false;
    }
}

void SetAsyncInFlightFenceL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 fenceValue) noexcept
{
    if (!state || !tex) {
        return;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    const auto it = shard.map.find(tex);
    if (it != shard.map.end() &&
        it->second.evictionEpoch == curEvictionEpoch &&
        it->second.asyncInFlight) {
        it->second.asyncFenceValue = fenceValue;
    }
}

void ClearAsyncInFlightL2(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 expectedEvictionEpoch) noexcept
{
    if (!state || !tex) {
        return;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    const auto it = shard.map.find(tex);
    if (it != shard.map.end() && it->second.asyncInFlight &&
        (expectedEvictionEpoch == 0ull || it->second.evictionEpoch == expectedEvictionEpoch)) {
        it->second.asyncInFlight = false;
        it->second.asyncFenceValue = 0ull;
    }
}

bool IsUploadByteBudgetExhausted(
    const UmaUpgradeState* state,
    UINT64 curFrameIndex,
    UINT64 maxUploadBytesPerFrame) noexcept
{
    if (!state || maxUploadBytesPerFrame == UINT64_MAX) {
        return false;
    }
    const UINT64 packed = state->packedUploadByteBudget.load(std::memory_order_acquire);
    const UINT64 frameTag = curFrameIndex & kUploadBudgetFrameTagMask;
    if ((packed >> kUploadBudgetFrameShift) != frameTag) {
        return false;
    }
    return (packed & kUploadBudgetBytesMask) >= maxUploadBytesPerFrame;
}

void RefundUploadByteBudget(
    UmaUpgradeState* state,
    UINT64 curFrameIndex,
    UINT64 refundBytes) noexcept
{
    if (!state || refundBytes == 0ull) {
        return;
    }
    const UINT64 frameTag = curFrameIndex & kUploadBudgetFrameTagMask;
    UINT64 cur = state->packedUploadByteBudget.load(std::memory_order_relaxed);
    for (;;) {
        if ((cur >> kUploadBudgetFrameShift) != frameTag) {
            return;
        }
        const UINT64 used = cur & kUploadBudgetBytesMask;
        const UINT64 nextUsed = (used > refundBytes) ? (used - refundBytes) : 0ull;
        const UINT64 next = (frameTag << kUploadBudgetFrameShift) | nextUsed;
        if (state->packedUploadByteBudget.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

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
    bool isLowerMipFill) noexcept
{
    outTrimStart = mipStart;
    outTrimCount = 0u;
    outTrimBytes = 0ull;
    const UINT maxCheck = (std::min)(mipCount, static_cast<UINT>(prefixLen));
    if (maxCheck == 0u || !prefixBytes || remainingBytes == 0ull) {
        return false;
    }

    if (isLowerMipFill) {
        for (UINT idx = maxCheck; idx > 0u; --idx) {
            if (prefixBytes[idx - 1u] <= remainingBytes) {
                outTrimStart = mipStart;
                outTrimCount = idx;
                outTrimBytes = prefixBytes[idx - 1u];
                return true;
            }
        }
        return false;
    }

    if (hasExisting) {
        for (UINT idx = maxCheck; idx > 0u; --idx) {
            if (prefixBytes[idx - 1u] <= remainingBytes &&
                (mipStart + idx) >= existingMip) {
                outTrimStart = mipStart;
                outTrimCount = idx;
                outTrimBytes = prefixBytes[idx - 1u];
                return true;
            }
        }
        if ((mipStart + maxCheck) >= existingMip && maxCheck > 1u) {
            const UINT64 totalCheckedBytes = prefixBytes[maxCheck - 1u];
            for (UINT offset = 1u; offset < maxCheck; ++offset) {
                const UINT64 tailBytes = totalCheckedBytes - prefixBytes[offset - 1u];
                if (tailBytes <= remainingBytes && (mipStart + offset) < existingMip) {
                    outTrimStart = mipStart + offset;
                    outTrimCount = maxCheck - offset;
                    outTrimBytes = tailBytes;
                    return true;
                }
            }
        }
        return false;
    }

    if (maxCheck == mipCount && prefixBytes[maxCheck - 1u] <= remainingBytes) {
        outTrimStart = mipStart;
        outTrimCount = maxCheck;
        outTrimBytes = prefixBytes[maxCheck - 1u];
        return true;
    }
    if (maxCheck == mipCount && maxCheck > 1u) {
        const UINT64 totalCheckedBytes = prefixBytes[maxCheck - 1u];
        for (UINT offset = 1u; offset < maxCheck; ++offset) {
            const UINT64 tailBytes = totalCheckedBytes - prefixBytes[offset - 1u];
            if (tailBytes <= remainingBytes) {
                outTrimStart = mipStart + offset;
                outTrimCount = maxCheck - offset;
                outTrimBytes = tailBytes;
                return true;
            }
        }
    }
    return false;
}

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
    bool& outWasBudgetTrimmed) noexcept
{
    outMipStart = mipStart;
    outMipCount = mipCount;
    outReservedBytes = 0ull;
    outWasBudgetTrimmed = false;
    if (!state || maxUploadBytesPerFrame == UINT64_MAX) {
        return true;
    }
    const UINT64 frameTag = curFrameIndex & kUploadBudgetFrameTagMask;
    UINT64 cur = state->packedUploadByteBudget.load(std::memory_order_relaxed);
    for (;;) {
        const UINT64 curTag = cur >> kUploadBudgetFrameShift;
        const UINT64 used = (curTag == frameTag) ? (cur & kUploadBudgetBytesMask) : 0ull;
        UINT chosenStart = mipStart;
        UINT chosenCount = mipCount;
        UINT64 chosenBytes = requestedBytes;
        bool trimmed = false;
        if (used > 0ull) {
            if (used >= maxUploadBytesPerFrame) {
                return false;
            }
            const UINT64 remaining = maxUploadBytesPerFrame - used;
            if (chosenBytes > remaining) {
                UINT trimStart = mipStart;
                UINT trimmedCount = 0u;
                UINT64 trimmedBytes = 0ull;
                if (!TrimMipRangeToBudget(
                        mipStart, mipCount, prefixBytes, prefixLen,
                        remaining, hasExisting, existingMip,
                        trimStart, trimmedCount, trimmedBytes, isLowerMipFill)) {
                    return false;
                }
                if (trimStart > mipStart || trimmedCount < mipCount) {
                    trimmed = true;
                }
                chosenStart = trimStart;
                chosenCount = trimmedCount;
                chosenBytes = trimmedBytes;
            }
        }
        const UINT64 nextUsed = (chosenBytes >= kUploadBudgetBytesMask - used)
            ? kUploadBudgetBytesMask
            : (used + chosenBytes);
        const UINT64 next = (frameTag << kUploadBudgetFrameShift) | nextUsed;
        if (state->packedUploadByteBudget.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            outMipStart = chosenStart;
            outMipCount = chosenCount;
            outReservedBytes = chosenBytes;
            outWasBudgetTrimmed = trimmed;
            return true;
        }
    }
}

UINT64 QueryUploadTimeBudgetUs(const UmaUpgradeState* state, UINT64 curFrameIndex) noexcept
{
    if (!state) {
        return 0ull;
    }
    const UINT64 packed = state->packedUploadTimeBudget.load(std::memory_order_acquire);
    const UINT64 frameTag = curFrameIndex & kUploadTimeBudgetFrameTagMask;
    if ((packed >> kUploadTimeBudgetFrameShift) != frameTag) {
        return 0ull;
    }
    return packed & kUploadTimeBudgetUsMask;
}

void AddUploadTimeBudgetUs(UmaUpgradeState* state, UINT64 curFrameIndex, UINT64 deltaUs) noexcept
{
    if (!state || deltaUs == 0ull) {
        return;
    }
    const UINT64 frameTag = curFrameIndex & kUploadTimeBudgetFrameTagMask;
    UINT64 cur = state->packedUploadTimeBudget.load(std::memory_order_relaxed);
    for (;;) {
        const UINT64 curTag = cur >> kUploadTimeBudgetFrameShift;
        const UINT64 used = (curTag == frameTag) ? (cur & kUploadTimeBudgetUsMask) : 0ull;
        const UINT64 nextUsed = (deltaUs >= kUploadTimeBudgetUsMask - used)
            ? kUploadTimeBudgetUsMask
            : (used + deltaUs);
        const UINT64 next = (frameTag << kUploadTimeBudgetFrameShift) | nextUsed;
        if (state->packedUploadTimeBudget.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

UINT64 AddUploadTimeBudgetSpanQpc(
    UmaUpgradeState* state,
    UINT64 curFrameIndex,
    UINT64 startQpc,
    UINT64 endQpc) noexcept
{
    if (!state || endQpc <= startQpc) {
        return 0ull;
    }
    UINT64 prevFrame = state->uploadTimeChargeFrame.load(std::memory_order_acquire);
    if (prevFrame != curFrameIndex) {
        if (state->uploadTimeChargeFrame.compare_exchange_strong(
                prevFrame, curFrameIndex, std::memory_order_acq_rel, std::memory_order_acquire)) {
            state->uploadTimeChargeEndQpc.store(0ull, std::memory_order_release);
        }
    }
    UINT64 prevEnd = state->uploadTimeChargeEndQpc.load(std::memory_order_acquire);
    UINT64 effectiveStart = startQpc;
    for (;;) {
        if (endQpc <= prevEnd) {
            return 0ull;
        }
        effectiveStart = (startQpc > prevEnd) ? startQpc : prevEnd;
        if (state->uploadTimeChargeEndQpc.compare_exchange_weak(
                prevEnd, endQpc, std::memory_order_acq_rel, std::memory_order_acquire)) {
            break;
        }
    }
    const UINT64 deltaUs = (endQpc > effectiveStart)
        ? QpcTicksToUs(endQpc - effectiveStart) : 0ull;
    AddUploadTimeBudgetUs(state, curFrameIndex, deltaUs);
    return deltaUs;
}

bool IsTailMipBudgetExhausted(
    const UmaUpgradeState* upgrades,
    UINT64 curFrameIndex,
    bool prioritizeCutout) noexcept
{
    if (!upgrades) {
        return false;
    }
    const UINT maxUploads = prioritizeCutout
        ? kReservedTailMipCutoutMaxUploadsPerFrame
        : kReservedTailMipMaxUploadsPerFrame;
    const UINT64 maxBytes = prioritizeCutout
        ? kReservedTailMipCutoutMaxBytesPerFrame
        : kReservedTailMipMaxBytesPerFrame;
    const UINT64 frameTag = curFrameIndex & kTailBudgetFrameTagMask;
    const UINT64 cur = upgrades->packedTailMipBudget.load(std::memory_order_acquire);
    if ((cur >> kTailBudgetFrameShift) != frameTag) {
        return false;
    }
    const UINT uploadsUsed = static_cast<UINT>((cur >> kTailBudgetCountShift) & kTailBudgetCountMask);
    const UINT64 bytesUsed = cur & kTailBudgetBytesMask;
    return (uploadsUsed >= maxUploads) || (bytesUsed >= maxBytes);
}

bool TryReserveTailMipBudget(
    UmaUpgradeState* upgrades,
    UINT64 curFrameIndex,
    UINT64 tailBytes,
    bool prioritizeCutout) noexcept
{
    if (!upgrades || tailBytes == 0ull || tailBytes > kReservedTailMipMaxSingleBytes) {
        return false;
    }
    const UINT maxUploads = prioritizeCutout
        ? kReservedTailMipCutoutMaxUploadsPerFrame
        : kReservedTailMipMaxUploadsPerFrame;
    const UINT64 maxBytes = prioritizeCutout
        ? kReservedTailMipCutoutMaxBytesPerFrame
        : kReservedTailMipMaxBytesPerFrame;
    const UINT64 frameTag = curFrameIndex & kTailBudgetFrameTagMask;
    UINT64 cur = upgrades->packedTailMipBudget.load(std::memory_order_relaxed);
    for (;;) {
        const UINT64 curTag = cur >> kTailBudgetFrameShift;
        const UINT uploadsUsed = (curTag == frameTag)
            ? static_cast<UINT>((cur >> kTailBudgetCountShift) & kTailBudgetCountMask)
            : 0u;
        const UINT64 bytesUsed = (curTag == frameTag)
            ? (cur & kTailBudgetBytesMask)
            : 0ull;
        if (uploadsUsed >= maxUploads ||
            bytesUsed >= maxBytes ||
            tailBytes > maxBytes - bytesUsed) {
            return false;
        }
        const UINT64 nextUploads = static_cast<UINT64>(uploadsUsed + 1u);
        const UINT64 nextBytes = bytesUsed + tailBytes;
        const UINT64 next =
            (frameTag << kTailBudgetFrameShift) |
            (nextUploads << kTailBudgetCountShift) |
            (nextBytes & kTailBudgetBytesMask);
        if (upgrades->packedTailMipBudget.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
}

void RefundTailMipBudget(
    UmaUpgradeState* upgrades,
    UINT64 curFrameIndex,
    UINT64 tailBytes,
    bool refundUploadCount) noexcept
{
    if (!upgrades) {
        return;
    }
    const UINT64 frameTag = curFrameIndex & kTailBudgetFrameTagMask;
    UINT64 cur = upgrades->packedTailMipBudget.load(std::memory_order_relaxed);
    for (;;) {
        if ((cur >> kTailBudgetFrameShift) != frameTag) {
            return;
        }
        const UINT uploadsUsed = static_cast<UINT>((cur >> kTailBudgetCountShift) & kTailBudgetCountMask);
        const UINT64 bytesUsed = cur & kTailBudgetBytesMask;
        const UINT64 nextUploads = (refundUploadCount && uploadsUsed > 0u)
            ? static_cast<UINT64>(uploadsUsed - 1u)
            : static_cast<UINT64>(uploadsUsed);
        const UINT64 nextBytes = (bytesUsed > tailBytes) ? (bytesUsed - tailBytes) : 0ull;
        const UINT64 next =
            (frameTag << kTailBudgetFrameShift) |
            (nextUploads << kTailBudgetCountShift) |
            (nextBytes & kTailBudgetBytesMask);
        if (upgrades->packedTailMipBudget.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

UINT64 ComputeUpgradeRetryDelay(UINT existingMip, UINT8 shift, bool inTargetedGrace) noexcept
{
    if (inTargetedGrace || existingMip >= 3u) {
        if (shift <= 1u) {
            return 1ull;
        }
        if (shift == 2u) {
            return 2ull;
        }
        return (std::min)(kUmaUpgradeRetryMaxFrames, UINT64{1} << (shift - 1u));
    }
    return (std::min)(kUmaUpgradeRetryMaxFrames, UINT64{2} << shift);
}

UpgradeProbeLane SelectUpgradeProbeLane(
    const UmaUpgradeState* state,
    ID3D12Resource* tex,
    const UmaUpgradeState::UploadedL2Entry* entry,
    UINT64 curFrame,
    UINT64 curEvictionEpoch,
    UINT64 curXmemMapGen,
    UINT minAllowedMip,
    bool isTargetedDirty) noexcept
{
    if (!state || !tex) {
        return UpgradeProbeLane::None;
    }
    const bool minMipDecreased =
        entry && (entry->hasUpgradeRetry || entry->hasUploaded) &&
        (minAllowedMip < entry->upgradeMinAllowedMip);
    const bool evictionMismatch =
        entry && (entry->evictionEpoch != curEvictionEpoch);
    const bool budgetDeferredDue =
        entry && entry->upgradeBudgetDeferred && (curFrame >= entry->upgradeRetryFrame);
    if (isTargetedDirty || minMipDecreased || evictionMismatch || budgetDeferredDue) {
        if (HasProbeBudget(
                state->upgradePriorityProbeBudget, curFrame, kUmaUpgradePriorityProbesPerFrame, true)) {
            return UpgradeProbeLane::Priority;
        }
        return UpgradeProbeLane::None;
    }
    const bool neverProbed = !entry || !entry->hasUpgradeRetry;
    const bool cooldownExpired = entry && (curFrame >= entry->upgradeRetryFrame);
    const bool xmemGenAdvanced = entry && (entry->upgradeXmemGen != curXmemMapGen);
    if (!neverProbed && !cooldownExpired && !xmemGenAdvanced) {
        return UpgradeProbeLane::None;
    }
    if (IsInRotatingUpgradePhase(tex, curFrame) &&
        HasProbeBudget(
            state->upgradeRotatingProbeBudget, curFrame, kUmaUpgradeRotatingProbesPerFrame, true)) {
        return UpgradeProbeLane::Rotating;
    }
    if (HasProbeBudget(
            state->upgradeProbeBudget, curFrame, kUmaUpgradeGeneralProbesPerFrame, true)) {
        return UpgradeProbeLane::General;
    }
    return UpgradeProbeLane::None;
}

bool TryConsumeUpgradeProbeLane(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UpgradeProbeLane preferredLane,
    UINT64 curFrame) noexcept
{
    if (!state || !tex || preferredLane == UpgradeProbeLane::None) {
        return false;
    }
    if (preferredLane == UpgradeProbeLane::Priority) {
        return TryConsumeProbeBudget(
            state->upgradePriorityProbeBudget, curFrame, kUmaUpgradePriorityProbesPerFrame, true);
    }
    if (preferredLane == UpgradeProbeLane::Rotating) {
        if (TryConsumeProbeBudget(
                state->upgradeRotatingProbeBudget, curFrame, kUmaUpgradeRotatingProbesPerFrame, true)) {
            return true;
        }
        return TryConsumeProbeBudget(
            state->upgradeProbeBudget, curFrame, kUmaUpgradeGeneralProbesPerFrame, true);
    }
    return TryConsumeProbeBudget(
        state->upgradeProbeBudget, curFrame, kUmaUpgradeGeneralProbesPerFrame, true);
}

void RecordUpgradeBudgetDeferred(
    UmaUpgradeState* state,
    ID3D12Resource* tex,
    UINT64 curEvictionEpoch,
    UINT64 curFrame,
    UINT64 curXmemMapGen,
    UINT existingMip,
    UINT existingCount,
    UINT minAllowedMip,
    UINT usableMipCount) noexcept
{
    if (!state || !tex) {
        return;
    }
    auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    EnsureUploadedL2Capacity(shard, tex, curEvictionEpoch);
    try {
        auto& entry = shard.map[tex];
        if (entry.evictionEpoch != curEvictionEpoch) {
            entry = UmaUpgradeState::UploadedL2Entry{};
            entry.evictionEpoch = curEvictionEpoch;
            entry.hasUploaded = (existingCount > 0u);
            entry.mip = existingMip;
            entry.count = existingCount;
            entry.usableMipCount = usableMipCount;
        } else if (usableMipCount > entry.usableMipCount) {
            entry.usableMipCount = usableMipCount;
        }
        const UINT effUsable = entry.usableMipCount ? entry.usableMipCount : usableMipCount;
        if (entry.hasUploaded &&
            (entry.mip > minAllowedMip ||
             UmaUpgradeState::IsMissingLowerMips(entry.mip, entry.count, effUsable))) {
            entry.hasUpgradeRetry = true;
            entry.upgradeRetryFrame = curFrame + 1ull;
            entry.upgradeXmemGen = curXmemMapGen;
            entry.upgradeMinAllowedMip = minAllowedMip;
            entry.upgradeShift = 0u;
            entry.upgradeBudgetDeferred = true;
        }
    } catch (...) {}
}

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
    UINT usableMipCount) noexcept
{
    if (state && tex) {
        auto& shard = state->uploadedL2[UploadedL2ShardIndex(tex)];
        std::unique_lock<std::shared_mutex> lock(shard.mutex);
        if (requireReservedMatch) {
            if (const auto it = shard.map.find(tex);
                it != shard.map.end() &&
                it->second.evictionEpoch == curEvictionEpoch &&
                it->second.hasUpgradeRetry &&
                it->second.upgradeXmemGen == curXmemMapGen &&
                it->second.upgradeRetryFrame == curFrame + 1ull &&
                it->second.upgradeMinAllowedMip == minAllowedMip) {
                bool inGrace = false;
                UINT8 effectiveShift = upgradeFailShift;
                if (targetedPriorityGen != 0ull) {
                    it->second.targetedGraceProbes = 2u;
                    effectiveShift = 0u;
                    inGrace = true;
                } else if (it->second.targetedGraceProbes > 0u) {
                    --it->second.targetedGraceProbes;
                    effectiveShift = (it->second.targetedGraceProbes == 0u) ? 2u : 1u;
                    inGrace = true;
                }
                const UINT64 delay = ComputeUpgradeRetryDelay(existingMip, effectiveShift, inGrace);
                it->second.upgradeShift = effectiveShift;
                it->second.upgradeRetryFrame = curFrame + delay;
                it->second.upgradeBudgetDeferred = false;
                if (usableMipCount > it->second.usableMipCount) {
                    it->second.usableMipCount = usableMipCount;
                }
            }
        } else {
            EnsureUploadedL2Capacity(shard, tex, curEvictionEpoch);
            try {
                auto& entry = shard.map[tex];
                if (entry.evictionEpoch != curEvictionEpoch) {
                    entry = UmaUpgradeState::UploadedL2Entry{};
                    entry.evictionEpoch = curEvictionEpoch;
                    entry.hasUploaded = (existingCount > 0u);
                    entry.mip = existingMip;
                    entry.count = existingCount;
                    entry.usableMipCount = usableMipCount;
                } else if (usableMipCount > entry.usableMipCount) {
                    entry.usableMipCount = usableMipCount;
                }
                const UINT effUsable = entry.usableMipCount ? entry.usableMipCount : usableMipCount;
                if (entry.hasUploaded &&
                    (entry.mip > minAllowedMip ||
                     UmaUpgradeState::IsMissingLowerMips(entry.mip, entry.count, effUsable))) {
                    bool inGrace = false;
                    UINT8 effectiveShift = upgradeFailShift;
                    if (targetedPriorityGen != 0ull) {
                        entry.targetedGraceProbes = 2u;
                        effectiveShift = 0u;
                        inGrace = true;
                    } else if (entry.targetedGraceProbes > 0u) {
                        --entry.targetedGraceProbes;
                        effectiveShift = (entry.targetedGraceProbes == 0u) ? 2u : 1u;
                        inGrace = true;
                    }
                    const UINT64 delay = ComputeUpgradeRetryDelay(existingMip, effectiveShift, inGrace);
                    entry.hasUpgradeRetry = true;
                    entry.upgradeShift = effectiveShift;
                    entry.upgradeRetryFrame = curFrame + delay;
                    entry.upgradeXmemGen = curXmemMapGen;
                    entry.upgradeMinAllowedMip = minAllowedMip;
                    entry.upgradeBudgetDeferred = false;
                }
            } catch (...) {}
        }
    }
    ConsumeTargetedPriority(tex, targetedPriorityGen);
}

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
    bool isTailFallback,
    const ScarlettCommandList* tailFallbackList,
    UINT64 tailFallbackFrameIndex,
    bool cutoutProbeDeferred) noexcept
{
    L2PublishResult res{};
    res.span = PublishedMipSpan{m, uploadedCount};
    if (upgrades && shared) {
        auto& shard = upgrades->uploadedL2[UploadedL2ShardIndex(tex)];
        std::unique_lock<std::shared_mutex> lock(shard.mutex);
        if (shared->umaEvictionEpoch.load(std::memory_order_acquire) == curEvictionEpoch) {
            EnsureUploadedL2Capacity(shard, tex, curEvictionEpoch);
            try {
                auto& entry = shard.map[tex];
                if (entry.evictionEpoch != curEvictionEpoch) {
                    entry = UmaUpgradeState::UploadedL2Entry{};
                    entry.evictionEpoch = curEvictionEpoch;
                }
                const bool prevHadUploaded = entry.hasUploaded && entry.count > 0u;
                const UINT prevMip = prevHadUploaded ? entry.mip : UINT_MAX;
                const UINT prevCount = prevHadUploaded ? entry.count : 0u;
                const bool prevWasTailPending = entry.tailFallbackPendingSameFrame;
                const UINT prevUpgradeMinAllowedMip = entry.upgradeMinAllowedMip;

                bool canMerge = false;
                UINT mergedMip = m;
                UINT mergedCount = uploadedCount;
                if (!prevHadUploaded) {
                    canMerge = true;
                } else if (m <= prevMip) {
                    canMerge = true;
                    mergedMip = m;
                    if (m == prevMip) {
                        mergedCount = (std::max)(uploadedCount, prevCount);
                    } else if (m + uploadedCount >= prevMip) {
                        const UINT spanFromPrev = (prevMip - m) + prevCount;
                        mergedCount = (std::min)(
                            usableMipCount - m, (std::max)(uploadedCount, spanFromPrev));
                    }
                } else if (m <= prevMip + prevCount) {
                    const UINT mergedEnd = (std::min)(
                        usableMipCount, (std::max)(prevMip + prevCount, m + uploadedCount));
                    if (mergedEnd > prevMip + prevCount || (!isTailFallback && prevWasTailPending)) {
                        canMerge = true;
                        mergedMip = prevMip;
                        mergedCount = mergedEnd - prevMip;
                    }
                }

                if (canMerge) {
                    entry.hasUploaded = true;
                    entry.mip = mergedMip;
                    entry.count = mergedCount;
                    entry.usableMipCount = usableMipCount;
                    entry.asyncInFlight = false;
                    entry.asyncFenceValue = 0ull;
                    entry.writeWatchTracked = false;
                    entry.writeWatchCpuBase = 0ull;
                    entry.writeWatchBytes = 0ull;
                    entry.writeWatchXmemGen = 0ull;
                    entry.writeWatchEpoch = 0ull;
                    entry.hasZeroRetry = false;
                    entry.isNonUma = false;
                    entry.budgetDeferFrameIndex = UINT64_MAX;
                    entry.budgetDeferCount = 0u;
                    entry.upgradeXmemGen = curXmemMapGen;
                    entry.upgradeMinAllowedMip = minAllowedMip;
                    if (shared) {
                        const UINT64 fIdx = shared->frameIndex.load(std::memory_order_relaxed);
                        if (fIdx > entry.lastUsedFrame) {
                            entry.lastUsedFrame = fIdx;
                        }
                    }
                    if (!cutoutProbeDeferred) {
                        entry.cutoutProbeDeferred = false;
                    } else if (!prevHadUploaded) {
                        entry.cutoutProbeDeferred = true;
                    }
                    if (isTailFallback) {
                        if (!prevHadUploaded || prevWasTailPending) {
                            entry.tailFallbackPendingSameFrame = true;
                            entry.tailFallbackFrameIndex = tailFallbackFrameIndex;
                            entry.tailFallbackList = tailFallbackList;
                            entry.tailFallbackGeneration =
                                tailFallbackList ? tailFallbackList->recordingGeneration : 0ull;
                            res.recordedTailFallbackOnly = true;
                        }
                    } else {
                        entry.tailFallbackPendingSameFrame = false;
                        entry.tailFallbackFrameIndex = UINT64_MAX;
                        entry.tailFallbackList = nullptr;
                        entry.tailFallbackGeneration = 0ull;
                    }
                    const bool missingLowerMips =
                        UmaUpgradeState::IsMissingLowerMips(mergedMip, mergedCount, usableMipCount);
                    if (mergedMip > minAllowedMip || missingLowerMips) {
                        if (wasBudgetTrimmed) {
                            entry.hasUpgradeRetry = true;
                            entry.upgradeRetryFrame = curFrame + 1ull;
                            entry.upgradeShift = 0u;
                            entry.upgradeBudgetDeferred = true;
                            if (isTargetedDirty) {
                                entry.targetedGraceProbes = 2u;
                            }
                        } else {
                            entry.upgradeBudgetDeferred = false;
                            const bool madeProgress =
                                (prevMip == UINT_MAX) ||
                                (mergedMip < prevMip) ||
                                (mergedMip == prevMip && mergedCount > prevCount);
                            UINT8 nextShift = 0u;
                            if (!madeProgress &&
                                !isTargetedDirty &&
                                entry.hasUpgradeRetry &&
                                minAllowedMip >= prevUpgradeMinAllowedMip) {
                                nextShift = (std::min)(
                                    static_cast<UINT8>(entry.upgradeShift + 1u), static_cast<UINT8>(5u));
                            }
                            if (isTargetedDirty) {
                                entry.targetedGraceProbes = 2u;
                            }
                            const UINT64 delay = ComputeUpgradeRetryDelay(mergedMip, nextShift, isTargetedDirty);
                            entry.hasUpgradeRetry = true;
                            entry.upgradeRetryFrame = curFrame + delay;
                            entry.upgradeShift = nextShift;
                        }
                    } else {
                        entry.upgradeBudgetDeferred = false;
                        entry.hasUpgradeRetry = false;
                        entry.upgradeShift = 0u;
                        entry.targetedGraceProbes = 0u;
                    }
                    res.span = PublishedMipSpan{mergedMip, mergedCount};
                    res.shouldMirrorShared = true;
                } else if (prevHadUploaded) {
                    if (!cutoutProbeDeferred) {
                        entry.cutoutProbeDeferred = false;
                    }
                    res.span = PublishedMipSpan{prevMip, prevCount};
                }
            } catch (...) {}
        }
    } else if (shared) {
        res.shouldMirrorShared = true;
    }
    ConsumeTargetedPriority(tex, targetedPriorityGen);
    return res;
}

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
    bool* outIsNewZeroMiss) noexcept
{
    outNextZeroRetryFrame = curFrame + 1ull;
    if (outIsNewZeroMiss) {
        *outIsNewZeroMiss = true;
    }
    if (!upgrades || !shared || !tex) {
        return (shared != nullptr && tex != nullptr);
    }
    auto& shard = upgrades->uploadedL2[UploadedL2ShardIndex(tex)];
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    if (shared->umaEvictionEpoch.load(std::memory_order_acquire) != curEvictionEpoch) {
        return false;
    }
    EnsureUploadedL2Capacity(shard, tex, curEvictionEpoch);
    try {
        auto& entry = shard.map[tex];
        if (entry.evictionEpoch != curEvictionEpoch) {
            entry = UmaUpgradeState::UploadedL2Entry{};
            entry.evictionEpoch = curEvictionEpoch;
        }
        if (!entry.hasUploaded) {
            const bool alreadyRecordedThisEpoch =
                entry.hasZeroRetry &&
                (curXmemMapGen == entry.zeroRetryXmemGen) &&
                !isTargetedDirty;
            const bool sameFrameRace =
                (entry.lastZeroMissFrame == curFrame) && !isTargetedDirty;
            if (outIsNewZeroMiss) {
                *outIsNewZeroMiss = (!alreadyRecordedThisEpoch && !sameFrameRace);
            }
            if (sameFrameRace && entry.hasZeroRetry) {
                outNextZeroRetryFrame = entry.zeroRetryFrame;
                return false;
            }
            UINT8 shift = 0u;
            UINT64 delay = 1ull;
            UINT8 nextZeroTailMisses = entry.zeroTailMissCount;
            if (isTargetedDirty) {
                entry.targetedGraceProbes = 2u;
                shift = 0u;
                delay = 1ull;
                nextZeroTailMisses = 0u;
            } else if (entry.hasZeroRetry && curXmemMapGen == entry.zeroRetryXmemGen) {
                if (entry.targetedGraceProbes > 0u) {
                    --entry.targetedGraceProbes;
                    shift = (entry.targetedGraceProbes == 0u) ? 1u : 0u;
                    delay = (shift == 0u) ? 1ull : 2ull;
                } else {
                    shift = (std::min)(
                        static_cast<UINT8>(entry.zeroRetryShift + 1u), static_cast<UINT8>(4u));
                    delay = (std::min)(kUmaZeroRetryMaxFrames, UINT64{1} << shift);
                }
                if (sawZeroTailRejection && nextZeroTailMisses < 255u) {
                    ++nextZeroTailMisses;
                }
            } else {
                nextZeroTailMisses = sawZeroTailRejection ? 1u : 0u;
            }
            outNextZeroRetryFrame = curFrame + delay;
            entry.hasZeroRetry = true;
            entry.zeroRetryFrame = outNextZeroRetryFrame;
            entry.zeroRetryEpoch = curCombinedEpoch;
            entry.zeroRetryXmemGen = curXmemMapGen;
            entry.lastZeroMissFrame = curFrame;
            entry.zeroTailMissCount = nextZeroTailMisses;
            entry.zeroRetryShift = shift;
            entry.isNonUma = false;
            entry.budgetDeferFrameIndex = UINT64_MAX;
            entry.budgetDeferCount = 0u;
            return true;
        }
        if (outIsNewZeroMiss) {
            *outIsNewZeroMiss = false;
        }
    } catch (...) {}
    return false;
}

void MirrorPublishedBatchToShared(
    ActivePassSharedState* shared,
    UmaUpgradeState* upgrades,
    UINT64 curEvictionEpoch,
    UINT64 curCombinedEpoch,
    std::span<SharedMirrorItem> items,
    std::span<const ZeroRetryMirrorItem> zeroRetries) noexcept
{
    if (!shared || (items.empty() && zeroRetries.empty())) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (shared->umaEvictionEpoch.load(std::memory_order_acquire) == curEvictionEpoch) {
            for (auto& item : items) {
                item.finalSpan = item.published;
                if (!item.tex) {
                    continue;
                }
                const auto publishedIt = shared->gbufferUmaUploadedMip.find(item.tex);
                if (publishedIt == shared->gbufferUmaUploadedMip.end()) {
                    shared->gbufferUmaUploadedMip[item.tex] = item.finalSpan.mip;
                    shared->gbufferUmaUploadedCount[item.tex] = item.finalSpan.count;
                    shared->gbufferUmaUploadedEpoch[item.tex] = curCombinedEpoch;
                    shared->gbufferUmaVaRanges[item.tex] =
                        std::make_pair(item.umaBaseAddress, item.umaBackingBytes);
                    shared->gbufferUmaZeroRetryFrame.erase(item.tex);
                } else {
                    const UINT prevMip = publishedIt->second;
                    UINT prevCount = 0u;
                    if (const auto cntIt = shared->gbufferUmaUploadedCount.find(item.tex);
                        cntIt != shared->gbufferUmaUploadedCount.end()) {
                        prevCount = cntIt->second;
                    }
                    UINT mirrorMip = item.finalSpan.mip;
                    UINT mirrorCount = item.finalSpan.count;
                    bool writeShared = false;
                    if (item.finalSpan.mip <= prevMip) {
                        writeShared = true;
                        if (prevCount > 0u) {
                            if (item.finalSpan.mip == prevMip) {
                                mirrorCount = (std::max)(mirrorCount, prevCount);
                            } else if (item.finalSpan.mip + mirrorCount >= prevMip) {
                                const UINT spanFromPrev = (prevMip - item.finalSpan.mip) + prevCount;
                                mirrorCount = (std::min)(
                                    item.usableMipCount - item.finalSpan.mip,
                                    (std::max)(mirrorCount, spanFromPrev));
                            }
                        }
                    } else if (prevCount > 0u && item.finalSpan.mip <= prevMip + prevCount) {
                        const UINT mergedEnd = (std::min)(
                            item.usableMipCount,
                            (std::max)(prevMip + prevCount, item.finalSpan.mip + mirrorCount));
                        if (mergedEnd > prevMip + prevCount) {
                            writeShared = true;
                            mirrorMip = prevMip;
                            mirrorCount = mergedEnd - prevMip;
                        }
                    }
                    if (writeShared) {
                        shared->gbufferUmaUploadedMip[item.tex] = mirrorMip;
                        shared->gbufferUmaUploadedCount[item.tex] = mirrorCount;
                        shared->gbufferUmaUploadedEpoch[item.tex] = curCombinedEpoch;
                        shared->gbufferUmaVaRanges[item.tex] =
                            std::make_pair(item.umaBaseAddress, item.umaBackingBytes);
                        shared->gbufferUmaZeroRetryFrame.erase(item.tex);
                        item.finalSpan = PublishedMipSpan{mirrorMip, mirrorCount};
                    }
                }
            }
            for (const auto& zr : zeroRetries) {
                if (!zr.tex) {
                    continue;
                }
                if (shared->gbufferUmaUploadedMip.find(zr.tex) == shared->gbufferUmaUploadedMip.end()) {
                    shared->gbufferUmaZeroRetryFrame[zr.tex] = zr.nextZeroRetryFrame;
                    shared->gbufferUmaUploadedEpoch[zr.tex] = curCombinedEpoch;
                }
            }
        } else {
            for (auto& item : items) {
                item.finalSpan = item.published;
            }
        }
    }
    for (const auto& item : items) {
        if (item.tex && !item.recordedTailFallbackOnly &&
            (item.finalSpan.mip < item.published.mip ||
             (item.finalSpan.mip == item.published.mip && item.finalSpan.count > item.published.count))) {
            StoreUploadedL2(
                upgrades, item.tex, curEvictionEpoch,
                item.finalSpan.mip, item.finalSpan.count, item.usableMipCount);
        }
    }
}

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
    bool isTailFallback,
    const ScarlettCommandList* tailFallbackList,
    UINT64 tailFallbackFrameIndex,
    bool cutoutProbeDeferred) noexcept
{
    const L2PublishResult l2Res = PublishUploadedTextureToL2Only(
        shared, upgrades, tex, curEvictionEpoch, curFrame, curXmemMapGen,
        m, uploadedCount, usableMipCount, minAllowedMip,
        isTargetedDirty, targetedPriorityGen, wasBudgetTrimmed,
        isTailFallback, tailFallbackList, tailFallbackFrameIndex, cutoutProbeDeferred);
    if (!l2Res.shouldMirrorShared || !shared) {
        return l2Res.span;
    }
    SharedMirrorItem item{};
    item.tex = tex;
    item.umaBaseAddress = umaBaseAddress;
    item.umaBackingBytes = umaBackingBytes;
    item.usableMipCount = usableMipCount;
    item.published = l2Res.span;
    item.finalSpan = l2Res.span;
    item.recordedTailFallbackOnly = l2Res.recordedTailFallbackOnly;
    MirrorPublishedBatchToShared(
        shared, upgrades, curEvictionEpoch, curCombinedEpoch, std::span<SharedMirrorItem>(&item, 1u));
    return item.finalSpan;
}

bool TryProbeCutoutAlphaBudgeted(
    UmaUpgradeState* /*upgrades*/,
    UINT64 /*curFrame*/,
    bool /*isWarmupFrame*/,
    ID3D12Resource* /*tex*/,
    const D3D12_RESOURCE_DESC& /*texDesc*/,
    const pc_compat::ScarlettTextureLayout& /*texLayout*/,
    DXGI_FORMAT /*scarlettFmt*/,
    UINT64 /*syntheticBase*/,
    UINT /*firstUploadedMip*/,
    UINT /*uploadedCount*/,
    UINT64 /*curEpoch*/,
    bool& outProbed) noexcept
{
    outProbed = true;
    return false;
}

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
    UINT& outFormat) noexcept
{
    outHasCutout = false;
    if (!self || (!self->resourceRegistry && !self->srvBacking) || !upgrades || !tex || uploadedCount == 0u) {
        return false;
    }
    const UINT64 first3d = upgrades->first3dFrameIndex.load(std::memory_order_relaxed);
    const bool isWarmupFrame =
        (first3d != UINT64_MAX) &&
        (curFrameIndex >= first3d) &&
        (curFrameIndex < first3d + static_cast<UINT64>(kWarmup3dFrameCount));
    const UINT maxProbes = isWarmupFrame ? kWarmupMaxCutoutProbesPerFrame : kMaxCutoutProbesPerFrame;
    if (!HasProbeBudget(upgrades->cutoutProbeBudget, curFrame, maxProbes, false)) {
        return false;
    }
    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry umaSource{};
    const bool hasUmaSource = TryResolveUmaSourceMeta(self, tex, umaSource);
    if (!hasUmaSource ||
        umaSource.backingBytes == 0ull ||
        umaSource.backingBytes > pc_compat::kMaxSingleUploadBytes) {
        return false;
    }
    const D3D12_RESOURCE_DESC texDesc =
        (umaSource.desc.Dimension != D3D12_RESOURCE_DIMENSION_UNKNOWN && umaSource.desc.Width > 0ull)
            ? umaSource.desc
            : tex->GetDesc();
    outWidth = texDesc.Width;
    outHeight = texDesc.Height;
    outFormat = static_cast<UINT>(texDesc.Format);
    const auto clearDeferredFlag = [&]() noexcept {
        auto& shard = upgrades->uploadedL2[UploadedL2ShardIndex(tex)];
        std::unique_lock<std::shared_mutex> lock(shard.mutex);
        const auto it = shard.map.find(tex);
        if (it != shard.map.end() && it->second.evictionEpoch == curEvictionEpoch) {
            it->second.cutoutProbeDeferred = false;
        }
    };
    if (!CanFormatHaveCutoutAlpha(umaSource.scarlettDesc.Format, texDesc.Format)) {
        clearDeferredFlag();
        return true;
    }
    pc_compat::ScarlettTextureLayout texLayout{};
    if (pc_compat::ComputeScarlettTextureLayout(umaSource.scarlettDesc, texLayout) != S_OK ||
        uploadedMip >= texLayout.mipLevels) {
        clearDeferredFlag();
        return true;
    }
    const UINT64 mOff = static_cast<UINT64>(texLayout.mips[uploadedMip].offsetBytes);
    const UINT64 mBytes = static_cast<UINT64>(
        texLayout.volume ? texLayout.mips[uploadedMip].sizeBytes : texLayout.mips[uploadedMip].slice2DSizeBytes);
    UINT64 mipCpuAddr = 0ull;
    if (mBytes == 0ull || mOff > umaSource.backingBytes || mBytes > umaSource.backingBytes - mOff ||
        !ResolveReadableUmaMipRange(umaSource.baseAddress + mOff, static_cast<SIZE_T>(mBytes), mipCpuAddr) ||
        mipCpuAddr < mOff || mipCpuAddr - mOff < 0x10000ull) {
        return false;
    }
    const UINT64 syntheticBase = mipCpuAddr - mOff;
    bool probed = false;
    outHasCutout = TryProbeCutoutAlphaBudgeted(
        upgrades, curFrame, isWarmupFrame,
        tex, texDesc, texLayout, umaSource.scarlettDesc.Format,
        syntheticBase, uploadedMip, uploadedCount, curEvictionEpoch, probed);
    if (probed) {
        clearDeferredFlag();
    }
    return probed;
}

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
    bool isWarmupFrame) noexcept
{
    (void)isWarmupFrame;
    outMip = 0u;
    outPublishedCount = 0u;
    outHasCutout = false;
    const bool allowStartMipCutoutFallback =
        probeCutoutAlpha &&
        CanFormatHaveCutoutAlpha(texDesc.Format, umaSource.scarlettDesc.Format);
    if (!self || !self->desktop || !self->umaUploader || !upgrades || !tex ||
        usableMipCount == 0u ||
        (!allowStartMipCutoutFallback && usableMipCount <= startMip + 1u)) {
        return false;
    }
    UmaUpgradeState::UploadedL2Entry existingL2{};
    if (LookupUploadedL2Entry(upgrades, tex, curEvictionEpoch, existingL2) &&
        existingL2.hasUploaded && existingL2.count > 0u) {
        if (!UmaUpgradeState::IsTailFallbackPendingForOtherList(existingL2, self, curFrameIndex)) {
            (void)probeCutoutAlpha;
            (void)wantCutoutAlpha;
            outMip = existingL2.mip;
            outPublishedCount = existingL2.count;
            outHasCutout = false;
            return true;
        }
        return false;
    }
    const UINT minFallbackMip = allowStartMipCutoutFallback ? startMip : (startMip + 1u);
    if (minFallbackMip >= usableMipCount) {
        return false;
    }
    for (UINT rev = usableMipCount; rev > minFallbackMip; --rev) {
        const UINT anchorMip = rev - 1u;
        const UINT64 anchorBytesEst = ComputeUmaMipAllSlicesBytes(texLayout, anchorMip);
        if (anchorBytesEst == 0ull || anchorBytesEst > kReservedTailMipMaxSingleBytes) {
            continue;
        }
        UINT64 syntheticBase = 0ull;
        UINT64 anchorBytes = 0ull;
        bool hasNonZero = false;
        bool dummyZeroTail = false;
        if (!ProbeUmaMipAcrossAllSlices(
                umaSource, texLayout, anchorMip, /*isLargeMip0=*/false, /*allowZeroTail=*/true,
                /*requireExistingSyntheticBase=*/false, syntheticBase, anchorBytes, hasNonZero, dummyZeroTail) ||
            !hasNonZero || anchorBytes > kReservedTailMipMaxSingleBytes) {
            continue;
        }
        std::array<UINT64, std::tuple_size_v<decltype(texLayout.mips)>> mipBytesTable{};
        if (anchorMip < mipBytesTable.size()) {
            mipBytesTable[anchorMip] = anchorBytes;
        }
        UINT tailStart = anchorMip;
        UINT64 totalBytes = anchorBytes;
        for (UINT k = anchorMip; k > minFallbackMip; --k) {
            const UINT cand = k - 1u;
            const UINT64 candBytesEst = ComputeUmaMipAllSlicesBytes(texLayout, cand);
            if (candBytesEst == 0ull || candBytesEst > kReservedTailMipMaxSingleBytes - totalBytes) {
                break;
            }
            UINT64 candBytes = 0ull;
            bool candNonZero = false;
            if (!ProbeUmaMipAcrossAllSlices(
                    umaSource, texLayout, cand, /*isLargeMip0=*/false, /*allowZeroTail=*/true,
                    /*requireExistingSyntheticBase=*/true, syntheticBase, candBytes, candNonZero, dummyZeroTail) ||
                !candNonZero) {
                break;
            }
            if (cand < mipBytesTable.size()) {
                mipBytesTable[cand] = candBytes;
            }
            tailStart = cand;
            totalBytes += candBytes;
        }
        UINT tailCount = anchorMip - tailStart + 1u;
        bool reserved = TryReserveTailMipBudget(upgrades, curFrameIndex, totalBytes, probeCutoutAlpha);
        while (!reserved && tailCount > 1u) {
            const UINT64 dropBytes = (tailStart < mipBytesTable.size()) ? mipBytesTable[tailStart] : 0ull;
            totalBytes = (totalBytes > dropBytes) ? (totalBytes - dropBytes) : anchorBytes;
            ++tailStart;
            --tailCount;
            reserved = TryReserveTailMipBudget(upgrades, curFrameIndex, totalBytes, probeCutoutAlpha);
        }
        if (!reserved) {
            return false;
        }
        if (!AllowInlineTextureUpload(upgrades, tex, curEvictionEpoch)) {
            RefundTailMipBudget(upgrades, curFrameIndex, totalBytes);
            return false;
        }
        const auto recordTailUpload = [&](UINT mipStart, UINT mipCount, bool& outUsedGpu) noexcept -> HRESULT {
            outUsedGpu = false;
            const UINT slices = texLayout.volume ? 1u : texLayout.slices;
            const UINT desktopMips = static_cast<UINT>(texDesc.MipLevels);
            const bool fullMultiSlice =
                IsFullContiguousMultiSliceRange(mipStart, mipCount, desktopMips, slices);
            if (auto* detiler = GetOrInitGpuDetiler(upgrades, self->desktop.Get())) {
                HRESULT gpuHr = S_OK;
                if (slices <= 1u || fullMultiSlice) {
                    pc_compat::Rdna2DetileCs::DetileRejectReason rejectReason =
                        pc_compat::Rdna2DetileCs::DetileRejectReason::NotReady;
                    gpuHr = detiler->RecordTextureDetileUpload(
                        *self->desktop.Get(),
                        *tex,
                        umaSource.scarlettDesc,
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(syntheticBase)),
                        D3D12_RESOURCE_STATE_COMMON,
                        self->transferResources,
                        fullMultiSlice ? 0u : mipStart,
                        fullMultiSlice ? (desktopMips * slices) : mipCount,
                        /*skipRangeValidation=*/true,
                        &texLayout,
                        pc_compat::Rdna2DetileCs::DefaultMinGpuDetileBytes(),
                        &texDesc,
                        &rejectReason);
                } else {
                    std::vector<pc_compat::Rdna2DetileCs::DetileUploadRequest> reqs;
                    std::vector<HRESULT> hrs;
                    try {
                        reqs.resize(slices);
                        hrs.assign(slices, E_FAIL);
                        for (UINT s = 0u; s < slices; ++s) {
                            auto& r = reqs[s];
                            r.destTexture = tex;
                            r.scarlettDesc = &umaSource.scarlettDesc;
                            r.cpuSrc = reinterpret_cast<const void*>(static_cast<UINT_PTR>(syntheticBase));
                            r.currentState = D3D12_RESOURCE_STATE_COMMON;
                            r.firstSubresource = s * desktopMips + mipStart;
                            r.subresourceCount = mipCount;
                            r.skipRangeValidation = true;
                            r.precomputedLayout = &texLayout;
                            r.minBytesThreshold = pc_compat::Rdna2DetileCs::DefaultMinGpuDetileBytes();
                            r.precomputedNativeDesc = &texDesc;
                        }
                        detiler->RecordTextureDetileUploadBatch(
                            *self->desktop.Get(), reqs.data(), reqs.size(),
                            self->transferResources, hrs.data());
                        for (HRESULT h : hrs) {
                            if (h != S_OK) {
                                gpuHr = h;
                                break;
                            }
                        }
                    } catch (...) {
                        gpuHr = E_OUTOFMEMORY;
                    }
                }
                if (gpuHr == S_OK) {
                    outUsedGpu = true;
                    self->desktopGraphicsRootClobbered = true;
                    self->computeRecording.InvalidateDesktopPipeline();
                    GlobalUmaDetileTelemetry().gpuHits.fetch_add(1u, std::memory_order_relaxed);
                    return S_OK;
                }
                if (gpuHr == HRESULT_FROM_WIN32(ERROR_NOACCESS)) {
                    return gpuHr;
                }
            }
            if (slices <= 1u || fullMultiSlice) {
                return self->umaUploader->RecordTextureUpload(
                    *self->desktop.Get(),
                    *tex,
                    umaSource.scarlettDesc,
                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(syntheticBase)),
                    D3D12_RESOURCE_STATE_COMMON,
                    self->transferResources,
                    fullMultiSlice ? 0u : mipStart,
                    fullMultiSlice ? (desktopMips * slices) : mipCount,
                    false,
                    true,
                    &texLayout);
            }
            for (UINT s = 0u; s < slices; ++s) {
                const HRESULT sliceHr = self->umaUploader->RecordTextureUpload(
                    *self->desktop.Get(),
                    *tex,
                    umaSource.scarlettDesc,
                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(syntheticBase)),
                    D3D12_RESOURCE_STATE_COMMON,
                    self->transferResources,
                    s * desktopMips + mipStart,
                    mipCount,
                    false,
                    true,
                    &texLayout);
                if (sliceHr != S_OK) {
                    return sliceHr;
                }
            }
            return S_OK;
        };
        bool usedGpuTail = false;
        HRESULT hr = recordTailUpload(tailStart, tailCount, usedGpuTail);
        if (hr != S_OK && tailCount > 1u) {
            hr = recordTailUpload(anchorMip, 1u, usedGpuTail);
            if (hr == S_OK) {
                if (totalBytes > anchorBytes) {
                    RefundTailMipBudget(upgrades, curFrameIndex, totalBytes - anchorBytes, /*refundUploadCount=*/false);
                }
                tailStart = anchorMip;
                tailCount = 1u;
                totalBytes = anchorBytes;
            }
        }
        if (hr != S_OK) {
            RefundTailMipBudget(upgrades, curFrameIndex, totalBytes);
            return false;
        }
        RetainTransferResourceDedup(self, tex);
        bool hasCutout = false;
        const bool cutoutDeferred = false;
        const PublishedMipSpan published = PublishUploadedTextureToL2AndShared(
            shared,
            upgrades,
            tex,
            umaSource.baseAddress,
            umaSource.backingBytes,
            curEvictionEpoch,
            curCombinedEpoch,
            curFrame,
            curXmemMapGen,
            tailStart,
            tailCount,
            usableMipCount,
            minAllowedMip,
            isTargetedDirty,
            targetedPriorityGen,
            /*wasBudgetTrimmed=*/true,
            /*isTailFallback=*/true,
            self,
            curFrameIndex,
            cutoutDeferred);
        StoreLocalTailMip(
            self,
            curEvictionEpoch,
            curTargetedGen,
            tex,
            published.mip,
            published.count,
            hasCutout,
            false);
        GlobalUmaMaterialTelemetry().tailMipFallbackOk.fetch_add(1ull, std::memory_order_relaxed);
        outMip = published.mip;
        outPublishedCount = published.count;
        outHasCutout = hasCutout;
        return true;
    }
    return false;
}

void StoreLocalTailMip(
    const ScarlettCommandList* self,
    UINT64 curEvictionEpoch,
    UINT64 curTargetedGen,
    ID3D12Resource* tex,
    UINT mip,
    UINT count,
    bool hasCutoutAlpha,
    bool cutoutProbed) noexcept
{
    (void)self;
    (void)curEvictionEpoch;
    (void)curTargetedGen;
    (void)tex;
    (void)mip;
    (void)count;
    (void)hasCutoutAlpha;
    (void)cutoutProbed;
}

bool RetainTransferResourceDedup(
    ScarlettCommandList* self,
    ID3D12Resource* res,
    size_t* outIndex) noexcept
{
    if (outIndex) {
        *outIndex = (std::numeric_limits<size_t>::max)();
    }
    if (!self || !res) {
        return false;
    }
    struct RetainScope {
        const ScarlettCommandList* list = nullptr;
        const ID3D12GraphicsCommandList* desktop = nullptr;
        UINT64 generation = 0ull;
        bool operator==(const RetainScope&) const = default;
    };
    struct RetainSlot {
        UINT64 scopeGen = 0ull;
        ID3D12Resource* res = nullptr;
        size_t index = (std::numeric_limits<size_t>::max)();
    };
    constexpr size_t kRetainSets = 2048u;
    constexpr size_t kRetainWays = 4u;
    struct RetainTable {
        std::array<std::array<RetainSlot, kRetainWays>, kRetainSets> sets{};
        std::array<uint8_t, kRetainSets> nextWay{};
    };
    static thread_local RetainScope tlScope{};
    static thread_local UINT64 tlScopeGen = 0ull;
    static thread_local std::unique_ptr<RetainTable> tlTable;
    if (!tlTable) {
        try {
            tlTable = std::make_unique<RetainTable>();
        } catch (...) {
        }
    }
    const RetainScope curScope{self, self->desktop.Get(), self->recordingGeneration};
    if (tlScope != curScope) {
        tlScope = curScope;
        if (++tlScopeGen == 0ull) {
            if (tlTable) {
                for (auto& s : tlTable->sets) {
                    s.fill(RetainSlot{});
                }
                tlTable->nextWay.fill(0u);
            }
            tlScopeGen = 1ull;
        }
    }
    RetainSlot* slot = nullptr;
    if (tlTable) {
        const size_t setIdx =
            static_cast<size_t>(SplitMix64(reinterpret_cast<UINT64>(res))) & (kRetainSets - 1u);
        auto& ways = tlTable->sets[setIdx];
        for (size_t w = 0u; w < kRetainWays; ++w) {
            if (ways[w].scopeGen == tlScopeGen && ways[w].res == res) {
                if (ways[w].index < self->transferResources.size() &&
                    self->transferResources[ways[w].index].Get() == res) {
                    if (outIndex) {
                        *outIndex = ways[w].index;
                    }
                    return true;
                }
                slot = &ways[w];
                break;
            }
        }
        if (!slot) {
            for (size_t w = 0u; w < kRetainWays; ++w) {
                if (ways[w].scopeGen != tlScopeGen) {
                    slot = &ways[w];
                    break;
                }
            }
        }
        if (!slot) {
            const uint8_t wayIdx = tlTable->nextWay[setIdx] & 3u;
            tlTable->nextWay[setIdx] = static_cast<uint8_t>((wayIdx + 1u) & 3u);
            slot = &ways[wayIdx];
        }
    }
    const size_t n = self->transferResources.size();
    const size_t scanStart = (n > 16u) ? (n - 16u) : 0u;
    for (size_t k = scanStart; k < n; ++k) {
        if (self->transferResources[k].Get() == res) {
            if (slot) {
                *slot = RetainSlot{tlScopeGen, res, k};
            }
            if (outIndex) {
                *outIndex = k;
            }
            return true;
        }
    }
    try {
        const size_t newIndex = self->transferResources.size();
        self->transferResources.emplace_back(res);
        if (slot) {
            *slot = RetainSlot{tlScopeGen, res, newIndex};
        }
        if (outIndex) {
            *outIndex = newIndex;
        }
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace cmdlist3d::uma_internal

namespace cmdlist3d {

__declspec(noinline) bool HasAnyNonZeroU64(
    const void* src, SIZE_T bytes, bool& outHasNonZero) noexcept
{
    outHasNonZero = false;
    if (!src || bytes == 0u) {
        return false;
    }
    __try {
        const auto* p = static_cast<const uint8_t*>(src);
        SIZE_T i = 0u;
        const __m128i zero = _mm_setzero_si128();
        const SIZE_T block64End = bytes & ~static_cast<SIZE_T>(63u);
        for (; i < block64End; i += 64u) {
            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 16u));
            const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 32u));
            const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 48u));
            const __m128i any = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
            if (_mm_movemask_epi8(_mm_cmpeq_epi8(any, zero)) != 0xFFFF) {
                outHasNonZero = true;
                return true;
            }
        }
        const SIZE_T qwordEnd = bytes & ~static_cast<SIZE_T>(7u);
        for (; i < qwordEnd; i += 8u) {
            uint64_t v = 0ull;
            std::memcpy(&v, p + i, 8u);
            if (v != 0ull) {
                outHasNonZero = true;
                return true;
            }
        }
        for (; i < bytes; ++i) {
            if (p[i] != 0u) {
                outHasNonZero = true;
                return true;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outHasNonZero = false;
        return false;
    }
}

__declspec(noinline) bool ValidateUmaMipDataReady(
    const void* src,
    SIZE_T bytes,
    bool isLargeMip0,
    bool allowZeroTail,
    bool& outReady,
    bool pagesAlreadyValidated) noexcept
{
    outReady = false;
    if (!src || bytes == 0u) {
        return false;
    }
    if (!isLargeMip0 || bytes < 65536u) {
        return HasAnyNonZeroU64(src, bytes, outReady);
    }
    if (!pagesAlreadyValidated && !FastIsUmaRangeReadable(src, bytes)) {
        outReady = false;
        return true;
    }
    const auto* base = static_cast<const uint8_t*>(src);
    constexpr SIZE_T kProbeWindowBytes = 4096u;
    const SIZE_T offsets[5] = {
        0u,
        (bytes / 4u) & ~static_cast<SIZE_T>(31u),
        (bytes / 2u) & ~static_cast<SIZE_T>(31u),
        ((bytes / 4u) * 3u) & ~static_cast<SIZE_T>(31u),
        bytes - kProbeWindowBytes,
    };
    bool probeNz[5]{};
    int nzCount = 0;
    for (int idx = 0; idx < 5; ++idx) {
        const SIZE_T winLen = (std::min)(kProbeWindowBytes, bytes - offsets[idx]);
        if (!HasAnyNonZeroU64(base + offsets[idx], winLen, probeNz[idx])) {
            outReady = false;
            return false;
        }
        if (probeNz[idx]) {
            ++nzCount;
        }
    }
    if (probeNz[4] && nzCount >= 2) {
        outReady = true;
        return true;
    }
    const SIZE_T tailCheckBytes = (std::min)(static_cast<SIZE_T>(65536u), bytes / 4u);
    const SIZE_T tailOffset = bytes - tailCheckBytes;
    bool tailNonZero = probeNz[4];
    if (!tailNonZero) {
        if (!HasAnyNonZeroU64(base + tailOffset, tailCheckBytes, tailNonZero)) {
            outReady = false;
            return false;
        }
    }
    if (tailNonZero) {
        if (nzCount >= 2) {
            outReady = true;
            return true;
        }
        bool headNonZero = probeNz[0];
        if (!headNonZero) {
            if (!HasAnyNonZeroU64(base, tailCheckBytes, headNonZero)) {
                outReady = false;
                return false;
            }
        }
        outReady = headNonZero || allowZeroTail;
        return true;
    }
    if (!allowZeroTail) {
        outReady = false;
        return true;
    }
    bool bodyNonZero = (nzCount > 0);
    if (!bodyNonZero) {
        if (!HasAnyNonZeroU64(base, tailOffset, bodyNonZero)) {
            outReady = false;
            return false;
        }
    }
    outReady = bodyNonZero;
    return true;
}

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
        "[pc_compat][uma_material_telemetry] lazyMaterialized=%llu deferredUmaMaterialized=%llu "
        "umaNotReadyZeroBc7=%llu umaNotReadyZeroOther=%llu umaNotReadyBudgetHit=%llu "
        "mipUpgradesOk=%llu tailMipFallbackOk=%llu "
        "asyncDetileSubmitted=%llu asyncDetileCompleted=%llu "
        "asyncCopySubmitted=%llu asyncCopyCompleted=%llu "
        "deltaSubSkipped=%llu deltaSubUploaded=%llu deltaWholeSkipped=%llu deltaSkippedMB=%.1f "
        "smoothColdTrims=%llu smoothColdTrimEvictedMB=%.1f "
        "smoothStagingTrimMB=%.1f smoothRetiredDrainedMB=%.1f "
        "coldSlotEvicts=%llu coldSlotEvictedMB=%.1f lazyRemat=%llu\n",
        static_cast<unsigned long long>(stats.lazyMaterialized.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.deferredUmaMaterialized.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.umaNotReadyZeroBc7.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.umaNotReadyZeroOther.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.umaNotReadyBudgetHit.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.mipUpgradesOk.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stats.tailMipFallbackOk.load(std::memory_order_relaxed)),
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
        static_cast<unsigned long long>(bindlessStats.lazyRematerializations));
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
    auto& registry = cmdlist3d::uma_internal::GlobalUmaUpgradeStateRegistry();
    std::vector<std::shared_ptr<cmdlist3d::uma_internal::UmaTextureAheadUploader>> aheadUploaders;
    {
        std::lock_guard<std::mutex> regLock(registry.mutex);
        std::erase_if(registry.states, [](const auto& entry) { return entry.first.expired(); });
        for (auto& [weakShared, state] : registry.states) {
            (void)weakShared;
            if (state.aheadUploaderFast.load(std::memory_order_acquire) != nullptr) {
                std::lock_guard<std::mutex> aheadLock(state.aheadUploaderMutex);
                if (state.aheadUploader) {
                    try {
                        aheadUploaders.push_back(state.aheadUploader);
                    } catch (...) {
                    }
                }
            }
            for (ID3D12Resource* tex : textures) {
                if (!tex) {
                    continue;
                }
                auto& shard = state.uploadedL2[cmdlist3d::uma_internal::UploadedL2ShardIndex(tex)];
                std::unique_lock<std::shared_mutex> lock(shard.mutex);
                if (const auto it = shard.map.find(tex); it != shard.map.end()) {
                    auto& entry = it->second;
                    if (entry.hasUploaded && entry.count > 0u) {
                        entry.hasUpgradeRetry = true;
                        entry.upgradeRetryFrame = 0ull;
                        entry.upgradeShift = 0u;
                        entry.upgradeBudgetDeferred = true;
                        entry.targetedGraceProbes = 2u;
                    } else {
                        entry.hasZeroRetry = false;
                        entry.zeroRetryFrame = 0ull;
                        entry.zeroRetryEpoch = 0ull;
                        entry.zeroRetryShift = 0u;
                        entry.targetedGraceProbes = 2u;
                        entry.isNonUma = false;
                        entry.nonUmaFrameIndex = UINT64_MAX;
                        entry.budgetDeferFrameIndex = UINT64_MAX;
                        entry.budgetDeferCount = 0u;
                    }
                }
            }
        }
    }
    for (const auto& ahead : aheadUploaders) {
        if (ahead) {
            ahead->InvalidateTargeted(textures);
        }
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
                shard.map[tex] = cmdlist3d::uma_internal::TargetedDirtyEntry{dirtyGen, dirtyGen};
            } catch (...) {
                if (dirtyGen > shard.evictedUpToGen) {
                    shard.evictedUpToGen = dirtyGen;
                }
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
