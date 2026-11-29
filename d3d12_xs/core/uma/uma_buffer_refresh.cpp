#include "uma_buffer_refresh.h"

#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../scarlett_compute_binding.h"
#include "../../scarlett_descriptor_bridge.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_resource_registry.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#if defined(_M_X64) || defined(__x86_64__)
#include <nmmintrin.h>
#endif
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT32 kSmallPageShift = 12u; // 4 KiB
constexpr UINT32 kLargePageShift = 16u; // 64 KiB
constexpr UINT64 kSmallPageBufferCapBytes = 2ull * 1024ull * 1024ull;
constexpr UINT64 kTitlePageBytes = 64ull * 1024ull;
constexpr UINT64 kDefaultRootSrvCapBytes = 16ull * 1024ull * 1024ull;
constexpr UINT64 kMinRootSrvCapBytes = 256ull * 1024ull;
constexpr UINT64 kMaxRootSrvCapBytes = 256ull * 1024ull * 1024ull;
constexpr UINT64 kUnsizedRootStripeBytes = 1ull * 1024ull * 1024ull;
constexpr UINT64 kPiece16kBytes = 16ull * 1024ull;
constexpr size_t kMaxHotSubPageEntriesPerBuffer = 2048u;
constexpr size_t kMaxPiece16kEntriesPerBuffer = 4096u;
constexpr UINT32 kDefaultCardCompareEvery = 30u;
constexpr UINT32 kMaxCardCompareEvery = 1000u;
constexpr UINT32 kDefaultGpuOnlyPromoteRounds = 4u;
constexpr UINT32 kMaxGpuOnlyPromoteRounds = 255u;
constexpr UINT32 kQuiescentCleanRounds = 2u;
constexpr UINT32 kHotQuiescentCleanRounds = 3u;
constexpr UINT64 kStagingBlockBytes = 4ull * 1024ull * 1024ull;
constexpr UINT64 kDedicatedStagingThresholdBytes = 2ull * 1024ull * 1024ull;
constexpr UINT kMaxTableScanSlots = 512u;
constexpr UINT kGlobalBindlessFallbackScanSlots = 256u;
constexpr UINT kGlobalBindlessTableThreshold = 1024u;
constexpr size_t kShardCount = 64u;
static_assert((kShardCount & (kShardCount - 1u)) == 0u);

struct RefreshStatsAtomics {
    std::atomic<UINT64> calls{0ull};
    std::atomic<UINT64> uploadHeapSyncs{0ull};
    std::atomic<UINT64> defaultHeapSyncs{0ull};
    std::atomic<UINT64> uploadHeapBytes{0ull};
    std::atomic<UINT64> defaultHeapBytes{0ull};
    std::atomic<UINT64> writeWatchSkips{0ull};
    std::atomic<UINT64> writeWatchDirty{0ull};
    std::atomic<UINT64> hashSkips{0ull};
    std::atomic<UINT64> memoSkips{0ull};
    std::atomic<UINT64> gpuWrittenSkips{0ull};
    std::atomic<UINT64> zeroPageSkips{0ull};
    std::atomic<UINT64> gpuOnlySkips{0ull};
    std::atomic<UINT64> roGuardCleanSkips{0ull};
    std::atomic<UINT64> directStorageDirtyMarks{0ull};
    std::atomic<UINT64> tableScans{0ull};
    std::atomic<UINT64> tableBufferSrvsSeen{0ull};
    std::atomic<UINT64> bindlessHeapScans{0ull};
    std::atomic<UINT64> bindlessBufferSrvsSeen{0ull};
    std::atomic<UINT64> errors{0ull};
    std::atomic<UINT64> cardPeriodicSkips{0ull};
    std::atomic<UINT64> autoGpuOnlyPromotions{0ull};
    std::atomic<UINT64> subPieceDiffUploads{0ull};
    std::atomic<UINT64> subPieceSavedBytes{0ull};
    std::atomic<UINT64> lazyLandDeferred{0ull};
    std::atomic<UINT64> lazyLandedBuffers{0ull};

    void Reset() noexcept
    {
        calls.store(0ull, std::memory_order_relaxed);
        uploadHeapSyncs.store(0ull, std::memory_order_relaxed);
        defaultHeapSyncs.store(0ull, std::memory_order_relaxed);
        uploadHeapBytes.store(0ull, std::memory_order_relaxed);
        defaultHeapBytes.store(0ull, std::memory_order_relaxed);
        writeWatchSkips.store(0ull, std::memory_order_relaxed);
        writeWatchDirty.store(0ull, std::memory_order_relaxed);
        hashSkips.store(0ull, std::memory_order_relaxed);
        memoSkips.store(0ull, std::memory_order_relaxed);
        gpuWrittenSkips.store(0ull, std::memory_order_relaxed);
        zeroPageSkips.store(0ull, std::memory_order_relaxed);
        gpuOnlySkips.store(0ull, std::memory_order_relaxed);
        roGuardCleanSkips.store(0ull, std::memory_order_relaxed);
        directStorageDirtyMarks.store(0ull, std::memory_order_relaxed);
        tableScans.store(0ull, std::memory_order_relaxed);
        tableBufferSrvsSeen.store(0ull, std::memory_order_relaxed);
        bindlessHeapScans.store(0ull, std::memory_order_relaxed);
        bindlessBufferSrvsSeen.store(0ull, std::memory_order_relaxed);
        errors.store(0ull, std::memory_order_relaxed);
        cardPeriodicSkips.store(0ull, std::memory_order_relaxed);
        autoGpuOnlyPromotions.store(0ull, std::memory_order_relaxed);
        subPieceDiffUploads.store(0ull, std::memory_order_relaxed);
        subPieceSavedBytes.store(0ull, std::memory_order_relaxed);
        lazyLandDeferred.store(0ull, std::memory_order_relaxed);
        lazyLandedBuffers.store(0ull, std::memory_order_relaxed);
    }
};

RefreshStatsAtomics g_stats{};
std::atomic<UINT64> g_resetEpoch{1ull};
std::atomic<UINT64> g_forgetEpoch{1ull};
std::atomic<UINT64> g_nextStreamingPoolRemapEpoch{1ull};
std::atomic<UINT64> g_streamingPoolRemapEpoch{1ull};
std::atomic<UINT32> g_cachedCardCompareEvery{UINT32_MAX};
std::atomic<UINT32> g_cachedGpuOnlyPromoteRounds{UINT32_MAX};

constexpr size_t kDsDirtyShardCount = 64u;
constexpr size_t kDsBloomWords = 64u; // 4096-bit bloom filter
constexpr UINT64 kMaxRemapPagesPerRange = 4096ull;

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
struct alignas(64) DirectStorageDirtyShard {
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<UINT64, UINT64> pageEpochs;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

struct DirectStorageDirtyTracker {
    static constexpr size_t kRecentRingSize = 512u;
    static constexpr size_t kNonStreamRingSize = 128u;
    static constexpr UINT64 kMaxExactFallbackPages = 64ull;
    static_assert((kRecentRingSize & (kRecentRingSize - 1u)) == 0u);
    static_assert((kNonStreamRingSize & (kNonStreamRingSize - 1u)) == 0u);
    struct RecentRange {
        std::atomic<UINT64> seq{0ull}; // seqlock: (epoch << 1) | 1 while writing, (epoch << 1) published
        UINT64 firstPage = 0ull;
        UINT64 lastPage = 0ull;
        UINT64 altFirstPage = 0ull;
        UINT64 altLastPage = 0ull;
    };
    std::atomic<UINT64> nextEpoch{0ull};
    std::atomic<UINT64> nonStreamNextEpoch{0ull};
    std::atomic<UINT64> globalSeq{0ull};
    std::atomic<UINT64> nonStreamingSeq{0ull};
    std::array<std::atomic<UINT64>, kDsBloomWords> bloom{};
    std::array<DirectStorageDirtyShard, kDsDirtyShardCount> shards{};
    std::array<RecentRange, kRecentRingSize> recent{};
    std::array<RecentRange, kNonStreamRingSize> nonStreamRecent{};

    void RecordRecentRange(
        UINT64 epoch,
        UINT64 firstPage,
        UINT64 lastPage,
        UINT64 altFirstPage,
        UINT64 altLastPage) noexcept
    {
        if (epoch == 0ull) {
            return;
        }
        auto& slot = recent[static_cast<size_t>(epoch & (kRecentRingSize - 1u))];
        const UINT64 oddSeq = (epoch << 1u) | 1ull;
        const UINT64 evenSeq = (epoch << 1u);
        slot.seq.store(oddSeq, std::memory_order_release);
        slot.firstPage = firstPage;
        slot.lastPage = lastPage;
        slot.altFirstPage = altFirstPage;
        slot.altLastPage = altLastPage;
        slot.seq.store(evenSeq, std::memory_order_release);
    }

    void RecordNonStreamingRecentRange(
        UINT64 nsEpoch,
        UINT64 firstPage,
        UINT64 lastPage,
        UINT64 altFirstPage,
        UINT64 altLastPage) noexcept
    {
        if (nsEpoch == 0ull) {
            return;
        }
        auto& slot = nonStreamRecent[static_cast<size_t>(nsEpoch & (kNonStreamRingSize - 1u))];
        const UINT64 oddSeq = (nsEpoch << 1u) | 1ull;
        const UINT64 evenSeq = (nsEpoch << 1u);
        slot.seq.store(oddSeq, std::memory_order_release);
        slot.firstPage = firstPage;
        slot.lastPage = lastPage;
        slot.altFirstPage = altFirstPage;
        slot.altLastPage = altLastPage;
        slot.seq.store(evenSeq, std::memory_order_release);
    }

    bool HasExactPageOverlapSinceGlobal(
        UINT64 sinceGlobalEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept
    {
        if (queryFirstPage < 0x10000ull || queryFirstPage > queryLastPage) {
            return true;
        }
        const UINT64 spanPages = ((queryLastPage - queryFirstPage) >> 16u) + 1ull;
        if (spanPages > kMaxExactFallbackPages) {
            return true;
        }
        for (UINT64 page = queryFirstPage; ; ) {
            if (QueryPageEpoch(page) > sinceGlobalEpoch) {
                return true;
            }
            const UINT64 cpuAlias = pc_compat::TranslateScarlettUmaAlias(page);
            if (cpuAlias >= 0x10000ull) {
                const UINT64 aliasPage = cpuAlias & ~(kTitlePageBytes - 1ull);
                if (aliasPage != page && QueryPageEpoch(aliasPage) > sinceGlobalEpoch) {
                    return true;
                }
            }
            if (page >= queryLastPage || page > UINT64_MAX - kTitlePageBytes) {
                break;
            }
            page += kTitlePageBytes;
        }
        return false;
    }

    bool HasRangeOverlapSince(
        UINT64 sinceEpoch,
        UINT64 curEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept
    {
        if (curEpoch <= sinceEpoch) {
            return false;
        }
        if (queryFirstPage > queryLastPage) {
            return true;
        }
        if ((curEpoch - sinceEpoch) > kRecentRingSize) {
            return HasExactPageOverlapSinceGlobal(sinceEpoch, queryFirstPage, queryLastPage);
        }
        for (UINT64 e = sinceEpoch + 1ull; e <= curEpoch; ++e) {
            const auto& slot = recent[static_cast<size_t>(e & (kRecentRingSize - 1u))];
            const UINT64 expected = (e << 1u);
            const UINT64 s1 = slot.seq.load(std::memory_order_acquire);
            if (s1 != expected) {
                return HasExactPageOverlapSinceGlobal(sinceEpoch, queryFirstPage, queryLastPage);
            }
            const UINT64 f0 = slot.firstPage;
            const UINT64 l0 = slot.lastPage;
            const UINT64 f1 = slot.altFirstPage;
            const UINT64 l1 = slot.altLastPage;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (slot.seq.load(std::memory_order_relaxed) != s1) {
                return HasExactPageOverlapSinceGlobal(sinceEpoch, queryFirstPage, queryLastPage);
            }
            if (f0 <= l0 && !(queryLastPage < f0 || queryFirstPage > l0)) {
                return true;
            }
            if (f1 != 0ull && f1 <= l1 && !(queryLastPage < f1 || queryFirstPage > l1)) {
                return true;
            }
        }
        return false;
    }

    bool HasNonStreamingRangeOverlapSince(
        UINT64 sinceNsEpoch,
        UINT64 curNsEpoch,
        UINT64 sinceGlobalEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept
    {
        if (curNsEpoch <= sinceNsEpoch) {
            return false;
        }
        if (queryFirstPage > queryLastPage) {
            return true;
        }
        if ((curNsEpoch - sinceNsEpoch) > kNonStreamRingSize) {
            return HasExactPageOverlapSinceGlobal(sinceGlobalEpoch, queryFirstPage, queryLastPage);
        }
        for (UINT64 e = sinceNsEpoch + 1ull; e <= curNsEpoch; ++e) {
            const auto& slot = nonStreamRecent[static_cast<size_t>(e & (kNonStreamRingSize - 1u))];
            const UINT64 expected = (e << 1u);
            const UINT64 s1 = slot.seq.load(std::memory_order_acquire);
            if (s1 != expected) {
                return HasExactPageOverlapSinceGlobal(sinceGlobalEpoch, queryFirstPage, queryLastPage);
            }
            const UINT64 f0 = slot.firstPage;
            const UINT64 l0 = slot.lastPage;
            const UINT64 f1 = slot.altFirstPage;
            const UINT64 l1 = slot.altLastPage;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (slot.seq.load(std::memory_order_relaxed) != s1) {
                return HasExactPageOverlapSinceGlobal(sinceGlobalEpoch, queryFirstPage, queryLastPage);
            }
            if (f0 <= l0 && !(queryLastPage < f0 || queryFirstPage > l0)) {
                return true;
            }
            if (f1 != 0ull && f1 <= l1 && !(queryLastPage < f1 || queryFirstPage > l1)) {
                return true;
            }
        }
        return false;
    }

    void PublishEpoch(UINT64 epoch) noexcept
    {
        UINT64 cur = globalSeq.load(std::memory_order_relaxed);
        while (cur < epoch &&
               !globalSeq.compare_exchange_weak(cur, epoch, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    void PublishNonStreamingEpoch(UINT64 epoch) noexcept
    {
        UINT64 cur = nonStreamingSeq.load(std::memory_order_relaxed);
        while (cur < epoch &&
               !nonStreamingSeq.compare_exchange_weak(cur, epoch, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    static UINT64 HashKey(UINT64 pageKey) noexcept
    {
        UINT64 x = (pageKey >> 16u) + 0x9E3779B97F4A7C15ull;
        x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
        return x ^ (x >> 31u);
    }

    void MarkPage(UINT64 pageKey, UINT64 epoch) noexcept
    {
        if (pageKey < 0x10000ull) {
            return;
        }
        const UINT64 h = HashKey(pageKey);
        const size_t bitIdx = static_cast<size_t>(h & ((kDsBloomWords * 64u) - 1u));
        bloom[bitIdx >> 6u].fetch_or(1ull << (bitIdx & 63u), std::memory_order_release);

        auto& shard = shards[static_cast<size_t>((h >> 12u) & (kDsDirtyShardCount - 1u))];
        AcquireSRWLockExclusive(&shard.lock);
        try {
            auto& dst = shard.pageEpochs[pageKey];
            if (epoch > dst) {
                dst = epoch;
            }
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    UINT64 QueryPageEpoch(UINT64 pageKey) const noexcept
    {
        if (pageKey < 0x10000ull || globalSeq.load(std::memory_order_acquire) == 0ull) {
            return 0ull;
        }
        const UINT64 h = HashKey(pageKey);
        const size_t bitIdx = static_cast<size_t>(h & ((kDsBloomWords * 64u) - 1u));
        if ((bloom[bitIdx >> 6u].load(std::memory_order_acquire) & (1ull << (bitIdx & 63u))) == 0ull) {
            return 0ull;
        }
        auto& shard = const_cast<DirectStorageDirtyShard&>(
            shards[static_cast<size_t>((h >> 12u) & (kDsDirtyShardCount - 1u))]);
        AcquireSRWLockShared(&shard.lock);
        UINT64 epoch = 0ull;
        if (const auto it = shard.pageEpochs.find(pageKey); it != shard.pageEpochs.end()) {
            epoch = it->second;
        }
        ReleaseSRWLockShared(&shard.lock);
        return epoch;
    }

    void Reset() noexcept
    {
        for (auto& shard : shards) {
            AcquireSRWLockExclusive(&shard.lock);
            shard.pageEpochs.clear();
            ReleaseSRWLockExclusive(&shard.lock);
        }
        for (auto& w : bloom) {
            w.store(0ull, std::memory_order_relaxed);
        }
        for (auto& r : recent) {
            r.seq.store(0ull, std::memory_order_relaxed);
            r.firstPage = 0ull;
            r.lastPage = 0ull;
            r.altFirstPage = 0ull;
            r.altLastPage = 0ull;
        }
        for (auto& r : nonStreamRecent) {
            r.seq.store(0ull, std::memory_order_relaxed);
            r.firstPage = 0ull;
            r.lastPage = 0ull;
            r.altFirstPage = 0ull;
            r.altLastPage = 0ull;
        }
        nextEpoch.store(0ull, std::memory_order_relaxed);
        nonStreamNextEpoch.store(0ull, std::memory_order_relaxed);
        globalSeq.store(0ull, std::memory_order_release);
        nonStreamingSeq.store(0ull, std::memory_order_release);
    }
};

DirectStorageDirtyTracker& GetDirectStorageDirtyTracker() noexcept
{
    static auto* s_tracker = new DirectStorageDirtyTracker();
    return *s_tracker;
}

struct StreamingRemapTracker {
    static constexpr size_t kRecentRingSize = 128u;
    static constexpr UINT64 kMaxExactFallbackPages = 64ull;
    static_assert((kRecentRingSize & (kRecentRingSize - 1u)) == 0u);
    struct RecentRemap {
        std::atomic<UINT64> seq{0ull};
        UINT64 firstPage = 0ull;
        UINT64 lastPage = 0ull;
    };
    std::atomic<UINT64> bulkEpoch{0ull};
    DirectStorageDirtyTracker pages{};
    std::array<RecentRemap, kRecentRingSize> recent{};

    void RecordRecentRemap(UINT64 epoch, UINT64 firstPage, UINT64 lastPage) noexcept
    {
        if (epoch == 0ull) {
            return;
        }
        auto& slot = recent[static_cast<size_t>(epoch & (kRecentRingSize - 1u))];
        slot.seq.store((epoch << 1u) | 1ull, std::memory_order_release);
        slot.firstPage = firstPage;
        slot.lastPage = lastPage;
        slot.seq.store(epoch << 1u, std::memory_order_release);
    }

    bool HasExactRemapOverlapSince(
        UINT64 sinceEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept
    {
        if (queryFirstPage < 0x10000ull || queryFirstPage > queryLastPage) {
            return true;
        }
        const UINT64 spanPages = ((queryLastPage - queryFirstPage) >> 16u) + 1ull;
        if (spanPages > kMaxExactFallbackPages) {
            return true;
        }
        for (UINT64 page = queryFirstPage; ; ) {
            if (pages.QueryPageEpoch(page) > sinceEpoch) {
                return true;
            }
            if (page >= queryLastPage || page > UINT64_MAX - kTitlePageBytes) {
                break;
            }
            page += kTitlePageBytes;
        }
        return false;
    }

    bool HasRangeOverlapSince(
        UINT64 sinceEpoch,
        UINT64 curEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept
    {
        if (curEpoch <= sinceEpoch) {
            return false;
        }
        if (bulkEpoch.load(std::memory_order_acquire) > sinceEpoch) {
            return true;
        }
        if (queryFirstPage > queryLastPage) {
            return true;
        }
        if ((curEpoch - sinceEpoch) > kRecentRingSize) {
            return HasExactRemapOverlapSince(sinceEpoch, queryFirstPage, queryLastPage);
        }
        for (UINT64 e = sinceEpoch + 1ull; e <= curEpoch; ++e) {
            const auto& slot = recent[static_cast<size_t>(e & (kRecentRingSize - 1u))];
            const UINT64 expected = (e << 1u);
            const UINT64 s1 = slot.seq.load(std::memory_order_acquire);
            if (s1 != expected) {
                return HasExactRemapOverlapSince(sinceEpoch, queryFirstPage, queryLastPage);
            }
            const UINT64 f0 = slot.firstPage;
            const UINT64 l0 = slot.lastPage;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (slot.seq.load(std::memory_order_relaxed) != s1) {
                return HasExactRemapOverlapSince(sinceEpoch, queryFirstPage, queryLastPage);
            }
            if (f0 <= l0 && !(queryLastPage < f0 || queryFirstPage > l0)) {
                return true;
            }
        }
        return false;
    }

    void MarkRanges(const std::pair<UINT64, UINT64>* ranges, size_t count, UINT64 epoch) noexcept
    {
        if (!ranges || count == 0u) {
            return;
        }
        UINT64 minCanon = UINT64_MAX;
        UINT64 maxCanon = 0ull;
        UINT64 totalPages = 0ull;
        for (size_t i = 0u; i < count; ++i) {
            const UINT64 startVa = ranges[i].first;
            const UINT64 endVa = ranges[i].second;
            if (startVa >= endVa || endVa <= 0x10000ull) {
                continue;
            }
            const UINT64 clampedStart = (startVa < 0x10000ull) ? 0x10000ull : startVa;
            const UINT64 firstPage = clampedStart & ~(kTitlePageBytes - 1ull);
            const UINT64 lastPage = (endVa - 1ull) & ~(kTitlePageBytes - 1ull);
            const UINT64 spanPages = ((lastPage - firstPage) >> 16u) + 1ull;
            if (spanPages > kMaxRemapPagesPerRange || totalPages + spanPages > kMaxRemapPagesPerRange) {
                MarkBulk(epoch);
                return;
            }
            totalPages += spanPages;
            for (UINT64 page = firstPage; ; ) {
                const UINT64 canonicalKey = pc_compat::CanonicalizeStreamingPageAddress(page);
                pages.MarkPage(canonicalKey, epoch);
                if (canonicalKey < minCanon) {
                    minCanon = canonicalKey;
                }
                if (canonicalKey > maxCanon) {
                    maxCanon = canonicalKey;
                }
                if (page >= lastPage || page > UINT64_MAX - kTitlePageBytes) {
                    break;
                }
                page += kTitlePageBytes;
            }
        }
        if (minCanon <= maxCanon) {
            RecordRecentRemap(epoch, minCanon, maxCanon);
        } else {
            RecordRecentRemap(epoch, 1ull, 0ull);
        }
        pages.PublishEpoch(epoch);
    }

    void MarkBulk(UINT64 epoch) noexcept
    {
        RecordRecentRemap(epoch, 0ull, UINT64_MAX);
        UINT64 cur = bulkEpoch.load(std::memory_order_relaxed);
        while (cur < epoch &&
               !bulkEpoch.compare_exchange_weak(cur, epoch, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    UINT64 QueryPageEpoch(UINT64 canonicalPageKey) const noexcept
    {
        const UINT64 bulk = bulkEpoch.load(std::memory_order_acquire);
        const UINT64 exact = pages.QueryPageEpoch(canonicalPageKey);
        return (bulk > exact) ? bulk : exact;
    }

    void Reset() noexcept
    {
        pages.Reset();
        for (auto& r : recent) {
            r.seq.store(0ull, std::memory_order_relaxed);
            r.firstPage = 0ull;
            r.lastPage = 0ull;
        }
        bulkEpoch.store(0ull, std::memory_order_release);
    }
};

StreamingRemapTracker& GetStreamingRemapTracker() noexcept
{
    static auto* s_remapTracker = new StreamingRemapTracker();
    return *s_remapTracker;
}

// Dynamic XCRDAPI.dll write-completion push/drain hook (zero static imports).
struct XcrdapiWriteRangePod {
    void* destVa;
    uint64_t byteSize;
};

using PfnXcrdapiWriteNotifyCallback = void (WINAPI*)(
    void* destVa,
    uint64_t byteSize,
    void* userContext);
using PfnXcrdapiRegisterWriteNotifyCallback = BOOL (WINAPI*)(
    PfnXcrdapiWriteNotifyCallback callback,
    void* userContext);
using PfnXcrdapiDrainCompletedWriteRanges = uint32_t (WINAPI*)(
    XcrdapiWriteRangePod* outRanges,
    uint32_t maxRanges,
    uint64_t* ioCursor);

struct XcrdapiNotifyHookState {
    SRWLOCK connectLock = SRWLOCK_INIT;
    std::atomic<bool> callbackConnected{false};
    std::atomic<PfnXcrdapiDrainCompletedWriteRanges> drainFallbackFn{nullptr};
    std::atomic<HMODULE> checkedMissingModule{nullptr};
    std::atomic<UINT64> lastModuleProbeMs{0ull};
    std::atomic<UINT64> lastDrainMs{0ull};
    std::atomic_flag draining = ATOMIC_FLAG_INIT;
    uint64_t drainCursor = 0ull;
};

XcrdapiNotifyHookState& GetXcrdapiNotifyHookState() noexcept
{
    static auto* s_hook = new XcrdapiNotifyHookState();
    return *s_hook;
}

void WINAPI OnXcrdapiWriteNotifyCallback(void* destVa, uint64_t byteSize, void* /*userContext*/) noexcept
{
    const UINT64 va = static_cast<UINT64>(reinterpret_cast<uintptr_t>(destVa));
    if (va >= 0x10000ull && byteSize > 0ull) {
        MarkDirectStorageDirtyRange(va, static_cast<UINT64>(byteSize));
    }
}

void DrainXcrdapiRangesNonBlocking(
    XcrdapiNotifyHookState& hook,
    PfnXcrdapiDrainCompletedWriteRanges drainFn,
    bool force) noexcept
{
    if (!drainFn) {
        return;
    }
    const UINT64 nowMs = ::GetTickCount64();
    if (!force && nowMs == hook.lastDrainMs.load(std::memory_order_relaxed)) {
        return;
    }
    if (hook.draining.test_and_set(std::memory_order_acquire)) {
        return;
    }
    constexpr uint32_t kBatchSize = 256u;
    XcrdapiWriteRangePod batch[kBatchSize]{};
    for (uint32_t round = 0u; round < 4u; ++round) {
        const uint32_t n = drainFn(batch, kBatchSize, &hook.drainCursor);
        if (n == 0u) {
            break;
        }
        for (uint32_t i = 0u; i < n; ++i) {
            const UINT64 va = static_cast<UINT64>(reinterpret_cast<uintptr_t>(batch[i].destVa));
            if (va >= 0x10000ull && batch[i].byteSize > 0ull) {
                MarkDirectStorageDirtyRange(va, static_cast<UINT64>(batch[i].byteSize));
            }
        }
        if (n < kBatchSize) {
            break;
        }
    }
    hook.lastDrainMs.store(nowMs, std::memory_order_relaxed);
    hook.draining.clear(std::memory_order_release);
}

void EnsureDirectStorageNotifyConnected() noexcept
{
    auto& hook = GetXcrdapiNotifyHookState();
    if (hook.callbackConnected.load(std::memory_order_acquire)) {
        return;
    }
    if (const auto drainFn = hook.drainFallbackFn.load(std::memory_order_acquire)) {
        DrainXcrdapiRangesNonBlocking(hook, drainFn, false);
        return;
    }
    const UINT64 nowMs = ::GetTickCount64();
    const UINT64 prevProbeMs = hook.lastModuleProbeMs.load(std::memory_order_relaxed);
    if (prevProbeMs != 0ull && nowMs >= prevProbeMs && (nowMs - prevProbeMs) < 64ull) {
        return;
    }
    HMODULE hXcrd = ::GetModuleHandleA("XCRDAPI.dll");
    if (!hXcrd) {
        hook.lastModuleProbeMs.store(nowMs, std::memory_order_relaxed);
        return;
    }
    if (hXcrd == hook.checkedMissingModule.load(std::memory_order_acquire)) {
        return;
    }

    AcquireSRWLockExclusive(&hook.connectLock);
    if (!hook.callbackConnected.load(std::memory_order_acquire) &&
        hook.drainFallbackFn.load(std::memory_order_acquire) == nullptr &&
        hXcrd != hook.checkedMissingModule.load(std::memory_order_acquire)) {
        const auto regFn = reinterpret_cast<PfnXcrdapiRegisterWriteNotifyCallback>(
            ::GetProcAddress(hXcrd, "XcrdapiRegisterWriteNotifyCallback"));
        const auto drainFn = reinterpret_cast<PfnXcrdapiDrainCompletedWriteRanges>(
            ::GetProcAddress(hXcrd, "XcrdapiDrainCompletedWriteRanges"));
        if (regFn != nullptr && regFn(&OnXcrdapiWriteNotifyCallback, nullptr) != FALSE) {
            if (drainFn != nullptr) {
                DrainXcrdapiRangesNonBlocking(hook, drainFn, true);
            }
            hook.callbackConnected.store(true, std::memory_order_release);
        } else if (drainFn != nullptr) {
            hook.drainFallbackFn.store(drainFn, std::memory_order_release);
            DrainXcrdapiRangesNonBlocking(hook, drainFn, true);
        } else {
            hook.checkedMissingModule.store(hXcrd, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&hook.connectLock);
}

bool NativeResourceIsInPlace(ID3D12Resource* nativeBuffer) noexcept
{
    UINT32 tag = 0u;
    UINT bytes = sizeof(tag);
    return SUCCEEDED(nativeBuffer->GetPrivateData(kScarlettInPlaceBufferGuid, &bytes, &tag)) &&
           bytes == sizeof(tag) && tag == kScarlettInPlaceBufferTag;
}

pc_compat::ScarlettWriteWatchJournal& GetWriteWatchJournal() noexcept
{
    return pc_compat::ScarlettWriteWatchJournal::SharedInstance();
}

UINT64 QueryXMemMappingGenerationFast() noexcept
{
    using GetMappingGenFn = UINT64(WINAPI*)();
    static std::atomic<GetMappingGenFn> s_fn{nullptr};
    static std::atomic<HMODULE> s_checkedModule{nullptr};
    static std::atomic<UINT64> s_lastNullProbeMs{0ull};

    GetMappingGenFn fn = s_fn.load(std::memory_order_acquire);
    if (!fn) {
        const UINT64 nowMs = ::GetTickCount64();
        const UINT64 prevMs = s_lastNullProbeMs.load(std::memory_order_relaxed);
        if (prevMs == 0ull || nowMs < prevMs || (nowMs - prevMs) >= 64ull) {
            HMODULE hXmem = ::GetModuleHandleW(L"xmem.dll");
            if (hXmem) {
                if (hXmem != s_checkedModule.load(std::memory_order_acquire)) {
                    fn = reinterpret_cast<GetMappingGenFn>(
                        ::GetProcAddress(hXmem, "XMemCompatGetMappingGeneration"));
                    if (fn) {
                        s_fn.store(fn, std::memory_order_release);
                    }
                    s_checkedModule.store(hXmem, std::memory_order_release);
                }
            } else {
                s_lastNullProbeMs.store(nowMs, std::memory_order_relaxed);
            }
        }
    }
    return fn ? fn() : 0ull;
}

bool IsCpuWritableHeap(const D3D12_HEAP_PROPERTIES& heap) noexcept
{
    if (heap.Type == D3D12_HEAP_TYPE_UPLOAD || heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
        return true;
    }
    if (heap.Type == D3D12_HEAP_TYPE_CUSTOM &&
        (heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
         heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)) {
        return true;
    }
    return false;
}

// Reads title UMA bytes across 64 KiB title page boundaries because adjacent
// title pages can map to non-contiguous CPU alias addresses.
bool ReadTitleUmaRange(UINT64 titleVa, std::byte* dst, size_t bytes) noexcept
{
    if (!titleVa || !dst) {
        return false;
    }
    if (bytes == 0u) {
        return true;
    }
    if (bytes > UINTPTR_MAX - titleVa) {
        return false;
    }
    while (bytes != 0u) {
        const size_t pageRemain = static_cast<size_t>(kTitlePageBytes - (titleVa % kTitlePageBytes));
        const size_t chunk = (std::min)(bytes, pageRemain);
        const UINT64 cpuVa = pc_compat::TranslateScarlettUmaAlias(titleVa);
        if (!cpuVa || !pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(cpuVa, dst, chunk)) {
            return false;
        }
        titleVa += chunk;
        dst += chunk;
        bytes -= chunk;
    }
    return true;
}

// Checks whether [titleStart, titleStart + bytes) translates linearly into a single
// contiguous CPU VA span so ScarlettWriteWatchJournal can query it safely.
bool ResolveContiguousCpuRange(UINT64 titleStart, UINT64 bytes, UINT64& outCpuStart) noexcept
{
    outCpuStart = 0ull;
    if (!titleStart || !bytes || bytes > UINTPTR_MAX - titleStart) {
        return false;
    }
    const UINT64 baseCpu = pc_compat::TranslateScarlettUmaAlias(titleStart);
    if (!baseCpu || bytes > UINTPTR_MAX - baseCpu) {
        return false;
    }
    const UINT64 endTitle = titleStart + bytes;
    UINT64 cursor = (titleStart + kTitlePageBytes) & ~(kTitlePageBytes - 1ull);
    while (cursor < endTitle) {
        const UINT64 expected = baseCpu + (cursor - titleStart);
        if (pc_compat::TranslateScarlettUmaAlias(cursor) != expected) {
            return false;
        }
        if (cursor > UINT64_MAX - kTitlePageBytes) {
            break;
        }
        cursor += kTitlePageBytes;
    }
    outCpuStart = baseCpu;
    return true;
}

// Single-pass 64-bit hash and non-zero probe over a page buffer.
UINT64 HashAndProbePage(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept
{
    UINT64 h0 = 0xCBF29CE484222325ull ^ static_cast<UINT64>(bytes);
    UINT64 h1 = 0x9E3779B97F4A7C15ull ^ static_cast<UINT64>(bytes);
    UINT64 h2 = 0x517CC1B727220A95ull ^ static_cast<UINT64>(bytes);
    UINT64 h3 = 0x94D049BB133111EBull ^ static_cast<UINT64>(bytes);
    UINT64 orAccum = 0ull;
    size_t offset = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    for (; bytes - offset >= 32u; offset += 32u) {
        UINT64 w0 = 0ull;
        UINT64 w1 = 0ull;
        UINT64 w2 = 0ull;
        UINT64 w3 = 0ull;
        std::memcpy(&w0, data + offset, sizeof(w0));
        std::memcpy(&w1, data + offset + 8u, sizeof(w1));
        std::memcpy(&w2, data + offset + 16u, sizeof(w2));
        std::memcpy(&w3, data + offset + 24u, sizeof(w3));
        orAccum |= (w0 | w1 | w2 | w3);
        h0 = _mm_crc32_u64(h0, w0);
        h1 = _mm_crc32_u64(h1, w1);
        h2 = _mm_crc32_u64(h2, w2);
        h3 = _mm_crc32_u64(h3, w3);
    }
#else
    for (; bytes - offset >= 32u; offset += 32u) {
        UINT64 w0 = 0ull;
        UINT64 w1 = 0ull;
        UINT64 w2 = 0ull;
        UINT64 w3 = 0ull;
        std::memcpy(&w0, data + offset, sizeof(w0));
        std::memcpy(&w1, data + offset + 8u, sizeof(w1));
        std::memcpy(&w2, data + offset + 16u, sizeof(w2));
        std::memcpy(&w3, data + offset + 24u, sizeof(w3));
        orAccum |= (w0 | w1 | w2 | w3);
        h0 = (h0 ^ w0) * 0x100000001B3ull;
        h1 = (h1 ^ w1) * 0x100000001B3ull;
        h2 = (h2 ^ w2) * 0x100000001B3ull;
        h3 = (h3 ^ w3) * 0x100000001B3ull;
    }
#endif
    UINT64 h = h0 ^
               ((h1 << 13u) | (h1 >> 51u)) ^
               ((h2 << 29u) | (h2 >> 35u)) ^
               ((h3 << 47u) | (h3 >> 17u));
    for (; bytes - offset >= sizeof(UINT64); offset += sizeof(UINT64)) {
        UINT64 word = 0ull;
        std::memcpy(&word, data + offset, sizeof(word));
        orAccum |= word;
        h ^= word;
        h *= 0x100000001B3ull;
        h ^= (h >> 32u);
    }
    for (; offset < bytes; ++offset) {
        const UINT64 b = static_cast<UINT64>(std::to_integer<uint8_t>(data[offset]));
        orAccum |= b;
        h ^= b;
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    outHasNonZero = (orAccum != 0ull);
    return h;
}

UINT64 HashZeroPiece16k(size_t bytes) noexcept
{
    static const std::array<std::byte, static_cast<size_t>(kPiece16kBytes)> s_zeroBuf{};
    static const UINT64 s_fullZeroHash = []() noexcept -> UINT64 {
        bool nz = false;
        return HashAndProbePage(s_zeroBuf.data(), s_zeroBuf.size(), nz);
    }();
    if (bytes == s_zeroBuf.size()) {
        return s_fullZeroHash;
    }
    bool nz = false;
    const size_t clamped = (std::min)(bytes, s_zeroBuf.size());
    return HashAndProbePage(s_zeroBuf.data(), clamped, nz);
}

void ComputePiece16kHashes(
    const std::byte* pageData,
    UINT64 pageLen,
    std::array<UINT64, 4u>& outHashes) noexcept
{
    outHashes.fill(0ull);
    const size_t pieceCount = static_cast<size_t>((pageLen + (kPiece16kBytes - 1ull)) >> 14u);
    for (size_t q = 0u; q < pieceCount && q < 4u; ++q) {
        const UINT64 relOff = static_cast<UINT64>(q) << 14u;
        const UINT64 len = (std::min)(kPiece16kBytes, pageLen - relOff);
        bool nz = false;
        outHashes[q] = HashAndProbePage(
            pageData + static_cast<size_t>(relOff), static_cast<size_t>(len), nz);
    }
}

__declspec(noinline) bool HashAndProbeCpuDirectSeh(
    UINT64 cpuVa, size_t bytes, UINT64& outHash, bool& outHasNonZero) noexcept
{
    if (cpuVa < 0x10000ull || bytes > UINTPTR_MAX - cpuVa) {
        return false;
    }
    if (bytes == 0u) {
        outHash = HashAndProbePage(nullptr, 0u, outHasNonZero);
        return true;
    }
    __try {
        const auto* ptr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuVa));
        outHash = HashAndProbePage(ptr, bytes, outHasNonZero);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Hashes all requested 4 KiB sub-pages inside a single 64 KiB title page under one SEH frame
// and one alias translation instead of up to 16 separate SEH + alias lookups per page.
__declspec(noinline) bool HashSubPagesContiguousSeh(
    UINT64 cpuBase,
    UINT64 pageLen,
    size_t firstSub,
    size_t lastSub,
    size_t totalSubs,
    bool filterWwSubs,
    uint16_t wwSubMask,
    std::array<UINT64, 16u>& outHashes) noexcept
{
    if (cpuBase < 0x10000ull || pageLen == 0ull || pageLen > UINTPTR_MAX - cpuBase) {
        return false;
    }
    __try {
        const auto* const basePtr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuBase));
        for (size_t s = firstSub; s <= lastSub && s < totalSubs && s < 16u; ++s) {
            if (filterWwSubs && ((wwSubMask & (1u << s)) == 0u)) {
                continue;
            }
            const UINT64 subRelOff = static_cast<UINT64>(s) << kSmallPageShift;
            if (subRelOff >= pageLen) {
                break;
            }
            const UINT64 subLen = (std::min)(UINT64{4096ull}, pageLen - subRelOff);
            bool subNonZero = false;
            outHashes[s] = HashAndProbePage(
                basePtr + static_cast<size_t>(subRelOff), static_cast<size_t>(subLen), subNonZero);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Zero-copy in-place hash when [titleVa, titleVa + bytes) stays inside one 64 KiB title page;
// falls back to ReadTitleUmaRange + HashAndProbePage when crossing a 64 KiB alias boundary.
bool HashAndProbeTitleUmaPage(
    UINT64 titleVa,
    std::byte* scratchBuf,
    size_t bytes,
    UINT64& outHash,
    bool& outHasNonZero,
    bool& outCopiedToScratch) noexcept
{
    outCopiedToScratch = false;
    if (titleVa < 0x10000ull || bytes > UINTPTR_MAX - titleVa) {
        return false;
    }
    const size_t pageRemain = static_cast<size_t>(kTitlePageBytes - (titleVa % kTitlePageBytes));
    if (bytes <= pageRemain) {
        const UINT64 cpuVa = pc_compat::TranslateScarlettUmaAlias(titleVa);
        if (!cpuVa) {
            return false;
        }
        return HashAndProbeCpuDirectSeh(cpuVa, bytes, outHash, outHasNonZero);
    }
    if (!scratchBuf || !ReadTitleUmaRange(titleVa, scratchBuf, bytes)) {
        return false;
    }
    outHash = HashAndProbePage(scratchBuf, bytes, outHasNonZero);
    outCopiedToScratch = true;
    return true;
}

UINT64 HashCpuSubSpansLayout(
    UINT64 pageOff,
    const std::vector<std::pair<UINT64, UINT64>>& cpuSubSpans) noexcept
{
    UINT64 h = 0xCBF29CE484222325ull ^ pageOff;
    h *= 0x100000001B3ull;
    for (const auto& sub : cpuSubSpans) {
        h ^= (sub.first - pageOff);
        h *= 0x100000001B3ull;
        h ^= sub.second;
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    return h;
}

UINT64 HashAndProbeCpuSubSpans(
    const std::byte* pageData,
    UINT64 pageOff,
    UINT64 pageLen,
    const std::vector<std::pair<UINT64, UINT64>>& cpuSubSpans,
    bool& outHasNonZero) noexcept
{
    UINT64 h = 0xCBF29CE484222325ull;
    bool anyNonZero = false;
    for (const auto& sub : cpuSubSpans) {
        const UINT64 subOff = sub.first;
        const UINT64 subLen = sub.second;
        if (subLen == 0ull || subOff < pageOff || (subOff - pageOff) + subLen > pageLen) {
            continue;
        }
        const size_t relOff = static_cast<size_t>(subOff - pageOff);
        bool subNonZero = false;
        const UINT64 subHash = HashAndProbePage(
            pageData + relOff, static_cast<size_t>(subLen), subNonZero);
        if (subNonZero) {
            anyNonZero = true;
        }
        h ^= (subOff - pageOff);
        h *= 0x100000001B3ull;
        h ^= subLen;
        h *= 0x100000001B3ull;
        h ^= subHash;
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    outHasNonZero = anyNonZero;
    return h;
}

__declspec(noinline) bool CopyTableTokensSeh(void* dst, const void* src, SIZE_T bytes) noexcept
{
    if (bytes == 0u) {
        return true;
    }
    if (!dst || !src) {
        return false;
    }
    const uintptr_t srcAddr = reinterpret_cast<uintptr_t>(src);
    if (srcAddr < 0x10000u || bytes > (~static_cast<uintptr_t>(0u)) - srcAddr) {
        return false;
    }
    __try {
        std::memcpy(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

UINT64 BufferElementBytesForFormat(DXGI_FORMAT fmt) noexcept
{
    const UINT64 common = pc_compat::GpuWrittenResourceTracker::EstimateFormatElementBytes(fmt);
    if (common != 0ull) {
        return common;
    }
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return 12ull;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return 4ull;
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return 2ull;
    default:
        return 0ull;
    }
}

struct DirtySlice {
    UINT64 dstOffset = 0ull;
    size_t payloadOffset = 0u;
    UINT64 bytes = 0ull;
};

struct SubPageCommitRecord {
    size_t pageIndex = 0u;
    size_t subIndex = 0u;
    UINT64 subHash = 0ull;
};

struct HotSubPagePromotion {
    size_t pageIndex = 0u;
    std::array<UINT64, 16u> subHashes{};
};

struct Piece16kCommitRecord {
    size_t pageIndex = 0u;
    std::array<UINT64, 4u> pieceHashes{};
};

struct PartialPageMeta {
    UINT64 fullPageHash = 0ull;
    UINT32 lastCpuSubSpanBytes = 0u;
};

UINT16 CoarseTickSec(UINT64 tickMs) noexcept
{
    return static_cast<UINT16>((tickMs >> 10u) & 0xFFFFu);
}

bool IsCoarseTickReached(UINT16 nowSec, UINT16 targetSec) noexcept
{
    return static_cast<int16_t>(nowSec - targetSec) >= 0;
}

void CanonicalizeTitleRangePages(
    UINT64 titleStart,
    UINT64 rangeBytes,
    UINT64& outFirstPage,
    UINT64& outLastPage) noexcept
{
    if (titleStart < 0x10000ull || rangeBytes == 0ull) {
        outFirstPage = 0ull;
        outLastPage = UINT64_MAX;
        return;
    }
    const UINT64 endVa = (rangeBytes <= UINT64_MAX - titleStart)
        ? (titleStart + rangeBytes)
        : UINT64_MAX;
    const UINT64 rawFirst = titleStart & ~(kTitlePageBytes - 1ull);
    const UINT64 rawLast = (endVa - 1ull) & ~(kTitlePageBytes - 1ull);
    const UINT64 cFirst = pc_compat::CanonicalizeStreamingPageAddress(rawFirst);
    const UINT64 cLast = pc_compat::CanonicalizeStreamingPageAddress(rawLast);
    if (cFirst <= cLast) {
        outFirstPage = cFirst;
        outLastPage = cLast;
    } else {
        outFirstPage = cLast;
        outLastPage = cFirst;
    }
}

struct PageCommitRecord {
    size_t pageIndex = 0u;
    UINT64 hash = 0ull;
    UINT64 subSpanDigest = 0ull;
    UINT64 fullPageHash = 0ull;
    UINT32 cpuSubSpanBytes = 0u;
    UINT64 wwEpoch = 0ull;
    uint8_t wwTracked = 0u;
    UINT64 dsEpoch = 0ull;
    UINT64 roGuardEpoch = 0ull;
    UINT64 roGuardPrimaryPage = 0ull;
    UINT32 roGuardPfn = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    uint8_t roGuardArmed = 0u;
    uint8_t streamKind = 0u;
    uint8_t partialHash = 0u;
    uint8_t hasFullPageHash = 0u;
    uint8_t subPageOnly = 0u;
    uint8_t clearSubPageHashes = 0u;
    uint8_t wasMutated = 0u;
    UINT64 observedRoFaultEpoch = 0ull;
    UINT64 remapEpoch = 0ull;
};

struct PageState {
    static constexpr uint8_t kFlagRoGuardTracked    = 1u << 0u;
    static constexpr uint8_t kFlagPartialHash       = 1u << 1u;
    static constexpr uint8_t kFlagHasSubPageHashes  = 1u << 2u;
    static constexpr uint8_t kFlagHasPiece16kHashes = 1u << 3u;
    static constexpr uint8_t kFlagAutoGpuOnly       = 1u << 4u;
    static constexpr uint8_t kFlagWasMutated        = 1u << 5u;

    UINT64 hash = 0ull;
    UINT64 subSpanDigest = 0ull;
    UINT64 wwEpoch = 0ull;
    UINT64 dsEpoch = 0ull;
    UINT64 roGuardEpoch = 0ull;
    UINT64 remapEpoch = 0ull;
    UINT32 roGuardPfn = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    UINT16 roRetryTickSec = 0u;
    UINT16 periodicSkipRemain = 0u;
    uint8_t uploaded = 0u;
    uint8_t wwTracked = 0u; // 0=untested, 1=tracked, 2=unsupported
    uint8_t streamKind = 0u;
    uint8_t roArmFailCount = 0u;
    uint8_t cleanRounds = 0u;
    uint8_t flags = 0u;
    UINT16 reserved = 0u;

    [[nodiscard]] bool RoGuardTracked() const noexcept { return (flags & kFlagRoGuardTracked) != 0u; }
    void SetRoGuardTracked(bool v) noexcept
    {
        flags = v ? static_cast<uint8_t>(flags | kFlagRoGuardTracked)
                  : static_cast<uint8_t>(flags & ~kFlagRoGuardTracked);
    }
    [[nodiscard]] bool PartialHash() const noexcept { return (flags & kFlagPartialHash) != 0u; }
    void SetPartialHash(bool v) noexcept
    {
        flags = v ? static_cast<uint8_t>(flags | kFlagPartialHash)
                  : static_cast<uint8_t>(flags & ~kFlagPartialHash);
    }
    [[nodiscard]] bool HasSubPageHashes() const noexcept { return (flags & kFlagHasSubPageHashes) != 0u; }
    void SetHasSubPageHashes(bool v) noexcept
    {
        flags = v ? static_cast<uint8_t>(flags | kFlagHasSubPageHashes)
                  : static_cast<uint8_t>(flags & ~kFlagHasSubPageHashes);
    }
    [[nodiscard]] bool HasPiece16kHashes() const noexcept { return (flags & kFlagHasPiece16kHashes) != 0u; }
    void SetHasPiece16kHashes(bool v) noexcept
    {
        flags = v ? static_cast<uint8_t>(flags | kFlagHasPiece16kHashes)
                  : static_cast<uint8_t>(flags & ~kFlagHasPiece16kHashes);
    }
    [[nodiscard]] bool IsAutoGpuOnly() const noexcept { return (flags & kFlagAutoGpuOnly) != 0u; }
    void SetAutoGpuOnly(bool v) noexcept
    {
        flags = v ? static_cast<uint8_t>(flags | kFlagAutoGpuOnly)
                  : static_cast<uint8_t>(flags & ~kFlagAutoGpuOnly);
    }
    [[nodiscard]] bool WasMutated() const noexcept { return (flags & kFlagWasMutated) != 0u; }
    void SetWasMutated(bool v) noexcept
    {
        flags = v ? static_cast<uint8_t>(flags | kFlagWasMutated)
                  : static_cast<uint8_t>(flags & ~kFlagWasMutated);
    }
};
static_assert(sizeof(PageState) == 64u);

struct BufferState {
    struct CleanSpanEntry {
        size_t firstPage = 0u;
        size_t lastPage = 0u;
        UINT64 canonFirst = 0ull;
        UINT64 canonLast = 0ull;
        UINT64 dsSeq = 0ull;
        UINT64 dsGlobalSeq = 0ull;
        UINT64 remapEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        UINT64 roFaultSeq = 0ull;
        UINT64 forgetEpoch = 0ull;
        UINT64 cleanFrameKey = 0ull;
        UINT64 wwStripeEpochSum = 0ull;
        uint32_t wwStripeMask = 0u;
        UINT32 gpuOnlyPages = 0u;
        UINT32 roCleanPages = 0u;
        UINT32 gpuWrittenPages = 0u;
        UINT32 unmappedPages = 0u;
        uint8_t valid = 0u;
        uint8_t inStreamingPool = 0u;
        uint8_t anyRoGuard = 0u;
        uint8_t anyGpuOnly = 0u;
        uint8_t eventProtected = 0u;
    };
    static constexpr size_t kCleanSpanSlots = 16u;

    std::mutex syncMutex;
    UINT64 titleBaseAddr = 0ull;
    UINT64 backingBytes = 0ull;
    UINT64 bufferWidth = 0ull;
    D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_CPU_PAGE_PROPERTY cpuPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    bool isCpuWritableHeap = false;
    bool isReadbackHeap = false;
    bool isInPlace = false;
    std::atomic<uint8_t> bindlessSkipKind{0u};
    bool wwUnsupported = false;
    bool anyRoArmed = false;
    bool initialized = false;
    bool landed = false;
    bool lazyRegistered = false;
    bool explicitTitleGpuWrite = false;
    UINT32 pageShift = kSmallPageShift;
    UINT64 streamingPoolRemapEpoch = 0ull;
    UINT64 cachedContigXmemGen = 0ull;
    UINT64 cachedContigCpuBase = 0ull;
    bool cachedContigValid = false;
    UINT64 verifiedNonStreamDsSeq = 0ull;
    UINT64 verifiedNonStreamDsGlobalSeq = 0ull;
    size_t verifiedNonStreamFirst = 0u;
    size_t verifiedNonStreamLast = 0u;
    bool wholeBufferUniformWw = false;
    const pc_compat::ScarlettWriteWatchJournal* wholeBufferWwJournal = nullptr;
    UINT64 wholeBufferWwEpoch = 0ull;
    UINT64 wholeBufferAutoGpuOnlyCount = 0ull;
    std::array<CleanSpanEntry, kCleanSpanSlots> cleanSpans{};
    uint8_t nextCleanSpanVictim = 0u;
    std::vector<PageState> pages;
    std::unordered_map<size_t, std::array<UINT64, 16u>> hotSubPageHashes;
    std::unordered_map<size_t, std::array<UINT64, 4u>> piece16kHashes;
    std::unordered_map<size_t, PartialPageMeta> partialMeta;

    void InvalidateCleanSpans() noexcept
    {
        for (auto& e : cleanSpans) {
            e.valid = 0u;
        }
        nextCleanSpanVictim = 0u;
    }

    void MaterializeUniformWwEpoch() noexcept
    {
        if (!wholeBufferUniformWw) {
            return;
        }
        for (auto& ps : pages) {
            if (ps.wwTracked == 1u && ps.wwEpoch < wholeBufferWwEpoch) {
                ps.wwEpoch = wholeBufferWwEpoch;
            }
        }
        wholeBufferUniformWw = false;
        wholeBufferWwJournal = nullptr;
    }
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
struct alignas(64) BufferShard {
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<const ID3D12Resource*, std::shared_ptr<BufferState>> entries;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

size_t ShardIndexFor(const ID3D12Resource* res) noexcept
{
    uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) >> 4u;
    x ^= x >> 33u;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33u;
    return static_cast<size_t>(x) & (kShardCount - 1u);
}

std::array<BufferShard, kShardCount>& GetBufferShards() noexcept
{
    static auto* s_shards = new std::array<BufferShard, kShardCount>();
    return *s_shards;
}

std::shared_ptr<BufferState> AcquireBufferState(ID3D12Resource* nativeBuffer) noexcept
{
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    AcquireSRWLockShared(&shard.lock);
    const auto it = shard.entries.find(nativeBuffer);
    if (it != shard.entries.end()) {
        std::shared_ptr<BufferState> found = it->second;
        ReleaseSRWLockShared(&shard.lock);
        return found;
    }
    ReleaseSRWLockShared(&shard.lock);

    std::shared_ptr<BufferState> created;
    try {
        created = std::make_shared<BufferState>();
    } catch (...) {
        return nullptr;
    }

    AcquireSRWLockExclusive(&shard.lock);
    try {
        auto [insIt, inserted] = shard.entries.try_emplace(nativeBuffer, created);
        std::shared_ptr<BufferState> result = inserted ? std::move(created) : insIt->second;
        ReleaseSRWLockExclusive(&shard.lock);
        return result;
    } catch (...) {
        ReleaseSRWLockExclusive(&shard.lock);
        return nullptr;
    }
}

struct ListRefreshMemo {
    static constexpr size_t kSets = 256u;
    static constexpr size_t kWays = 4u;
    static constexpr size_t kSlots = kSets * kWays;
    static_assert((kSets & (kSets - 1u)) == 0u);

    struct Entry {
        UINT64 resetEpoch = 0ull;
        UINT64 forgetEpoch = 0ull;
        const void* listKey = nullptr;
        UINT64 listGeneration = 0ull;
        const ID3D12Resource* nativeBuffer = nullptr;
        UINT64 titleBaseAddr = 0ull;
        UINT64 offsetBytes = 0ull;
        UINT64 rangeBytes = 0ull;
        UINT64 dsSeq = 0ull;
        UINT64 dsGlobalSeq = 0ull;
        UINT64 poolRemapEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        UINT64 roFaultSeq = 0ull;
        uint8_t inStreamingPool = 0u;
        uint8_t usesRoGuard = 0u;
        uint8_t eventProtected = 0u;
    };

    std::array<Entry, kSlots> slots{};
    std::array<uint8_t, kSets> nextVictim{};

    static size_t SetFor(const ID3D12Resource* res) noexcept
    {
        uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) >> 4u;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return static_cast<size_t>(h) & (kSets - 1u);
    }

    bool Contains(const void* listKey, UINT64 listGen, const ID3D12Resource* res,
                  UINT64 titleBase, UINT64 offsetBytes, UINT64 rangeBytes,
                  UINT64 curEpoch, UINT64 curForgetEpoch,
                  UINT64 curDsGlobalSeq, UINT64 curDsNonStreamSeq,
                  UINT64 curPoolRemapEpoch, UINT64 curXmemMapGen, UINT64 curRoFaultSeq,
                  const DirectStorageDirtyTracker& dsTracker,
                  const StreamingRemapTracker& remapTracker,
                  bool* outInStreamingPool = nullptr,
                  bool* outUsesRoGuard = nullptr) noexcept
    {
        if (!listKey || !res) {
            return false;
        }
        const UINT64 reqEnd = (rangeBytes <= UINT64_MAX - offsetBytes)
            ? (offsetBytes + rangeBytes)
            : UINT64_MAX;
        const size_t base = SetFor(res) * kWays;
        for (size_t w = 0u; w < kWays; ++w) {
            auto& e = slots[base + w];
            const UINT64 eEnd = (e.rangeBytes <= UINT64_MAX - e.offsetBytes)
                ? (e.offsetBytes + e.rangeBytes)
                : UINT64_MAX;
            const bool sameList = (e.listKey == listKey && e.listGeneration == listGen);
            const bool crossListEventProtected =
                (e.eventProtected != 0u &&
                 (e.inStreamingPool == 0u || (curXmemMapGen != 0ull && e.xmemMapGen == curXmemMapGen)));
            if (e.resetEpoch == curEpoch &&
                e.forgetEpoch == curForgetEpoch &&
                (sameList || crossListEventProtected) &&
                e.nativeBuffer == res &&
                e.titleBaseAddr == titleBase &&
                (e.usesRoGuard == 0u || e.roFaultSeq == curRoFaultSeq)) {
                const bool rangeCovered = (offsetBytes >= e.offsetBytes && reqEnd <= eEnd);
                if (!rangeCovered) {
                    continue;
                }
                const UINT64 expectedDsSeq = (e.inStreamingPool != 0u)
                    ? curDsGlobalSeq
                    : curDsNonStreamSeq;
                const bool dsChanged = (e.dsSeq != expectedDsSeq);
                const bool remapChanged = (e.inStreamingPool != 0u && e.poolRemapEpoch != curPoolRemapEpoch);
                if (dsChanged || remapChanged) {
                    UINT64 canonFirst = 0ull;
                    UINT64 canonLast = UINT64_MAX;
                    const UINT64 checkStart = (offsetBytes <= UINT64_MAX - titleBase)
                        ? (titleBase + offsetBytes)
                        : UINT64_MAX;
                    CanonicalizeTitleRangePages(checkStart, rangeBytes, canonFirst, canonLast);
                    if (dsChanged) {
                        const bool dsOverlap = (e.inStreamingPool != 0u)
                            ? dsTracker.HasRangeOverlapSince(e.dsSeq, expectedDsSeq, canonFirst, canonLast)
                            : dsTracker.HasNonStreamingRangeOverlapSince(
                                  e.dsSeq, expectedDsSeq, e.dsGlobalSeq, canonFirst, canonLast);
                        if (dsOverlap) {
                            continue;
                        }
                    }
                    if (remapChanged &&
                        remapTracker.HasRangeOverlapSince(e.poolRemapEpoch, curPoolRemapEpoch, canonFirst, canonLast)) {
                        continue;
                    }
                    // Proven no overlap with [canonFirst, canonLast]; advance memo epochs for future hits.
                    if (dsChanged && e.offsetBytes == offsetBytes && e.rangeBytes == rangeBytes) {
                        e.dsSeq = expectedDsSeq;
                        e.dsGlobalSeq = curDsGlobalSeq;
                    }
                    if (remapChanged && e.offsetBytes == offsetBytes && e.rangeBytes == rangeBytes) {
                        e.poolRemapEpoch = curPoolRemapEpoch;
                    }
                }
                if (outInStreamingPool) {
                    *outInStreamingPool = (e.inStreamingPool != 0u);
                }
                if (outUsesRoGuard) {
                    *outUsesRoGuard = (e.usesRoGuard != 0u);
                }
                return true;
            }
        }
        return false;
    }

    void Record(const void* listKey, UINT64 listGen, const ID3D12Resource* res,
                UINT64 titleBase, UINT64 offsetBytes, UINT64 rangeBytes,
                UINT64 curEpoch, UINT64 curForgetEpoch,
                UINT64 curDsGlobalSeq, UINT64 curDsNonStreamSeq,
                UINT64 curPoolRemapEpoch, UINT64 curXmemMapGen, UINT64 curRoFaultSeq,
                bool inStreamingPool, bool usesRoGuard, bool eventProtected = false) noexcept
    {
        if (!listKey || !res) {
            return;
        }
        const uint8_t streamFlag = inStreamingPool ? uint8_t{1u} : uint8_t{0u};
        const uint8_t roFlag = usesRoGuard ? uint8_t{1u} : uint8_t{0u};
        const uint8_t eventProtFlag = eventProtected ? uint8_t{1u} : uint8_t{0u};
        const UINT64 scopedDsSeq = inStreamingPool ? curDsGlobalSeq : curDsNonStreamSeq;
        const UINT64 reqEnd = (rangeBytes <= UINT64_MAX - offsetBytes)
            ? (offsetBytes + rangeBytes)
            : UINT64_MAX;
        const size_t setIdx = SetFor(res);
        const size_t base = setIdx * kWays;
        size_t freeWay = kWays;
        for (size_t w = 0u; w < kWays; ++w) {
            auto& e = slots[base + w];
            if (e.resetEpoch == curEpoch &&
                e.forgetEpoch == curForgetEpoch &&
                e.listKey == listKey &&
                e.listGeneration == listGen &&
                e.nativeBuffer == res &&
                e.titleBaseAddr == titleBase) {
                const UINT64 eEnd = (e.rangeBytes <= UINT64_MAX - e.offsetBytes)
                    ? (e.offsetBytes + e.rangeBytes)
                    : UINT64_MAX;
                const bool epochsMatch =
                    (e.inStreamingPool == streamFlag) &&
                    (e.usesRoGuard == roFlag) &&
                    (e.eventProtected == eventProtFlag) &&
                    (e.dsSeq == scopedDsSeq) &&
                    (streamFlag == 0u || (e.poolRemapEpoch == curPoolRemapEpoch && e.xmemMapGen == curXmemMapGen)) &&
                    (roFlag == 0u || e.roFaultSeq == curRoFaultSeq);
                if (epochsMatch && offsetBytes <= eEnd && reqEnd >= e.offsetBytes) {
                    const UINT64 mergedStart = (std::min)(e.offsetBytes, offsetBytes);
                    const UINT64 mergedEnd = (std::max)(eEnd, reqEnd);
                    e.offsetBytes = mergedStart;
                    e.rangeBytes = mergedEnd - mergedStart;
                    e.dsGlobalSeq = curDsGlobalSeq;
                    return;
                }
                if (e.offsetBytes == offsetBytes) {
                    e.rangeBytes = epochsMatch ? (std::max)(e.rangeBytes, rangeBytes) : rangeBytes;
                    e.dsSeq = scopedDsSeq;
                    e.dsGlobalSeq = curDsGlobalSeq;
                    e.poolRemapEpoch = curPoolRemapEpoch;
                    e.xmemMapGen = curXmemMapGen;
                    e.roFaultSeq = curRoFaultSeq;
                    e.inStreamingPool = streamFlag;
                    e.usesRoGuard = roFlag;
                    e.eventProtected = eventProtFlag;
                    return;
                }
            }
            if (freeWay == kWays && e.eventProtected == 0u &&
                (e.resetEpoch != curEpoch || e.forgetEpoch != curForgetEpoch ||
                 e.listKey != listKey || e.listGeneration != listGen)) {
                freeWay = w;
            }
        }
        const size_t targetWay = (freeWay < kWays)
            ? freeWay
            : static_cast<size_t>(nextVictim[setIdx]++ & (kWays - 1u));
        slots[base + targetWay] = Entry{
            curEpoch, curForgetEpoch, listKey, listGen, res, titleBase,
            offsetBytes, rangeBytes, scopedDsSeq, curDsGlobalSeq, curPoolRemapEpoch,
            curXmemMapGen, curRoFaultSeq, streamFlag, roFlag, eventProtFlag};
    }

    void InvalidateResource(const ID3D12Resource* res) noexcept
    {
        if (!res) {
            return;
        }
        const size_t base = SetFor(res) * kWays;
        for (size_t w = 0u; w < kWays; ++w) {
            auto& e = slots[base + w];
            if (e.nativeBuffer == res) {
                e.nativeBuffer = nullptr;
                e.resetEpoch = 0ull;
            }
        }
    }
};

struct ThreadStagingBlock {
    UINT64 resetEpoch = 0ull;
    ID3D12Device* device = nullptr;
    ComPtr<ID3D12Resource> resource;
    std::byte* mapped = nullptr;
    UINT64 capacity = 0ull;
    UINT64 used = 0ull;

    void Reset() noexcept
    {
        if (resource && mapped) {
            constexpr D3D12_RANGE kNoWrite{0u, 0u};
            resource->Unmap(0u, &kNoWrite);
        }
        resource.Reset();
        mapped = nullptr;
        device = nullptr;
        capacity = 0ull;
        used = 0ull;
        resetEpoch = 0ull;
    }

    bool Allocate(ID3D12Device& reqDevice, UINT64 bytes,
                  ComPtr<ID3D12Resource>& outResource, std::byte*& outPtr,
                  UINT64& outOffset, bool& outNeedsUnmap) noexcept
    {
        outResource.Reset();
        outPtr = nullptr;
        outOffset = 0ull;
        outNeedsUnmap = false;
        if (bytes == 0ull) {
            return false;
        }
        const UINT64 alignedBytes = (bytes + 15ull) & ~15ull;
        if (alignedBytes == 0ull) {
            return false;
        }

        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        uploadHeap.CreationNodeMask = 1u;
        uploadHeap.VisibleNodeMask = 1u;

        auto makeDesc = [](UINT64 width) noexcept -> D3D12_RESOURCE_DESC {
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = width;
            d.Height = 1u;
            d.DepthOrArraySize = 1u;
            d.MipLevels = 1u;
            d.Format = DXGI_FORMAT_UNKNOWN;
            d.SampleDesc = {1u, 0u};
            d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            d.Flags = D3D12_RESOURCE_FLAG_NONE;
            return d;
        };

        if (alignedBytes > kDedicatedStagingThresholdBytes) {
            const D3D12_RESOURCE_DESC desc = makeDesc(alignedBytes);
            ComPtr<ID3D12Resource> dedicated;
            if (FAILED(reqDevice.CreateCommittedResource(
                    &uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                    IID_PPV_ARGS(dedicated.GetAddressOf()))) || !dedicated) {
                return false;
            }
            constexpr D3D12_RANGE kNoRead{0u, 0u};
            void* ptr = nullptr;
            if (FAILED(dedicated->Map(0u, &kNoRead, &ptr)) || !ptr) {
                return false;
            }
            outResource = std::move(dedicated);
            outPtr = static_cast<std::byte*>(ptr);
            outOffset = 0ull;
            outNeedsUnmap = true;
            return true;
        }

        const UINT64 curEpoch = g_resetEpoch.load(std::memory_order_acquire);
        if (resetEpoch != curEpoch || device != &reqDevice || !resource || !mapped ||
            alignedBytes > capacity - used) {
            Reset();
            const D3D12_RESOURCE_DESC desc = makeDesc(kStagingBlockBytes);
            ComPtr<ID3D12Resource> block;
            if (FAILED(reqDevice.CreateCommittedResource(
                    &uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                    IID_PPV_ARGS(block.GetAddressOf()))) || !block) {
                return false;
            }
            constexpr D3D12_RANGE kNoRead{0u, 0u};
            void* ptr = nullptr;
            if (FAILED(block->Map(0u, &kNoRead, &ptr)) || !ptr) {
                return false;
            }
            resetEpoch = curEpoch;
            device = &reqDevice;
            resource = std::move(block);
            mapped = static_cast<std::byte*>(ptr);
            capacity = kStagingBlockBytes;
            used = 0ull;
        }

        outResource = resource;
        outPtr = mapped + used;
        outOffset = used;
        outNeedsUnmap = false;
        used += alignedBytes;
        return true;
    }
};

struct ThreadLocalScratch {
    std::unique_ptr<ListRefreshMemo> memoPtr;
    struct PageRangePod {
        UINT64 firstPage = 0ull;
        UINT64 lastPage = 0ull;
    };
    struct TableMemoEntry {
        static constexpr size_t kMaxTrackedRanges = 8u;
        UINT64 resetEpoch = 0ull;
        UINT64 forgetEpoch = 0ull;
        const void* listKey = nullptr;
        UINT64 listGeneration = 0ull;
        UINT64 wwStripeEpochSum = 0ull;
        const pc_compat::ScarlettWriteWatchJournal* wwJournal = nullptr;
        UINT64 xmemMapGen = 0ull;
        uint32_t wwStripeMask = 0u;
        UINT srvTokenCount = 0u;
        UINT64 tokenDigestLo = 0ull;
        UINT64 tokenDigestHi = 0ull;
        UINT64 dsSeq = 0ull;
        UINT64 dsGlobalSeq = 0ull;
        UINT64 poolRemapEpoch = 0ull;
        UINT64 roFaultSeq = 0ull;
        uint8_t anyStreaming = 0u;
        uint8_t anyRoGuard = 0u;
        uint8_t trackedRangeCount = 0u;
        uint8_t trackedRangeOverflow = 0u;
        std::array<PageRangePod, kMaxTrackedRanges> trackedRanges{};
    };
    static constexpr size_t kTableMemoSets = 512u;
    static constexpr size_t kTableMemoWays = 4u;
    static constexpr size_t kTableMemoSlots = kTableMemoSets * kTableMemoWays;
    static_assert((kTableMemoSets & (kTableMemoSets - 1u)) == 0u);
    struct TableMemoStorage {
        std::array<TableMemoEntry, kTableMemoSlots> entries{};
        std::array<uint8_t, kTableMemoSets> victim{};
    };
    std::unique_ptr<TableMemoStorage> tableMemoPtr;
    ID3D12Device* cachedDescIncDevice = nullptr;
    UINT cachedDescIncStride = 0u;
    std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken, kMaxTableScanSlots> tableTokens{};
    std::array<uint16_t, kMaxTableScanSlots> tableSrvIndices{};
    ThreadStagingBlock staging{};
    std::vector<std::byte> pageBuf;
    std::vector<std::byte> dirtyPayload;
    std::vector<DirtySlice> dirtySlices;
    std::vector<PageCommitRecord> pageCommits;
    std::vector<SubPageCommitRecord> subPageCommits;
    std::vector<HotSubPagePromotion> hotSubPagePromotions;
    std::vector<Piece16kCommitRecord> piece16kCommits;
    std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange> wwRanges;
    std::vector<uint8_t> wwDirtyFlags;
    std::vector<uint16_t> wwSubPageMasks;
    std::vector<uint8_t> wwPageValid;
    std::vector<UINT64> wwPageEpochs;
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> gpuWrittenRanges;
    std::vector<std::pair<UINT64, UINT64>> cpuSubSpans;
    struct CoalescedBufferSpan {
        ID3D12Resource* res = nullptr;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 begin = 0ull;
        UINT64 end = 0ull;
    };
    struct FastResAccumSlot {
        uint32_t gen = 0u;
        uint32_t firstSpanIdx = 0u;
        uint32_t lastSpanIdx = 0u;
        uint32_t spanCount = 0u;
        ID3D12Resource* res = nullptr;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 width = 0ull;
        uint8_t valid = 0u;
        uint8_t coversFullBuffer = 0u;
        uint8_t pad[6]{};
    };
    static constexpr size_t kFastResMapSlots = 1024u;
    static_assert((kFastResMapSlots & (kFastResMapSlots - 1u)) == 0u);
    std::unique_ptr<std::array<FastResAccumSlot, kFastResMapSlots>> fastResMapPtr;
    uint32_t fastResMapGen = 0u;
    std::vector<ComPtr<ID3D12Resource>> tableHeldResources;
    std::vector<CoalescedBufferSpan> tableSpans;
    std::vector<pc_compat::ScarlettDescriptorBridge::DirectBufferSrvEntry> bindlessEntries;

    ListRefreshMemo* EnsureMemo() noexcept
    {
        if (!memoPtr) {
            memoPtr.reset(new (std::nothrow) ListRefreshMemo());
        }
        return memoPtr.get();
    }

    TableMemoStorage* EnsureTableMemo() noexcept
    {
        if (!tableMemoPtr) {
            tableMemoPtr.reset(new (std::nothrow) TableMemoStorage());
        }
        return tableMemoPtr.get();
    }

    uint32_t NextFastResMapGen() noexcept
    {
        if (!fastResMapPtr) {
            fastResMapPtr.reset(new (std::nothrow) std::array<FastResAccumSlot, kFastResMapSlots>{});
            if (!fastResMapPtr) {
                return 0u;
            }
        }
        ++fastResMapGen;
        if (fastResMapGen == 0u) {
            for (auto& s : *fastResMapPtr) {
                s.gen = 0u;
            }
            fastResMapGen = 1u;
        }
        return fastResMapGen;
    }

    FastResAccumSlot* FindOrInsertFastResSlot(
        ID3D12Resource* res, uint32_t gen, bool& outInserted) noexcept
    {
        outInserted = false;
        if (gen == 0u || !fastResMapPtr) {
            return nullptr;
        }
        uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) >> 4u;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        const size_t mask = kFastResMapSlots - 1u;
        const size_t start = static_cast<size_t>(h) & mask;
        auto& map = *fastResMapPtr;
        for (size_t probe = 0u; probe < 16u; ++probe) {
            auto& slot = map[(start + probe) & mask];
            if (slot.gen != gen) {
                slot.gen = gen;
                slot.res = res;
                slot.baseAddress = 0ull;
                slot.backingBytes = 0ull;
                slot.width = 0ull;
                slot.firstSpanIdx = 0u;
                slot.lastSpanIdx = 0u;
                slot.spanCount = 0u;
                slot.valid = 0u;
                slot.coversFullBuffer = 0u;
                outInserted = true;
                return &slot;
            }
            if (slot.res == res) {
                return &slot;
            }
        }
        return nullptr;
    }
};

ThreadLocalScratch& GetTlsScratch() noexcept
{
    static thread_local ThreadLocalScratch s_tls{};
    return s_tls;
}

bool RetainTransferResourceUnique(
    std::vector<ComPtr<ID3D12Resource>>& transferResources,
    ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return false;
    }
    const size_t n = transferResources.size();
    const size_t scanStart = (n > 16u) ? (n - 16u) : 0u;
    for (size_t i = n; i > scanStart; --i) {
        if (transferResources[i - 1u].Get() == resource) {
            return true;
        }
    }
    try {
        transferResources.emplace_back(resource);
        return true;
    } catch (...) {
        return false;
    }
}

bool EnsureStateInitializedLocked(
    BufferState& state,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    const UmaBufferRefreshContext& ctx,
    bool& outDeferredLazy,
    bool& outWholeGpuWrittenSkip) noexcept
{
    outDeferredLazy = false;
    outWholeGpuWrittenSkip = false;
    const bool identityMatches =
        state.initialized &&
        state.titleBaseAddr == titleBaseAddr &&
        state.backingBytes == backingBytes;
    if (identityMatches) {
        if (ctx.isInPlace) {
            state.isInPlace = true;
        }
        if (state.isInPlace || state.isReadbackHeap || state.landed) {
            return true;
        }
    }

    if (!identityMatches) {
        bool detectedInPlace = ctx.isInPlace || NativeResourceIsInPlace(nativeBuffer);
        D3D12_RESOURCE_FLAGS scarlettFlags = D3D12_RESOURCE_FLAG_NONE;
        bool hasScarlettFlags = false;
        if (ctx.resourceRegistry != nullptr) {
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
            if (ctx.resourceRegistry->TryPeekByNativeMetadata(nativeBuffer, spanMeta)) {
                scarlettFlags = spanMeta.scarlettDesc.Flags;
                hasScarlettFlags = true;
            }
        }
        if (detectedInPlace) {
            state.titleBaseAddr = titleBaseAddr;
            state.backingBytes = backingBytes;
            state.isInPlace = true;
            state.isReadbackHeap = false;
            state.bindlessSkipKind.store(1u, std::memory_order_release);
            state.wwUnsupported = false;
            state.anyRoArmed = false;
            state.landed = true;
            state.lazyRegistered = false;
            state.explicitTitleGpuWrite = false;
            state.pages.clear();
            state.hotSubPageHashes.clear();
            state.piece16kHashes.clear();
            state.partialMeta.clear();
            state.streamingPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
            state.cachedContigValid = false;
            state.cachedContigXmemGen = 0ull;
            state.cachedContigCpuBase = 0ull;
            state.verifiedNonStreamDsSeq = 0ull;
            state.verifiedNonStreamDsGlobalSeq = 0ull;
            state.wholeBufferUniformWw = false;
            state.wholeBufferWwJournal = nullptr;
            state.InvalidateCleanSpans();
            state.initialized = true;
            return true;
        }

        const D3D12_RESOURCE_DESC desc = nativeBuffer->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width == 0ull) {
            return false;
        }
        D3D12_HEAP_PROPERTIES heap{};
        D3D12_HEAP_FLAGS heapFlags{};
        if (FAILED(nativeBuffer->GetHeapProperties(&heap, &heapFlags))) {
            return false;
        }

        const UINT64 effectiveSpan = (backingBytes > 0ull) ? (std::min)(desc.Width, backingBytes) : desc.Width;
        if (effectiveSpan == 0ull) {
            return false;
        }
        const UINT32 pageShift = (effectiveSpan <= kSmallPageBufferCapBytes) ? kSmallPageShift : kLargePageShift;
        const UINT64 pageSize = 1ull << pageShift;
        const UINT64 numPages64 = (effectiveSpan + pageSize - 1ull) >> pageShift;
        if (numPages64 == 0ull || numPages64 > 262144ull) {
            return false;
        }

        state.titleBaseAddr = titleBaseAddr;
        state.backingBytes = backingBytes;
        state.bufferWidth = desc.Width;
        state.heapType = heap.Type;
        state.cpuPageProperty = heap.CPUPageProperty;
        state.isCpuWritableHeap = IsCpuWritableHeap(heap);
        state.isReadbackHeap = (heap.Type == D3D12_HEAP_TYPE_READBACK);
        state.isInPlace = false;
        state.bindlessSkipKind.store(state.isReadbackHeap ? uint8_t{1u} : uint8_t{0u}, std::memory_order_release);
        state.wwUnsupported = false;
        state.anyRoArmed = false;
        state.pageShift = pageShift;
        state.landed = false;
        state.pages.clear();
        state.hotSubPageHashes.clear();
        state.piece16kHashes.clear();
        state.partialMeta.clear();
        state.streamingPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
        state.cachedContigValid = false;
        state.cachedContigXmemGen = 0ull;
        state.cachedContigCpuBase = 0ull;
        state.verifiedNonStreamDsSeq = 0ull;
        state.verifiedNonStreamDsGlobalSeq = 0ull;
        state.wholeBufferUniformWw = false;
        state.wholeBufferWwJournal = nullptr;
        state.InvalidateCleanSpans();

        pc_compat::ScarlettResourcePlacementRequest placeReq{};
        placeReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        placeReq.flags = hasScarlettFlags ? scarlettFlags : desc.Flags;
        placeReq.byteSize = effectiveSpan;
        placeReq.hasTitleAddress = (titleBaseAddr >= 0x10000ull);
        state.explicitTitleGpuWrite =
            !state.isCpuWritableHeap && !state.isReadbackHeap &&
            pc_compat::IsScarlettResourceGpuWriteDomain(placeReq);
        state.initialized = true;

        if (state.isReadbackHeap) {
            return true;
        }
    }

    // Lazy GPU landing (LAND_LAZY): avoid allocating page-tracking tables or staging
    // uploads until the buffer is actually referenced by a command list.
    const bool hasValidCmdListForDefault =
        (ctx.cmdList != nullptr && ctx.transferResources != nullptr &&
         ctx.cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_BUNDLE);
    const bool shouldDeferLazy =
        UmaBufferLazyLandingEnabled() &&
        !ctx.forceRescan &&
        !state.landed &&
        ((ctx.deferUntilReferenced && ctx.cmdList == nullptr) ||
         (!state.isCpuWritableHeap && ctx.cmdList == nullptr && ctx.transferResources == nullptr));
    if (shouldDeferLazy) {
        state.lazyRegistered = true;
        outDeferredLazy = true;
        return true;
    }
    if (!state.isCpuWritableHeap && !hasValidCmdListForDefault) {
        return true;
    }
    if (!state.isCpuWritableHeap && !state.landed) {
        auto& gpuWritten = pc_compat::GpuWrittenResourceTracker::Instance();
        std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> tmpRanges;
        bool wholeGpu = false;
        if (gpuWritten.GetRangeSnapshot(nativeBuffer, tmpRanges, wholeGpu) && wholeGpu) {
            outWholeGpuWrittenSkip = true;
            return true;
        }
    }

    const UINT64 effectiveSpan = (state.backingBytes > 0ull)
        ? (std::min)(state.bufferWidth, state.backingBytes)
        : state.bufferWidth;
    if (effectiveSpan == 0ull) {
        return false;
    }
    const UINT64 pageSize = 1ull << state.pageShift;
    const UINT64 numPages64 = (effectiveSpan + pageSize - 1ull) >> state.pageShift;
    if (numPages64 == 0ull || numPages64 > 262144ull) {
        return false;
    }

    const UINT64 initialRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    try {
        PageState initPage{};
        initPage.remapEpoch = initialRemapEpoch;
        state.pages.assign(static_cast<size_t>(numPages64), initPage);
    } catch (...) {
        return false;
    }
    state.hotSubPageHashes.clear();
    state.piece16kHashes.clear();
    state.partialMeta.clear();
    state.streamingPoolRemapEpoch = initialRemapEpoch;
    state.verifiedNonStreamDsSeq = 0ull;
    state.verifiedNonStreamDsGlobalSeq = 0ull;
    state.wholeBufferUniformWw = false;
    state.wholeBufferWwJournal = nullptr;
    state.InvalidateCleanSpans();
    state.landed = true;
    if (state.lazyRegistered) {
        g_stats.lazyLandedBuffers.fetch_add(1ull, std::memory_order_relaxed);
        state.lazyRegistered = false;
    }
    return true;
}

} // namespace

bool UmaBufferRefreshEnabled() noexcept
{
    static const bool s_enabled = []() noexcept -> bool {
        char val[16]{};
        const DWORD len = GetEnvironmentVariableA("PC_COMPAT_UMA_BUFFER_REFRESH", val, static_cast<DWORD>(sizeof(val)));
        if (len == 1u && val[0] == '0') {
            return false;
        }
        return true;
    }();
    return s_enabled;
}

UINT32 UmaBufferCardCompareEvery() noexcept
{
    UINT32 cached = g_cachedCardCompareEvery.load(std::memory_order_acquire);
    if (cached != UINT32_MAX) {
        return cached;
    }
    UINT32 parsed = kDefaultCardCompareEvery;
    char val[32]{};
    const DWORD len = GetEnvironmentVariableA(
        "PC_COMPAT_UMA_CARD_COMPARE_EVERY", val, static_cast<DWORD>(sizeof(val)));
    if (len > 0u && len < sizeof(val)) {
        char* endPtr = nullptr;
        const unsigned long long n = std::strtoull(val, &endPtr, 10);
        if (endPtr != val) {
            parsed = (n <= 1ull)
                ? 1u
                : static_cast<UINT32>((std::min)(n, static_cast<unsigned long long>(kMaxCardCompareEvery)));
        }
    }
    g_cachedCardCompareEvery.store(parsed, std::memory_order_release);
    return parsed;
}

UINT32 UmaBufferGpuOnlyPromoteRounds() noexcept
{
    UINT32 cached = g_cachedGpuOnlyPromoteRounds.load(std::memory_order_acquire);
    if (cached != UINT32_MAX) {
        return cached;
    }
    UINT32 parsed = kDefaultGpuOnlyPromoteRounds;
    char val[32]{};
    const DWORD len = GetEnvironmentVariableA(
        "PC_COMPAT_UMA_GPUONLY_PROMOTE_ROUNDS", val, static_cast<DWORD>(sizeof(val)));
    if (len > 0u && len < sizeof(val)) {
        char* endPtr = nullptr;
        const unsigned long long n = std::strtoull(val, &endPtr, 10);
        if (endPtr != val) {
            parsed = static_cast<UINT32>((std::min)(n, static_cast<unsigned long long>(kMaxGpuOnlyPromoteRounds)));
        }
    }
    g_cachedGpuOnlyPromoteRounds.store(parsed, std::memory_order_release);
    return parsed;
}

bool UmaBufferLazyLandingEnabled() noexcept
{
    return pc_compat::IsLazyGpuLandingEnabled();
}

UINT64 UmaBufferRefreshRootSrvCapBytes() noexcept
{
    static const UINT64 s_cap = []() noexcept -> UINT64 {
        char val[32]{};
        const DWORD len = GetEnvironmentVariableA("PC_COMPAT_UMA_BUF_ROOT_SRV_MB", val, static_cast<DWORD>(sizeof(val)));
        if (len == 0u || len >= sizeof(val)) {
            return kDefaultRootSrvCapBytes;
        }
        char* endPtr = nullptr;
        const unsigned long long mb = std::strtoull(val, &endPtr, 10);
        if (endPtr == val || mb == 0ull) {
            return kDefaultRootSrvCapBytes;
        }
        if (mb > (kMaxRootSrvCapBytes >> 20u)) {
            return kMaxRootSrvCapBytes;
        }
        const UINT64 bytes = static_cast<UINT64>(mb) << 20u;
        return (std::max)(bytes, kMinRootSrvCapBytes);
    }();
    return s_cap;
}

bool ComputeBufferSrvByteRange(
    const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc,
    UINT64 bufferWidth,
    UINT64& outOffset,
    UINT64& outBytes) noexcept
{
    outOffset = 0ull;
    outBytes = 0ull;
    if (srvDesc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER || bufferWidth == 0ull) {
        return false;
    }
    const auto& buf = srvDesc.Buffer;
    UINT64 elemBytes = 0ull;
    if ((buf.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0) {
        elemBytes = 4ull;
    } else if (buf.StructureByteStride > 0u) {
        elemBytes = static_cast<UINT64>(buf.StructureByteStride);
    } else {
        elemBytes = BufferElementBytesForFormat(srvDesc.Format);
    }
    if (elemBytes == 0ull) {
        // Unknown format or default view: fall back to full buffer span.
        outOffset = 0ull;
        outBytes = bufferWidth;
        return true;
    }
    if (buf.FirstElement > UINT64_MAX / elemBytes) {
        return false;
    }
    const UINT64 byteOffset = buf.FirstElement * elemBytes;
    if (byteOffset >= bufferWidth) {
        return false;
    }
    const UINT64 avail = bufferWidth - byteOffset;
    UINT64 byteLen = avail;
    if (buf.NumElements > 0u) {
        const UINT64 requested = static_cast<UINT64>(buf.NumElements) * elemBytes;
        byteLen = (std::min)(avail, requested);
    }
    if (byteLen == 0ull) {
        return false;
    }
    outOffset = byteOffset;
    outBytes = byteLen;
    return true;
}

namespace {

UmaBufferRefreshResult RefreshUmaBufferRangeInternal(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    bool* outInStreamingPool,
    bool* outUsedRoGuard,
    uint32_t* outWwStripeMask = nullptr) noexcept
{
    if (outInStreamingPool) {
        *outInStreamingPool = false;
    }
    if (outUsedRoGuard) {
        *outUsedRoGuard = false;
    }
    if (outWwStripeMask) {
        *outWwStripeMask = 0u;
    }
    UmaBufferRefreshResult result{};
    if (!UmaBufferRefreshEnabled()) {
        result.status = UmaBufferRefreshStatus::Disabled;
        return result;
    }
    EnsureDirectStorageNotifyConnected();
    g_stats.calls.fetch_add(1ull, std::memory_order_relaxed);
    if (!nativeBuffer || titleBaseAddr < 0x10000ull || rangeBytes == 0ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (ctx.isInPlace) {
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    auto& tls = GetTlsScratch();
    auto& dsTracker = GetDirectStorageDirtyTracker();
    auto& remapTracker = GetStreamingRemapTracker();
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    const UINT64 curResetEpoch = g_resetEpoch.load(std::memory_order_acquire);
    const UINT64 curForgetEpoch = g_forgetEpoch.load(std::memory_order_acquire);
    const UINT64 curDsGlobalSeq = dsTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curDsNonStreamSeq = dsTracker.nonStreamingSeq.load(std::memory_order_acquire);
    const UINT64 curPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    const UINT64 curRoFaultSeq = roGuard.FaultCount();
    const UINT64 curXmemMapGen = QueryXMemMappingGenerationFast();
    bool memoInStreaming = false;
    bool memoUsesRoGuard = false;
    if (auto* memo = (!ctx.forceRescan && ctx.listKey != nullptr) ? tls.EnsureMemo() : nullptr;
        memo != nullptr &&
        memo->Contains(ctx.listKey, ctx.listGeneration, nativeBuffer, titleBaseAddr,
                          offsetBytes, rangeBytes, curResetEpoch, curForgetEpoch,
                          curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, curXmemMapGen,
                          curRoFaultSeq,
                          dsTracker, remapTracker,
                          &memoInStreaming, &memoUsesRoGuard)) {
        if (outInStreamingPool) {
            *outInStreamingPool = memoInStreaming;
        }
        if (outUsedRoGuard) {
            *outUsedRoGuard = memoUsesRoGuard;
        }
        g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    std::shared_ptr<BufferState> state = AcquireBufferState(nativeBuffer);
    if (!state) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }

    std::lock_guard<std::mutex> stateLock(state->syncMutex);
    bool deferredLazy = false;
    bool wholeGpuWrittenPreSkip = false;
    if (!EnsureStateInitializedLocked(
            *state, nativeBuffer, titleBaseAddr, backingBytes, ctx,
            deferredLazy, wholeGpuWrittenPreSkip)) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (deferredLazy) {
        g_stats.lazyLandDeferred.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::DeferredLazyLanding;
        return result;
    }
    if (wholeGpuWrittenPreSkip) {
        const UINT64 estSpan = (state->backingBytes > 0ull)
            ? (std::min)(state->bufferWidth, state->backingBytes)
            : state->bufferWidth;
        const UINT64 estLen = (offsetBytes < estSpan) ? (std::min)(rangeBytes, estSpan - offsetBytes) : 0ull;
        const UINT64 estPages = (estLen > 0ull)
            ? (((offsetBytes + estLen - 1ull) >> state->pageShift) - (offsetBytes >> state->pageShift) + 1ull)
            : 1ull;
        g_stats.gpuWrittenSkips.fetch_add(estPages, std::memory_order_relaxed);
        if (!ctx.forceRescan && ctx.listKey != nullptr) {
            if (auto* memo = tls.EnsureMemo()) {
                memo->Record(ctx.listKey, ctx.listGeneration, nativeBuffer, titleBaseAddr,
                            offsetBytes, rangeBytes, curResetEpoch, curForgetEpoch,
                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, curXmemMapGen,
                            curRoFaultSeq,
                            false, false, /*eventProtected=*/true);
            }
        }
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }
    if (state->isInPlace) {
        if (!ctx.forceRescan && ctx.listKey != nullptr) {
            if (auto* memo = tls.EnsureMemo()) {
                memo->Record(ctx.listKey, ctx.listGeneration, nativeBuffer, titleBaseAddr,
                            offsetBytes, rangeBytes, curResetEpoch, curForgetEpoch,
                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, curXmemMapGen,
                            curRoFaultSeq,
                            false, false, /*eventProtected=*/true);
            }
        }
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }
    if (state->isReadbackHeap) {
        result.status = UmaBufferRefreshStatus::SkippedReadbackHeap;
        return result;
    }

    const UINT64 effectiveSpan = (state->backingBytes > 0ull)
        ? (std::min)(state->bufferWidth, state->backingBytes)
        : state->bufferWidth;
    if (offsetBytes >= effectiveSpan) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    const UINT64 clampedLen = (std::min)(rangeBytes, effectiveSpan - offsetBytes);
    if (clampedLen == 0ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }

    const UINT32 pageShift = state->pageShift;
    const UINT64 pageSize = 1ull << pageShift;
    const size_t firstPage = static_cast<size_t>(offsetBytes >> pageShift);
    const size_t lastPage = static_cast<size_t>((offsetBytes + clampedLen - 1ull) >> pageShift);
    if (firstPage >= state->pages.size() || lastPage >= state->pages.size()) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }

    // For DEFAULT heaps, we need a command list and transfer resource vector before doing work.
    if (!state->isCpuWritableHeap) {
        if (!ctx.cmdList || !ctx.transferResources ||
            ctx.cmdList->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
            result.status = UmaBufferRefreshStatus::SkippedInvalid;
            return result;
        }
    }

    const size_t pageCount = lastPage - firstPage + 1u;
    const UINT64 spanStart = static_cast<UINT64>(firstPage) << pageShift;
    const UINT64 spanEnd = (std::min)(effectiveSpan, static_cast<UINT64>(lastPage + 1u) << pageShift);
    const UINT64 spanBytes = spanEnd - spanStart;
    const bool inStreamingPool =
        pc_compat::IsAddressInStreamingPagePool(titleBaseAddr + spanStart, spanBytes);
    if (outInStreamingPool) {
        *outInStreamingPool = inStreamingPool;
    }
    const pc_compat::ScarlettWriteWatchJournal* const curWwJournal =
        ctx.writeWatchJournal ? ctx.writeWatchJournal : &GetWriteWatchJournal();

    bool hasSpanCanon = false;
    UINT64 spanCanonFirst = 0ull;
    UINT64 spanCanonLast = UINT64_MAX;
    const auto ensureSpanCanon = [&]() noexcept {
        if (!hasSpanCanon) {
            CanonicalizeTitleRangePages(titleBaseAddr + spanStart, spanBytes, spanCanonFirst, spanCanonLast);
            hasSpanCanon = true;
        }
    };

    // Cross-command-list O(1) clean-span fast path for event-monitored spans
    // (Streaming GpuOnly / Unmapped, RO-guarded pages, and full-page GPU-written spans)
    // as well as same-frame verified quiescent/WriteWatch-clean spans.
    if (!ctx.forceRescan && (!inStreamingPool || curXmemMapGen != 0ull)) {
        const uint8_t wantStream = inStreamingPool ? uint8_t{1u} : uint8_t{0u};
        for (auto& cs : state->cleanSpans) {
            if (cs.valid == 0u ||
                cs.inStreamingPool != wantStream ||
                firstPage < cs.firstPage ||
                lastPage > cs.lastPage) {
                continue;
            }
            if (cs.eventProtected == 0u) {
                if (ctx.frameKey == 0ull || cs.cleanFrameKey != ctx.frameKey) {
                    if (ctx.frameKey != 0ull && cs.cleanFrameKey != ctx.frameKey) {
                        cs.valid = 0u;
                    }
                    continue;
                }
                if (cs.wwStripeMask != 0u &&
                    (!curWwJournal || curWwJournal->StripeDirtyEpochSum(cs.wwStripeMask) != cs.wwStripeEpochSum)) {
                    cs.valid = 0u;
                    continue;
                }
            }
            if (cs.anyRoGuard != 0u &&
                (cs.roFaultSeq != curRoFaultSeq || cs.forgetEpoch != curForgetEpoch)) {
                cs.valid = 0u;
                continue;
            }
            if (inStreamingPool && cs.xmemMapGen != curXmemMapGen) {
                cs.valid = 0u;
                continue;
            }
            const UINT64 expectedDsSeq = inStreamingPool ? curDsGlobalSeq : curDsNonStreamSeq;
            const bool dsChanged = (cs.dsSeq != expectedDsSeq);
            const bool remapChanged = (inStreamingPool && cs.remapEpoch != curPoolRemapEpoch);
            const bool exactSpan = (firstPage == cs.firstPage && lastPage == cs.lastPage);
            if (dsChanged || remapChanged) {
                UINT64 qFirst = cs.canonFirst;
                UINT64 qLast = cs.canonLast;
                if (!exactSpan) {
                    ensureSpanCanon();
                    qFirst = spanCanonFirst;
                    qLast = spanCanonLast;
                }
                if (dsChanged) {
                    const bool dsOverlap = inStreamingPool
                        ? dsTracker.HasRangeOverlapSince(cs.dsSeq, expectedDsSeq, qFirst, qLast)
                        : dsTracker.HasNonStreamingRangeOverlapSince(
                              cs.dsSeq, expectedDsSeq, cs.dsGlobalSeq, qFirst, qLast);
                    if (dsOverlap) {
                        if (exactSpan) {
                            cs.valid = 0u;
                        }
                        continue;
                    }
                }
                if (remapChanged &&
                    remapTracker.HasRangeOverlapSince(cs.remapEpoch, curPoolRemapEpoch, qFirst, qLast)) {
                    if (exactSpan) {
                        cs.valid = 0u;
                    }
                    continue;
                }
                if (exactSpan) {
                    cs.dsSeq = expectedDsSeq;
                    cs.dsGlobalSeq = curDsGlobalSeq;
                    if (remapChanged) {
                        cs.remapEpoch = curPoolRemapEpoch;
                    }
                }
            }
            if (exactSpan) {
                if (cs.gpuOnlyPages != 0u) {
                    g_stats.gpuOnlySkips.fetch_add(cs.gpuOnlyPages, std::memory_order_relaxed);
                }
                if (cs.roCleanPages != 0u) {
                    g_stats.roGuardCleanSkips.fetch_add(cs.roCleanPages, std::memory_order_relaxed);
                }
                if (cs.gpuWrittenPages != 0u) {
                    g_stats.gpuWrittenSkips.fetch_add(cs.gpuWrittenPages, std::memory_order_relaxed);
                }
            } else if (cs.anyRoGuard == 0u && cs.gpuWrittenPages == 0u && cs.unmappedPages == 0u) {
                g_stats.gpuOnlySkips.fetch_add(static_cast<UINT64>(pageCount), std::memory_order_relaxed);
            } else if (cs.anyGpuOnly == 0u && cs.gpuWrittenPages == 0u && cs.unmappedPages == 0u) {
                g_stats.roGuardCleanSkips.fetch_add(static_cast<UINT64>(pageCount), std::memory_order_relaxed);
            } else if (cs.anyGpuOnly == 0u && cs.anyRoGuard == 0u && cs.unmappedPages == 0u) {
                g_stats.gpuWrittenSkips.fetch_add(static_cast<UINT64>(pageCount), std::memory_order_relaxed);
            } else {
                g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (outUsedRoGuard) {
                *outUsedRoGuard = (cs.anyRoGuard != 0u);
            }
            if (outWwStripeMask && cs.wwStripeMask != 0u) {
                *outWwStripeMask |= cs.wwStripeMask;
            }
            if (ctx.listKey != nullptr) {
                if (auto* memo = tls.EnsureMemo()) {
                    memo->Record(ctx.listKey, ctx.listGeneration, nativeBuffer, titleBaseAddr,
                                offsetBytes, rangeBytes, curResetEpoch, curForgetEpoch,
                                curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, curXmemMapGen,
                                curRoFaultSeq,
                                inStreamingPool, cs.anyRoGuard != 0u, cs.eventProtected != 0u);
                }
            }
            if (exactSpan && cs.gpuWrittenPages == pageCount) {
                result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
            } else if (!exactSpan && cs.eventProtected != 0u &&
                       cs.anyGpuOnly == 0u && cs.anyRoGuard == 0u && cs.unmappedPages == 0u) {
                result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
            } else {
                result.status = UmaBufferRefreshStatus::UpToDate;
            }
            return result;
        }
    }

    const bool poolRemappedSinceFullPass =
        inStreamingPool && (state->streamingPoolRemapEpoch != curPoolRemapEpoch);
    bool spanNeedsPerPageStreamDsQuery = false;
    bool spanNeedsPerPageStreamRemapQuery = false;
    if (inStreamingPool) {
        if (curDsGlobalSeq != 0ull || poolRemappedSinceFullPass) {
            UINT64 minStreamDsEpoch = UINT64_MAX;
            UINT64 minStreamRemapEpoch = UINT64_MAX;
            for (size_t p = firstPage; p <= lastPage; ++p) {
                const auto& ps = state->pages[p];
                if (ps.dsEpoch < minStreamDsEpoch) {
                    minStreamDsEpoch = ps.dsEpoch;
                }
                if (ps.remapEpoch < minStreamRemapEpoch) {
                    minStreamRemapEpoch = ps.remapEpoch;
                }
            }
            if (curDsGlobalSeq != 0ull && minStreamDsEpoch < curDsGlobalSeq) {
                ensureSpanCanon();
                spanNeedsPerPageStreamDsQuery =
                    dsTracker.HasRangeOverlapSince(minStreamDsEpoch, curDsGlobalSeq, spanCanonFirst, spanCanonLast);
            }
            if (poolRemappedSinceFullPass && minStreamRemapEpoch < curPoolRemapEpoch) {
                ensureSpanCanon();
                spanNeedsPerPageStreamRemapQuery =
                    remapTracker.HasRangeOverlapSince(minStreamRemapEpoch, curPoolRemapEpoch, spanCanonFirst, spanCanonLast);
            }
        }
    }

    // Resolve contiguous CPU VA range using BufferState's xmem-generation-validated cache when available.
    const auto resolveSpanCpuRange = [&](UINT64& outCpuBase) noexcept -> bool {
        if (curXmemMapGen != 0ull && state->cachedContigValid && state->cachedContigXmemGen == curXmemMapGen) {
            if (spanStart <= UINTPTR_MAX - state->cachedContigCpuBase &&
                spanBytes <= UINTPTR_MAX - (state->cachedContigCpuBase + spanStart)) {
                outCpuBase = state->cachedContigCpuBase + spanStart;
                return true;
            }
        }
        if (!ResolveContiguousCpuRange(titleBaseAddr + spanStart, spanBytes, outCpuBase)) {
            return false;
        }
        if (curXmemMapGen != 0ull && firstPage == 0u && lastPage + 1u == state->pages.size()) {
            state->cachedContigCpuBase = outCpuBase;
            state->cachedContigXmemGen = curXmemMapGen;
            state->cachedContigValid = true;
        }
        return true;
    };

    // O(1) whole-buffer uniform WriteWatch fast path (avoids per-page pre-scan, per-page epoch
    // writes, and ResolveContiguousCpuRange page walks when nothing in the buffer was written).
    if (!inStreamingPool && !ctx.forceRescan && !state->wwUnsupported && state->wholeBufferUniformWw) {
        auto& journal = ctx.writeWatchJournal ? *ctx.writeWatchJournal : GetWriteWatchJournal();
        if (state->wholeBufferWwJournal == &journal) {
            bool nonStreamDsClean = (curDsNonStreamSeq == 0ull);
            if (!nonStreamDsClean) {
                if (state->verifiedNonStreamDsSeq == curDsNonStreamSeq &&
                    state->verifiedNonStreamFirst <= firstPage &&
                    state->verifiedNonStreamLast >= lastPage) {
                    nonStreamDsClean = true;
                } else {
                    ensureSpanCanon();
                    const UINT64 prevNsSeq =
                        (state->verifiedNonStreamDsSeq != 0ull &&
                         state->verifiedNonStreamFirst <= firstPage &&
                         state->verifiedNonStreamLast >= lastPage)
                        ? state->verifiedNonStreamDsSeq
                        : 0ull;
                    const UINT64 prevDsGlobal =
                        (prevNsSeq != 0ull) ? state->verifiedNonStreamDsGlobalSeq : 0ull;
                    if (!dsTracker.HasNonStreamingRangeOverlapSince(
                            prevNsSeq, curDsNonStreamSeq, prevDsGlobal, spanCanonFirst, spanCanonLast)) {
                        nonStreamDsClean = true;
                        if (firstPage == 0u && lastPage + 1u == state->pages.size()) {
                            state->verifiedNonStreamDsSeq = curDsNonStreamSeq;
                            state->verifiedNonStreamDsGlobalSeq = curDsGlobalSeq;
                            state->verifiedNonStreamFirst = 0u;
                            state->verifiedNonStreamLast = state->pages.size() - 1u;
                        }
                    }
                }
            }
            UINT64 fastCpuBase = 0ull;
            if (nonStreamDsClean && resolveSpanCpuRange(fastCpuBase)) {
                const auto* cpuPtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(fastCpuBase));
                tls.wwRanges.clear();
                UINT64 fastObsEpoch = 0ull;
                if (journal.QueryDirtySubPages(cpuPtr, static_cast<size_t>(spanBytes),
                                               state->wholeBufferWwEpoch, tls.wwRanges, fastObsEpoch) &&
                    tls.wwRanges.empty()) {
                    const uint32_t fastWwMask = pc_compat::ScarlettWriteWatchJournal::ComputeStripeMask(
                        static_cast<uintptr_t>(fastCpuBase), static_cast<size_t>(spanBytes));
                    if (outWwStripeMask && fastWwMask != 0u) {
                        *outWwStripeMask |= fastWwMask;
                    }
                    UINT64 fastGpuOnly = 0ull;
                    if (firstPage == 0u && lastPage + 1u == state->pages.size()) {
                        state->wholeBufferWwEpoch = fastObsEpoch;
                        fastGpuOnly = state->wholeBufferAutoGpuOnlyCount;
                    } else if (state->wholeBufferAutoGpuOnlyCount == 0ull) {
                        fastGpuOnly = 0ull;
                    } else if (state->wholeBufferAutoGpuOnlyCount == state->pages.size()) {
                        fastGpuOnly = static_cast<UINT64>(pageCount);
                    } else {
                        for (size_t p = firstPage; p <= lastPage; ++p) {
                            if (state->pages[p].IsAutoGpuOnly()) {
                                ++fastGpuOnly;
                            }
                        }
                    }
                    if (ctx.frameKey != 0ull && !ctx.forceRescan) {
                        bool anyMutated = false;
                        for (size_t p = firstPage; p <= lastPage; ++p) {
                            if (state->pages[p].WasMutated()) {
                                anyMutated = true;
                                break;
                            }
                        }
                        if (!anyMutated) {
                            ensureSpanCanon();
                            size_t slotIdx = BufferState::kCleanSpanSlots;
                            for (size_t i = 0u; i < BufferState::kCleanSpanSlots; ++i) {
                                const auto& existing = state->cleanSpans[i];
                                if (existing.valid == 0u ||
                                    (existing.firstPage == firstPage && existing.lastPage == lastPage)) {
                                    slotIdx = i;
                                    break;
                                }
                            }
                            if (slotIdx == BufferState::kCleanSpanSlots) {
                                slotIdx = static_cast<size_t>(
                                    state->nextCleanSpanVictim++ & (BufferState::kCleanSpanSlots - 1u));
                            }
                            state->cleanSpans[slotIdx] = BufferState::CleanSpanEntry{
                                firstPage,
                                lastPage,
                                spanCanonFirst,
                                spanCanonLast,
                                curDsNonStreamSeq,
                                curDsGlobalSeq,
                                curPoolRemapEpoch,
                                curXmemMapGen,
                                curRoFaultSeq,
                                curForgetEpoch,
                                ctx.frameKey,
                                journal.StripeDirtyEpochSum(fastWwMask),
                                fastWwMask,
                                static_cast<UINT32>((std::min)(fastGpuOnly, UINT64{UINT32_MAX})),
                                0u,
                                0u,
                                0u,
                                uint8_t{1u},
                                uint8_t{0u},
                                uint8_t{0u},
                                (fastGpuOnly > 0ull) ? uint8_t{1u} : uint8_t{0u},
                                uint8_t{0u}};
                        }
                    }
                    if (fastGpuOnly != 0ull) {
                        g_stats.gpuOnlySkips.fetch_add(fastGpuOnly, std::memory_order_relaxed);
                    }
                    if (static_cast<UINT64>(pageCount) > fastGpuOnly) {
                        g_stats.writeWatchSkips.fetch_add(
                            static_cast<UINT64>(pageCount) - fastGpuOnly, std::memory_order_relaxed);
                    }
                    if (ctx.listKey != nullptr) {
                        if (auto* memo = tls.EnsureMemo()) {
                            memo->Record(ctx.listKey, ctx.listGeneration, nativeBuffer, titleBaseAddr,
                                        offsetBytes, rangeBytes, curResetEpoch, curForgetEpoch,
                                        curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, curXmemMapGen,
                                        curRoFaultSeq,
                                        false, false, /*eventProtected=*/false);
                        }
                    }
                    result.status = UmaBufferRefreshStatus::UpToDate;
                    return result;
                }
            }
        }
        state->MaterializeUniformWwEpoch();
    } else if (state->wholeBufferUniformWw) {
        state->MaterializeUniformWwEpoch();
    }

    bool allPagesUploaded = true;
    bool allWwTracked = true;
    bool anyWwTracked = false;
    bool allWwUnsupported = true;
    UINT64 minTrackedWwEpoch = UINT64_MAX;
    UINT64 minNonStreamDsEpoch = UINT64_MAX;
    if (!inStreamingPool && !state->wwUnsupported) {
        for (size_t p = firstPage; p <= lastPage; ++p) {
            const auto& ps = state->pages[p];
            if (ps.dsEpoch < minNonStreamDsEpoch) {
                minNonStreamDsEpoch = ps.dsEpoch;
            }
            if (ps.wwTracked != 2u) {
                allWwUnsupported = false;
            }
            if (ps.uploaded == 0u) {
                allPagesUploaded = false;
                allWwTracked = false;
            } else if (ps.wwTracked != 1u) {
                allWwTracked = false;
            } else {
                anyWwTracked = true;
                minTrackedWwEpoch = (std::min)(minTrackedWwEpoch, ps.wwEpoch);
            }
        }
    }
    if (!anyWwTracked) {
        minTrackedWwEpoch = 0ull;
    }
    if (minNonStreamDsEpoch == UINT64_MAX) {
        minNonStreamDsEpoch = 0ull;
    }

    bool spanHasNonStreamDsOverlap = false;
    if (!inStreamingPool && curDsNonStreamSeq != 0ull) {
        if (state->verifiedNonStreamDsSeq == curDsNonStreamSeq &&
            state->verifiedNonStreamFirst <= firstPage &&
            state->verifiedNonStreamLast >= lastPage) {
            spanHasNonStreamDsOverlap = false;
        } else {
            ensureSpanCanon();
            const bool prevCovers =
                (state->verifiedNonStreamDsSeq != 0ull &&
                 state->verifiedNonStreamFirst <= firstPage &&
                 state->verifiedNonStreamLast >= lastPage);
            const UINT64 prevNsSeq = prevCovers ? state->verifiedNonStreamDsSeq : 0ull;
            const UINT64 prevDsGlobal = prevCovers ? state->verifiedNonStreamDsGlobalSeq : minNonStreamDsEpoch;
            spanHasNonStreamDsOverlap = dsTracker.HasNonStreamingRangeOverlapSince(
                prevNsSeq, curDsNonStreamSeq, prevDsGlobal, spanCanonFirst, spanCanonLast);
            if (!spanHasNonStreamDsOverlap &&
                (prevCovers || (firstPage == 0u && lastPage + 1u == state->pages.size()) ||
                 state->verifiedNonStreamDsSeq == 0ull)) {
                state->verifiedNonStreamDsSeq = curDsNonStreamSeq;
                state->verifiedNonStreamDsGlobalSeq = curDsGlobalSeq;
                state->verifiedNonStreamFirst = firstPage;
                state->verifiedNonStreamLast = lastPage;
            }
        }
    }

    if (ctx.forceRescan || spanNeedsPerPageStreamRemapQuery) {
        state->wwUnsupported = false;
        allWwUnsupported = false;
        state->InvalidateCleanSpans();
        for (size_t p = firstPage; p <= lastPage; ++p) {
            auto& ps = state->pages[p];
            if (ps.wwTracked == 2u) {
                ps.wwTracked = 0u;
            }
            ps.roArmFailCount = 0u;
        }
    }
    bool useWwFilter = false;
    bool wwSampleOk = false;
    bool wwPerPageValid = false;
    bool wwRangesEmpty = false;
    UINT64 observedWwEpoch = 0ull;
    UINT64 cpuSpanBase = 0ull;
    uint32_t spanWwStripeMask = 0u;
    auto markWwRangesIntoFlags = [&](const std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange>& ranges,
                                     size_t relPageBase,
                                     UINT64 chunkBytes,
                                     UINT64& ioDirtyPages) noexcept {
        for (const auto& r : ranges) {
            if (r.sizeBytes == 0u || r.offsetBytes >= chunkBytes) {
                continue;
            }
            const UINT64 rEnd = (std::min)(chunkBytes, static_cast<UINT64>(r.offsetBytes + r.sizeBytes));
            const size_t relFirst = relPageBase + static_cast<size_t>(r.offsetBytes >> pageShift);
            const size_t relLast = relPageBase + static_cast<size_t>((rEnd - 1ull) >> pageShift);
            for (size_t rp = relFirst; rp <= relLast && rp < pageCount; ++rp) {
                if (rp >= tls.wwDirtyFlags.size()) {
                    break;
                }
                if (tls.wwDirtyFlags[rp] == 0u) {
                    tls.wwDirtyFlags[rp] = 1u;
                    ++ioDirtyPages;
                }
                if (pageShift == kLargePageShift && rp < tls.wwSubPageMasks.size()) {
                    const UINT64 pRelStart = static_cast<UINT64>(rp - relPageBase) << kLargePageShift;
                    const UINT64 pRelEnd = pRelStart + kTitlePageBytes;
                    const UINT64 ovStart = (std::max)(static_cast<UINT64>(r.offsetBytes), pRelStart);
                    const UINT64 ovEnd = (std::min)(rEnd, pRelEnd);
                    if (ovEnd > ovStart) {
                        const unsigned sFirst = static_cast<unsigned>((ovStart - pRelStart) >> kSmallPageShift);
                        const unsigned sLast = static_cast<unsigned>((ovEnd - 1ull - pRelStart) >> kSmallPageShift);
                        uint16_t mask = 0u;
                        for (unsigned s = sFirst; s <= sLast && s < 16u; ++s) {
                            mask = static_cast<uint16_t>(mask | (1u << s));
                        }
                        tls.wwSubPageMasks[rp] = static_cast<uint16_t>(tls.wwSubPageMasks[rp] | mask);
                    }
                }
            }
        }
    };
    if (!inStreamingPool && !state->wwUnsupported && !allWwUnsupported) {
        auto& journal = ctx.writeWatchJournal ? *ctx.writeWatchJournal : GetWriteWatchJournal();
        const bool wholeSpanCpuOk = resolveSpanCpuRange(cpuSpanBase);
        if (wholeSpanCpuOk) {
            const auto* cpuPtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuSpanBase));
            if (anyWwTracked) {
                tls.wwRanges.clear();
                if (journal.QueryDirtySubPages(cpuPtr, static_cast<size_t>(spanBytes),
                                               minTrackedWwEpoch, tls.wwRanges, observedWwEpoch)) {
                    wwSampleOk = true;
                    wwRangesEmpty = tls.wwRanges.empty();
                    spanWwStripeMask |= pc_compat::ScarlettWriteWatchJournal::ComputeStripeMask(
                        static_cast<uintptr_t>(cpuSpanBase), static_cast<size_t>(spanBytes));
                    if (outWwStripeMask && spanWwStripeMask != 0u) {
                        *outWwStripeMask |= spanWwStripeMask;
                    }
                    if (allPagesUploaded && allWwTracked && wwRangesEmpty &&
                        !spanHasNonStreamDsOverlap && !ctx.forceRescan) {
                        UINT64 fastGpuOnly = 0ull;
                        bool anyMutated = false;
                        for (size_t p = firstPage; p <= lastPage; ++p) {
                            state->pages[p].wwEpoch = observedWwEpoch;
                            state->pages[p].wwTracked = 1u;
                            if (state->pages[p].IsAutoGpuOnly()) {
                                ++fastGpuOnly;
                            }
                            if (state->pages[p].WasMutated()) {
                                anyMutated = true;
                            }
                        }
                        if (firstPage == 0u && lastPage + 1u == state->pages.size()) {
                            state->wholeBufferUniformWw = true;
                            state->wholeBufferWwJournal = &journal;
                            state->wholeBufferWwEpoch = observedWwEpoch;
                            state->wholeBufferAutoGpuOnlyCount = fastGpuOnly;
                            state->verifiedNonStreamDsSeq = curDsNonStreamSeq;
                            state->verifiedNonStreamDsGlobalSeq = curDsGlobalSeq;
                            state->verifiedNonStreamFirst = 0u;
                            state->verifiedNonStreamLast = state->pages.size() - 1u;
                        }
                        if (ctx.frameKey != 0ull && !anyMutated) {
                            ensureSpanCanon();
                            size_t slotIdx = BufferState::kCleanSpanSlots;
                            for (size_t i = 0u; i < BufferState::kCleanSpanSlots; ++i) {
                                const auto& existing = state->cleanSpans[i];
                                if (existing.valid == 0u ||
                                    (existing.firstPage == firstPage && existing.lastPage == lastPage)) {
                                    slotIdx = i;
                                    break;
                                }
                            }
                            if (slotIdx == BufferState::kCleanSpanSlots) {
                                slotIdx = static_cast<size_t>(
                                    state->nextCleanSpanVictim++ & (BufferState::kCleanSpanSlots - 1u));
                            }
                            state->cleanSpans[slotIdx] = BufferState::CleanSpanEntry{
                                firstPage,
                                lastPage,
                                spanCanonFirst,
                                spanCanonLast,
                                curDsNonStreamSeq,
                                curDsGlobalSeq,
                                curPoolRemapEpoch,
                                curXmemMapGen,
                                curRoFaultSeq,
                                curForgetEpoch,
                                ctx.frameKey,
                                journal.StripeDirtyEpochSum(spanWwStripeMask),
                                spanWwStripeMask,
                                static_cast<UINT32>((std::min)(fastGpuOnly, UINT64{UINT32_MAX})),
                                0u,
                                0u,
                                0u,
                                uint8_t{1u},
                                uint8_t{0u},
                                uint8_t{0u},
                                (fastGpuOnly > 0ull) ? uint8_t{1u} : uint8_t{0u},
                                uint8_t{0u}};
                        }
                        if (fastGpuOnly != 0ull) {
                            g_stats.gpuOnlySkips.fetch_add(fastGpuOnly, std::memory_order_relaxed);
                        }
                        if (static_cast<UINT64>(pageCount) > fastGpuOnly) {
                            g_stats.writeWatchSkips.fetch_add(
                                static_cast<UINT64>(pageCount) - fastGpuOnly, std::memory_order_relaxed);
                        }
                        if (!ctx.forceRescan && ctx.listKey != nullptr) {
                            if (auto* memo = tls.EnsureMemo()) {
                                memo->Record(ctx.listKey, ctx.listGeneration, nativeBuffer, titleBaseAddr,
                                            offsetBytes, rangeBytes, curResetEpoch, curForgetEpoch,
                                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, curXmemMapGen,
                                            curRoFaultSeq,
                                            false, false, /*eventProtected=*/false);
                            }
                        }
                        result.status = UmaBufferRefreshStatus::UpToDate;
                        return result;
                    }
                    try {
                        tls.wwDirtyFlags.assign(pageCount, 0u);
                        if (pageShift == kLargePageShift) {
                            tls.wwSubPageMasks.assign(pageCount, 0u);
                        }
                    } catch (...) {
                        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                        result.status = UmaBufferRefreshStatus::Error;
                        return result;
                    }
                    UINT64 wwDirtyPages = 0ull;
                    markWwRangesIntoFlags(tls.wwRanges, 0u, spanBytes, wwDirtyPages);
                    if (!wwRangesEmpty) {
                        g_stats.writeWatchDirty.fetch_add(
                            wwDirtyPages > 0ull ? wwDirtyPages : 1ull, std::memory_order_relaxed);
                    }
                    useWwFilter = true;
                }
            } else {
                // Sample write-watch epoch BEFORE reading bytes for initial page uploads so
                // concurrent CPU writes after this sample are caught by the next refresh.
                tls.wwRanges.clear();
                UINT64 preEpoch = 0ull;
                if (journal.QueryDirtySubPages(cpuPtr, static_cast<size_t>(spanBytes),
                                               0ull, tls.wwRanges, preEpoch)) {
                    observedWwEpoch = preEpoch;
                    wwSampleOk = true;
                    spanWwStripeMask |= pc_compat::ScarlettWriteWatchJournal::ComputeStripeMask(
                        static_cast<uintptr_t>(cpuSpanBase), static_cast<size_t>(spanBytes));
                    if (outWwStripeMask && spanWwStripeMask != 0u) {
                        *outWwStripeMask |= spanWwStripeMask;
                    }
                }
            }
        }
        // If whole-span WW failed, avoid poisoning state->wwUnsupported on multi-page spans
        // that simply cross VirtualAlloc reservation or alias boundaries.
        if (!wwSampleOk) {
            if (pageCount == 1u) {
                if (wholeSpanCpuOk) {
                    state->pages[firstPage].wwTracked = 2u;
                    if (firstPage == 0u && lastPage + 1u == state->pages.size()) {
                        state->wwUnsupported = true;
                    }
                }
            } else {
                const UINT64 firstPageBytes = (std::min)(pageSize, effectiveSpan - spanStart);
                UINT64 firstCpu = 0ull;
                UINT64 probeEpoch = 0ull;
                tls.wwRanges.clear();
                const bool firstCpuOk =
                    ResolveContiguousCpuRange(titleBaseAddr + spanStart, firstPageBytes, firstCpu);
                const bool firstOk = firstCpuOk &&
                    journal.QueryDirtySubPages(
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(firstCpu)),
                        static_cast<size_t>(firstPageBytes), 0ull, tls.wwRanges, probeEpoch);
                bool lastOk = false;
                bool midOk = false;
                if (!firstOk && !anyWwTracked) {
                    const UINT64 lastOff = static_cast<UINT64>(lastPage) << pageShift;
                    const UINT64 lastPageBytes = (std::min)(pageSize, effectiveSpan - lastOff);
                    UINT64 lastCpu = 0ull;
                    tls.wwRanges.clear();
                    const bool lastCpuOk =
                        ResolveContiguousCpuRange(titleBaseAddr + lastOff, lastPageBytes, lastCpu);
                    lastOk = lastCpuOk &&
                        journal.QueryDirtySubPages(
                            reinterpret_cast<const void*>(static_cast<UINT_PTR>(lastCpu)),
                            static_cast<size_t>(lastPageBytes), 0ull, tls.wwRanges, probeEpoch);
                    bool midCpuOk = true;
                    if (!lastOk && pageCount > 2u) {
                        const size_t midPage = firstPage + (pageCount / 2u);
                        const UINT64 midOff = static_cast<UINT64>(midPage) << pageShift;
                        const UINT64 midPageBytes = (std::min)(pageSize, effectiveSpan - midOff);
                        UINT64 midCpu = 0ull;
                        tls.wwRanges.clear();
                        midCpuOk = ResolveContiguousCpuRange(titleBaseAddr + midOff, midPageBytes, midCpu);
                        midOk = midCpuOk &&
                            journal.QueryDirtySubPages(
                                reinterpret_cast<const void*>(static_cast<UINT_PTR>(midCpu)),
                                static_cast<size_t>(midPageBytes), 0ull, tls.wwRanges, probeEpoch);
                    }
                    if (!lastOk && !midOk && firstCpuOk && lastCpuOk && midCpuOk) {
                        for (size_t p = firstPage; p <= lastPage; ++p) {
                            if (state->pages[p].wwTracked == 0u) {
                                state->pages[p].wwTracked = 2u;
                            }
                        }
                        if (firstPage == 0u && lastPage + 1u == state->pages.size()) {
                            state->wwUnsupported = true;
                        }
                    }
                }
                if (firstOk || lastOk || midOk || anyWwTracked) {
                    try {
                        tls.wwDirtyFlags.assign(pageCount, 0u);
                        tls.wwPageValid.assign(pageCount, 0u);
                        tls.wwPageEpochs.assign(pageCount, 0ull);
                        if (pageShift == kLargePageShift) {
                            tls.wwSubPageMasks.assign(pageCount, 0u);
                        }
                    } catch (...) {
                        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                        result.status = UmaBufferRefreshStatus::Error;
                        return result;
                    }
                    UINT64 chunkDirtyPages = 0ull;
                    bool anyChunkOk = false;
                    constexpr size_t kMaxChunkPages = 16u;
                    for (size_t rp = 0u; rp < pageCount; ) {
                        const size_t pStart = firstPage + rp;
                        if (state->pages[pStart].wwTracked == 2u) {
                            ++rp;
                            continue;
                        }
                        const UINT64 cStartOff = static_cast<UINT64>(pStart) << pageShift;
                        const UINT64 firstChunkPageBytes = (std::min)(pageSize, effectiveSpan - cStartOff);
                        UINT64 cCpuBase = 0ull;
                        if (!ResolveContiguousCpuRange(titleBaseAddr + cStartOff, firstChunkPageBytes, cCpuBase)) {
                            ++rp;
                            continue;
                        }
                        size_t chunkPages = 1u;
                        while (chunkPages < kMaxChunkPages && (rp + chunkPages) < pageCount) {
                            const size_t pNext = pStart + chunkPages;
                            if (state->pages[pNext].wwTracked == 2u) {
                                break;
                            }
                            const UINT64 nOff = static_cast<UINT64>(pNext) << pageShift;
                            const UINT64 nPageBytes = (std::min)(pageSize, effectiveSpan - nOff);
                            const UINT64 expectedCpu = cCpuBase + (nOff - cStartOff);
                            UINT64 nPageCpu = 0ull;
                            if (!ResolveContiguousCpuRange(titleBaseAddr + nOff, nPageBytes, nPageCpu) ||
                                nPageCpu != expectedCpu) {
                                break;
                            }
                            ++chunkPages;
                        }
                        size_t tryPages = chunkPages;
                        bool chunkOk = false;
                        UINT64 chunkEpoch = 0ull;
                        UINT64 tryBytes = 0ull;
                        bool tryAnyTracked = false;
                        while (tryPages >= 1u) {
                            tryAnyTracked = false;
                            UINT64 tryMinEpoch = UINT64_MAX;
                            for (size_t k = 0u; k < tryPages; ++k) {
                                const auto& cps = state->pages[pStart + k];
                                if (cps.wwTracked == 1u) {
                                    tryAnyTracked = true;
                                    if (cps.wwEpoch < tryMinEpoch) {
                                        tryMinEpoch = cps.wwEpoch;
                                    }
                                }
                            }
                            const UINT64 cEndOff = (std::min)(
                                effectiveSpan, static_cast<UINT64>(pStart + tryPages) << pageShift);
                            tryBytes = cEndOff - cStartOff;
                            tls.wwRanges.clear();
                            chunkEpoch = 0ull;
                            if (journal.QueryDirtySubPages(
                                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(cCpuBase)),
                                    static_cast<size_t>(tryBytes),
                                    tryAnyTracked ? tryMinEpoch : 0ull,
                                    tls.wwRanges, chunkEpoch)) {
                                chunkOk = true;
                                break;
                            }
                            if (tryPages == 1u) {
                                break;
                            }
                            tryPages /= 2u;
                        }
                        if (chunkOk) {
                            anyChunkOk = true;
                            spanWwStripeMask |= pc_compat::ScarlettWriteWatchJournal::ComputeStripeMask(
                                static_cast<uintptr_t>(cCpuBase), static_cast<size_t>(tryBytes));
                            for (size_t k = 0u; k < tryPages; ++k) {
                                tls.wwPageValid[rp + k] = 1u;
                                tls.wwPageEpochs[rp + k] = chunkEpoch;
                            }
                            if (tryAnyTracked && !tls.wwRanges.empty()) {
                                markWwRangesIntoFlags(tls.wwRanges, rp, tryBytes, chunkDirtyPages);
                            }
                            rp += tryPages;
                        } else {
                            state->pages[pStart].wwTracked = 2u;
                            ++rp;
                        }
                    }
                    if (anyChunkOk) {
                        if (outWwStripeMask && spanWwStripeMask != 0u) {
                            *outWwStripeMask |= spanWwStripeMask;
                        }
                        bool allChunkPagesValid = true;
                        for (size_t rp = 0u; rp < pageCount; ++rp) {
                            if (tls.wwPageValid[rp] == 0u) {
                                allChunkPagesValid = false;
                                break;
                            }
                        }
                        if (allChunkPagesValid && allPagesUploaded && allWwTracked &&
                            chunkDirtyPages == 0ull && !spanHasNonStreamDsOverlap && !ctx.forceRescan) {
                            UINT64 fastGpuOnly = 0ull;
                            bool anyMutated = false;
                            for (size_t p = firstPage; p <= lastPage; ++p) {
                                state->pages[p].wwEpoch = tls.wwPageEpochs[p - firstPage];
                                state->pages[p].wwTracked = 1u;
                                if (state->pages[p].IsAutoGpuOnly()) {
                                    ++fastGpuOnly;
                                }
                                if (state->pages[p].WasMutated()) {
                                    anyMutated = true;
                                }
                            }
                            if (ctx.frameKey != 0ull && !anyMutated) {
                                ensureSpanCanon();
                                size_t slotIdx = BufferState::kCleanSpanSlots;
                                for (size_t i = 0u; i < BufferState::kCleanSpanSlots; ++i) {
                                    const auto& existing = state->cleanSpans[i];
                                    if (existing.valid == 0u ||
                                        (existing.firstPage == firstPage && existing.lastPage == lastPage)) {
                                        slotIdx = i;
                                        break;
                                    }
                                }
                                if (slotIdx == BufferState::kCleanSpanSlots) {
                                    slotIdx = static_cast<size_t>(
                                        state->nextCleanSpanVictim++ & (BufferState::kCleanSpanSlots - 1u));
                                }
                                state->cleanSpans[slotIdx] = BufferState::CleanSpanEntry{
                                    firstPage,
                                    lastPage,
                                    spanCanonFirst,
                                    spanCanonLast,
                                    curDsNonStreamSeq,
                                    curDsGlobalSeq,
                                    curPoolRemapEpoch,
                                    curXmemMapGen,
                                    curRoFaultSeq,
                                    curForgetEpoch,
                                    ctx.frameKey,
                                    journal.StripeDirtyEpochSum(spanWwStripeMask),
                                    spanWwStripeMask,
                                    static_cast<UINT32>((std::min)(fastGpuOnly, UINT64{UINT32_MAX})),
                                    0u,
                                    0u,
                                    0u,
                                    uint8_t{1u},
                                    uint8_t{0u},
                                    uint8_t{0u},
                                    (fastGpuOnly > 0ull) ? uint8_t{1u} : uint8_t{0u},
                                    uint8_t{0u}};
                            }
                            if (fastGpuOnly != 0ull) {
                                g_stats.gpuOnlySkips.fetch_add(fastGpuOnly, std::memory_order_relaxed);
                            }
                            if (static_cast<UINT64>(pageCount) > fastGpuOnly) {
                                g_stats.writeWatchSkips.fetch_add(
                                    static_cast<UINT64>(pageCount) - fastGpuOnly, std::memory_order_relaxed);
                            }
                            if (!ctx.forceRescan && ctx.listKey != nullptr) {
                                if (auto* memo = tls.EnsureMemo()) {
                                    memo->Record(ctx.listKey, ctx.listGeneration, nativeBuffer, titleBaseAddr,
                                                offsetBytes, rangeBytes, curResetEpoch, curForgetEpoch,
                                                curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, curXmemMapGen,
                                                curRoFaultSeq,
                                                false, false, /*eventProtected=*/false);
                                }
                            }
                            result.status = UmaBufferRefreshStatus::UpToDate;
                            return result;
                        }
                        wwSampleOk = true;
                        wwPerPageValid = true;
                        useWwFilter = true;
                        if (chunkDirtyPages > 0ull) {
                            g_stats.writeWatchDirty.fetch_add(chunkDirtyPages, std::memory_order_relaxed);
                        }
                    }
                }
            }
        }
    }

    try {
        if (tls.pageBuf.size() < static_cast<size_t>(pageSize)) {
            tls.pageBuf.resize(static_cast<size_t>(pageSize));
        }
        tls.dirtyPayload.clear();
        tls.dirtySlices.clear();
        tls.pageCommits.clear();
        tls.subPageCommits.clear();
        tls.hotSubPagePromotions.clear();
        tls.piece16kCommits.clear();
    } catch (...) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }

    const bool checkGpuWritten =
        (!state->isCpuWritableHeap || state->heapType == D3D12_HEAP_TYPE_GPU_UPLOAD);
    auto& gpuWritten = pc_compat::GpuWrittenResourceTracker::Instance();
    bool wholeGpuWritten = false;
    const bool hasGpuWrittenRanges = checkGpuWritten &&
        gpuWritten.GetRangeSnapshot(nativeBuffer, tls.gpuWrittenRanges, wholeGpuWritten);
    if (wholeGpuWritten) {
        g_stats.gpuWrittenSkips.fetch_add(static_cast<UINT64>(pageCount), std::memory_order_relaxed);
        if (!ctx.forceRescan && ctx.listKey != nullptr) {
            if (auto* memo = tls.EnsureMemo()) {
                memo->Record(ctx.listKey, ctx.listGeneration, nativeBuffer, titleBaseAddr,
                            offsetBytes, rangeBytes, curResetEpoch, curForgetEpoch,
                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, curXmemMapGen,
                            curRoFaultSeq,
                            false, false, /*eventProtected=*/true);
            }
        }
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }
    size_t gpuRangeCursor = 0u;
    UINT64 gpuSkippedPages = 0ull;
    UINT64 zeroSkippedPages = 0ull;
    UINT64 hashSkippedPages = 0ull;
    UINT64 wwSkippedPages = 0ull;
    UINT64 gpuOnlySkippedPages = 0ull;
    UINT64 roGuardCleanSkippedPages = 0ull;
    UINT64 cardPeriodicSkippedPages = 0ull;
    UINT64 autoGpuOnlyPromotedPages = 0ull;
    UINT64 subPieceDiffUploadCount = 0ull;
    UINT64 subPieceSavedByteCount = 0ull;
    bool rangeAnyRoArmed = false;
    bool allEventProtected = !ctx.forceRescan && (!inStreamingPool || curXmemMapGen != 0ull);
    UINT32 cleanSpanGpuOnlyPages = 0u;
    UINT32 cleanSpanRoCleanPages = 0u;
    UINT32 cleanSpanGpuWrittenPages = 0u;
    UINT32 cleanSpanUnmappedPages = 0u;

    const UINT32 cardCompareEvery = UmaBufferCardCompareEvery();
    const UINT32 gpuOnlyPromoteRounds = UmaBufferGpuOnlyPromoteRounds();
    const bool bufferAutoGpuOnlyEligible =
        !state->isCpuWritableHeap && !state->isReadbackHeap &&
        (hasGpuWrittenRanges || state->explicitTitleGpuWrite) &&
        (gpuOnlyPromoteRounds > 0u);
    const bool anyDsNonStreamMarks = spanHasNonStreamDsOverlap;
    auto advanceQuiescentAndMaybePromote = [&](PageState& pageSt, bool allowPeriodicArm) noexcept {
        if (pageSt.cleanRounds < 255u) {
            ++pageSt.cleanRounds;
        }
        const UINT32 quietThresh = pageSt.WasMutated() ? kHotQuiescentCleanRounds : kQuiescentCleanRounds;
        if (allowPeriodicArm && cardCompareEvery > 1u && pageSt.cleanRounds >= quietThresh) {
            if (pageSt.WasMutated()) {
                // A page that mutated earlier (e.g. during streaming/setup) and has remained
                // byte-identical for kHotQuiescentCleanRounds consecutive checks has cooled down;
                // clear WasMutated and arm a conservative periodic interval so future mutations
                // are still caught promptly without hashing 64 KiB on every command list.
                pageSt.SetWasMutated(false);
                const UINT32 cooledInterval = (std::max)(UINT32{2u}, cardCompareEvery / 2u);
                pageSt.periodicSkipRemain = static_cast<UINT16>(cooledInterval - 1u);
            } else {
                pageSt.periodicSkipRemain = static_cast<UINT16>(cardCompareEvery - 1u);
            }
        }
        // Only auto-promote pages that have never been observed mutating on CPU and are
        // actively write-monitored (WriteWatch or armed RO guard); unguarded pages must
        // never permanently stop checking for CPU writes.
        const bool hasActiveWriteMonitor = !allowPeriodicArm || pageSt.RoGuardTracked();
        if (bufferAutoGpuOnlyEligible && hasActiveWriteMonitor &&
            !pageSt.WasMutated() && !pageSt.IsAutoGpuOnly() && pageSt.uploaded == 1u) {
            if (pageSt.cleanRounds >= gpuOnlyPromoteRounds) {
                pageSt.SetAutoGpuOnly(true);
                ++autoGpuOnlyPromotedPages;
            }
        }
    };

    const bool roGuardGlobalEnabled = pc_compat::ScarlettReadOnlyPageGuard::IsEnabled();
    const bool streamingRoGuardEnabled = inStreamingPool && roGuardGlobalEnabled;
    const bool nonStreamingRoGuardEnabled = !inStreamingPool && !wwSampleOk && roGuardGlobalEnabled;
    const UINT64 bufferTitleEnd = (effectiveSpan <= UINT64_MAX - titleBaseAddr)
        ? (titleBaseAddr + effectiveSpan)
        : UINT64_MAX;
    UINT64 cachedStreamPageBase = 0ull;
    pc_compat::StreamingPageQueryResult cachedStreamInfo{};
    UINT64 cachedDsEpoch = 0ull;
    UINT64 cachedRemapEpoch = 0ull;
    UINT64 cachedPoolAPage = 0ull;
    UINT64 cachedPoolBPage = 0ull;
    bool cachedRoArmAttempted = false;
    bool cachedRoArmed = false;
    UINT64 cachedRoArmedEpoch = 0ull;
    UINT64 cachedNonStreamRoPageBase = 0ull;
    UINT64 cachedNonStreamRoPrimary = 0ull;
    UINT64 cachedNonStreamRoPeer = 0ull;
    UINT64 cachedNonStreamDsEpoch = 0ull;
    UINT64 cachedNonStreamDsPageBase = 0ull;
    UINT64 cachedNonStreamDsOnlyEpoch = 0ull;
    bool cachedNonStreamRoArmAttempted = false;
    bool cachedNonStreamRoArmed = false;
    UINT64 cachedNonStreamRoArmedEpoch = 0ull;
    bool hasCallNowSec = false;
    UINT16 callNowSec = 0u;
    auto getCallNowSec = [&]() noexcept -> UINT16 {
        if (!hasCallNowSec) {
            callNowSec = CoarseTickSec(::GetTickCount64());
            hasCallNowSec = true;
        }
        return callNowSec;
    };

    for (size_t p = firstPage; p <= lastPage; ++p) {
        const size_t relIdx = p - firstPage;
        auto& ps = state->pages[p];
        const bool pageWwValid = wwSampleOk && (!wwPerPageValid || tls.wwPageValid[relIdx] != 0u);
        const UINT64 pageObservedWwEpoch =
            (pageWwValid && wwPerPageValid) ? tls.wwPageEpochs[relIdx] : observedWwEpoch;
        const UINT64 pageOff = static_cast<UINT64>(p) << pageShift;
        const UINT64 pageLen = (std::min)(pageSize, effectiveSpan - pageOff);
        if (pageLen == 0ull) {
            continue;
        }
        const UINT64 pageTitleVa = titleBaseAddr + pageOff;
        const bool pageWwDirty = (useWwFilter && pageWwValid && tls.wwDirtyFlags[relIdx] != 0u);
        if (useWwFilter && pageWwValid && ps.uploaded != 0u && ps.wwTracked == 1u && !pageWwDirty) {
            bool wwCardTouched = false;
            if (!inStreamingPool && anyDsNonStreamMarks) {
                const UINT64 alignedTitlePage = pageTitleVa & ~(kTitlePageBytes - 1ull);
                if (alignedTitlePage != cachedNonStreamDsPageBase) {
                    cachedNonStreamDsPageBase = alignedTitlePage;
                    cachedNonStreamDsOnlyEpoch = dsTracker.QueryPageEpoch(alignedTitlePage);
                    const UINT64 cpuAliasPage = pc_compat::TranslateScarlettUmaAlias(alignedTitlePage);
                    if (cpuAliasPage >= 0x10000ull) {
                        const UINT64 aliasAligned = cpuAliasPage & ~(kTitlePageBytes - 1ull);
                        if (aliasAligned != alignedTitlePage) {
                            const UINT64 aliasEpoch = dsTracker.QueryPageEpoch(aliasAligned);
                            if (aliasEpoch > cachedNonStreamDsOnlyEpoch) {
                                cachedNonStreamDsOnlyEpoch = aliasEpoch;
                            }
                        }
                    }
                }
                wwCardTouched = (cachedNonStreamDsOnlyEpoch > ps.dsEpoch);
            }
            if (!wwCardTouched) {
                ps.wwEpoch = pageObservedWwEpoch;
                ps.wwTracked = 1u;
                allEventProtected = false;
                if (!ctx.forceRescan) {
                    if (ps.IsAutoGpuOnly()) {
                        ++gpuOnlySkippedPages;
                        continue;
                    }
                    advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/false);
                }
                ++wwSkippedPages;
                continue;
            }
        }

        bool partialGpuOverlap = false;
        if (hasGpuWrittenRanges) {
            const UINT64 pageEnd = pageOff + pageLen;
            while (gpuRangeCursor < tls.gpuWrittenRanges.size() &&
                   tls.gpuWrittenRanges[gpuRangeCursor].end <= pageOff) {
                ++gpuRangeCursor;
            }
            if (gpuRangeCursor < tls.gpuWrittenRanges.size() &&
                tls.gpuWrittenRanges[gpuRangeCursor].begin < pageEnd) {
                tls.cpuSubSpans.clear();
                UINT64 cur = pageOff;
                try {
                    for (size_t k = gpuRangeCursor; k < tls.gpuWrittenRanges.size(); ++k) {
                        const auto& gr = tls.gpuWrittenRanges[k];
                        if (gr.begin >= pageEnd) {
                            break;
                        }
                        if (gr.begin > cur) {
                            const UINT64 segEnd = (std::min)(gr.begin, pageEnd);
                            if (segEnd > cur) {
                                tls.cpuSubSpans.emplace_back(cur, segEnd - cur);
                            }
                        }
                        if (gr.end > cur) {
                            cur = gr.end;
                        }
                        if (cur >= pageEnd) {
                            break;
                        }
                    }
                    if (cur < pageEnd) {
                        tls.cpuSubSpans.emplace_back(cur, pageEnd - cur);
                    }
                } catch (...) {
                    g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                    result.status = UmaBufferRefreshStatus::Error;
                    return result;
                }
                if (tls.cpuSubSpans.empty()) {
                    // Entire page is GPU-written: skip CPU sync completely.
                    if (ps.uploaded == 0u) {
                        ps.uploaded = 2u;
                    }
                    if (pageWwValid) {
                        ps.wwEpoch = pageObservedWwEpoch;
                        ps.wwTracked = 1u;
                    }
                    ++gpuSkippedPages;
                    ++cleanSpanGpuWrittenPages;
                    continue;
                }
                // Only part of the page is GPU-written: upload only CPU-owned sub-intervals.
                partialGpuOverlap = true;
            }
        }

        const bool pageMayUsePartialHotSub =
            (pageShift == kLargePageShift &&
             !partialGpuOverlap &&
             ps.uploaded == 1u &&
             !ps.PartialHash() &&
             ps.HasSubPageHashes() &&
             !ctx.forceRescan &&
             (offsetBytes > pageOff || offsetBytes + clampedLen < pageOff + pageLen));

        pc_compat::StreamingPageKind pageKind = pc_compat::StreamingPageKind::Unknown;
        UINT32 pagePfnSlot = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
        UINT64 pageDsEpoch = 0ull;
        UINT64 pageRemapEpoch = 0ull;
        bool pageRemapped = false;
        UINT64 pageRoPrimary = 0ull;
        bool pageRoArmed = false;
        UINT64 pageRoArmedEpoch = 0ull;
        bool roGuardFaultedOnThisPage = false;
        UINT64 observedRoFaultEpoch = 0ull;

        if (inStreamingPool) {
            const UINT64 streamPageBase = pageTitleVa & ~(kTitlePageBytes - 1ull);
            if (streamPageBase != cachedStreamPageBase) {
                cachedStreamPageBase = streamPageBase;
                cachedStreamInfo = pc_compat::QueryStreamingPageInfo(streamPageBase);
                if (spanNeedsPerPageStreamDsQuery || spanNeedsPerPageStreamRemapQuery) {
                    const UINT64 canonicalStreamPage =
                        pc_compat::CanonicalizeStreamingPageAddress(streamPageBase);
                    cachedDsEpoch = spanNeedsPerPageStreamDsQuery
                        ? dsTracker.QueryPageEpoch(canonicalStreamPage)
                        : 0ull;
                    cachedRemapEpoch = spanNeedsPerPageStreamRemapQuery
                        ? remapTracker.QueryPageEpoch(canonicalStreamPage)
                        : 0ull;
                } else {
                    cachedDsEpoch = 0ull;
                    cachedRemapEpoch = 0ull;
                }
                cachedPoolAPage = 0ull;
                cachedPoolBPage = 0ull;
                if (cachedStreamInfo.kind == pc_compat::StreamingPageKind::DualMappedKind0) {
                    (void)pc_compat::ResolveStreamingPoolPeerPages(
                        streamPageBase, cachedPoolAPage, cachedPoolBPage);
                }
                cachedRoArmAttempted = false;
                cachedRoArmed = false;
                cachedRoArmedEpoch = 0ull;
            }
            pageKind = cachedStreamInfo.kind;
            pagePfnSlot = cachedStreamInfo.pfnSlot;
            pageDsEpoch = spanNeedsPerPageStreamDsQuery ? cachedDsEpoch : ps.dsEpoch;
            pageRemapEpoch = spanNeedsPerPageStreamRemapQuery ? cachedRemapEpoch : ps.remapEpoch;
            pageRemapped = (pageRemapEpoch > ps.remapEpoch);
            if (pageRemapped) {
                ps.SetRoGuardTracked(false);
                ps.roGuardPfn = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                ps.roArmFailCount = 0u;
                ps.cleanRounds = 0u;
                ps.periodicSkipRemain = 0u;
                ps.SetAutoGpuOnly(false);
            }
            ps.streamKind = static_cast<uint8_t>(pageKind);

            if (pageKind == pc_compat::StreamingPageKind::GpuOnly) {
                ps.SetRoGuardTracked(false);
                if (!ctx.forceRescan && !pageRemapped &&
                    (ps.uploaded == 1u || ps.uploaded == 3u) &&
                    ps.roGuardPfn == pagePfnSlot && pageDsEpoch <= ps.dsEpoch) {
                    if (!spanNeedsPerPageStreamDsQuery && ps.dsEpoch < curDsGlobalSeq) {
                        ps.dsEpoch = curDsGlobalSeq;
                    }
                    if (!spanNeedsPerPageStreamRemapQuery && ps.remapEpoch < curPoolRemapEpoch) {
                        ps.remapEpoch = curPoolRemapEpoch;
                    }
                    ++gpuOnlySkippedPages;
                    ++cleanSpanGpuOnlyPages;
                    continue;
                }
                if (cachedPoolAPage == 0ull && cachedPoolBPage == 0ull) {
                    (void)pc_compat::ResolveStreamingPoolPeerPages(
                        streamPageBase, cachedPoolAPage, cachedPoolBPage);
                }
            } else if (pageKind == pc_compat::StreamingPageKind::DualMappedKind0) {
                // Require BOTH Pool A and Pool B peer addresses before arming or trusting RO guard
                // so an unguarded alias view can never silently bypass PAGE_READONLY write detection.
                const bool haveBothPeers = (cachedPoolAPage != 0ull && cachedPoolBPage != 0ull);
                pageRoPrimary = haveBothPeers ? cachedPoolAPage : 0ull;
                const UINT64 pageRoPeer = haveBothPeers ? cachedPoolBPage : 0ull;
                if (!pageRemapped &&
                    ps.uploaded == 1u &&
                    ps.RoGuardTracked() &&
                    ps.roGuardPfn == pagePfnSlot &&
                    pageDsEpoch <= ps.dsEpoch &&
                    pageRoPrimary != 0ull &&
                    roGuard.IsPageStillClean(pageRoPrimary, pagePfnSlot, ps.roGuardEpoch)) {
                    rangeAnyRoArmed = true;
                    if (!spanNeedsPerPageStreamDsQuery && ps.dsEpoch < curDsGlobalSeq) {
                        ps.dsEpoch = curDsGlobalSeq;
                    }
                    if (!spanNeedsPerPageStreamRemapQuery && ps.remapEpoch < curPoolRemapEpoch) {
                        ps.remapEpoch = curPoolRemapEpoch;
                    }
                    if (!ctx.forceRescan) {
                        if (ps.IsAutoGpuOnly()) {
                            ++gpuOnlySkippedPages;
                            ++cleanSpanGpuOnlyPages;
                            continue;
                        }
                        advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/false);
                    }
                    ++roGuardCleanSkippedPages;
                    ++cleanSpanRoCleanPages;
                    continue;
                }
                bool roSlotBackedOff = false;
                if (pageRoPrimary != 0ull) {
                    const auto rgSt = roGuard.QueryPageState(pageRoPrimary);
                    if (ps.RoGuardTracked()) {
                        roGuardFaultedOnThisPage = true;
                        ps.SetRoGuardTracked(false);
                    }
                    if ((rgSt.faulted || rgSt.backedOff) && rgSt.epoch != 0ull) {
                        observedRoFaultEpoch = rgSt.epoch;
                        if (rgSt.epoch != ps.roGuardEpoch) {
                            roGuardFaultedOnThisPage = true;
                        }
                    }
                    if (rgSt.backedOff && rgSt.pfnSlot == pagePfnSlot) {
                        roSlotBackedOff = true;
                        if (roGuardFaultedOnThisPage || ps.roGuardEpoch == 0ull) {
                            ps.SetWasMutated(true);
                        }
                    }
                } else if (ps.RoGuardTracked()) {
                    ps.SetRoGuardTracked(false);
                }
                if (pageDsEpoch > ps.dsEpoch || ps.roGuardPfn != pagePfnSlot) {
                    ps.roArmFailCount = 0u;
                }
                const bool skipRoArmForQuiescentCard =
                    !ctx.forceRescan && !pageRemapped && !pageWwDirty &&
                    !roGuardFaultedOnThisPage && pageDsEpoch <= ps.dsEpoch &&
                    ps.uploaded == 1u && !partialGpuOverlap &&
                    (!ps.WasMutated() && cardCompareEvery > 1u && ps.periodicSkipRemain > 0u);
                // Arm PAGE_READONLY BEFORE reading so any concurrent write during our read
                // triggers the VEH and invalidates armedEpoch (closing the TOCTOU window).
                if (streamingRoGuardEnabled && pageRoPrimary != 0ull &&
                    !pageMayUsePartialHotSub && !roSlotBackedOff && !skipRoArmForQuiescentCard) {
                    const bool roArmAllowed =
                        (ps.roArmFailCount == 0u) ||
                        IsCoarseTickReached(getCallNowSec(), ps.roRetryTickSec);
                    if (roArmAllowed && !cachedRoArmAttempted) {
                        cachedRoArmAttempted = true;
                        cachedRoArmed = roGuard.TryArmPage(
                            pageRoPrimary, pageRoPeer, pagePfnSlot, cachedRoArmedEpoch);
                    }
                    if (cachedRoArmAttempted) {
                        pageRoArmed = cachedRoArmed;
                        pageRoArmedEpoch = cachedRoArmedEpoch;
                        if (pageRoArmed) {
                            ps.roArmFailCount = 0u;
                        } else if (roArmAllowed) {
                            if (ps.roArmFailCount < 255u) {
                                ++ps.roArmFailCount;
                            }
                            const UINT16 delaySec = (ps.roArmFailCount >= 4u)
                                ? UINT16{30u}
                                : static_cast<UINT16>(ps.roArmFailCount * 2u);
                            ps.roRetryTickSec = static_cast<UINT16>(getCallNowSec() + delaySec);
                        }
                    }
                }
            } else if (pageKind == pc_compat::StreamingPageKind::Unmapped) {
                ps.SetRoGuardTracked(false);
                ps.SetAutoGpuOnly(false);
                ps.cleanRounds = 0u;
                ps.periodicSkipRemain = 0u;
                if (!ctx.forceRescan) {
                    ps.uploaded = 3u;
                    const UINT64 updDs = (!spanNeedsPerPageStreamDsQuery && curDsGlobalSeq > pageDsEpoch)
                        ? curDsGlobalSeq : pageDsEpoch;
                    ps.dsEpoch = updDs;
                    const UINT64 updRemap = (!spanNeedsPerPageStreamRemapQuery && curPoolRemapEpoch > pageRemapEpoch)
                        ? curPoolRemapEpoch : pageRemapEpoch;
                    if (updRemap > ps.remapEpoch) {
                        ps.remapEpoch = updRemap;
                    }
                    ++cleanSpanUnmappedPages;
                    continue;
                }
            } else if (ps.RoGuardTracked()) {
                ps.SetRoGuardTracked(false);
            }
        } else {
            if (anyDsNonStreamMarks) {
                const UINT64 alignedTitlePage = pageTitleVa & ~(kTitlePageBytes - 1ull);
                if (alignedTitlePage != cachedNonStreamDsPageBase) {
                    cachedNonStreamDsPageBase = alignedTitlePage;
                    cachedNonStreamDsOnlyEpoch = dsTracker.QueryPageEpoch(alignedTitlePage);
                    const UINT64 cpuAliasPage = pc_compat::TranslateScarlettUmaAlias(alignedTitlePage);
                    if (cpuAliasPage >= 0x10000ull) {
                        const UINT64 aliasAligned = cpuAliasPage & ~(kTitlePageBytes - 1ull);
                        if (aliasAligned != alignedTitlePage) {
                            const UINT64 aliasEpoch = dsTracker.QueryPageEpoch(aliasAligned);
                            if (aliasEpoch > cachedNonStreamDsOnlyEpoch) {
                                cachedNonStreamDsOnlyEpoch = aliasEpoch;
                            }
                        }
                    }
                }
                pageDsEpoch = cachedNonStreamDsOnlyEpoch;
            }
            if (nonStreamingRoGuardEnabled) {
            const UINT64 alignedTitlePage = pageTitleVa & ~(kTitlePageBytes - 1ull);
            if (alignedTitlePage >= titleBaseAddr &&
                alignedTitlePage <= bufferTitleEnd &&
                (bufferTitleEnd - alignedTitlePage) >= kTitlePageBytes) {
                if (alignedTitlePage != cachedNonStreamRoPageBase) {
                    cachedNonStreamRoPageBase = alignedTitlePage;
                    if (anyDsNonStreamMarks) {
                        cachedNonStreamDsEpoch = (alignedTitlePage == cachedNonStreamDsPageBase)
                            ? cachedNonStreamDsOnlyEpoch
                            : dsTracker.QueryPageEpoch(alignedTitlePage);
                    } else {
                        cachedNonStreamDsEpoch = 0ull;
                    }
                    const UINT64 cpuAliasPage = pc_compat::TranslateScarlettUmaAlias(alignedTitlePage);
                    UINT64 peerAligned = 0ull;
                    if (cpuAliasPage >= 0x10000ull) {
                        const UINT64 aliasAligned = cpuAliasPage & ~(kTitlePageBytes - 1ull);
                        if (aliasAligned != alignedTitlePage) {
                            peerAligned = aliasAligned;
                            if (anyDsNonStreamMarks && alignedTitlePage != cachedNonStreamDsPageBase) {
                                const UINT64 aliasDsEpoch = dsTracker.QueryPageEpoch(aliasAligned);
                                if (aliasDsEpoch > cachedNonStreamDsEpoch) {
                                    cachedNonStreamDsEpoch = aliasDsEpoch;
                                }
                            }
                        }
                    }
                    // Arm both the title VA and any resolved CPU alias peer symmetrically
                    // (ScarlettReadOnlyPageGuard handles per-page fault backoff for hot buffers).
                    cachedNonStreamRoPrimary = alignedTitlePage;
                    cachedNonStreamRoPeer = peerAligned;
                    cachedNonStreamRoArmAttempted = false;
                    cachedNonStreamRoArmed = false;
                    cachedNonStreamRoArmedEpoch = 0ull;
                }
                pageDsEpoch = cachedNonStreamDsEpoch;
                pageRoPrimary = cachedNonStreamRoPrimary;
                const UINT64 pageRoPeer = cachedNonStreamRoPeer;
                if (ps.uploaded == 1u &&
                    ps.RoGuardTracked() &&
                    pageDsEpoch <= ps.dsEpoch &&
                    pageRoPrimary != 0ull &&
                    roGuard.IsPageStillClean(pageRoPrimary, pagePfnSlot, ps.roGuardEpoch)) {
                    rangeAnyRoArmed = true;
                    if (!ctx.forceRescan) {
                        if (ps.IsAutoGpuOnly()) {
                            ++gpuOnlySkippedPages;
                            ++cleanSpanGpuOnlyPages;
                            continue;
                        }
                        advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/false);
                    }
                    ++roGuardCleanSkippedPages;
                    ++cleanSpanRoCleanPages;
                    continue;
                }
                bool roSlotBackedOff = false;
                if (pageRoPrimary != 0ull) {
                    const auto rgSt = roGuard.QueryPageState(pageRoPrimary);
                    if (ps.RoGuardTracked()) {
                        roGuardFaultedOnThisPage = true;
                        ps.SetRoGuardTracked(false);
                    }
                    if ((rgSt.faulted || rgSt.backedOff) && rgSt.epoch != 0ull) {
                        observedRoFaultEpoch = rgSt.epoch;
                        if (rgSt.epoch != ps.roGuardEpoch) {
                            roGuardFaultedOnThisPage = true;
                        }
                    }
                    if (rgSt.backedOff) {
                        roSlotBackedOff = true;
                        if (roGuardFaultedOnThisPage || ps.roGuardEpoch == 0ull) {
                            ps.SetWasMutated(true);
                        }
                    }
                } else if (ps.RoGuardTracked()) {
                    ps.SetRoGuardTracked(false);
                }
                if (pageDsEpoch > ps.dsEpoch) {
                    ps.roArmFailCount = 0u;
                }
                const bool skipRoArmForQuiescentCard =
                    !ctx.forceRescan && !pageRemapped && !pageWwDirty &&
                    !roGuardFaultedOnThisPage && pageDsEpoch <= ps.dsEpoch &&
                    ps.uploaded == 1u && !partialGpuOverlap &&
                    (!ps.WasMutated() && cardCompareEvery > 1u && ps.periodicSkipRemain > 0u);
                if (pageRoPrimary != 0ull && !pageMayUsePartialHotSub &&
                    !roSlotBackedOff && !skipRoArmForQuiescentCard) {
                    const bool roArmAllowed =
                        (ps.roArmFailCount == 0u) ||
                        IsCoarseTickReached(getCallNowSec(), ps.roRetryTickSec);
                    if (roArmAllowed && !cachedNonStreamRoArmAttempted) {
                        cachedNonStreamRoArmAttempted = true;
                        cachedNonStreamRoArmed = roGuard.TryArmPage(
                            pageRoPrimary, pageRoPeer, pagePfnSlot, cachedNonStreamRoArmedEpoch);
                    }
                    if (cachedNonStreamRoArmAttempted) {
                        pageRoArmed = cachedNonStreamRoArmed;
                        pageRoArmedEpoch = cachedNonStreamRoArmedEpoch;
                        if (pageRoArmed) {
                            ps.roArmFailCount = 0u;
                        } else if (roArmAllowed) {
                            if (ps.roArmFailCount < 255u) {
                                ++ps.roArmFailCount;
                            }
                            const UINT16 delaySec = (ps.roArmFailCount >= 4u)
                                ? UINT16{30u}
                                : static_cast<UINT16>(ps.roArmFailCount * 2u);
                            ps.roRetryTickSec = static_cast<UINT16>(getCallNowSec() + delaySec);
                        }
                    }
                }
            } else if (ps.RoGuardTracked()) {
                ps.SetRoGuardTracked(false);
            }
            }
        }

        const bool cardTouched =
            ctx.forceRescan ||
            pageRemapped ||
            (pageDsEpoch > ps.dsEpoch) ||
            pageWwDirty ||
            roGuardFaultedOnThisPage;
        if (cardTouched) {
            ps.cleanRounds = 0u;
            ps.periodicSkipRemain = 0u;
            ps.SetAutoGpuOnly(false);
            if (pageWwDirty || roGuardFaultedOnThisPage) {
                ps.SetWasMutated(true);
            }
        } else if (ps.uploaded == 1u) {
            bool partialLayoutMatches = !partialGpuOverlap;
            if (partialGpuOverlap && ps.PartialHash()) {
                const UINT64 curLayoutDigest = HashCpuSubSpansLayout(pageOff, tls.cpuSubSpans);
                partialLayoutMatches = (curLayoutDigest == ps.subSpanDigest);
            }
            if (partialLayoutMatches) {
                if (ps.IsAutoGpuOnly()) {
                    // Reached unprotected hash path (neither WW nor RO guard proved this page
                    // clean); drop stale AutoGpuOnly so CPU writes are never silently ignored.
                    ps.SetAutoGpuOnly(false);
                }
                if (!ps.WasMutated() && cardCompareEvery > 1u && ps.periodicSkipRemain > 0u) {
                    --ps.periodicSkipRemain;
                    if (pageWwValid) {
                        if (ps.wwTracked == 0u || pageObservedWwEpoch > ps.wwEpoch) {
                            ps.wwEpoch = pageObservedWwEpoch;
                        }
                        ps.wwTracked = 1u;
                    }
                    ++cardPeriodicSkippedPages;
                    allEventProtected = false;
                    continue;
                }
            }
        }
        UINT64 effectiveReadVa = pageTitleVa;
        if (inStreamingPool &&
            pageKind == pc_compat::StreamingPageKind::GpuOnly &&
            cachedPoolBPage != 0ull &&
            cachedStreamInfo.inPoolA &&
            (pageTitleVa & ~(kTitlePageBytes - 1ull)) == cachedStreamPageBase) {
            const UINT64 inPageOff = pageTitleVa & (kTitlePageBytes - 1ull);
            if (pageLen <= (kTitlePageBytes - inPageOff)) {
                effectiveReadVa = cachedPoolBPage + inPageOff;
            }
        }

        const auto tryFallbackPoolBRead = [&](UINT64& ioVa) noexcept -> bool {
            if (inStreamingPool &&
                pageKind == pc_compat::StreamingPageKind::GpuOnly &&
                cachedPoolBPage != 0ull &&
                (pageTitleVa & ~(kTitlePageBytes - 1ull)) == cachedStreamPageBase) {
                const UINT64 inPageOff = pageTitleVa & (kTitlePageBytes - 1ull);
                const UINT64 fallbackVa = cachedPoolBPage + inPageOff;
                if (fallbackVa != ioVa && pageLen <= (kTitlePageBytes - inPageOff)) {
                    ioVa = fallbackVa;
                    return true;
                }
            }
            return false;
        };

        const auto finalizeCleanPage = [&]() noexcept {
            const UINT64 cleanDsEpoch = (inStreamingPool && !spanNeedsPerPageStreamDsQuery &&
                                         curDsGlobalSeq > pageDsEpoch)
                ? curDsGlobalSeq
                : pageDsEpoch;
            if (cleanDsEpoch > ps.dsEpoch || !inStreamingPool) {
                ps.dsEpoch = cleanDsEpoch;
            }
            const UINT64 cleanRemapEpoch = (inStreamingPool && !spanNeedsPerPageStreamRemapQuery &&
                                            curPoolRemapEpoch > pageRemapEpoch)
                ? curPoolRemapEpoch
                : pageRemapEpoch;
            if (cleanRemapEpoch > ps.remapEpoch) {
                ps.remapEpoch = cleanRemapEpoch;
            }
            if (pageWwValid) {
                if (ps.wwTracked == 0u || pageObservedWwEpoch > ps.wwEpoch) {
                    ps.wwEpoch = pageObservedWwEpoch;
                }
                ps.wwTracked = 1u;
            }
            if (pageRoArmed && pageRoPrimary != 0ull &&
                roGuard.IsPageStillClean(pageRoPrimary, pagePfnSlot, pageRoArmedEpoch)) {
                ps.SetRoGuardTracked(true);
                ps.roGuardEpoch = pageRoArmedEpoch;
                ps.roGuardPfn = pagePfnSlot;
                state->anyRoArmed = true;
                rangeAnyRoArmed = true;
                ++cleanSpanRoCleanPages;
            } else {
                ps.SetRoGuardTracked(false);
                if (observedRoFaultEpoch != 0ull) {
                    ps.roGuardEpoch = observedRoFaultEpoch;
                }
                if (pageKind == pc_compat::StreamingPageKind::GpuOnly) {
                    ps.roGuardPfn = pagePfnSlot;
                    ++cleanSpanGpuOnlyPages;
                } else {
                    allEventProtected = false;
                }
            }
        };

        const auto markUnreadablePage = [&]() noexcept {
            ps.uploaded = 3u;
            ps.SetPartialHash(false);
            ps.SetAutoGpuOnly(false);
            ps.cleanRounds = 0u;
            ps.periodicSkipRemain = 0u;
            ps.subSpanDigest = 0ull;
            if (ps.HasSubPageHashes()) {
                state->hotSubPageHashes.erase(p);
                ps.SetHasSubPageHashes(false);
            }
            if (ps.HasPiece16kHashes()) {
                state->piece16kHashes.erase(p);
                ps.SetHasPiece16kHashes(false);
            }
            state->partialMeta.erase(p);
            ps.dsEpoch = pageDsEpoch;
            if (pageRemapEpoch > ps.remapEpoch) {
                ps.remapEpoch = pageRemapEpoch;
            }
            ps.SetRoGuardTracked(false);
            if (pageKind == pc_compat::StreamingPageKind::GpuOnly) {
                ps.roGuardPfn = pagePfnSlot;
                ++cleanSpanGpuOnlyPages;
            } else {
                allEventProtected = false;
            }
            if (pageWwValid) {
                ps.wwEpoch = pageObservedWwEpoch;
                ps.wwTracked = 1u;
            }
        };

        // Hot 64 KiB page fast path: check and upload ONLY the 4 KiB sub-pages intersecting
        // [offsetBytes, offsetBytes + clampedLen) (and marked dirty by WriteWatch if tracked).
        if (pageShift == kLargePageShift &&
            !partialGpuOverlap &&
            ps.uploaded == 1u &&
            !ps.PartialHash() &&
            ps.HasSubPageHashes() &&
            !pageRemapped &&
            !ctx.forceRescan) {
            const auto subIt = state->hotSubPageHashes.find(p);
            if (subIt != state->hotSubPageHashes.end()) {
                const auto& prevSubHashes = subIt->second;
                const UINT64 reqStart = (std::max)(pageOff, offsetBytes);
                const UINT64 reqEnd = (std::min)(pageOff + pageLen, offsetBytes + clampedLen);
                const size_t firstSub = static_cast<size_t>((reqStart - pageOff) >> kSmallPageShift);
                const size_t lastSub = static_cast<size_t>((reqEnd - 1ull - pageOff) >> kSmallPageShift);
                const size_t totalSubs = static_cast<size_t>((pageLen + 4095ull) >> kSmallPageShift);
                const bool filterWwSubs =
                    (useWwFilter && pageWwValid && ps.wwTracked == 1u &&
                     pageDsEpoch <= ps.dsEpoch && relIdx < tls.wwSubPageMasks.size());
                const uint16_t wwSubMask = filterWwSubs ? tls.wwSubPageMasks[relIdx] : uint16_t{0xFFFFu};
                uint16_t checkedMask = 0u;
                bool anySubDirty = false;
                bool anySubUnreadable = false;
                bool anySubHashed = false;
                UINT64 subUploadedBytes = 0ull;
                std::array<UINT64, 16u> batchSubHashes{};
                UINT64 batchPageCpuBase = 0ull;
                bool usedBatchSubHash = false;
                const size_t pageRemainForBatch =
                    static_cast<size_t>(kTitlePageBytes - (effectiveReadVa % kTitlePageBytes));
                if (effectiveReadVa >= 0x10000ull && pageLen <= pageRemainForBatch) {
                    const UINT64 cpuBase = pc_compat::TranslateScarlettUmaAlias(effectiveReadVa);
                    if (cpuBase >= 0x10000ull &&
                        HashSubPagesContiguousSeh(
                            cpuBase, pageLen, firstSub, lastSub, totalSubs,
                            filterWwSubs, wwSubMask, batchSubHashes)) {
                        batchPageCpuBase = cpuBase;
                        usedBatchSubHash = true;
                    }
                }
                for (size_t s = firstSub; s <= lastSub && s < totalSubs && s < 16u; ++s) {
                    checkedMask = static_cast<uint16_t>(checkedMask | (1u << s));
                    if (filterWwSubs && ((wwSubMask & (1u << s)) == 0u)) {
                        continue;
                    }
                    anySubHashed = true;
                    const UINT64 subRelOff = static_cast<UINT64>(s) << kSmallPageShift;
                    if (subRelOff >= pageLen) {
                        break;
                    }
                    const UINT64 subOff = pageOff + subRelOff;
                    const UINT64 subLen = (std::min)(UINT64{4096ull}, pageLen - subRelOff);
                    if (subLen == 0ull || subLen > tls.pageBuf.size()) {
                        anySubUnreadable = true;
                        continue;
                    }
                    UINT64 subReadVa = effectiveReadVa + subRelOff;
                    UINT64 subHash = 0ull;
                    bool subNonZero = false;
                    bool subCopied = false;
                    if (usedBatchSubHash) {
                        subHash = batchSubHashes[s];
                        if (subHash == prevSubHashes[s]) {
                            continue;
                        }
                        if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                                batchPageCpuBase + subRelOff, tls.pageBuf.data(), static_cast<size_t>(subLen))) {
                            if (!ReadTitleUmaRange(subReadVa, tls.pageBuf.data(), static_cast<size_t>(subLen))) {
                                anySubUnreadable = true;
                                continue;
                            }
                        }
                        subHash = HashAndProbePage(tls.pageBuf.data(), static_cast<size_t>(subLen), subNonZero);
                        if (subHash == prevSubHashes[s]) {
                            continue;
                        }
                    } else {
                        bool subProbeOk = HashAndProbeTitleUmaPage(
                            subReadVa, tls.pageBuf.data(), static_cast<size_t>(subLen),
                            subHash, subNonZero, subCopied);
                        if (!subProbeOk) {
                            UINT64 fbPageVa = effectiveReadVa;
                            if (tryFallbackPoolBRead(fbPageVa)) {
                                subReadVa = fbPageVa + subRelOff;
                                subProbeOk = HashAndProbeTitleUmaPage(
                                    subReadVa, tls.pageBuf.data(), static_cast<size_t>(subLen),
                                    subHash, subNonZero, subCopied);
                            }
                        }
                        if (!subProbeOk) {
                            anySubUnreadable = true;
                            continue;
                        }
                        if (subHash == prevSubHashes[s]) {
                            continue;
                        }
                        if (!subCopied) {
                            if (!ReadTitleUmaRange(subReadVa, tls.pageBuf.data(), static_cast<size_t>(subLen))) {
                                anySubUnreadable = true;
                                continue;
                            }
                            subHash = HashAndProbePage(tls.pageBuf.data(), static_cast<size_t>(subLen), subNonZero);
                            if (subHash == prevSubHashes[s]) {
                                continue;
                            }
                        }
                    }
                    try {
                        const size_t payloadOffset = tls.dirtyPayload.size();
                        tls.dirtyPayload.insert(
                            tls.dirtyPayload.end(),
                            tls.pageBuf.data(),
                            tls.pageBuf.data() + static_cast<size_t>(subLen));
                        if (!tls.dirtySlices.empty() &&
                            tls.dirtySlices.back().dstOffset + tls.dirtySlices.back().bytes == subOff &&
                            tls.dirtySlices.back().payloadOffset + tls.dirtySlices.back().bytes == payloadOffset) {
                            tls.dirtySlices.back().bytes += subLen;
                        } else {
                            tls.dirtySlices.push_back(DirtySlice{subOff, payloadOffset, subLen});
                        }
                        tls.subPageCommits.push_back(SubPageCommitRecord{p, s, subHash});
                        anySubDirty = true;
                        subUploadedBytes += subLen;
                    } catch (...) {
                        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                        result.status = UmaBufferRefreshStatus::Error;
                        return result;
                    }
                }
                const bool coveredAllSubs = (firstSub == 0u && lastSub + 1u >= totalSubs);
                const bool coveredAllWwDirty =
                    filterWwSubs && ((wwSubMask & static_cast<uint16_t>(~checkedMask)) == 0u);
                if (!anySubDirty) {
                    if (!anySubUnreadable) {
                        if (coveredAllSubs || coveredAllWwDirty) {
                            if (pageWwValid) {
                                if (ps.wwTracked == 0u || pageObservedWwEpoch > ps.wwEpoch) {
                                    ps.wwEpoch = pageObservedWwEpoch;
                                }
                                ps.wwTracked = 1u;
                            }
                            if (coveredAllSubs && pageDsEpoch > ps.dsEpoch) {
                                ps.dsEpoch = pageDsEpoch;
                            }
                            if (coveredAllSubs && pageRoArmed && pageRoPrimary != 0ull &&
                                roGuard.IsPageStillClean(pageRoPrimary, pagePfnSlot, pageRoArmedEpoch)) {
                                ps.SetRoGuardTracked(true);
                                ps.roGuardEpoch = pageRoArmedEpoch;
                                ps.roGuardPfn = pagePfnSlot;
                                state->anyRoArmed = true;
                                rangeAnyRoArmed = true;
                                ++cleanSpanRoCleanPages;
                            } else if (coveredAllSubs && observedRoFaultEpoch != 0ull) {
                                ps.roGuardEpoch = observedRoFaultEpoch;
                                allEventProtected = false;
                            } else {
                                allEventProtected = false;
                            }
                            if (coveredAllSubs) {
                                advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                            }
                        } else {
                            allEventProtected = false;
                        }
                        if (filterWwSubs && !anySubHashed) {
                            ++wwSkippedPages;
                        } else {
                            ++hashSkippedPages;
                        }
                    }
                    continue;
                }
                if (subUploadedBytes > 0ull && subUploadedBytes < pageLen) {
                    ++subPieceDiffUploadCount;
                    subPieceSavedByteCount += (pageLen - subUploadedBytes);
                }
                ps.cleanRounds = 0u;
                ps.periodicSkipRemain = 0u;
                ps.SetAutoGpuOnly(false);
                ps.SetWasMutated(true);
                if (coveredAllSubs || coveredAllWwDirty) {
                    try {
                        tls.pageCommits.push_back(PageCommitRecord{
                            p,
                            0ull,
                            0ull,
                            0ull,
                            0u,
                            pageObservedWwEpoch,
                            pageWwValid ? uint8_t{1u} : uint8_t{0u},
                            coveredAllSubs ? pageDsEpoch : ps.dsEpoch,
                            pageRoArmedEpoch,
                            pageRoPrimary,
                            pagePfnSlot,
                            (coveredAllSubs && pageRoArmed) ? uint8_t{1u} : uint8_t{0u},
                            static_cast<uint8_t>(pageKind),
                            0u,
                            0u,
                            1u, // subPageOnly
                            0u,
                            1u, // wasMutated
                            observedRoFaultEpoch,
                            pageRemapEpoch});
                    } catch (...) {
                        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                        result.status = UmaBufferRefreshStatus::Error;
                        return result;
                    }
                }
                continue;
            }
            ps.SetHasSubPageHashes(false);
        }

        UINT64 curHash = 0ull;
        UINT64 curSubSpanDigest = 0ull;
        UINT64 curFullPageHash = 0ull;
        UINT32 curCpuSubSpanBytes = 0u;
        uint8_t curPartialHash = 0u;
        uint8_t curHasFullPageHash = 0u;
        uint8_t curClearSubPageHashes = ps.HasSubPageHashes() ? uint8_t{1u} : uint8_t{0u};
        uint8_t curWasMutated = (ps.uploaded == 1u || ps.WasMutated()) ? uint8_t{1u} : uint8_t{0u};
        bool hasNonZero = false;
        bool copiedToScratch = false;
        bool promoteHotSubPages = false;
        bool recordPiece16k = false;
        std::array<UINT64, 4u> curPiece16kHashes{};
        uint16_t wwUploadSubMask = 0xFFFFu;

        if (!partialGpuOverlap) {
            bool probeOk = HashAndProbeTitleUmaPage(
                effectiveReadVa, tls.pageBuf.data(), static_cast<size_t>(pageLen),
                curHash, hasNonZero, copiedToScratch);
            if (!probeOk) {
                UINT64 fallbackVa = effectiveReadVa;
                if (tryFallbackPoolBRead(fallbackVa)) {
                    probeOk = HashAndProbeTitleUmaPage(
                        fallbackVa, tls.pageBuf.data(), static_cast<size_t>(pageLen),
                        curHash, hasNonZero, copiedToScratch);
                    if (probeOk) {
                        effectiveReadVa = fallbackVa;
                    }
                }
            }
            if (!probeOk) {
                // Mark sparse/unmapped hole as probed (3) so remaps, DS writes, or future
                // re-probes can still detect subsequent commits.
                markUnreadablePage();
                continue;
            }
            if (ps.uploaded == 0u && !hasNonZero) {
                // Fresh D3D12 committed buffers are zero-initialized; skip redundant initial zero uploads
                // while storing the exact zero-page hash so future non-zero writes are detected.
                // Never skip when ps.uploaded == 3u (previously unmapped/read-error) in case stale GPU
                // bytes exist from an earlier placed/reused allocation.
                ps.uploaded = 1u;
                ps.SetPartialHash(false);
                ps.subSpanDigest = 0ull;
                ps.hash = curHash;
                if (pageShift == kLargePageShift && pageLen > kPiece16kBytes &&
                    state->piece16kHashes.size() < kMaxPiece16kEntriesPerBuffer) {
                    std::array<UINT64, 4u> zeroPieces{};
                    const size_t pieceCount = static_cast<size_t>((pageLen + (kPiece16kBytes - 1ull)) >> 14u);
                    for (size_t q = 0u; q < pieceCount && q < 4u; ++q) {
                        const UINT64 relOff = static_cast<UINT64>(q) << 14u;
                        const UINT64 len = (std::min)(kPiece16kBytes, pageLen - relOff);
                        zeroPieces[q] = HashZeroPiece16k(static_cast<size_t>(len));
                    }
                    try {
                        state->piece16kHashes[p] = zeroPieces;
                        ps.SetHasPiece16kHashes(true);
                    } catch (...) {
                    }
                }
                finalizeCleanPage();
                advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                ++zeroSkippedPages;
                continue;
            }
            if (ps.uploaded == 1u && !ps.PartialHash() && !ps.HasSubPageHashes() && ps.hash == curHash) {
                finalizeCleanPage();
                advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                ++hashSkippedPages;
                continue;
            }
            if (!copiedToScratch) {
                if (!ReadTitleUmaRange(effectiveReadVa, tls.pageBuf.data(), static_cast<size_t>(pageLen))) {
                    markUnreadablePage();
                    continue;
                }
                // Re-hash the copied snapshot so ps.hash matches the staged bytes exactly (zero TOCTOU).
                curHash = HashAndProbePage(tls.pageBuf.data(), static_cast<size_t>(pageLen), hasNonZero);
                if (ps.uploaded == 1u && !ps.PartialHash() && !ps.HasSubPageHashes() && ps.hash == curHash) {
                    finalizeCleanPage();
                    advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                    ++hashSkippedPages;
                    continue;
                }
            }
            // COMPARE_PIECES: track 4x16 KiB piece hashes for 64 KiB cards so the very first
            // mutation uploads only dirty 16 KiB pieces instead of all 64 KiB, then promote
            // mutating cards to 16x4 KiB sub-page hashes.
            const bool willPromoteHotSubPages =
                (pageShift == kLargePageShift &&
                 ps.uploaded == 1u &&
                 !ps.PartialHash() &&
                 !pageRemapped &&
                 pageDsEpoch <= ps.dsEpoch &&
                 (state->hotSubPageHashes.size() + tls.hotSubPagePromotions.size() <
                  kMaxHotSubPageEntriesPerBuffer));
            if (pageShift == kLargePageShift && pageLen > kPiece16kBytes) {
                if (ps.uploaded == 1u && !ps.PartialHash() && !ps.HasSubPageHashes() && ps.HasPiece16kHashes()) {
                    ComputePiece16kHashes(tls.pageBuf.data(), pageLen, curPiece16kHashes);
                    recordPiece16k = !willPromoteHotSubPages;
                    const auto pit = state->piece16kHashes.find(p);
                    if (pit != state->piece16kHashes.end()) {
                        const size_t pieceCount = static_cast<size_t>((pageLen + (kPiece16kBytes - 1ull)) >> 14u);
                        const size_t totalSubs = static_cast<size_t>((pageLen + 4095ull) >> kSmallPageShift);
                        const uint16_t allSubsMask = (totalSubs >= 16u)
                            ? uint16_t{0xFFFFu}
                            : static_cast<uint16_t>((1u << totalSubs) - 1u);
                        uint16_t pieceSubMask = 0u;
                        for (size_t q = 0u; q < pieceCount && q < 4u; ++q) {
                            if (curPiece16kHashes[q] != pit->second[q]) {
                                pieceSubMask = static_cast<uint16_t>(pieceSubMask | (uint16_t{0xFu} << (q * 4u)));
                            }
                        }
                        pieceSubMask = static_cast<uint16_t>(pieceSubMask & allSubsMask);
                        if (pieceSubMask != 0u) {
                            wwUploadSubMask = pieceSubMask;
                        }
                    }
                } else if (!willPromoteHotSubPages) {
                    ComputePiece16kHashes(tls.pageBuf.data(), pageLen, curPiece16kHashes);
                    recordPiece16k = true;
                }
            }
            if (pageShift == kLargePageShift &&
                ps.uploaded == 1u &&
                !ps.PartialHash() &&
                !pageRemapped &&
                pageDsEpoch <= ps.dsEpoch) {
                if (!ctx.forceRescan && useWwFilter && pageWwValid && ps.wwTracked == 1u &&
                    relIdx < tls.wwSubPageMasks.size() &&
                    tls.wwSubPageMasks[relIdx] != 0u) {
                    const uint16_t wwMask = tls.wwSubPageMasks[relIdx];
                    if (wwUploadSubMask == 0xFFFFu) {
                        wwUploadSubMask = wwMask;
                    } else {
                        const uint16_t refined = static_cast<uint16_t>(wwUploadSubMask & wwMask);
                        wwUploadSubMask = (refined != 0u) ? refined : wwMask;
                    }
                }
                if (state->hotSubPageHashes.size() + tls.hotSubPagePromotions.size() <
                    kMaxHotSubPageEntriesPerBuffer) {
                    promoteHotSubPages = true;
                    curClearSubPageHashes = 0u;
                    recordPiece16k = false;
                }
            }
        } else {
            curSubSpanDigest = HashCpuSubSpansLayout(pageOff, tls.cpuSubSpans);
            curPartialHash = 1u;
            UINT64 sumCpuSubBytes = 0ull;
            for (const auto& sub : tls.cpuSubSpans) {
                sumCpuSubBytes += sub.second;
            }
            curCpuSubSpanBytes = static_cast<UINT32>((std::min)(sumCpuSubBytes, UINT64{UINT32_MAX}));
            bool hasPrevFullHash = false;
            UINT64 prevFullHash = 0ull;
            UINT32 prevCpuSubBytes = 0u;
            if (ps.uploaded == 1u) {
                if (!ps.PartialHash() && !ps.HasSubPageHashes()) {
                    hasPrevFullHash = true;
                    prevFullHash = ps.hash;
                    prevCpuSubBytes = static_cast<UINT32>(pageLen);
                } else if (const auto pmIt = state->partialMeta.find(p); pmIt != state->partialMeta.end()) {
                    hasPrevFullHash = true;
                    prevFullHash = pmIt->second.fullPageHash;
                    prevCpuSubBytes = pmIt->second.lastCpuSubSpanBytes;
                }
            }
            // GpuWrittenResourceTracker is monotonic (CPU-owned sub-spans only shrink), so if the
            // full CPU page hash still matches and CPU-owned bytes did not expand, every remaining
            // CPU sub-span is already synced on GPU with zero CPU writes.
            if (hasPrevFullHash && curCpuSubSpanBytes <= prevCpuSubBytes) {
                UINT64 fullHash = 0ull;
                bool fullHasNonZero = false;
                bool probeOk = HashAndProbeTitleUmaPage(
                    effectiveReadVa, tls.pageBuf.data(), static_cast<size_t>(pageLen),
                    fullHash, fullHasNonZero, copiedToScratch);
                if (!probeOk) {
                    UINT64 fallbackVa = effectiveReadVa;
                    if (tryFallbackPoolBRead(fallbackVa)) {
                        probeOk = HashAndProbeTitleUmaPage(
                            fallbackVa, tls.pageBuf.data(), static_cast<size_t>(pageLen),
                            fullHash, fullHasNonZero, copiedToScratch);
                        if (probeOk) {
                            effectiveReadVa = fallbackVa;
                        }
                    }
                }
                if (!probeOk) {
                    markUnreadablePage();
                    continue;
                }
                if (fullHash == prevFullHash) {
                    finalizeCleanPage();
                    advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                    ++hashSkippedPages;
                    continue;
                }
            }
            if (!copiedToScratch) {
                bool readOk = ReadTitleUmaRange(
                    effectiveReadVa, tls.pageBuf.data(), static_cast<size_t>(pageLen));
                if (!readOk) {
                    UINT64 fallbackVa = effectiveReadVa;
                    if (tryFallbackPoolBRead(fallbackVa)) {
                        readOk = ReadTitleUmaRange(
                            fallbackVa, tls.pageBuf.data(), static_cast<size_t>(pageLen));
                        if (readOk) {
                            effectiveReadVa = fallbackVa;
                        }
                    }
                }
                if (!readOk) {
                    markUnreadablePage();
                    continue;
                }
                copiedToScratch = true;
            }
            bool snapFullNonZero = false;
            curFullPageHash = HashAndProbePage(
                tls.pageBuf.data(), static_cast<size_t>(pageLen), snapFullNonZero);
            curHasFullPageHash = 1u;
            if (hasPrevFullHash && curCpuSubSpanBytes <= prevCpuSubBytes &&
                curFullPageHash == prevFullHash) {
                finalizeCleanPage();
                advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                ++hashSkippedPages;
                continue;
            }
            // Hash and zero-probe ONLY CPU-owned sub-spans so bytes inside GPU-written sub-ranges
            // never trigger spurious uploads or clobber untracked GPU writes.
            curHash = HashAndProbeCpuSubSpans(
                tls.pageBuf.data(), pageOff, pageLen, tls.cpuSubSpans, hasNonZero);
            if (ps.uploaded == 0u && !hasNonZero) {
                ps.uploaded = 1u;
                ps.SetPartialHash(true);
                ps.subSpanDigest = curSubSpanDigest;
                ps.hash = curHash;
                try {
                    state->partialMeta[p] = PartialPageMeta{curFullPageHash, curCpuSubSpanBytes};
                } catch (...) {
                }
                finalizeCleanPage();
                advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                ++zeroSkippedPages;
                continue;
            }
            if (ps.uploaded == 1u && ps.PartialHash() &&
                ps.subSpanDigest == curSubSpanDigest && ps.hash == curHash) {
                try {
                    state->partialMeta[p] = PartialPageMeta{curFullPageHash, curCpuSubSpanBytes};
                } catch (...) {
                }
                finalizeCleanPage();
                advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                ++hashSkippedPages;
                continue;
            }
        }

        try {
            if (!partialGpuOverlap) {
                if (pageShift == kLargePageShift && wwUploadSubMask != 0xFFFFu && wwUploadSubMask != 0u) {
                    const size_t totalSubs = static_cast<size_t>((pageLen + 4095ull) >> kSmallPageShift);
                    UINT64 pieceUploadedBytes = 0ull;
                    for (size_t s = 0u; s < totalSubs && s < 16u; ++s) {
                        if ((wwUploadSubMask & (1u << s)) == 0u) {
                            continue;
                        }
                        const UINT64 subRelOff = static_cast<UINT64>(s) << kSmallPageShift;
                        if (subRelOff >= pageLen) {
                            break;
                        }
                        const UINT64 subOff = pageOff + subRelOff;
                        const UINT64 subLen = (std::min)(UINT64{4096ull}, pageLen - subRelOff);
                        if (subLen == 0ull ||
                            subRelOff > tls.pageBuf.size() ||
                            subLen > tls.pageBuf.size() - subRelOff) {
                            continue;
                        }
                        const size_t payloadOffset = tls.dirtyPayload.size();
                        tls.dirtyPayload.insert(
                            tls.dirtyPayload.end(),
                            tls.pageBuf.data() + static_cast<size_t>(subRelOff),
                            tls.pageBuf.data() + static_cast<size_t>(subRelOff + subLen));
                        if (!tls.dirtySlices.empty() &&
                            tls.dirtySlices.back().dstOffset + tls.dirtySlices.back().bytes == subOff &&
                            tls.dirtySlices.back().payloadOffset + tls.dirtySlices.back().bytes == payloadOffset) {
                            tls.dirtySlices.back().bytes += subLen;
                        } else {
                            tls.dirtySlices.push_back(DirtySlice{subOff, payloadOffset, subLen});
                        }
                        pieceUploadedBytes += subLen;
                    }
                    if (pieceUploadedBytes > 0ull && pieceUploadedBytes < pageLen) {
                        ++subPieceDiffUploadCount;
                        subPieceSavedByteCount += (pageLen - pieceUploadedBytes);
                    }
                } else {
                    const size_t payloadOffset = tls.dirtyPayload.size();
                    tls.dirtyPayload.insert(
                        tls.dirtyPayload.end(),
                        tls.pageBuf.data(),
                        tls.pageBuf.data() + static_cast<size_t>(pageLen));
                    if (!tls.dirtySlices.empty() &&
                        tls.dirtySlices.back().dstOffset + tls.dirtySlices.back().bytes == pageOff &&
                        tls.dirtySlices.back().payloadOffset + tls.dirtySlices.back().bytes == payloadOffset) {
                        tls.dirtySlices.back().bytes += pageLen;
                    } else {
                        tls.dirtySlices.push_back(DirtySlice{pageOff, payloadOffset, pageLen});
                    }
                }
                if (promoteHotSubPages) {
                    HotSubPagePromotion promo{};
                    promo.pageIndex = p;
                    const size_t totalSubs = static_cast<size_t>((pageLen + 4095ull) >> kSmallPageShift);
                    for (size_t s = 0u; s < totalSubs && s < 16u; ++s) {
                        const UINT64 subRelOff = static_cast<UINT64>(s) << kSmallPageShift;
                        const UINT64 subLen = (std::min)(UINT64{4096ull}, pageLen - subRelOff);
                        bool subNz = false;
                        promo.subHashes[s] = HashAndProbePage(
                            tls.pageBuf.data() + static_cast<size_t>(subRelOff),
                            static_cast<size_t>(subLen), subNz);
                    }
                    tls.hotSubPagePromotions.push_back(promo);
                }
                if (recordPiece16k) {
                    tls.piece16kCommits.push_back(Piece16kCommitRecord{p, curPiece16kHashes});
                }
            } else {
                for (const auto& sub : tls.cpuSubSpans) {
                    const UINT64 subOff = sub.first;
                    const UINT64 subLen = sub.second;
                    if (subLen == 0ull || subOff < pageOff || (subOff - pageOff) + subLen > pageLen) {
                        continue;
                    }
                    const size_t relOff = static_cast<size_t>(subOff - pageOff);
                    const size_t payloadOffset = tls.dirtyPayload.size();
                    tls.dirtyPayload.insert(
                        tls.dirtyPayload.end(),
                        tls.pageBuf.data() + relOff,
                        tls.pageBuf.data() + relOff + static_cast<size_t>(subLen));
                    if (!tls.dirtySlices.empty() &&
                        tls.dirtySlices.back().dstOffset + tls.dirtySlices.back().bytes == subOff &&
                        tls.dirtySlices.back().payloadOffset + tls.dirtySlices.back().bytes == payloadOffset) {
                        tls.dirtySlices.back().bytes += subLen;
                    } else {
                        tls.dirtySlices.push_back(DirtySlice{subOff, payloadOffset, subLen});
                    }
                }
            }
            const UINT64 commitDsEpoch = (inStreamingPool && !spanNeedsPerPageStreamDsQuery &&
                                          curDsGlobalSeq > pageDsEpoch)
                ? curDsGlobalSeq
                : pageDsEpoch;
            const UINT64 commitRemapEpoch = (inStreamingPool && !spanNeedsPerPageStreamRemapQuery &&
                                             curPoolRemapEpoch > pageRemapEpoch)
                ? curPoolRemapEpoch
                : pageRemapEpoch;
            tls.pageCommits.push_back(PageCommitRecord{
                p,
                curHash,
                curSubSpanDigest,
                curFullPageHash,
                curCpuSubSpanBytes,
                pageObservedWwEpoch,
                pageWwValid ? uint8_t{1u} : uint8_t{0u},
                commitDsEpoch,
                pageRoArmedEpoch,
                pageRoPrimary,
                pagePfnSlot,
                pageRoArmed ? uint8_t{1u} : uint8_t{0u},
                static_cast<uint8_t>(pageKind),
                curPartialHash,
                curHasFullPageHash,
                0u, // subPageOnly
                curClearSubPageHashes,
                curWasMutated,
                observedRoFaultEpoch,
                commitRemapEpoch});
        } catch (...) {
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
    }

    if (wwSkippedPages != 0ull) {
        g_stats.writeWatchSkips.fetch_add(wwSkippedPages, std::memory_order_relaxed);
    }
    if (gpuSkippedPages != 0ull) {
        g_stats.gpuWrittenSkips.fetch_add(gpuSkippedPages, std::memory_order_relaxed);
    }
    if (zeroSkippedPages != 0ull) {
        g_stats.zeroPageSkips.fetch_add(zeroSkippedPages, std::memory_order_relaxed);
    }
    if (hashSkippedPages != 0ull) {
        g_stats.hashSkips.fetch_add(hashSkippedPages, std::memory_order_relaxed);
    }
    if (gpuOnlySkippedPages != 0ull) {
        g_stats.gpuOnlySkips.fetch_add(gpuOnlySkippedPages, std::memory_order_relaxed);
    }
    if (roGuardCleanSkippedPages != 0ull) {
        g_stats.roGuardCleanSkips.fetch_add(roGuardCleanSkippedPages, std::memory_order_relaxed);
    }
    if (cardPeriodicSkippedPages != 0ull) {
        g_stats.cardPeriodicSkips.fetch_add(cardPeriodicSkippedPages, std::memory_order_relaxed);
    }
    if (autoGpuOnlyPromotedPages != 0ull) {
        g_stats.autoGpuOnlyPromotions.fetch_add(autoGpuOnlyPromotedPages, std::memory_order_relaxed);
    }
    if (subPieceDiffUploadCount != 0ull) {
        g_stats.subPieceDiffUploads.fetch_add(subPieceDiffUploadCount, std::memory_order_relaxed);
        g_stats.subPieceSavedBytes.fetch_add(subPieceSavedByteCount, std::memory_order_relaxed);
    }

    const auto recordListMemo = [&](bool eventProtectedSpan) noexcept {
        const bool usesRoGuard = rangeAnyRoArmed || (roGuardCleanSkippedPages > 0ull);
        if (outUsedRoGuard) {
            *outUsedRoGuard = usesRoGuard;
        }
        if (!ctx.forceRescan && ctx.listKey != nullptr) {
            if (auto* memo = tls.EnsureMemo()) {
                memo->Record(ctx.listKey, ctx.listGeneration, nativeBuffer, titleBaseAddr,
                            offsetBytes, rangeBytes, curResetEpoch, curForgetEpoch,
                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, curXmemMapGen,
                            curRoFaultSeq,
                            inStreamingPool, usesRoGuard, eventProtectedSpan);
            }
        }
    };

    if (tls.dirtySlices.empty()) {
        if (inStreamingPool && firstPage == 0u && lastPage + 1u == state->pages.size()) {
            state->streamingPoolRemapEpoch = curPoolRemapEpoch;
        }
        const bool isFullyEventProtected =
            allEventProtected && !ctx.forceRescan && (!inStreamingPool || curXmemMapGen != 0ull) &&
            (cleanSpanGpuOnlyPages + cleanSpanRoCleanPages + cleanSpanGpuWrittenPages + cleanSpanUnmappedPages ==
             pageCount);
        bool isFrameCleanQuiescent = false;
        if (!isFullyEventProtected && !ctx.forceRescan && ctx.frameKey != 0ull &&
            (!inStreamingPool || curXmemMapGen != 0ull)) {
            isFrameCleanQuiescent = true;
            for (size_t p = firstPage; p <= lastPage; ++p) {
                const auto& ps = state->pages[p];
                if (ps.uploaded == 0u || ps.WasMutated()) {
                    isFrameCleanQuiescent = false;
                    break;
                }
            }
        }
        if (isFullyEventProtected || isFrameCleanQuiescent) {
            ensureSpanCanon();
            size_t slotIdx = BufferState::kCleanSpanSlots;
            for (size_t i = 0u; i < BufferState::kCleanSpanSlots; ++i) {
                const auto& existing = state->cleanSpans[i];
                if (existing.valid == 0u ||
                    (existing.firstPage == firstPage && existing.lastPage == lastPage)) {
                    slotIdx = i;
                    break;
                }
            }
            if (slotIdx == BufferState::kCleanSpanSlots) {
                slotIdx = static_cast<size_t>(state->nextCleanSpanVictim++ & (BufferState::kCleanSpanSlots - 1u));
            }
            const uint32_t csWwMask = isFullyEventProtected ? 0u : spanWwStripeMask;
            const UINT64 csWwSum = (csWwMask != 0u && curWwJournal != nullptr)
                ? curWwJournal->StripeDirtyEpochSum(csWwMask)
                : 0ull;
            state->cleanSpans[slotIdx] = BufferState::CleanSpanEntry{
                firstPage,
                lastPage,
                spanCanonFirst,
                spanCanonLast,
                inStreamingPool ? curDsGlobalSeq : curDsNonStreamSeq,
                curDsGlobalSeq,
                curPoolRemapEpoch,
                curXmemMapGen,
                curRoFaultSeq,
                curForgetEpoch,
                isFullyEventProtected ? 0ull : ctx.frameKey,
                csWwSum,
                csWwMask,
                cleanSpanGpuOnlyPages,
                cleanSpanRoCleanPages,
                cleanSpanGpuWrittenPages,
                cleanSpanUnmappedPages,
                uint8_t{1u},
                inStreamingPool ? uint8_t{1u} : uint8_t{0u},
                (rangeAnyRoArmed || cleanSpanRoCleanPages > 0u) ? uint8_t{1u} : uint8_t{0u},
                (cleanSpanGpuOnlyPages > 0u) ? uint8_t{1u} : uint8_t{0u},
                isFullyEventProtected ? uint8_t{1u} : uint8_t{0u}};
        }
        recordListMemo(isFullyEventProtected);
        if (gpuSkippedPages == pageCount) {
            result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
        } else {
            result.status = UmaBufferRefreshStatus::UpToDate;
        }
        return result;
    }

    auto commitSyncedPages = [&]() noexcept {
        state->InvalidateCleanSpans();
        for (const auto& c : tls.pageCommits) {
            if (c.pageIndex >= state->pages.size()) {
                continue;
            }
            auto& ps = state->pages[c.pageIndex];
            if (c.subPageOnly == 0u) {
                ps.uploaded = 1u;
                ps.hash = c.hash;
                ps.subSpanDigest = c.subSpanDigest;
                ps.SetPartialHash(c.partialHash != 0u);
                if (c.clearSubPageHashes != 0u && ps.HasSubPageHashes()) {
                    state->hotSubPageHashes.erase(c.pageIndex);
                    ps.SetHasSubPageHashes(false);
                }
                if (c.partialHash != 0u && ps.HasPiece16kHashes()) {
                    state->piece16kHashes.erase(c.pageIndex);
                    ps.SetHasPiece16kHashes(false);
                }
                if (c.partialHash != 0u && c.hasFullPageHash != 0u) {
                    try {
                        state->partialMeta[c.pageIndex] =
                            PartialPageMeta{c.fullPageHash, c.cpuSubSpanBytes};
                    } catch (...) {
                    }
                } else if (c.partialHash == 0u) {
                    state->partialMeta.erase(c.pageIndex);
                }
            }
            ps.cleanRounds = 0u;
            ps.periodicSkipRemain = 0u;
            ps.SetAutoGpuOnly(false);
            if (c.wasMutated != 0u) {
                ps.SetWasMutated(true);
            }
            ps.dsEpoch = c.dsEpoch;
            ps.streamKind = c.streamKind;
            if (c.remapEpoch > ps.remapEpoch) {
                ps.remapEpoch = c.remapEpoch;
            }
            if (c.wwTracked != 0u) {
                ps.wwEpoch = c.wwEpoch;
                ps.wwTracked = 1u;
            }
            if (c.roGuardArmed != 0u &&
                c.roGuardPrimaryPage != 0ull &&
                roGuard.IsPageStillClean(c.roGuardPrimaryPage, c.roGuardPfn, c.roGuardEpoch)) {
                ps.SetRoGuardTracked(true);
                ps.roGuardEpoch = c.roGuardEpoch;
                ps.roGuardPfn = c.roGuardPfn;
                state->anyRoArmed = true;
                rangeAnyRoArmed = true;
            } else {
                ps.SetRoGuardTracked(false);
                if (c.observedRoFaultEpoch != 0ull) {
                    ps.roGuardEpoch = c.observedRoFaultEpoch;
                }
                if (c.streamKind == static_cast<uint8_t>(pc_compat::StreamingPageKind::GpuOnly)) {
                    ps.roGuardPfn = c.roGuardPfn;
                }
            }
        }
        for (const auto& sc : tls.subPageCommits) {
            const auto it = state->hotSubPageHashes.find(sc.pageIndex);
            if (it != state->hotSubPageHashes.end() && sc.subIndex < 16u) {
                it->second[sc.subIndex] = sc.subHash;
            }
        }
        for (const auto& promo : tls.hotSubPagePromotions) {
            if (promo.pageIndex >= state->pages.size()) {
                continue;
            }
            if (state->hotSubPageHashes.size() < kMaxHotSubPageEntriesPerBuffer ||
                state->hotSubPageHashes.find(promo.pageIndex) != state->hotSubPageHashes.end()) {
                try {
                    state->hotSubPageHashes[promo.pageIndex] = promo.subHashes;
                    state->pages[promo.pageIndex].SetHasSubPageHashes(true);
                    if (state->pages[promo.pageIndex].HasPiece16kHashes()) {
                        state->piece16kHashes.erase(promo.pageIndex);
                        state->pages[promo.pageIndex].SetHasPiece16kHashes(false);
                    }
                } catch (...) {
                }
            }
        }
        for (const auto& pc16 : tls.piece16kCommits) {
            if (pc16.pageIndex >= state->pages.size()) {
                continue;
            }
            if (state->pages[pc16.pageIndex].HasSubPageHashes()) {
                continue;
            }
            if (state->piece16kHashes.size() < kMaxPiece16kEntriesPerBuffer ||
                state->piece16kHashes.find(pc16.pageIndex) != state->piece16kHashes.end()) {
                try {
                    state->piece16kHashes[pc16.pageIndex] = pc16.pieceHashes;
                    state->pages[pc16.pageIndex].SetHasPiece16kHashes(true);
                } catch (...) {
                }
            }
        }
    };

    const UINT64 totalDirtyBytes = static_cast<UINT64>(tls.dirtyPayload.size());

    if (state->isCpuWritableHeap) {
        void* mapped = nullptr;
        constexpr D3D12_RANGE kNoRead{0u, 0u};
        if (FAILED(nativeBuffer->Map(0u, &kNoRead, &mapped)) || !mapped) {
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
        auto* const dstBytes = static_cast<std::byte*>(mapped);
        UINT64 minOff = UINT64_MAX;
        UINT64 maxEnd = 0ull;
        for (const auto& s : tls.dirtySlices) {
            if (s.bytes == 0ull ||
                s.dstOffset > state->bufferWidth ||
                s.bytes > state->bufferWidth - s.dstOffset ||
                s.payloadOffset > tls.dirtyPayload.size() ||
                s.bytes > tls.dirtyPayload.size() - s.payloadOffset) {
                continue;
            }
            std::memcpy(dstBytes + s.dstOffset, tls.dirtyPayload.data() + s.payloadOffset,
                        static_cast<size_t>(s.bytes));
            minOff = (std::min)(minOff, s.dstOffset);
            maxEnd = (std::max)(maxEnd, s.dstOffset + s.bytes);
        }
        const D3D12_RANGE writtenRange{
            static_cast<SIZE_T>(minOff <= maxEnd ? minOff : 0ull),
            static_cast<SIZE_T>(minOff <= maxEnd ? maxEnd : 0ull)};
        nativeBuffer->Unmap(0u, &writtenRange);

        commitSyncedPages();
        if (inStreamingPool && firstPage == 0u && lastPage + 1u == state->pages.size()) {
            state->streamingPoolRemapEpoch = curPoolRemapEpoch;
        }
        recordListMemo(false);

        g_stats.uploadHeapSyncs.fetch_add(1ull, std::memory_order_relaxed);
        g_stats.uploadHeapBytes.fetch_add(totalDirtyBytes, std::memory_order_relaxed);

        result.status = UmaBufferRefreshStatus::SyncedUploadHeap;
        result.syncedBytes = totalDirtyBytes;
        result.dirtySliceCount = static_cast<UINT32>(tls.dirtySlices.size());
        result.recordedGpuCopy = false;
        return result;
    }

    // DEFAULT heap: stage coalesced dirty slices into a thread-local upload block and emit
    // Restore the state expected by the rest of the recording after the upload.
    ID3D12Device* device = ctx.device;
    ComPtr<ID3D12Device> deviceHold;
    if (!device) {
        if (FAILED(nativeBuffer->GetDevice(IID_PPV_ARGS(deviceHold.GetAddressOf()))) || !deviceHold) {
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
        device = deviceHold.Get();
    }

    ComPtr<ID3D12Resource> stagingRes;
    std::byte* stagingPtr = nullptr;
    UINT64 stagingOffset = 0ull;
    bool needsUnmap = false;
    if (!tls.staging.Allocate(*device, totalDirtyBytes, stagingRes, stagingPtr, stagingOffset, needsUnmap) ||
        !stagingRes || !stagingPtr || totalDirtyBytes > tls.dirtyPayload.size()) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }
    std::memcpy(stagingPtr, tls.dirtyPayload.data(), static_cast<size_t>(totalDirtyBytes));
    if (needsUnmap) {
        const D3D12_RANGE written{0u, static_cast<SIZE_T>(totalDirtyBytes)};
        stagingRes->Unmap(0u, &written);
    }

    if (!RetainTransferResourceUnique(*ctx.transferResources, nativeBuffer) ||
        !RetainTransferResourceUnique(*ctx.transferResources, stagingRes.Get())) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }

    const bool copyQueueImplicitCommon = (ctx.cmdList->GetType() == D3D12_COMMAND_LIST_TYPE_COPY);
    const auto previousState = ctx.computeRecording
        ? ctx.computeRecording->UmaPoolStateBeforeCopy(nativeBuffer)
        : D3D12_RESOURCE_STATE_COMMON;
    const bool needsTransition = !copyQueueImplicitCommon && previousState != D3D12_RESOURCE_STATE_COPY_DEST;
    if (needsTransition) {
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource = nativeBuffer;
        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy.Transition.StateBefore = previousState;
        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        ctx.cmdList->ResourceBarrier(1u, &toCopy);
    }

    for (const auto& s : tls.dirtySlices) {
        ctx.cmdList->CopyBufferRegion(
            nativeBuffer, s.dstOffset,
            stagingRes.Get(), stagingOffset + static_cast<UINT64>(s.payloadOffset),
            s.bytes);
    }
    if (ctx.onGpuBufferCopy && ctx.listKey) {
        ctx.onGpuBufferCopy(ctx.listKey, nativeBuffer);
    }

    if (needsTransition) {
        D3D12_RESOURCE_BARRIER restore{};
        restore.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        restore.Transition = {nativeBuffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_COPY_DEST, previousState};
        ctx.cmdList->ResourceBarrier(1u, &restore);
    }

    commitSyncedPages();
    if (inStreamingPool && firstPage == 0u && lastPage + 1u == state->pages.size()) {
        state->streamingPoolRemapEpoch = curPoolRemapEpoch;
    }
    recordListMemo(false);

    g_stats.defaultHeapSyncs.fetch_add(1ull, std::memory_order_relaxed);
    g_stats.defaultHeapBytes.fetch_add(totalDirtyBytes, std::memory_order_relaxed);

    if (ctx.outRecordedGpuCopy) {
        *ctx.outRecordedGpuCopy = true;
    }
    result.status = UmaBufferRefreshStatus::SyncedDefaultHeap;
    result.syncedBytes = totalDirtyBytes;
    result.dirtySliceCount = static_cast<UINT32>(tls.dirtySlices.size());
    result.recordedGpuCopy = true;
    return result;
}

} // namespace

UmaBufferRefreshResult RefreshUmaBufferRange(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes) noexcept
{
    return RefreshUmaBufferRangeInternal(
        ctx, nativeBuffer, titleBaseAddr, backingBytes, offsetBytes, rangeBytes, nullptr, nullptr);
}

UmaBufferRefreshResult RefreshRegisteredUmaBufferAtVa(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleVa,
    UINT64 requestedBytes) noexcept
{
    UmaBufferRefreshResult result{};
    if (!UmaBufferRefreshEnabled()) {
        result.status = UmaBufferRefreshStatus::Disabled;
        return result;
    }
    EnsureDirectStorageNotifyConnected();
    if (!nativeBuffer || !ctx.resourceRegistry || titleVa < 0x10000ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (ctx.isInPlace) {
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
    if (!ctx.resourceRegistry->TryPeekByNativeMetadata(nativeBuffer, spanMeta) ||
        spanMeta.baseAddress == 0ull || spanMeta.backingBytes == 0ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (titleVa < spanMeta.baseAddress || titleVa >= spanMeta.baseAddress + spanMeta.backingBytes) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    const UINT64 offset = titleVa - spanMeta.baseAddress;
    const UINT64 avail = spanMeta.backingBytes - offset;
    UINT64 bytes = 0ull;
    if (requestedBytes != 0ull) {
        bytes = (std::min)(requestedBytes, avail);
    } else {
        const UINT64 cap = UmaBufferRefreshRootSrvCapBytes();
        const UINT64 stripe = (std::min)(
            kUnsizedRootStripeBytes,
            (std::max)(kTitlePageBytes, cap / 2ull));
        const UINT64 maxStripedWindow = (stripe <= UINT64_MAX / 2ull) ? (stripe * 2ull) : cap;
        if ((offset == 0ull && avail <= cap) || avail <= maxStripedWindow) {
            bytes = avail;
        } else {
            // Quantize the right edge to 1 MiB stripes (1..2 MiB window) for sub-allocations and
            // giant pools so sliding offsets reuse already-synced pages without sweeping 8..16 MiB
            // of unrelated dynamic sub-buffers or crossing WriteWatch reservation boundaries.
            const UINT64 stripeIdx = offset / stripe;
            const UINT64 quantizedEnd = (stripeIdx <= (UINT64_MAX / stripe) - 2ull)
                ? (std::min)(spanMeta.backingBytes, (stripeIdx + 2ull) * stripe)
                : spanMeta.backingBytes;
            const UINT64 quantizedSpan = (quantizedEnd > offset) ? (quantizedEnd - offset) : avail;
            bytes = (std::min)(quantizedSpan, cap);
        }
    }
    return RefreshUmaBufferRange(ctx, nativeBuffer, spanMeta.baseAddress, spanMeta.backingBytes, offset, bytes);
}

UINT RefreshTranslatedTableUmaBuffers(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount) noexcept
{
    if (!UmaBufferRefreshEnabled() || !descriptors || !ctx.resourceRegistry ||
        !descriptors->CpuCopyMirrorEnabled() || titleHandle < 0x10000ull || tableCount == 0u) {
        return 0u;
    }
    EnsureDirectStorageNotifyConnected();
    g_stats.tableScans.fetch_add(1ull, std::memory_order_relaxed);

    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const UINT scanLimit = (tableCount > kGlobalBindlessTableThreshold)
        ? kGlobalBindlessFallbackScanSlots
        : (std::min)(tableCount, kMaxTableScanSlots);
    auto& tls = GetTlsScratch();
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
    UINT slotStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
    if (ctx.device) {
        if (tls.cachedDescIncDevice != ctx.device || tls.cachedDescIncStride == 0u) {
            const UINT nativeInc = ctx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            tls.cachedDescIncDevice = ctx.device;
            tls.cachedDescIncStride = (nativeInc > slotStride && nativeInc <= 256u) ? nativeInc : slotStride;
        }
        slotStride = tls.cachedDescIncStride;
    }

    UINT copiedCount = 0u;
    if (slotStride == sizeof(Bridge::CpuMirrorToken)) {
        if (CopyTableTokensSeh(tls.tableTokens.data(), srcBase,
                               static_cast<SIZE_T>(scanLimit) * sizeof(Bridge::CpuMirrorToken))) {
            copiedCount = scanLimit;
        } else {
            for (UINT i = 0u; i < scanLimit; ++i) {
                if (!CopyTableTokensSeh(&tls.tableTokens[i],
                                        srcBase + static_cast<SIZE_T>(i) * sizeof(Bridge::CpuMirrorToken),
                                        sizeof(Bridge::CpuMirrorToken))) {
                    break;
                }
                ++copiedCount;
            }
        }
    } else {
        for (UINT i = 0u; i < scanLimit; ++i) {
            if (!CopyTableTokensSeh(&tls.tableTokens[i],
                                    srcBase + static_cast<SIZE_T>(i) * static_cast<SIZE_T>(slotStride),
                                    sizeof(Bridge::CpuMirrorToken))) {
                break;
            }
            ++copiedCount;
        }
    }
    if (copiedCount == 0u) {
        return 0u;
    }

    bool stableTokens = copiedCount == scanLimit;
    UINT64 tokenDigestLo = 0xCBF29CE484222325ull ^ static_cast<UINT64>(copiedCount);
    UINT64 tokenDigestHi = 0x9E3779B97F4A7C15ull ^ (static_cast<UINT64>(scanLimit) << 16u);
    UINT srvTokenCount = 0u;
    for (UINT i = 0u; i < copiedCount; ++i) {
        const auto& token = tls.tableTokens[i];
        if (token.magic != Bridge::kCpuMirrorTokenMagic) {
            continue;
        }
        const uint8_t kind = static_cast<uint8_t>(token.kindAndGen & 0xFu);
        if (kind != Bridge::kCpuMirrorKindSrv && kind != Bridge::kCpuMirrorKindLazySrv) {
            continue;
        }
        stableTokens = stableTokens && kind == Bridge::kCpuMirrorKindSrv;
        tls.tableSrvIndices[srvTokenCount++] = static_cast<uint16_t>(i);
        const UINT64 w0 = (static_cast<UINT64>(i) << 32u) | static_cast<UINT64>(token.kindAndGen);
        const UINT64 w1 = (static_cast<UINT64>(token.view.recordId) << 32u) | static_cast<UINT64>(token.view.encodedStride);
        tokenDigestLo = (tokenDigestLo ^ w0) * 0x100000001B3ull;
        tokenDigestLo = (tokenDigestLo ^ w1) * 0x100000001B3ull;
        tokenDigestLo = (tokenDigestLo ^ token.view.contentHash) * 0x100000001B3ull;
        tokenDigestLo = (tokenDigestLo ^ token.view.reserved) * 0x100000001B3ull;
        tokenDigestHi = (tokenDigestHi ^ (w1 + 0x9E3779B97F4A7C15ull)) * 0xBF58476D1CE4E5B9ull;
        tokenDigestHi = (tokenDigestHi ^ (token.view.contentHash ^ (w0 >> 17u))) * 0x94D049BB133111EBull;
    }
    if (srvTokenCount == 0u) {
        return 0u;
    }
    tokenDigestLo ^= tokenDigestLo >> 33u;
    tokenDigestLo *= 0xFF51AFD7ED558CCDull;
    tokenDigestLo ^= tokenDigestLo >> 33u;
    tokenDigestHi ^= tokenDigestHi >> 31u;
    tokenDigestHi *= 0xC4CEB9FE1A85EC53ull;
    tokenDigestHi ^= tokenDigestHi >> 31u;

    const UINT64 curEpoch = g_resetEpoch.load(std::memory_order_acquire);
    const UINT64 curForgetEpoch = g_forgetEpoch.load(std::memory_order_acquire);
    auto& dsTracker = GetDirectStorageDirtyTracker();
    auto& remapTracker = GetStreamingRemapTracker();
    const UINT64 curDsGlobalSeq = dsTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curDsNonStreamSeq = dsTracker.nonStreamingSeq.load(std::memory_order_acquire);
    const UINT64 curPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    const UINT64 curRoFaultSeq = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().FaultCount();
    const pc_compat::ScarlettWriteWatchJournal* const wwJournal =
        ctx.writeWatchJournal ? ctx.writeWatchJournal : &pc_compat::ScarlettWriteWatchJournal::SharedInstance();
    size_t tableMemoSet = 0u;
    ThreadLocalScratch::TableMemoStorage* const tableMemoStore =
        (stableTokens && !ctx.forceRescan && ctx.listKey != nullptr) ? tls.EnsureTableMemo() : nullptr;
    const UINT64 tableXmemMapGen = tableMemoStore != nullptr ? QueryXMemMappingGenerationFast() : 0ull;
    if (tableMemoStore != nullptr) {
        uint64_t th = tokenDigestLo ^ tokenDigestHi;
        th ^= th >> 33u;
        th *= 0xFF51AFD7ED558CCDull;
        th ^= th >> 33u;
        tableMemoSet = static_cast<size_t>(th) & (ThreadLocalScratch::kTableMemoSets - 1u);
        const size_t base = tableMemoSet * ThreadLocalScratch::kTableMemoWays;
        for (size_t w = 0u; w < ThreadLocalScratch::kTableMemoWays; ++w) {
            auto& tm = tableMemoStore->entries[base + w];
            const UINT64 expectedDsSeq = (tm.anyStreaming != 0u)
                ? curDsGlobalSeq
                : curDsNonStreamSeq;
            const bool sameListMatch =
                (tm.listKey == ctx.listKey && tm.listGeneration == ctx.listGeneration);
            if (tm.resetEpoch == curEpoch &&
                tm.forgetEpoch == curForgetEpoch &&
                sameListMatch &&
                (tm.anyStreaming == 0u ||
                 (tableXmemMapGen != 0ull && tm.xmemMapGen == tableXmemMapGen)) &&
                (tm.wwStripeMask == 0u ||
                 (tm.wwJournal == wwJournal &&
                  wwJournal->StripeDirtyEpochSum(tm.wwStripeMask) == tm.wwStripeEpochSum)) &&
                tm.srvTokenCount == srvTokenCount &&
                tm.tokenDigestLo == tokenDigestLo &&
                tm.tokenDigestHi == tokenDigestHi &&
                (tm.anyRoGuard == 0u || tm.roFaultSeq == curRoFaultSeq)) {
                const bool dsChanged = (tm.dsSeq != expectedDsSeq);
                const bool remapChanged = (tm.anyStreaming != 0u && tm.poolRemapEpoch != curPoolRemapEpoch);
                if (dsChanged || remapChanged) {
                    if (tm.trackedRangeOverflow != 0u) {
                        continue;
                    }
                    bool overlaps = false;
                    for (uint8_t ri = 0u; ri < tm.trackedRangeCount; ++ri) {
                        const auto& pr = tm.trackedRanges[ri];
                        if (dsChanged) {
                            const bool dsOverlap = (tm.anyStreaming != 0u)
                                ? dsTracker.HasRangeOverlapSince(tm.dsSeq, expectedDsSeq, pr.firstPage, pr.lastPage)
                                : dsTracker.HasNonStreamingRangeOverlapSince(
                                      tm.dsSeq, expectedDsSeq, tm.dsGlobalSeq, pr.firstPage, pr.lastPage);
                            if (dsOverlap) {
                                overlaps = true;
                                break;
                            }
                        }
                        if (remapChanged &&
                            remapTracker.HasRangeOverlapSince(tm.poolRemapEpoch, curPoolRemapEpoch, pr.firstPage, pr.lastPage)) {
                            overlaps = true;
                            break;
                        }
                    }
                    if (overlaps) {
                        continue;
                    }
                    tm.dsSeq = expectedDsSeq;
                    tm.dsGlobalSeq = curDsGlobalSeq;
                    if (remapChanged) {
                        tm.poolRemapEpoch = curPoolRemapEpoch;
                    }
                }
                g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
                return 0u;
            }
        }
    }

    struct TableScratchGuard {
        ThreadLocalScratch& s;
        ~TableScratchGuard() noexcept
        {
            s.tableHeldResources.clear();
            s.tableSpans.clear();
        }
    } scratchGuard{tls};

    tls.tableHeldResources.clear();
    tls.tableSpans.clear();
    const uint32_t mapGen = tls.NextFastResMapGen();
    bool needsSpanSort = false;
    UINT64 localTableBufSrvs = 0ull;
    bool memoizable = true;
    std::array<uint16_t, kMaxTableScanSlots> inspectedSrvIndices{};

    try {
        auto accumulateSpan = [&](ThreadLocalScratch::FastResAccumSlot* slot,
                                  ID3D12Resource* resPtr,
                                  UINT64 baseAddr,
                                  UINT64 backingBytesVal,
                                  UINT64 widthVal,
                                  UINT64 byteOffset,
                                  UINT64 byteEnd) {
            if (slot != nullptr) {
                if (slot->spanCount > 0u) {
                    auto& lastSpan = tls.tableSpans[slot->lastSpanIdx];
                    if (byteOffset >= lastSpan.begin && byteEnd <= lastSpan.end) {
                        return;
                    }
                    if (byteOffset <= lastSpan.end && byteEnd >= lastSpan.begin) {
                        lastSpan.begin = (std::min)(lastSpan.begin, byteOffset);
                        lastSpan.end = (std::max)(lastSpan.end, byteEnd);
                        if (lastSpan.begin == 0ull && lastSpan.end >= widthVal) {
                            slot->coversFullBuffer = 1u;
                        }
                        return;
                    }
                    if (slot->firstSpanIdx != slot->lastSpanIdx) {
                        auto& firstSpan = tls.tableSpans[slot->firstSpanIdx];
                        if (byteOffset >= firstSpan.begin && byteEnd <= firstSpan.end) {
                            return;
                        }
                        if (byteOffset <= firstSpan.end && byteEnd >= firstSpan.begin) {
                            firstSpan.begin = (std::min)(firstSpan.begin, byteOffset);
                            firstSpan.end = (std::max)(firstSpan.end, byteEnd);
                            if (firstSpan.begin == 0ull && firstSpan.end >= widthVal) {
                                slot->coversFullBuffer = 1u;
                            }
                            return;
                        }
                    }
                }
                const uint32_t newIdx = static_cast<uint32_t>(tls.tableSpans.size());
                tls.tableSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
                    resPtr, baseAddr, backingBytesVal, byteOffset, byteEnd});
                if (slot->spanCount == 0u) {
                    slot->firstSpanIdx = newIdx;
                } else {
                    needsSpanSort = true;
                }
                slot->lastSpanIdx = newIdx;
                ++slot->spanCount;
                if (byteOffset == 0ull && byteEnd >= widthVal) {
                    slot->coversFullBuffer = 1u;
                }
                return;
            }
            tls.tableSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
                resPtr, baseAddr, backingBytesVal, byteOffset, byteEnd});
            needsSpanSort = true;
        };

        for (UINT si = 0u; si < srvTokenCount; ++si) {
            const auto& token = tls.tableTokens[tls.tableSrvIndices[si]];
            // Stable SRVs resolve by record ID and generation. Lazy tokens can
            // acquire backing during recording and must still be inspected.
            if ((token.kindAndGen & 0xFu) == Bridge::kCpuMirrorKindSrv) {
                const size_t bucket = token.view.recordId % inspectedSrvIndices.size();
                const uint16_t previous = inspectedSrvIndices[bucket];
                if (previous != 0u) {
                    const auto& inspected = tls.tableTokens[previous - 1u];
                    if (inspected.view.recordId == token.view.recordId &&
                        inspected.kindAndGen == token.kindAndGen) {
                        continue;
                    }
                }
                inspectedSrvIndices[bucket] = static_cast<uint16_t>(tls.tableSrvIndices[si] + 1u);
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            ComPtr<ID3D12Resource> res;
            descriptors->InspectCpuMirrorBufferSrv(token, srvDesc, res);
            if (!res || srvDesc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
                continue;
            }
            ++localTableBufSrvs;

            if (ctx.isInPlace) {
                continue;
            }

            ID3D12Resource* const rawRes = res.Get();
            bool inserted = false;
            auto* slot = tls.FindOrInsertFastResSlot(rawRes, mapGen, inserted);
            UINT64 baseAddr = 0ull;
            UINT64 backingBytesVal = 0ull;
            UINT64 widthVal = 0ull;
            if (slot != nullptr) {
                if (inserted) {
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                    if (ctx.resourceRegistry->TryPeekByNativeMetadata(rawRes, spanMeta) &&
                        spanMeta.baseAddress != 0ull && spanMeta.backingBytes != 0ull) {
                        slot->baseAddress = spanMeta.baseAddress;
                        slot->backingBytes = spanMeta.backingBytes;
                        slot->width = (spanMeta.desc.Width > 0ull)
                            ? spanMeta.desc.Width
                            : spanMeta.backingBytes;
                        slot->valid = 1u;
                        tls.tableHeldResources.push_back(std::move(res));
                    }
                }
                if (slot->valid == 0u || slot->coversFullBuffer != 0u) {
                    continue;
                }
                baseAddr = slot->baseAddress;
                backingBytesVal = slot->backingBytes;
                widthVal = slot->width;
            } else {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                if (!ctx.resourceRegistry->TryPeekByNativeMetadata(rawRes, spanMeta) ||
                    spanMeta.baseAddress == 0ull || spanMeta.backingBytes == 0ull) {
                    continue;
                }
                baseAddr = spanMeta.baseAddress;
                backingBytesVal = spanMeta.backingBytes;
                widthVal = (spanMeta.desc.Width > 0ull) ? spanMeta.desc.Width : spanMeta.backingBytes;
                tls.tableHeldResources.push_back(std::move(res));
            }

            UINT64 byteOffset = 0ull;
            UINT64 byteLen = 0ull;
            if (!ComputeBufferSrvByteRange(srvDesc, widthVal, byteOffset, byteLen)) {
                continue;
            }
            const UINT64 byteEnd = (byteLen <= UINT64_MAX - byteOffset)
                ? (byteOffset + byteLen)
                : UINT64_MAX;
            accumulateSpan(slot, rawRes, baseAddr, backingBytesVal, widthVal, byteOffset, byteEnd);
        }
    } catch (...) {
        if (localTableBufSrvs != 0ull) {
            g_stats.tableBufferSrvsSeen.fetch_add(localTableBufSrvs, std::memory_order_relaxed);
        }
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        return 0u;
    }
    if (localTableBufSrvs != 0ull) {
        g_stats.tableBufferSrvsSeen.fetch_add(localTableBufSrvs, std::memory_order_relaxed);
    }

    UINT syncedCount = 0u;
    bool anyStreaming = false;
    bool anyRoGuard = false;
    uint32_t tableWwStripeMask = 0u;
    std::array<ThreadLocalScratch::PageRangePod, ThreadLocalScratch::TableMemoEntry::kMaxTrackedRanges> trackedRanges{};
    uint8_t trackedRangeCount = 0u;
    uint8_t trackedRangeOverflow = 0u;
    const size_t spanCount = tls.tableSpans.size();
    if (needsSpanSort && spanCount > 1u) {
        std::sort(tls.tableSpans.begin(), tls.tableSpans.end(),
                  [](const ThreadLocalScratch::CoalescedBufferSpan& a,
                     const ThreadLocalScratch::CoalescedBufferSpan& b) noexcept {
                      if (a.res != b.res) {
                          return a.res < b.res;
                      }
                      if (a.begin != b.begin) {
                          return a.begin < b.begin;
                      }
                      return a.end < b.end;
                  });
    }
    for (size_t idx = 0u; idx < spanCount; ) {
        ThreadLocalScratch::CoalescedBufferSpan merged = tls.tableSpans[idx++];
        while (idx < spanCount &&
               tls.tableSpans[idx].res == merged.res &&
               tls.tableSpans[idx].begin <= merged.end) {
            if (tls.tableSpans[idx].end > merged.end) {
                merged.end = tls.tableSpans[idx].end;
            }
            ++idx;
        }
        if (merged.end <= merged.begin) {
            continue;
        }
        if (tableMemoStore != nullptr && trackedRangeOverflow == 0u) {
            UINT64 cFirst = 0ull;
            UINT64 cLast = UINT64_MAX;
            const UINT64 spanVa = (merged.begin <= UINT64_MAX - merged.baseAddress)
                ? (merged.baseAddress + merged.begin)
                : UINT64_MAX;
            CanonicalizeTitleRangePages(spanVa, merged.end - merged.begin, cFirst, cLast);
            bool mergedIntoTracked = false;
            for (uint8_t ri = 0u; ri < trackedRangeCount; ++ri) {
                auto& pr = trackedRanges[ri];
                if (cFirst <= pr.lastPage && cLast >= pr.firstPage) {
                    pr.firstPage = (std::min)(pr.firstPage, cFirst);
                    pr.lastPage = (std::max)(pr.lastPage, cLast);
                    mergedIntoTracked = true;
                    break;
                }
            }
            if (!mergedIntoTracked) {
                if (trackedRangeCount < ThreadLocalScratch::TableMemoEntry::kMaxTrackedRanges) {
                    trackedRanges[trackedRangeCount++] = ThreadLocalScratch::PageRangePod{cFirst, cLast};
                } else {
                    trackedRangeOverflow = 1u;
                }
            }
        }
        bool spanStreaming = false;
        bool spanRoGuard = false;
        uint32_t spanWwMask = 0u;
        const UmaBufferRefreshResult r = RefreshUmaBufferRangeInternal(
            ctx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin,
            &spanStreaming, &spanRoGuard, &spanWwMask);
        anyStreaming = anyStreaming || spanStreaming;
        anyRoGuard = anyRoGuard || spanRoGuard;
        tableWwStripeMask |= spanWwMask;
        memoizable = memoizable &&
            (r.status == UmaBufferRefreshStatus::UpToDate || r.DidSync() ||
             r.status == UmaBufferRefreshStatus::SkippedGpuWritten);
        if (r.DidSync()) {
            ++syncedCount;
        }
    }

    if (tableMemoStore != nullptr && memoizable) {
        const size_t base = tableMemoSet * ThreadLocalScratch::kTableMemoWays;
        size_t targetWay = ThreadLocalScratch::kTableMemoWays;
        for (size_t w = 0u; w < ThreadLocalScratch::kTableMemoWays; ++w) {
            const auto& tm = tableMemoStore->entries[base + w];
            if (tm.resetEpoch != curEpoch || tm.forgetEpoch != curForgetEpoch ||
                (tm.srvTokenCount == srvTokenCount &&
                 tm.tokenDigestLo == tokenDigestLo &&
                 tm.tokenDigestHi == tokenDigestHi)) {
                targetWay = w;
                break;
            }
        }
        if (targetWay == ThreadLocalScratch::kTableMemoWays) {
            targetWay = static_cast<size_t>(
                tableMemoStore->victim[tableMemoSet]++ & (ThreadLocalScratch::kTableMemoWays - 1u));
        }
        const UINT64 tableWwSum = (tableWwStripeMask != 0u && wwJournal != nullptr)
            ? wwJournal->StripeDirtyEpochSum(tableWwStripeMask)
            : 0ull;
        tableMemoStore->entries[base + targetWay] = ThreadLocalScratch::TableMemoEntry{
            curEpoch,
            curForgetEpoch,
            ctx.listKey,
            ctx.listGeneration,
            tableWwSum,
            wwJournal,
            tableXmemMapGen,
            tableWwStripeMask,
            srvTokenCount,
            tokenDigestLo,
            tokenDigestHi,
            anyStreaming ? curDsGlobalSeq : curDsNonStreamSeq,
            curDsGlobalSeq,
            curPoolRemapEpoch,
            curRoFaultSeq,
            anyStreaming ? uint8_t{1u} : uint8_t{0u},
            anyRoGuard ? uint8_t{1u} : uint8_t{0u},
            trackedRangeCount,
            trackedRangeOverflow,
            trackedRanges};
    }

    return syncedCount;
}

UINT RefreshBindlessHeapUmaBuffers(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* visibleHeap,
    UINT64 frameKey) noexcept
{
    if (!UmaBufferRefreshEnabled() || !descriptors || !ctx.resourceRegistry ||
        !ctx.cmdList || !visibleHeap || ctx.isInPlace) {
        return 0u;
    }
    EnsureDirectStorageNotifyConnected();
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    auto& tls = GetTlsScratch();
    struct BindlessScratchGuard {
        ThreadLocalScratch& s;
        ~BindlessScratchGuard() noexcept
        {
            s.bindlessEntries.clear();
            s.tableSpans.clear();
        }
    } guard{tls};

    tls.bindlessEntries.clear();
    tls.tableSpans.clear();
    const UINT collected = descriptors->CollectDirectBufferSrvViewsForFrame(
        visibleHeap, frameKey, tls.bindlessEntries);
    if (collected == 0u) {
        return 0u;
    }
    g_stats.bindlessHeapScans.fetch_add(1ull, std::memory_order_relaxed);
    g_stats.bindlessBufferSrvsSeen.fetch_add(static_cast<UINT64>(collected), std::memory_order_relaxed);

    const uint32_t mapGen = tls.NextFastResMapGen();
    bool needsSpanSort = false;
    try {
        ID3D12Resource* prevRes = nullptr;
        UINT64 prevFirstElem = 0ull;
        UINT prevNumElems = 0u;
        UINT prevStride = 0u;
        DXGI_FORMAT prevFormat = DXGI_FORMAT_UNKNOWN;
        D3D12_BUFFER_SRV_FLAGS prevFlags = D3D12_BUFFER_SRV_FLAG_NONE;
        ThreadLocalScratch::FastResAccumSlot* prevSlot = nullptr;

        for (const auto& entry : tls.bindlessEntries) {
            ID3D12Resource* const res = entry.resource.Get();
            if (!res || entry.srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
                continue;
            }
            if (res == prevRes &&
                entry.srv.Buffer.FirstElement == prevFirstElem &&
                entry.srv.Buffer.NumElements == prevNumElems &&
                entry.srv.Buffer.StructureByteStride == prevStride &&
                entry.srv.Format == prevFormat &&
                entry.srv.Buffer.Flags == prevFlags) {
                continue;
            }

            if (pc_compat::GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(res)) {
                continue;
            }

            ThreadLocalScratch::FastResAccumSlot* slot = nullptr;
            if (res == prevRes && prevSlot != nullptr) {
                slot = prevSlot;
            } else {
                bool inserted = false;
                slot = tls.FindOrInsertFastResSlot(res, mapGen, inserted);
                if (slot != nullptr && inserted) {
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                    if (ctx.resourceRegistry->TryPeekByNativeMetadata(res, spanMeta) &&
                        spanMeta.baseAddress != 0ull && spanMeta.backingBytes != 0ull) {
                        slot->baseAddress = spanMeta.baseAddress;
                        slot->backingBytes = spanMeta.backingBytes;
                        slot->width = (spanMeta.desc.Width > 0ull)
                            ? spanMeta.desc.Width
                            : spanMeta.backingBytes;
                        slot->valid = 1u;
                    }
                }
            }

            prevRes = res;
            prevFirstElem = entry.srv.Buffer.FirstElement;
            prevNumElems = entry.srv.Buffer.NumElements;
            prevStride = entry.srv.Buffer.StructureByteStride;
            prevFormat = entry.srv.Format;
            prevFlags = entry.srv.Buffer.Flags;
            prevSlot = slot;

            UINT64 curBase = 0ull;
            UINT64 curBacking = 0ull;
            UINT64 curWidth = 0ull;
            if (slot != nullptr) {
                if (slot->valid == 0u || slot->coversFullBuffer != 0u) {
                    continue;
                }
                curBase = slot->baseAddress;
                curBacking = slot->backingBytes;
                curWidth = slot->width;
            } else {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
                if (!ctx.resourceRegistry->TryPeekByNativeMetadata(res, spanMeta) ||
                    spanMeta.baseAddress == 0ull || spanMeta.backingBytes == 0ull) {
                    continue;
                }
                curBase = spanMeta.baseAddress;
                curBacking = spanMeta.backingBytes;
                curWidth = (spanMeta.desc.Width > 0ull) ? spanMeta.desc.Width : spanMeta.backingBytes;
            }

            UINT64 byteOffset = 0ull;
            UINT64 byteLen = 0ull;
            if (!ComputeBufferSrvByteRange(entry.srv, curWidth, byteOffset, byteLen)) {
                continue;
            }
            const UINT64 byteEnd = (byteLen <= UINT64_MAX - byteOffset)
                ? (byteOffset + byteLen)
                : UINT64_MAX;
            if (slot != nullptr) {
                if (slot->spanCount > 0u) {
                    auto& lastSpan = tls.tableSpans[slot->lastSpanIdx];
                    if (byteOffset >= lastSpan.begin && byteEnd <= lastSpan.end) {
                        continue;
                    }
                    if (byteOffset <= lastSpan.end && byteEnd >= lastSpan.begin) {
                        lastSpan.begin = (std::min)(lastSpan.begin, byteOffset);
                        lastSpan.end = (std::max)(lastSpan.end, byteEnd);
                        if (lastSpan.begin == 0ull && lastSpan.end >= curWidth) {
                            slot->coversFullBuffer = 1u;
                        }
                        continue;
                    }
                    if (slot->firstSpanIdx != slot->lastSpanIdx) {
                        auto& firstSpan = tls.tableSpans[slot->firstSpanIdx];
                        if (byteOffset >= firstSpan.begin && byteEnd <= firstSpan.end) {
                            continue;
                        }
                        if (byteOffset <= firstSpan.end && byteEnd >= firstSpan.begin) {
                            firstSpan.begin = (std::min)(firstSpan.begin, byteOffset);
                            firstSpan.end = (std::max)(firstSpan.end, byteEnd);
                            if (firstSpan.begin == 0ull && firstSpan.end >= curWidth) {
                                slot->coversFullBuffer = 1u;
                            }
                            continue;
                        }
                    }
                }
                const uint32_t newIdx = static_cast<uint32_t>(tls.tableSpans.size());
                tls.tableSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
                    res, curBase, curBacking, byteOffset, byteEnd});
                if (slot->spanCount == 0u) {
                    slot->firstSpanIdx = newIdx;
                } else {
                    needsSpanSort = true;
                }
                slot->lastSpanIdx = newIdx;
                ++slot->spanCount;
                if (byteOffset == 0ull && byteEnd >= curWidth) {
                    slot->coversFullBuffer = 1u;
                }
                continue;
            }
            tls.tableSpans.push_back(ThreadLocalScratch::CoalescedBufferSpan{
                res, curBase, curBacking, byteOffset, byteEnd});
            needsSpanSort = true;
        }
    } catch (...) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        return 0u;
    }

    const size_t spanCount = tls.tableSpans.size();
    if (needsSpanSort && spanCount > 1u) {
        std::sort(tls.tableSpans.begin(), tls.tableSpans.end(),
                  [](const ThreadLocalScratch::CoalescedBufferSpan& a,
                     const ThreadLocalScratch::CoalescedBufferSpan& b) noexcept {
                      if (a.res != b.res) {
                          return a.res < b.res;
                      }
                      if (a.begin != b.begin) {
                          return a.begin < b.begin;
                      }
                      return a.end < b.end;
                  });
    }
    UINT syncedCount = 0u;
    for (size_t idx = 0u; idx < spanCount; ) {
        ThreadLocalScratch::CoalescedBufferSpan merged = tls.tableSpans[idx++];
        while (idx < spanCount &&
               tls.tableSpans[idx].res == merged.res &&
               tls.tableSpans[idx].begin <= merged.end) {
            if (tls.tableSpans[idx].end > merged.end) {
                merged.end = tls.tableSpans[idx].end;
            }
            ++idx;
        }
        if (merged.end <= merged.begin) {
            continue;
        }
        const UmaBufferRefreshResult r = RefreshUmaBufferRangeInternal(
            ctx, merged.res, merged.baseAddress, merged.backingBytes,
            merged.begin, merged.end - merged.begin, nullptr, nullptr);
        if (r.DidSync()) {
            ++syncedCount;
        }
    }
    return syncedCount;
}

void ForgetUmaRefreshedBuffer(ID3D12Resource* nativeBuffer) noexcept
{
    if (!nativeBuffer) {
        return;
    }
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    std::shared_ptr<BufferState> removed;
    AcquireSRWLockExclusive(&shard.lock);
    if (const auto it = shard.entries.find(nativeBuffer); it != shard.entries.end()) {
        removed = std::move(it->second);
        shard.entries.erase(it);
    }
    ReleaseSRWLockExclusive(&shard.lock);

    if (removed) {
        std::lock_guard<std::mutex> stateLock(removed->syncMutex);
        if (removed->anyRoArmed && removed->titleBaseAddr >= 0x10000ull && !removed->pages.empty()) {
            auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
            const UINT32 pageShift = removed->pageShift;
            UINT64 lastDisarmedPage = 0ull;
            for (size_t p = 0u; p < removed->pages.size(); ++p) {
                if (!removed->pages[p].RoGuardTracked()) {
                    continue;
                }
                const UINT64 titlePage =
                    (removed->titleBaseAddr + (static_cast<UINT64>(p) << pageShift)) &
                    ~(kTitlePageBytes - 1ull);
                if (titlePage >= 0x10000ull && titlePage != lastDisarmedPage) {
                    lastDisarmedPage = titlePage;
                    roGuard.DisarmRange(titlePage, kTitlePageBytes);
                    const UINT64 cpuAlias = pc_compat::TranslateScarlettUmaAlias(titlePage);
                    if (cpuAlias >= 0x10000ull && (cpuAlias & ~(kTitlePageBytes - 1ull)) != titlePage) {
                        roGuard.DisarmRange(cpuAlias & ~(kTitlePageBytes - 1ull), kTitlePageBytes);
                    }
                }
            }
        }
    }

    if (auto* memo = GetTlsScratch().memoPtr.get()) {
        memo->InvalidateResource(nativeBuffer);
    }
    g_forgetEpoch.fetch_add(1ull, std::memory_order_release);
}

void RegisterLazyUmaBuffer(
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes) noexcept
{
    if (!nativeBuffer || titleBaseAddr < 0x10000ull) {
        return;
    }
    std::shared_ptr<BufferState> state = AcquireBufferState(nativeBuffer);
    if (!state) {
        return;
    }
    std::lock_guard<std::mutex> stateLock(state->syncMutex);
    if (!state->landed) {
        state->titleBaseAddr = titleBaseAddr;
        state->backingBytes = backingBytes;
        state->lazyRegistered = true;
        if (!state->initialized) {
            g_stats.lazyLandDeferred.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
}

bool IsUmaBufferLanded(ID3D12Resource* nativeBuffer) noexcept
{
    if (!nativeBuffer) {
        return false;
    }
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    AcquireSRWLockShared(&shard.lock);
    std::shared_ptr<BufferState> found;
    if (const auto it = shard.entries.find(nativeBuffer); it != shard.entries.end()) {
        found = it->second;
    }
    ReleaseSRWLockShared(&shard.lock);
    if (!found) {
        return false;
    }
    std::lock_guard<std::mutex> stateLock(found->syncMutex);
    return found->landed || found->isInPlace;
}

bool IsUmaBufferKnownSkipForBindless(const ID3D12Resource* nativeBuffer) noexcept
{
    if (!nativeBuffer) {
        return true;
    }
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    AcquireSRWLockShared(&shard.lock);
    uint8_t skipKind = 0u;
    if (const auto it = shard.entries.find(nativeBuffer); it != shard.entries.end() && it->second) {
        skipKind = it->second->bindlessSkipKind.load(std::memory_order_acquire);
    }
    ReleaseSRWLockShared(&shard.lock);
    return skipKind != 0u;
}

namespace {

void MarkCardDirtyRangeInternal(UINT64 titleOrCpuVa, UINT64 sizeBytes, bool countDirectStorageStat) noexcept
{
    if (titleOrCpuVa < 0x10000ull || sizeBytes == 0ull) {
        return;
    }
    const UINT64 end = (sizeBytes <= UINT64_MAX - titleOrCpuVa)
        ? (titleOrCpuVa + sizeBytes)
        : UINT64_MAX;
    const UINT64 firstPage = titleOrCpuVa & ~(kTitlePageBytes - 1ull);
    const UINT64 lastPage = (end - 1ull) & ~(kTitlePageBytes - 1ull);

    auto& tracker = GetDirectStorageDirtyTracker();
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    const UINT64 epoch = tracker.nextEpoch.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    roGuard.DisarmRange(titleOrCpuVa, sizeBytes);
    bool anyNonStreaming = false;
    UINT64 minCanon = UINT64_MAX;
    UINT64 maxCanon = 0ull;
    UINT64 minAlt = UINT64_MAX;
    UINT64 maxAlt = 0ull;
    for (UINT64 page = firstPage; ; ) {
        const UINT64 canonicalKey = pc_compat::CanonicalizeStreamingPageAddress(page);
        tracker.MarkPage(canonicalKey, epoch);
        if (canonicalKey < minCanon) {
            minCanon = canonicalKey;
        }
        if (canonicalKey > maxCanon) {
            maxCanon = canonicalKey;
        }
        uint64_t poolAPage = 0ull;
        uint64_t poolBPage = 0ull;
        if (pc_compat::ResolveStreamingPoolPeerPages(page, poolAPage, poolBPage)) {
            if (poolAPage >= 0x10000ull && poolAPage != page) {
                roGuard.DisarmRange(poolAPage, kTitlePageBytes);
            }
            if (poolBPage >= 0x10000ull && poolBPage != page) {
                roGuard.DisarmRange(poolBPage, kTitlePageBytes);
            }
        } else {
            anyNonStreaming = true;
        }
        const UINT64 cpuAlias = pc_compat::TranslateScarlettUmaAlias(page);
        if (cpuAlias >= 0x10000ull) {
            const UINT64 cpuAliasPage = cpuAlias & ~(kTitlePageBytes - 1ull);
            if (cpuAliasPage != canonicalKey) {
                tracker.MarkPage(cpuAliasPage, epoch);
                if (!anyNonStreaming && !pc_compat::IsAddressInStreamingPagePool(cpuAliasPage, kTitlePageBytes)) {
                    anyNonStreaming = true;
                }
                if (cpuAliasPage < minAlt) {
                    minAlt = cpuAliasPage;
                }
                if (cpuAliasPage > maxAlt) {
                    maxAlt = cpuAliasPage;
                }
            }
            if (cpuAliasPage != page) {
                roGuard.DisarmRange(cpuAliasPage, kTitlePageBytes);
            }
        }
        if (page >= lastPage || page > UINT64_MAX - kTitlePageBytes) {
            break;
        }
        page += kTitlePageBytes;
    }
    if (minCanon <= maxCanon) {
        tracker.RecordRecentRange(
            epoch,
            minCanon,
            maxCanon,
            (minAlt <= maxAlt) ? minAlt : 0ull,
            (minAlt <= maxAlt) ? maxAlt : 0ull);
    } else {
        tracker.RecordRecentRange(epoch, 0ull, UINT64_MAX, 0ull, 0ull);
    }
    tracker.PublishEpoch(epoch);
    if (anyNonStreaming) {
        const UINT64 nsEpoch =
            tracker.nonStreamNextEpoch.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
        if (minCanon <= maxCanon) {
            tracker.RecordNonStreamingRecentRange(
                nsEpoch,
                minCanon,
                maxCanon,
                (minAlt <= maxAlt) ? minAlt : 0ull,
                (minAlt <= maxAlt) ? maxAlt : 0ull);
        } else {
            tracker.RecordNonStreamingRecentRange(nsEpoch, 0ull, UINT64_MAX, 0ull, 0ull);
        }
        tracker.PublishNonStreamingEpoch(nsEpoch);
    }
    if (countDirectStorageStat) {
        g_stats.directStorageDirtyMarks.fetch_add(1ull, std::memory_order_relaxed);
    }
}

} // namespace

void MarkUmaBufferCardTouched(UINT64 titleOrCpuVa, UINT64 sizeBytes) noexcept
{
    MarkCardDirtyRangeInternal(titleOrCpuVa, sizeBytes, /*countDirectStorageStat=*/false);
}

void MarkDirectStorageDirtyRange(UINT64 titleOrCpuVa, UINT64 sizeBytes) noexcept
{
    MarkCardDirtyRangeInternal(titleOrCpuVa, sizeBytes, /*countDirectStorageStat=*/true);
}

UINT64 QueryDirectStorageDirtyEpoch(UINT64 titleOrCpuVa) noexcept
{
    if (titleOrCpuVa < 0x10000ull) {
        return 0ull;
    }
    const UINT64 canonicalKey = pc_compat::CanonicalizeStreamingPageAddress(titleOrCpuVa);
    return GetDirectStorageDirtyTracker().QueryPageEpoch(canonicalKey);
}

void EnsureDirectStorageWriteNotifyHooked() noexcept
{
    EnsureDirectStorageNotifyConnected();
}

void InvalidateUmaBufferPoolRanges(
    const std::pair<UINT64, UINT64>* ranges,
    size_t count) noexcept
{
    if (count == 0u) {
        return;
    }
    const UINT64 remapEpoch = g_nextStreamingPoolRemapEpoch.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    auto& tracker = GetStreamingRemapTracker();
    if (!ranges) {
        tracker.MarkBulk(remapEpoch);
    } else {
        tracker.MarkRanges(ranges, count, remapEpoch);
    }
    UINT64 cur = g_streamingPoolRemapEpoch.load(std::memory_order_relaxed);
    while (cur < remapEpoch &&
           !g_streamingPoolRemapEpoch.compare_exchange_weak(
               cur, remapEpoch, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

UmaBufferRefreshStats SnapshotUmaBufferRefreshStats() noexcept
{
    UmaBufferRefreshStats s{};
    s.calls = g_stats.calls.load(std::memory_order_relaxed);
    s.uploadHeapSyncs = g_stats.uploadHeapSyncs.load(std::memory_order_relaxed);
    s.defaultHeapSyncs = g_stats.defaultHeapSyncs.load(std::memory_order_relaxed);
    s.uploadHeapBytes = g_stats.uploadHeapBytes.load(std::memory_order_relaxed);
    s.defaultHeapBytes = g_stats.defaultHeapBytes.load(std::memory_order_relaxed);
    s.writeWatchSkips = g_stats.writeWatchSkips.load(std::memory_order_relaxed);
    s.writeWatchDirty = g_stats.writeWatchDirty.load(std::memory_order_relaxed);
    s.hashSkips = g_stats.hashSkips.load(std::memory_order_relaxed);
    s.memoSkips = g_stats.memoSkips.load(std::memory_order_relaxed);
    s.gpuWrittenSkips = g_stats.gpuWrittenSkips.load(std::memory_order_relaxed);
    s.zeroPageSkips = g_stats.zeroPageSkips.load(std::memory_order_relaxed);
    s.gpuOnlySkips = g_stats.gpuOnlySkips.load(std::memory_order_relaxed);
    s.roGuardCleanSkips = g_stats.roGuardCleanSkips.load(std::memory_order_relaxed);
    s.roGuardFaults = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().FaultCount();
    s.directStorageDirtyMarks = g_stats.directStorageDirtyMarks.load(std::memory_order_relaxed);
    s.tableScans = g_stats.tableScans.load(std::memory_order_relaxed);
    s.tableBufferSrvsSeen = g_stats.tableBufferSrvsSeen.load(std::memory_order_relaxed);
    s.bindlessHeapScans = g_stats.bindlessHeapScans.load(std::memory_order_relaxed);
    s.bindlessBufferSrvsSeen = g_stats.bindlessBufferSrvsSeen.load(std::memory_order_relaxed);
    s.errors = g_stats.errors.load(std::memory_order_relaxed);
    s.cardPeriodicSkips = g_stats.cardPeriodicSkips.load(std::memory_order_relaxed);
    s.autoGpuOnlyPromotions = g_stats.autoGpuOnlyPromotions.load(std::memory_order_relaxed);
    s.subPieceDiffUploads = g_stats.subPieceDiffUploads.load(std::memory_order_relaxed);
    s.subPieceSavedBytes = g_stats.subPieceSavedBytes.load(std::memory_order_relaxed);
    s.lazyLandDeferred = g_stats.lazyLandDeferred.load(std::memory_order_relaxed);
    s.lazyLandedBuffers = g_stats.lazyLandedBuffers.load(std::memory_order_relaxed);
    return s;
}

bool FormatUmaBufferRefreshTelemetry(char* outBuf, size_t outBufBytes) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return false;
    }
    const UmaBufferRefreshStats s = SnapshotUmaBufferRefreshStats();
    constexpr double kMiB = 1024.0 * 1024.0;
    const int n = std::snprintf(
        outBuf, outBufBytes,
        "calls=%llu upSync=%llu(%.2fMB) defSync=%llu(%.2fMB) "
        "skip(ww=%llu wwDirty=%llu gpuOnly=%llu roClean=%llu roFault=%llu hash=%llu card=%llu memo=%llu gpuWr=%llu zero=%llu) "
        "opt(gpuProm=%llu pieceDiff=%llu(%.2fMB) lazy=%llu/%llu) "
        "dsMarks=%llu tbl(scans=%llu bufSrvs=%llu) bindless(scans=%llu bufSrvs=%llu) err=%llu",
        static_cast<unsigned long long>(s.calls),
        static_cast<unsigned long long>(s.uploadHeapSyncs),
        static_cast<double>(s.uploadHeapBytes) / kMiB,
        static_cast<unsigned long long>(s.defaultHeapSyncs),
        static_cast<double>(s.defaultHeapBytes) / kMiB,
        static_cast<unsigned long long>(s.writeWatchSkips),
        static_cast<unsigned long long>(s.writeWatchDirty),
        static_cast<unsigned long long>(s.gpuOnlySkips),
        static_cast<unsigned long long>(s.roGuardCleanSkips),
        static_cast<unsigned long long>(s.roGuardFaults),
        static_cast<unsigned long long>(s.hashSkips),
        static_cast<unsigned long long>(s.cardPeriodicSkips),
        static_cast<unsigned long long>(s.memoSkips),
        static_cast<unsigned long long>(s.gpuWrittenSkips),
        static_cast<unsigned long long>(s.zeroPageSkips),
        static_cast<unsigned long long>(s.autoGpuOnlyPromotions),
        static_cast<unsigned long long>(s.subPieceDiffUploads),
        static_cast<double>(s.subPieceSavedBytes) / kMiB,
        static_cast<unsigned long long>(s.lazyLandedBuffers),
        static_cast<unsigned long long>(s.lazyLandDeferred),
        static_cast<unsigned long long>(s.directStorageDirtyMarks),
        static_cast<unsigned long long>(s.tableScans),
        static_cast<unsigned long long>(s.tableBufferSrvsSeen),
        static_cast<unsigned long long>(s.bindlessHeapScans),
        static_cast<unsigned long long>(s.bindlessBufferSrvsSeen),
        static_cast<unsigned long long>(s.errors));
    if (n < 0 || static_cast<size_t>(n) >= outBufBytes) {
        outBuf[0] = 0;
        return false;
    }
    return true;
}

void ResetUmaBufferRefreshForTesting() noexcept
{
    for (auto& shard : GetBufferShards()) {
        AcquireSRWLockExclusive(&shard.lock);
        shard.entries.clear();
        ReleaseSRWLockExclusive(&shard.lock);
    }
    GetDirectStorageDirtyTracker().Reset();
    GetStreamingRemapTracker().Reset();
    pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmAllForTesting();
    g_stats.Reset();
    g_cachedCardCompareEvery.store(UINT32_MAX, std::memory_order_release);
    g_cachedGpuOnlyPromoteRounds.store(UINT32_MAX, std::memory_order_release);
    g_resetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    g_forgetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    const UINT64 nextRemap = g_nextStreamingPoolRemapEpoch.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    UINT64 curRemap = g_streamingPoolRemapEpoch.load(std::memory_order_relaxed);
    while (curRemap < nextRemap &&
           !g_streamingPoolRemapEpoch.compare_exchange_weak(
               curRemap, nextRemap, std::memory_order_release, std::memory_order_relaxed)) {
    }
    auto& tls = GetTlsScratch();
    tls.staging.Reset();
    tls.cachedDescIncDevice = nullptr;
    tls.cachedDescIncStride = 0u;
}

} // namespace pc_compat::d3d12_internal
