#include "uma_budget_trim.h"
#include "uma_sync_shared.h"
#include "../d3d12_xs_internal.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_write_watch_journal.h"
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

struct BindlessSlotLruSnapshot {
    UINT64 trackedSlots = 0ull;
    UINT64 sampleHits = 0ull;
    UINT64 coldEvictions = 0ull;
    UINT64 coldEvictedBytes = 0ull;
    UINT64 lazyRematerializations = 0ull;
    UINT64 activeEvictedSlots = 0ull;
};

struct BindlessColdEvictionCandidate {
    UINT64 slotKey = 0ull;
    ID3D12Resource* resource = nullptr;
    UINT64 estimatedBytes = 0ull;
    UINT64 lastSampledFrame = 0ull;
    UINT64 ageFrames = 0ull;
};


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
        std::vector<BindlessColdEvictionCandidate>* outEvicted = nullptr) noexcept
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

struct UmaUpgradeState {
    std::atomic<UINT64> lastSmoothVramMaintFrame{UINT64_MAX};
    std::atomic<UINT64> lastSmoothEvictFrame{0ull};
    std::atomic<bool> hasPendingRetiredDrain{false};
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
    for (const auto& entry : shard.map) {
        maxEvictedGen = (std::max)(maxEvictedGen, entry.second.invalidatedGen);
    }
    shard.map.clear();
    shard.evictedUpToGen = maxEvictedGen;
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

void NoteBindlessSlotSampled(
    UINT64 slotKey,
    ID3D12Resource* resource,
    UINT64 frame,
    UINT64 estimatedBytes) noexcept
{
    BindlessLruFeedbackTracker::Instance().NoteSampled(slotKey, resource, frame, estimatedBytes);
}

size_t EvictColdBindlessSlots(
    UINT64 curFrame,
    UINT64 minAgeFrames,
    UINT64 hotProtectFrames,
    size_t maxCandidates,
    std::vector<BindlessColdEvictionCandidate>* outEvicted = nullptr) noexcept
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
                if (descriptors) {
                    descriptors->ForgetMirroredResource(coldRes, /*allowComDeref=*/false);
                }
                if (activePassShared) {
                    activePassShared->PurgeResource(coldRes, /*allowComDeref=*/false);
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
        "coldSlotEvicts=%llu coldSlotEvictedMB=%.1f lazyRemat=%llu\n",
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
