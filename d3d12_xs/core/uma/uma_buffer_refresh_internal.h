#pragma once

// Private cross-TU contract shared by the split UMA buffer refresh modules:
// - core/uma/uma_buffer_refresh_state.cpp  (shared state, trackers, hash/memory helpers, lifecycle/stats)
// - core/uma/uma_buffer_refresh_tables.cpp (root-VA, descriptor-table, and bindless-heap scanners)
// - core/uma/uma_buffer_refresh.cpp        (core range refresh implementation)

#include "uma_buffer_refresh.h"

#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../scarlett_descriptor_bridge.h"
#include "../../scarlett_gpu_written_tracker.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::uma_refresh_detail {

inline void AtomicAdvanceMax(std::atomic<UINT64>& target, UINT64 value) noexcept
{
    UINT64 cur = target.load(std::memory_order_relaxed);
    while (cur < value &&
           !target.compare_exchange_weak(
               cur, value, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

inline constexpr UINT32 kSmallPageShift = 12u; // 4 KiB
inline constexpr UINT32 kLargePageShift = 16u; // 64 KiB
inline constexpr UINT64 kTitlePageBytes = 64ull * 1024ull;
inline constexpr UINT64 kPiece16kBytes = 16ull * 1024ull;
inline constexpr UINT kMaxTableScanSlots = 512u;
inline constexpr size_t kDsDirtyShardCount = 64u;
inline constexpr size_t kDsBloomWords = 64u; // 4096-bit bloom filter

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
    std::atomic<UINT64> tableMemoHits{0ull};
    std::atomic<UINT64> tableSrvDedup{0ull};
    std::atomic<UINT64> tableRefreshSpans{0ull};
    std::atomic<UINT64> bindlessHeapScans{0ull};
    std::atomic<UINT64> bindlessBufferSrvsSeen{0ull};
    std::atomic<UINT64> errors{0ull};
    std::atomic<UINT64> subPieceDiffUploads{0ull};
    std::atomic<UINT64> subPieceSavedBytes{0ull};
    std::atomic<UINT64> lazyLandDeferred{0ull};
    std::atomic<UINT64> lazyLandedBuffers{0ull};
    std::atomic<UINT64> tableLayer1Hits{0ull};
    std::atomic<UINT64> tablePartialSpanSkips{0ull};
    std::atomic<UINT64> sharedLockHits{0ull};
    std::atomic<UINT64> hashHotSubPages{0ull};
    std::atomic<UINT64> hashHotSubNoRoPages{0ull};
    std::atomic<UINT64> hashHotSubArmFailPages{0ull};
    std::atomic<UINT64> hashHotSubStreamPages{0ull};
    std::atomic<UINT64> hashFullNonStreamPages{0ull};
    std::atomic<UINT64> hashFullNonStreamNoRoPages{0ull};
    std::atomic<UINT64> hashFullNonStreamArmFailPages{0ull};
    std::atomic<UINT64> hashFullNonStreamCooldownPages{0ull};
    std::atomic<UINT64> hashFullStreamPages{0ull};
    std::atomic<UINT64> hashPartialGpuPages{0ull};
    std::atomic<UINT64> hashBackedOffRoPages{0ull};
    std::atomic<UINT64> profTblScanTicks{0ull};
    std::atomic<UINT64> profRangeMemoTicks{0ull};
    std::atomic<UINT64> profRangeLockTicks{0ull};
    std::atomic<UINT64> profRangeSharedTicks{0ull};
    std::atomic<UINT64> profRangeCleanTicks{0ull};
    std::atomic<UINT64> profRangeWwTicks{0ull};
    std::atomic<UINT64> profRangeLoopTicks{0ull};
    std::atomic<UINT64> profRangeHashTicks{0ull};
    std::atomic<UINT64> profRangeUploadTicks{0ull};
    std::atomic<UINT64> profExclCalls{0ull};
    std::atomic<UINT64> profWwCalls{0ull};
    std::atomic<UINT64> profRoArmCalls{0ull};
    std::atomic<UINT64> profRoLoopCleanPages{0ull};
    std::atomic<UINT64> profRevalCalls{0ull};
    std::atomic<UINT64> profTableMemoStores{0ull};
    std::atomic<UINT64> profTableMemoSpanOvf{0ull};

    void Reset() noexcept;
};

[[nodiscard]] inline bool IsUmaPhaseProfileEnabled() noexcept
{
    static const bool s_enabled = []() noexcept -> bool {
        char buf[16]{};
        const DWORD len = ::GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_PHASE_PROFILE", buf, static_cast<DWORD>(sizeof(buf)));
        return (len > 0u && buf[0] != '0');
    }();
    return s_enabled;
}

[[nodiscard]] inline UINT64 UmaQpcNow() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return static_cast<UINT64>(li.QuadPart);
}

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
        // Sequentially consistent atomic payloads make wrapped-slot reads
        // well-defined even while another thread publishes a new record.
        std::atomic<UINT64> seq{0ull};
        std::atomic<UINT64> firstPage{0ull};
        std::atomic<UINT64> lastPage{0ull};
        std::atomic<UINT64> altFirstPage{0ull};
        std::atomic<UINT64> altLastPage{0ull};
    };
    SRWLOCK publicationLock = SRWLOCK_INIT;
    std::atomic<UINT64> bulkEpoch{0ull};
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
        UINT64 altLastPage) noexcept;
    void RecordNonStreamingRecentRange(
        UINT64 nsEpoch,
        UINT64 firstPage,
        UINT64 lastPage,
        UINT64 altFirstPage,
        UINT64 altLastPage) noexcept;
    bool HasExactPageOverlapSinceGlobal(
        UINT64 sinceGlobalEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept;
    bool HasRangeOverlapSince(
        UINT64 sinceEpoch,
        UINT64 curEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept;
    bool HasNonStreamingRangeOverlapSince(
        UINT64 sinceNsEpoch,
        UINT64 curNsEpoch,
        UINT64 sinceGlobalEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept;
    void PublishEpoch(UINT64 epoch) noexcept;
    void PublishNonStreamingEpoch(UINT64 epoch) noexcept;
    void InvalidateAll() noexcept;
    static UINT64 HashKey(UINT64 pageKey) noexcept;
    void MarkPage(UINT64 pageKey, UINT64 epoch) noexcept;
    UINT64 QueryPageEpoch(UINT64 pageKey) const noexcept;
    void Reset() noexcept;
};

struct StreamingRemapTracker {
    static constexpr size_t kRecentRingSize = 128u;
    static constexpr UINT64 kMaxExactFallbackPages = 64ull;
    static_assert((kRecentRingSize & (kRecentRingSize - 1u)) == 0u);
    struct RecentRemap {
        std::atomic<UINT64> seq{0ull};
        std::atomic<UINT64> firstPage{0ull};
        std::atomic<UINT64> lastPage{0ull};
    };
    SRWLOCK publicationLock = SRWLOCK_INIT;
    std::atomic<UINT64> bulkEpoch{0ull};
    DirectStorageDirtyTracker pages{};
    std::array<RecentRemap, kRecentRingSize> recent{};

    void RecordRecentRemap(UINT64 epoch, UINT64 firstPage, UINT64 lastPage) noexcept;
    bool HasExactRemapOverlapSince(
        UINT64 sinceEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept;
    bool HasRangeOverlapSince(
        UINT64 sinceEpoch,
        UINT64 curEpoch,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept;
    void MarkRanges(const std::pair<UINT64, UINT64>* ranges, size_t count, UINT64 epoch) noexcept;
    void MarkBulk(UINT64 epoch) noexcept;
    UINT64 QueryPageEpoch(UINT64 canonicalPageKey) const noexcept;
    void Reset() noexcept;
};

// Tracks 64 KiB ranges whose PAGE_READONLY guard was disarmed outside a VEH fault
// (ForgetUmaRefreshedBuffer and InvalidateUmaBufferPoolRanges, including non-streaming unmaps).
// Keeps unrelated RO-guarded buffers from suffering global invalidation storms while
// closing the disarm-without-faultCount-bump coherency gap for in-scope callers.
struct RoDisarmTracker {
    static constexpr size_t kRecentRingSize = 128u;
    static_assert((kRecentRingSize & (kRecentRingSize - 1u)) == 0u);
    struct RecentRange {
        std::atomic<UINT64> seq{0ull};
        std::atomic<UINT64> firstPage{0ull};
        std::atomic<UINT64> lastPage{0ull};
        std::atomic<UINT64> altFirstPage{0ull};
        std::atomic<UINT64> altLastPage{0ull};
    };
    SRWLOCK publicationLock = SRWLOCK_INIT;
    std::atomic<UINT64> bulkEpoch{0ull};
    std::atomic<UINT64> nextEpoch{0ull};
    std::atomic<UINT64> globalSeq{0ull};
    std::array<RecentRange, kRecentRingSize> recent{};

    void RecordRange(UINT64 firstPage, UINT64 lastPage, UINT64 altFirstPage = 0ull, UINT64 altLastPage = 0ull) noexcept;
    void RecordRanges(const std::pair<UINT64, UINT64>* ranges, size_t count) noexcept;
    void RecordBulk() noexcept;
    bool HasRangeOverlapSince(
        UINT64 sinceSeq,
        UINT64 curSeq,
        UINT64 queryFirstPage,
        UINT64 queryLastPage) const noexcept;
    void Reset() noexcept;
};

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
    UINT64 observedRoFaultEpoch = 0ull;
    UINT64 remapEpoch = 0ull;
    UINT64 roGuardPeerPage = 0ull;
    UINT64 roGuardPhysicalId = 0ull;
    UINT64 roGuardSectionMapEpoch = 0ull;
    UINT64 roGuardGlobalMapGen = 0ull;
    UINT64 roGuardAliasSetHash = 0ull;
    uint16_t wwPendingSubMask = 0u;
    uint8_t hasWwPendingSubMask = 0u;
    uint8_t roGuardAliasCount = 0u;
};

struct PageState {
    static constexpr uint8_t kFlagRoGuardTracked    = 1u << 0u;
    static constexpr uint8_t kFlagPartialHash       = 1u << 1u;
    static constexpr uint8_t kFlagHasSubPageHashes  = 1u << 2u;
    static constexpr uint8_t kFlagHasPiece16kHashes = 1u << 3u;

    UINT64 hash = 0ull;
    UINT64 subSpanDigest = 0ull;
    UINT64 wwEpoch = 0ull;
    UINT64 dsEpoch = 0ull;
    UINT64 roGuardEpoch = 0ull;
    UINT64 remapEpoch = 0ull;
    UINT32 roGuardPfn = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    UINT16 roRetryTickSec = 0u;
    uint8_t uploaded = 0u;
    uint8_t wwTracked = 0u; // 0=untested, 1=tracked, 2=unsupported
    uint8_t streamKind = 0u;
    uint8_t roArmFailCount = 0u;
    uint8_t flags = 0u;
    uint8_t reserved0 = 0u;
    uint16_t wwPendingSubMask = 0u; // Dirty 4 KiB sub-pages not yet synced on 64 KiB pages
    uint8_t reserved[2]{};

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
};
static_assert(sizeof(PageState) == 64u);

struct BufferState {
    // Per-64 KiB block RO-guard metadata for fast lock-free CleanSpan revalidation
    // across unrelated global roGuard.FaultCount() and xmem mapping generation bumps.
    struct RoBlockState {
        UINT64 primaryPage = 0ull;
        UINT64 peerPage = 0ull;
        UINT64 aliasSetHash = 0ull;
        UINT64 physicalId = 0ull;
        UINT64 sectionMapEpoch = 0ull;
        mutable std::atomic<UINT64> observedGlobalMapGen{0ull};
        UINT64 roEpoch = 0ull;
        UINT32 pfnSlot = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
        uint8_t armed = 0u; // 0=not armed, 1=clean single-epoch armed, 2=mixed/fallback
        uint8_t aliasCount = 0u;
        uint8_t pad[2]{};

        RoBlockState() noexcept = default;
        RoBlockState(const RoBlockState& o) noexcept
            : primaryPage(o.primaryPage)
            , peerPage(o.peerPage)
            , aliasSetHash(o.aliasSetHash)
            , physicalId(o.physicalId)
            , sectionMapEpoch(o.sectionMapEpoch)
            , observedGlobalMapGen(o.observedGlobalMapGen.load(std::memory_order_relaxed))
            , roEpoch(o.roEpoch)
            , pfnSlot(o.pfnSlot)
            , armed(o.armed)
            , aliasCount(o.aliasCount) {}
        RoBlockState& operator=(const RoBlockState& o) noexcept {
            primaryPage = o.primaryPage;
            peerPage = o.peerPage;
            aliasSetHash = o.aliasSetHash;
            physicalId = o.physicalId;
            sectionMapEpoch = o.sectionMapEpoch;
            observedGlobalMapGen.store(
                o.observedGlobalMapGen.load(std::memory_order_relaxed), std::memory_order_relaxed);
            roEpoch = o.roEpoch;
            pfnSlot = o.pfnSlot;
            armed = o.armed;
            aliasCount = o.aliasCount;
            return *this;
        }
    };

    struct CleanSpanEntry {
        static constexpr size_t kMaxUnprotectedPages = 64u;
        static constexpr size_t kMaxFastRevalidateRoBlocks = 16384u;

        size_t firstPage = 0u;
        size_t lastPage = 0u;
        UINT64 canonFirst = 0ull;
        UINT64 canonLast = 0ull;
        UINT64 altFirst = 0ull;
        UINT64 altLast = 0ull;
        // Atomic epoch cursors may advance monotonically under shared_lock on exact clean hits.
        std::atomic<UINT64> dsSeq{0ull};
        std::atomic<UINT64> dsGlobalSeq{0ull};
        std::atomic<UINT64> remapEpoch{0ull};
        std::atomic<UINT64> xmemMapGen{0ull};
        std::atomic<UINT64> roFaultLogSeq{0ull};
        std::atomic<UINT64> roDisarmSeq{0ull};
        std::atomic<UINT64> wwMinEpoch{0ull};
        const pc_compat::ScarlettWriteWatchJournal* wwJournal = nullptr;
        UINT64 contigCpuBase = 0ull;
        UINT64 roBlockHash = 0ull;
        UINT64 wwStripeEpochSum = 0ull;
        UINT64 gpuOwnershipEpoch = 0ull;
        uint32_t wwStripeMask = 0u;
        UINT32 expectedArmedBlocks = 0u;
        UINT32 gpuOnlyPages = 0u;
        UINT32 roCleanPages = 0u;
        UINT32 gpuWrittenPages = 0u;
        UINT32 unmappedPages = 0u;
        uint8_t valid = 0u;
        uint8_t inStreamingPool = 0u;
        uint8_t anyRoGuard = 0u;
        uint8_t anyXmemRoGuard = 0u;
        uint8_t anyGpuOnly = 0u;
        uint8_t eventProtected = 0u;
        uint8_t wwCleanSpan = 0u;
        uint8_t roBlockRevalidatable = 0u;
        uint8_t unprotectedCount = 0u;
        std::array<uint32_t, kMaxUnprotectedPages> unprotectedPages{};
    };
    static constexpr size_t kCleanSpanSlots = 32u;

    std::shared_mutex syncMutex;
    std::atomic<bool> alive{true};
    UINT64 titleBaseAddr = 0ull;
    UINT64 backingBytes = 0ull;
    UINT64 bufferWidth = 0ull;
    D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT;
    bool isCpuWritableHeap = false;
    bool isReadbackHeap = false;
    bool isInPlace = false;
    std::atomic<uint8_t> bindlessSkipKind{0u};
    bool wwUnsupported = false;
    bool preferWriteWatchOverRo = false;
    std::atomic<UINT64> roCooldownWwUntilTick{0ull};
    bool anyRoArmed = false;
    bool anyWwTracked = false;
    bool initialized = false;
    bool landed = false;
    bool lazyRegistered = false;
    UINT32 pageShift = kSmallPageShift;
    UINT64 streamingPoolRemapEpoch = 0ull;
    std::atomic<UINT64> cachedContigXmemGen{0ull};
    UINT64 cachedContigCpuBase = 0ull;
    bool cachedContigValid = false;
    std::atomic<UINT64> cachedNoGpuWriteEpoch{UINT64_MAX};
    std::atomic<UINT64> verifiedNonStreamDsSeq{0ull};
    std::atomic<UINT64> verifiedNonStreamDsGlobalSeq{0ull};
    size_t verifiedNonStreamFirst = 0u;
    size_t verifiedNonStreamLast = 0u;
    bool wholeBufferUniformWw = false;
    bool wholeBufferSubRangeAdvanced = false;
    const pc_compat::ScarlettWriteWatchJournal* wholeBufferWwJournal = nullptr;
    std::atomic<UINT64> wholeBufferWwEpoch{0ull};
    bool wholeGpuRoVerifiedValid = false;
    bool wholeGpuRoVerifiedAnyXmem = false;
    size_t wholeGpuRoVerifiedFirst = 0u;
    size_t wholeGpuRoVerifiedLast = 0u;
    UINT64 wholeGpuRoVerifiedCanonFirst = 0ull;
    UINT64 wholeGpuRoVerifiedCanonLast = 0ull;
    UINT64 wholeGpuRoVerifiedAltFirst = 0ull;
    UINT64 wholeGpuRoVerifiedAltLast = 0ull;
    std::atomic<UINT64> wholeGpuRoVerifiedFaultLogSeq{0ull};
    std::atomic<UINT64> wholeGpuRoVerifiedDisarmSeq{0ull};
    std::atomic<UINT64> wholeGpuRoVerifiedXmemGen{0ull};
    std::array<CleanSpanEntry, kCleanSpanSlots> cleanSpans{};
    uint8_t nextCleanSpanVictim = 0u;
    std::vector<PageState> pages;
    UINT64 roBlockBasePage = 0ull;
    std::vector<RoBlockState> roBlocks;
    std::unordered_map<size_t, std::array<UINT64, 16u>> hotSubPageHashes;
    std::unordered_map<size_t, std::array<UINT64, 4u>> piece16kHashes;
    std::unordered_map<size_t, PartialPageMeta> partialMeta;

    void InvalidateCleanSpans() noexcept;
    void InvalidateCleanSpansCoveringBlock(size_t blockIdx) noexcept;
    void InvalidateCleanSpansCovering(size_t pageIdx) noexcept;
    void InvalidateCleanSpansForCommittedPages(
        const std::vector<PageCommitRecord>& commits,
        bool anyArmedRoBlockChanged) noexcept;
    void MaterializeUniformWwEpoch() noexcept;
    [[nodiscard]] bool ComputeRoBlockRange(
        size_t firstPage, size_t lastPage, size_t& outFirstBlock, size_t& outLastBlock) const noexcept;
    [[nodiscard]] const RoBlockState* FindRoBlockForPage(size_t pageIdx) const noexcept;
    [[nodiscard]] bool IsNonStreamRoBlockStillClean(
        size_t pageIdx,
        UINT64 fallbackAlignedRo,
        UINT32 pagePfnSlot,
        UINT64 pageRoEpoch,
        const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
        bool* outIsXmemMapped = nullptr,
        UINT64 hoistedXmemMapGen = 0ull) const noexcept;
    [[nodiscard]] bool NoteRoBlockArmed(
        size_t pageIdx, UINT64 primaryPage, UINT32 pfnSlot, UINT64 roEpoch,
        UINT64 peerPage = 0ull, UINT64 physicalId = 0ull,
        UINT64 sectionMapEpoch = 0ull, UINT64 observedGlobalMapGen = 0ull,
        bool* outReplacedExisting = nullptr,
        uint8_t aliasCount = 0u, UINT64 aliasSetHash = 0ull) noexcept;
    void ClearRoBlockForPage(size_t pageIdx) noexcept;
    [[nodiscard]] bool BuildCleanSpanRoSignature(
        size_t firstPage, size_t lastPage, UINT32& outArmedBlocks, UINT64& outHash,
        bool* outAnyXmemRo = nullptr) const noexcept;
    [[nodiscard]] bool RevalidateCleanSpanRoBlocks(
        const CleanSpanEntry& cs,
        const pc_compat::ScarlettReadOnlyPageGuard& roGuard) const noexcept;
};

struct ListRefreshMemo {
    static constexpr size_t kSets = 256u;
    static constexpr size_t kWays = 4u;
    static constexpr size_t kSlots = kSets * kWays;
    static_assert((kSets & (kSets - 1u)) == 0u);

    struct Entry {
        UINT64 resetEpoch = 0ull;
        std::weak_ptr<BufferState> stateLifetime;
        const ID3D12Resource* nativeBuffer = nullptr;
        UINT64 titleBaseAddr = 0ull;
        UINT64 offsetBytes = 0ull;
        UINT64 rangeBytes = 0ull;
        UINT64 canonFirst = 0ull;
        UINT64 canonLast = 0ull;
        UINT64 altFirst = 0ull;
        UINT64 altLast = 0ull;
        UINT64 dsSeq = 0ull;
        UINT64 dsGlobalSeq = 0ull;
        UINT64 poolRemapEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        UINT64 roFaultLogSeq = 0ull;
        UINT64 roDisarmSeq = 0ull;
        UINT64 gpuOwnershipEpoch = 0ull;
        uint8_t inStreamingPool = 0u;
        uint8_t usesRoGuard = 0u;
        uint8_t usesXmemRoGuard = 0u;
        uint8_t eventProtected = 0u;
        uint8_t hasGpuWritten = 0u;
    };

    std::array<Entry, kSlots> slots{};
    std::array<uint8_t, kSets> nextVictim{};

    static size_t SetFor(const ID3D12Resource* res) noexcept;
    bool Contains(const ID3D12Resource* res,
                  UINT64 titleBase, UINT64 offsetBytes, UINT64 rangeBytes,
                  UINT64 curEpoch,
                  UINT64 curDsGlobalSeq, UINT64 curDsNonStreamSeq,
                  UINT64 curPoolRemapEpoch, UINT64& ioXmemMapGen,
                  UINT64 curRoDisarmSeq, UINT64 curGpuOwnershipEpoch,
                  const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
                  const DirectStorageDirtyTracker& dsTracker,
                  const StreamingRemapTracker& remapTracker,
                  const RoDisarmTracker& roDisarmTracker,
                  bool* outInStreamingPool = nullptr,
                  bool* outUsesRoGuard = nullptr,
                  bool* outEventProtected = nullptr,
                  bool* outHasGpuWritten = nullptr,
                  std::shared_ptr<BufferState>* outBufferState = nullptr,
                  bool* outUsesXmemRoGuard = nullptr) noexcept;
    void Record(const std::shared_ptr<BufferState>& stateLifetime,
                const ID3D12Resource* res,
                UINT64 titleBase, UINT64 offsetBytes, UINT64 rangeBytes,
                UINT64 curEpoch,
                UINT64 curDsGlobalSeq, UINT64 curDsNonStreamSeq,
                UINT64 curPoolRemapEpoch, UINT64 curXmemMapGen,
                UINT64 roFaultLogSeq, UINT64 curRoDisarmSeq,
                UINT64 gpuOwnershipEpoch,
                bool inStreamingPool, bool usesRoGuard,
                bool eventProtected = false, bool hasGpuWritten = false,
                bool usesXmemRoGuard = false) noexcept;
    void InvalidateResource(const ID3D12Resource* res) noexcept;
};

struct ThreadStagingBlock {
    std::mutex stateMutex;
    UINT64 resetEpoch = 0ull;
    ID3D12Device* device = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::byte* mapped = nullptr;
    UINT64 capacity = 0ull;
    UINT64 used = 0ull;
    UINT64 nextBlockBytes = 0ull;
    bool registered = false;

    ThreadStagingBlock() = default;
    ~ThreadStagingBlock() noexcept;
    ThreadStagingBlock(const ThreadStagingBlock&) = delete;
    ThreadStagingBlock& operator=(const ThreadStagingBlock&) = delete;

    void Reset() noexcept;
    bool Allocate(ID3D12Device& reqDevice, UINT64 bytes,
                  Microsoft::WRL::ComPtr<ID3D12Resource>& outResource, std::byte*& outPtr,
                  UINT64& outOffset, bool& outNeedsUnmap) noexcept;
};

struct ThreadLocalScratch {
    std::unique_ptr<ListRefreshMemo> memoPtr;
    struct PageRangePod {
        UINT64 firstPage = 0ull;
        UINT64 lastPage = 0ull;
    };
    struct CoalescedBufferSpan {
        ID3D12Resource* res = nullptr;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 begin = 0ull;
        UINT64 end = 0ull;
    };
    struct TableMemoEntry {
        static constexpr size_t kMaxInlinePlanSpans = 32u;
        static constexpr size_t kMaxUnresolvedRes = 16u;
        static constexpr size_t kMaxPlanLifetimes = kMaxInlinePlanSpans + kMaxUnresolvedRes;
        UINT64 resetEpoch = 0ull;
        UINT64 bridgeGeneration = 0ull;
        UINT64 registryBufferEpoch = 0ull;
        UINT64 wwStripeEpochSum = 0ull;
        const pc_compat::ScarlettWriteWatchJournal* wwJournal = nullptr;
        UINT64 xmemMapGen = 0ull;
        uint32_t wwStripeMask = 0u;
        UINT srvTokenCount = 0u;
        UINT64 tokenDigestLo = 0ull;
        UINT64 tokenDigestHi = 0ull;
        UINT64 dsGlobalSeq = 0ull;
        UINT64 dsNonStreamSeq = 0ull;
        UINT64 poolRemapEpoch = 0ull;
        UINT64 roFaultLogSeq = 0ull;
        UINT64 roDisarmSeq = 0ull;
        UINT64 gpuOwnershipEpoch = 0ull;
        uint32_t eventProtectedSpanMask = 0u;
        uint32_t streamingSpanMask = 0u;
        uint32_t roGuardSpanMask = 0u;
        uint32_t xmemRoSpanMask = 0u;
        uint32_t wwGuardSpanMask = 0u;
        uint32_t gpuWrittenSpanMask = 0u;
        uint8_t hasResolvedPlan = 0u;
        uint8_t planSpanCount = 0u;
        uint8_t planLifetimeCount = 0u;
        uint8_t unresolvedResCount = 0u;
        uint8_t hasUnresolvedOverflow = 0u;
        // Allocate only the resolved spans/lifetimes actually used by this
        // entry. A recording thread can touch thousands of mostly short
        // tables; the previous inline maximum was paid even for empty plans.
        std::vector<pc_compat::ScarlettReadOnlyPageGuard::FaultPageRange> spanPages;
        std::vector<CoalescedBufferSpan> planSpans;
        std::vector<std::weak_ptr<const void>> planLifetimes;
        std::vector<std::weak_ptr<BufferState>> planBufferStates;
        std::vector<ID3D12Resource*> unresolvedRes;

        void Invalidate() noexcept {
            hasResolvedPlan = 0u;
            eventProtectedSpanMask = 0u;
            planSpans.clear();
            spanPages.clear();
            planLifetimes.clear();
            planBufferStates.clear();
            unresolvedRes.clear();
        }
    };
    static_assert(sizeof(TableMemoEntry) <= 320u,
                  "Table memo metadata must not embed worst-case plan arrays");
    static constexpr size_t kTableMemoSets = 256u;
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
        bool registryMiss = false;
        uint8_t pad[5]{};
    };
    static constexpr size_t kFastResMapSlots = 2048u;
    static_assert((kFastResMapSlots & (kFastResMapSlots - 1u)) == 0u);
    std::unique_ptr<std::array<FastResAccumSlot, kFastResMapSlots>> fastResMapPtr;
    uint32_t fastResMapGen = 0u;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> tableHeldResources;
    std::vector<std::shared_ptr<const void>> tableHeldLifetimes;
    std::vector<CoalescedBufferSpan> tableSpans;
    std::vector<pc_compat::ScarlettDescriptorBridge::DirectBufferSrvEntry> bindlessEntries;

    ListRefreshMemo* EnsureMemo() noexcept;
    TableMemoStorage* EnsureTableMemo() noexcept;
    uint32_t NextFastResMapGen() noexcept;
    FastResAccumSlot* FindOrInsertFastResSlot(
        ID3D12Resource* res, uint32_t gen, bool& outInserted) noexcept;
};

// Single-TU shared atomics (defined in uma_buffer_refresh_state.cpp).
extern RefreshStatsAtomics g_stats;
extern std::atomic<UINT64> g_resetEpoch;
extern std::atomic<UINT64> g_streamingPoolRemapEpoch;

// Process-wide and thread-local singletons (defined in uma_buffer_refresh_state.cpp).
DirectStorageDirtyTracker& GetDirectStorageDirtyTracker() noexcept;
StreamingRemapTracker& GetStreamingRemapTracker() noexcept;
RoDisarmTracker& GetRoDisarmTracker() noexcept;
pc_compat::ScarlettWriteWatchJournal& GetWriteWatchJournal() noexcept;
ThreadLocalScratch* TryGetTlsScratch() noexcept;
ThreadLocalScratch* PeekTlsScratch() noexcept;

// XCRDAPI write-notify hookup (defined in uma_buffer_refresh_state.cpp).
void EnsureDirectStorageNotifyConnected() noexcept;

// UMA memory and hashing helpers (defined in uma_buffer_refresh_state.cpp).
UINT64 QueryXMemMappingGenerationFast() noexcept;
bool ReadTitleUmaRange(UINT64 titleVa, std::byte* dst, size_t bytes) noexcept;
bool ResolveContiguousCpuRange(UINT64 titleStart, UINT64 bytes, UINT64& outCpuStart) noexcept;
UINT64 HashAndProbePage(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept;

// Single-pass hierarchical 64 KiB page hash producing 16x4 KiB sub-page hashes,
// 4x16 KiB piece hashes, and the combined 64 KiB full-page hash in one memory pass.
struct Page64kHashes {
    UINT64 pageHash = 0ull;
    std::array<UINT64, 4u> pieceHashes{};
    std::array<UINT64, 16u> subHashes{};
    bool hasNonZero = false;
};
void ComputePage64kHashes(const std::byte* pageData, size_t pageLen, Page64kHashes& out) noexcept;
bool HashAndProbeTitleUmaPage(
    UINT64 titleVa,
    std::byte* scratchBuf,
    size_t bytes,
    UINT64& outHash,
    bool& outHasNonZero,
    bool& outCopiedToScratch,
    bool isLargePage = false,
    UINT64 knownCpuVa = 0ull,
    bool* outKnownCpuFailed = nullptr) noexcept;
bool ReadCpuDirectSeh(UINT64 cpuVa, std::byte* dst, size_t bytes) noexcept;

UINT64 HashCpuSubSpansLayout(
    UINT64 pageOff,
    const std::vector<std::pair<UINT64, UINT64>>& cpuSubSpans) noexcept;
UINT64 HashAndProbeCpuSubSpans(
    const std::byte* pageData,
    UINT64 pageOff,
    UINT64 pageLen,
    const std::vector<std::pair<UINT64, UINT64>>& cpuSubSpans,
    bool& outHasNonZero) noexcept;
void CanonicalizeTitleRangePages(
    UINT64 titleStart,
    UINT64 rangeBytes,
    UINT64& outFirstPage,
    UINT64& outLastPage) noexcept;
void ComputeTitleRangeAltAliasPages(
    UINT64 titleStart,
    UINT64 rangeBytes,
    bool inStreamingPool,
    UINT64& outAltFirst,
    UINT64& outAltLast) noexcept;

// Buffer state registry and transfer helpers (defined in uma_buffer_refresh_state.cpp).
std::shared_ptr<BufferState> AcquireBufferState(ID3D12Resource* nativeBuffer) noexcept;
bool RetainTransferResourceUnique(
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& transferResources,
    ID3D12Resource* resource) noexcept;
bool EnqueueUmaBufferPrologueCopies(
    ID3D12Device* device,
    ID3D12Resource* dstBuffer,
    ID3D12Resource* srcStaging,
    UINT64 stagingOffset,
    std::span<const DirtySlice> slices) noexcept;
bool EnsureStateInitializedLocked(
    BufferState& state,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    const UmaBufferRefreshContext& ctx,
    bool& outDeferredLazy,
    bool& outWholeGpuWrittenSkip) noexcept;

// Core range refresh implementation (defined in uma_buffer_refresh.cpp).
UmaBufferRefreshResult RefreshUmaBufferRangeInternal(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    bool* outInStreamingPool,
    bool* outUsedRoGuard,
    uint32_t* outWwStripeMask = nullptr,
    uint8_t* outCleanClass = nullptr,
    std::shared_ptr<BufferState>* outBufferState = nullptr,
    const std::shared_ptr<BufferState>* preResolvedState = nullptr,
    bool* outUsesXmemRoGuard = nullptr) noexcept;

// Shared buffer-span accumulation and coalescing helpers (defined in uma_buffer_refresh_tables.cpp).
void AccumulateCoalescedBufferSpan(
    std::vector<ThreadLocalScratch::CoalescedBufferSpan>& spans,
    bool& needsSpanSort,
    ThreadLocalScratch::FastResAccumSlot* slot,
    ID3D12Resource* resPtr,
    UINT64 baseAddr,
    UINT64 backingBytesVal,
    UINT64 widthVal,
    UINT64 byteOffset,
    UINT64 byteEnd);

size_t CoalesceBufferSpansInPlace(
    std::vector<ThreadLocalScratch::CoalescedBufferSpan>& spans,
    bool needsSpanSort) noexcept;

} // namespace pc_compat::d3d12_internal::uma_refresh_detail
