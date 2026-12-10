#pragma once

// Private cross-TU contract shared by the split UMA buffer refresh modules:
// - core/uma/uma_buffer_refresh_state.cpp  (BufferSyncRecord registry, ListDeferredRefs, staging, upload hub, lifecycle/stats)
// - core/uma/uma_buffer_refresh_tables.cpp (root-VA, descriptor-table, and bindless-heap scanners)
// - core/uma/uma_buffer_refresh.cpp        (UmaPageEpochRadix-driven sync engine + submission batch drain)

#include "uma_buffer_refresh.h"

#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_page_epochs.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../scarlett_descriptor_bridge.h"
#include "../../scarlett_gpu_written_tracker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {

// Removes staged uploads for a discarded resource independently of page tracking.
void ForgetUmaBufferPrologueBuffer(ID3D12Resource* nativeBuffer) noexcept;

} // namespace pc_compat::d3d12_internal

namespace pc_compat::d3d12_internal::uma_refresh_detail {

inline constexpr UINT32 kSmallPageShift = 12u; // 4 KiB
inline constexpr UINT32 kLargePageShift = 16u; // 64 KiB
inline constexpr UINT64 kSubPageBytes = 4096ull;
inline constexpr UINT64 kTitlePageBytes = 64ull * 1024ull;
inline constexpr UINT64 kWholeBufferSyncCapBytes = 4ull * 1024ull * 1024ull;
inline constexpr size_t kMaxGlobalProjectedBaselinePages = 32768u; // 128 MiB global cap across all projected records
inline std::atomic<size_t> g_globalProjectedBaselinePages{0u};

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
    std::atomic<UINT64> listCacheHits{0ull};
    std::atomic<UINT64> listCacheMisses{0ull};
    std::atomic<UINT64> listCacheInserts{0ull};
    std::atomic<UINT64> listSlotEvictions{0ull};
    std::atomic<UINT64> tokenInspectHits{0ull};
    std::atomic<UINT64> tokenInspectMisses{0ull};
    std::atomic<UINT64> tokenInspectFillsKind1{0ull};
    std::atomic<UINT64> tokenInspectFillsKind2{0ull};
    std::atomic<UINT64> tokenInspectLifetimeInvalidations{0ull};
    std::atomic<UINT64> tablePlanLocalProofHits{0ull};
    std::atomic<UINT64> tablePlanLocalProofDisqualified{0ull};
    std::atomic<UINT64> tablePlanLocalProofFailures{0ull};
    std::atomic<UINT64> tlsThreadCount{0ull};
    std::atomic<UINT64> tlsThreadPeakCount{0ull};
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
    std::atomic<UINT64> lazyLandDeferred{0ull};
    std::atomic<UINT64> lazyLandedBuffers{0ull};
    std::atomic<UINT64> sharedLockHits{0ull};
    std::atomic<UINT64> hashHotSubPages{0ull};
    std::atomic<UINT64> hashFullNonStreamPages{0ull};
    std::atomic<UINT64> hashFullStreamPages{0ull};
    std::atomic<UINT64> profTblScanTicks{0ull};
    std::atomic<UINT64> profRangeWwTicks{0ull};
    std::atomic<UINT64> profRangeLoopTicks{0ull};
    std::atomic<UINT64> profRangeLoopWwTicks{0ull};
    std::atomic<UINT64> profRangeHashTicks{0ull};
    std::atomic<UINT64> profRangeUploadTicks{0ull};
    std::atomic<UINT64> profWwCalls{0ull};
    std::atomic<UINT64> profWwSyscalls{0ull};
    std::atomic<UINT64> wwDrainCalls{0ull};
    std::atomic<UINT64> profRoArmCalls{0ull};
    std::atomic<UINT64> profRoArmFails{0ull};
    std::atomic<UINT64> profRoArmTicks{0ull};
    std::atomic<UINT64> profRoRevalTicks{0ull};
    std::atomic<UINT64> profRbPublishTicks{0ull};
    std::atomic<UINT64> profRbNotifyTicks{0ull};
    std::atomic<UINT64> profRbNotifyLockTicks{0ull};
    std::atomic<UINT64> profRbWrites32Ticks{0ull};
    std::atomic<UINT64> profSyncCollectTicks{0ull};
    std::atomic<UINT64> profSyncLoop1Ticks{0ull};
    std::atomic<UINT64> profSyncLoop2Ticks{0ull};
    std::atomic<UINT64> profHashWbPages{0ull};
    std::atomic<UINT64> profHashWcPages{0ull};
    std::atomic<UINT64> summaryDedupHits{0ull};
    std::atomic<UINT64> summaryFirstBinds{0ull};
    std::atomic<UINT64> summaryZeroReadSkips{0ull};
    std::atomic<UINT64> summaryFallbacks{0ull};
    std::atomic<UINT64> summaryFbUnresolvedBufSrv{0ull};
    std::atomic<UINT64> summaryFbForcedRescan{0ull};
    std::atomic<UINT64> summaryFbRangeShort{0ull};
    std::atomic<UINT64> summaryFbRegEpoch{0ull};
    std::atomic<UINT64> summaryFbMirrorEpoch{0ull};
    std::atomic<UINT64> summaryFbTlsCache{0ull};
    std::atomic<UINT64> summaryFbInvalidContext{0ull};
    std::atomic<UINT64> summaryFbBindingStale{0ull};
    std::atomic<UINT64> summaryFbBackingExpired{0ull};
    std::atomic<UINT64> summaryFbForgetOrReset{0ull};
    std::atomic<UINT64> summarySpanRefreshFailed{0ull};
    std::atomic<UINT64> summaryPlanHits{0ull};
    std::atomic<UINT64> summaryPlanMisses{0ull};
    std::atomic<UINT64> summaryPlanLocalProofHits{0ull};
    std::atomic<UINT64> summaryPlanLocalProofDisqualified{0ull};
    std::atomic<UINT64> summaryPlanLocalProofFailures{0ull};
    std::atomic<UINT64> summaryDedupLocalProofHits{0ull};
    std::atomic<UINT64> summaryDedupLocalProofDisqualified{0ull};
    std::atomic<UINT64> tablePlanHits{0ull};
    std::atomic<UINT64> tablePlanMisses{0ull};
    std::atomic<UINT64> rootVaCacheHits{0ull};
    std::atomic<UINT64> rootVaCacheMisses{0ull};
    std::atomic<UINT64> attrDedupInvalidExternalWrite{0ull};
    std::atomic<UINT64> attrDedupInvalidLocal{0ull};
    std::atomic<UINT64> attrDedupInvalidUnrelated{0ull};
    std::atomic<UINT64> attrPlanInvalidExternalWrite{0ull};
    std::atomic<UINT64> attrPlanInvalidLocal{0ull};
    std::atomic<UINT64> attrPlanInvalidUnrelated{0ull};
    std::atomic<UINT64> attrListBindInvalidLocal{0ull};
    std::atomic<UINT64> attrListBindInvalidUnrelated{0ull};
    std::atomic<UINT64> attrRegRepeeksTotal{0ull};
    std::atomic<UINT64> attrRegRepeeksUnrelated{0ull};
    std::atomic<UINT64> attrPlanRescanBytes{0ull};
    std::atomic<UINT64> attrUnrelatedRescanBytes{0ull};
    std::atomic<UINT64> deferredRegistryRecordFailures{0ull};
    std::atomic<UINT64> deferredRegistryCollectMismatches{0ull};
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

enum class SyncDomain : uint8_t {
    Unclassified = 0u,
    InPlaceOrReadback = 1u,
    XmemWriteWatch = 2u,
    NativeWriteWatch = 3u,
    StreamingPool = 4u,
    SectionOrNoWw = 5u,
};

struct RoBlockState {
    UINT64 primaryPage = 0ull;
    UINT64 peerPage = 0ull;
    UINT64 aliasSetHash = 0ull;
    UINT64 physicalId = 0ull;
    UINT64 sectionMapEpoch = 0ull;
    UINT64 observedGlobalMapGen = 0ull;
    UINT64 roEpoch = 0ull;
    UINT32 pfnSlot = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    uint8_t aliasCount = 0u;
    uint8_t armed = 0u;
    // Consecutive clean hash passes survived without CPU mutation before arming
    // PAGE_READONLY (prevents VirtualProtect TLB storms on one-shot/hot buffers).
    uint8_t cleanHashStreak = 0u;
    // Saturating count of RO faults / readback disarms on this block; drives
    // exponential clean-pass backoff (2, 4, 8, 16) before re-arming VirtualProtect.
    uint8_t faultBackoff = 0u;
};

struct XmemSectionRangeEpochToken {
    UINT32 sectionSlotId = 0u;
    UINT32 firstChunk = 0u;
    UINT32 chunkCount = 0u;
    UINT32 reserved = 0u;
    UINT64 expectedEpochSum = 0ull;
    UINT64 mappingGen = 0ull;
};

struct XmemMultiSectionRangeEpochToken {
    static constexpr UINT32 kMaxSpans = 4u;
    static constexpr UINT64 kMaxSpanBytes = 252ull * 1024ull * 1024ull; // <= 64 4-MiB chunks even unaligned
    UINT32 count = 0u;
    XmemSectionRangeEpochToken spans[kMaxSpans]{};
    // Optional lock-free LogicalPoolPeerGeneration guards for GPU-aliased
    // ManagedPoolAlias <-> ManagedPoolDirect buffers (cpuBaseAddr != titleBaseAddr).
    UINT64 peerGuardAddr0 = 0ull;
    UINT64 peerGuardGen0 = 0ull;
    UINT64 peerGuardAddr1 = 0ull;
    UINT64 peerGuardGen1 = 0ull;
};

using pc_compat::d3d12_internal::UmaBufferBinding;

struct BufferSyncRecord {
    mutable std::shared_mutex syncMutex;
    std::atomic<bool> alive{true};
    std::atomic<uint8_t> bindlessSkipKind{0u}; // 1 = InPlace or Readback, 2 = AliasPoolGpuOwned
    ID3D12Resource* nativeBuffer = nullptr;
    UINT64 titleBaseAddr = 0ull;
    UINT64 backingBytes = 0ull;
    UmaBufferBinding binding;
    UINT64 effectiveSpan = 0ull;
    UINT64 cpuBaseAddr = 0ull;
    UINT64 xmemVadBase = 0ull; // Cached AllocationBase for same-VAD WriteWatch coalescing.
    std::atomic<UINT64> cachedXmemGen{0ull};
    UINT64 cachedStreamRemapEpoch = 0ull;
    XmemMultiSectionRangeEpochToken xmemSectionEpoch{};
    bool hasXmemSectionEpoch = false;
    D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_DEFAULT;
    bool isCpuWritableHeap = false;
    std::atomic<bool> initialized{false};
    bool landed = false;
    bool lazyRegistered = false;
    // Cached GpuWrittenResourceTracker::ShardWriteEpoch when last confirmed to have
    // ZERO GPU-written ranges (lock-free fast path skipping shard SRWLock on CPU-only buffers).
    std::atomic<UINT64> cachedNoGpuWriteEpoch{UINT64_MAX};
    // Captured on first deferred reference BEFORE the caller invokes MarkWritten,
    // so a CPU-initialized buffer bound as RW UAV still uploads its initial CPU contents.
    // Flipped atomically to true as soon as ANY submitted batch publishes a GPU write
    // on this native buffer so later-submitting SRV lists never bypass respectGpuWritten.
    std::atomic<bool> initialWasGpuWritten{false};
    // True once UmaPageEpochRadix L2 leaves covering this buffer's VA(s) are pre-allocated,
    // allowing MarkDirectStorageDirtyRange to stamp existing leaves with zero allocations.
    bool radixLeavesPreAllocated = false;
    SyncDomain domain = SyncDomain::Unclassified;
    // Lock-free mirror of `domain` for recording-time merge policy & Loop 1 WW filtering.
    std::atomic<uint8_t> domainSnapshot{0u};
    // Quiescent radix watermark up to which whole-buffer clean state was already proved
    // (skipping radix tree walks under shared_lock when radix.CurrentEpoch() hasn't moved).
    std::atomic<UINT64> fastCleanRadixEpoch{0ull};

    void SetDomain(SyncDomain nextDomain) noexcept
    {
        domain = nextDomain;
        domainSnapshot.store(static_cast<uint8_t>(nextDomain), std::memory_order_release);
    }

    // Radix epoch tracking:
    // - For effectiveSpan <= kWholeBufferSyncCapBytes (4 MiB): whole buffer syncs atomically
    //   and syncedEpoch is its single authoritative epoch.
    // - For effectiveSpan > kWholeBufferSyncCapBytes: blockSyncedEpoch tracks one uint64_t per
    //   64 KiB block (partial-range safe!), with O(1) whole-buffer & 4 MiB chunk min summaries:
    //   * Effective epoch of landed block b: max(blockSyncedEpoch[b], landedBlocksFloorEpoch)
    //   * blockMinEpoch4m[c] = min(raw blockSyncedEpoch in 4 MiB chunk c)
    //   * wholeMinBlockEpoch = exact effective min across all blocks (0 if empty or any 0)
    static constexpr size_t kBlockChunkShift = 6u; // 64 blocks (4 MiB) per summary chunk
    static constexpr size_t kBlockChunkSize = size_t{1u} << kBlockChunkShift;
    UINT64 syncedEpoch = 0ull;
    UINT64 landedBlocksFloorEpoch = 0ull;
    UINT64 wholeMinBlockEpoch = 0ull;
    std::vector<UINT64> blockSyncedEpoch;
    std::vector<UINT64> blockMinEpoch4m;
    // True unless VirtualQuery at classification proved non-WC Write-Back RAM.
    bool cpuPagesWriteCombined = true;

    [[nodiscard]] UINT64 EffectiveBlockEpoch(size_t b) const noexcept
    {
        if (b >= blockSyncedEpoch.size()) {
            return 0ull;
        }
        const UINT64 raw = blockSyncedEpoch[b];
        return (raw == 0ull) ? 0ull : (std::max)(raw, landedBlocksFloorEpoch);
    }

    void ClearBlockEpochs() noexcept
    {
        blockSyncedEpoch.clear();
        blockMinEpoch4m.clear();
        landedBlocksFloorEpoch = 0ull;
        wholeMinBlockEpoch = 0ull;
    }

    void ResetBlockEpochsToZero() noexcept
    {
        std::fill(blockSyncedEpoch.begin(), blockSyncedEpoch.end(), 0ull);
        std::fill(blockMinEpoch4m.begin(), blockMinEpoch4m.end(), 0ull);
        landedBlocksFloorEpoch = 0ull;
        wholeMinBlockEpoch = 0ull;
    }

    void AssignBlockEpochs(size_t count, UINT64 val)
    {
        blockSyncedEpoch.assign(count, val);
        const size_t chunks = (count + kBlockChunkSize - 1u) >> kBlockChunkShift;
        blockMinEpoch4m.assign(chunks, val);
        landedBlocksFloorEpoch = 0ull;
        wholeMinBlockEpoch = (count > 0u) ? val : 0ull;
    }

    void ResizeBlockEpochs(size_t count, UINT64 fillVal)
    {
        const size_t prevSize = blockSyncedEpoch.size();
        if (count <= prevSize) {
            return;
        }
        blockSyncedEpoch.resize(count, fillVal);
        const size_t chunks = (count + kBlockChunkSize - 1u) >> kBlockChunkShift;
        blockMinEpoch4m.resize(chunks, 0ull);
        const size_t firstDirtyChunk = (prevSize > 0u) ? ((prevSize - 1u) >> kBlockChunkShift) : 0u;
        RecomputeBlockMinChunks(firstDirtyChunk, chunks - 1u);
    }

    void RecomputeBlockMinChunks(size_t firstChunk, size_t lastChunk) noexcept
    {
        if (blockSyncedEpoch.empty()) {
            blockMinEpoch4m.clear();
            wholeMinBlockEpoch = 0ull;
            return;
        }
        if (blockMinEpoch4m.empty()) {
            wholeMinBlockEpoch = 0ull;
            return;
        }
        if (lastChunk >= blockMinEpoch4m.size()) {
            lastChunk = blockMinEpoch4m.size() - 1u;
        }
        for (size_t c = firstChunk; c <= lastChunk; ++c) {
            const size_t b0 = c << kBlockChunkShift;
            const size_t b1 = (std::min)(blockSyncedEpoch.size(), b0 + kBlockChunkSize);
            UINT64 mn = UINT64_MAX;
            for (size_t b = b0; b < b1; ++b) {
                if (blockSyncedEpoch[b] < mn) {
                    mn = blockSyncedEpoch[b];
                }
            }
            blockMinEpoch4m[c] = (mn == UINT64_MAX) ? 0ull : mn;
        }
        UINT64 wholeRawMin = UINT64_MAX;
        for (UINT64 cm : blockMinEpoch4m) {
            if (cm < wholeRawMin) {
                wholeRawMin = cm;
            }
        }
        wholeMinBlockEpoch = (wholeRawMin == 0ull || wholeRawMin == UINT64_MAX)
            ? 0ull
            : (std::max)(wholeRawMin, landedBlocksFloorEpoch);
    }

    void RaiseLandedBlocksFloor(UINT64 floorEpoch) noexcept
    {
        if (floorEpoch <= landedBlocksFloorEpoch) {
            return;
        }
        landedBlocksFloorEpoch = floorEpoch;
        if (wholeMinBlockEpoch > 0ull && wholeMinBlockEpoch < floorEpoch) {
            wholeMinBlockEpoch = floorEpoch;
        }
    }

    [[nodiscard]] UINT64 QueryMinBlockEpoch(size_t firstBlk, size_t lastBlk) const noexcept
    {
        if (blockSyncedEpoch.empty() || firstBlk > lastBlk) {
            return 0ull;
        }
        if (lastBlk >= blockSyncedEpoch.size()) {
            lastBlk = blockSyncedEpoch.size() - 1u;
        }
        if (firstBlk == 0u && lastBlk + 1u == blockSyncedEpoch.size()) {
            return wholeMinBlockEpoch;
        }
        const size_t cFirst = firstBlk >> kBlockChunkShift;
        const size_t cLast = lastBlk >> kBlockChunkShift;
        UINT64 rawMin = UINT64_MAX;
        if (cFirst == cLast || blockMinEpoch4m.size() <= cLast) {
            for (size_t b = firstBlk; b <= lastBlk; ++b) {
                if (blockSyncedEpoch[b] < rawMin) {
                    rawMin = blockSyncedEpoch[b];
                }
            }
        } else {
            const size_t headEnd = (cFirst + 1u) << kBlockChunkShift;
            for (size_t b = firstBlk; b < headEnd; ++b) {
                if (blockSyncedEpoch[b] < rawMin) {
                    rawMin = blockSyncedEpoch[b];
                }
            }
            for (size_t c = cFirst + 1u; c < cLast; ++c) {
                if (blockMinEpoch4m[c] < rawMin) {
                    rawMin = blockMinEpoch4m[c];
                }
            }
            const size_t tailBegin = cLast << kBlockChunkShift;
            for (size_t b = tailBegin; b <= lastBlk; ++b) {
                if (blockSyncedEpoch[b] < rawMin) {
                    rawMin = blockSyncedEpoch[b];
                }
            }
        }
        return (rawMin == 0ull || rawMin == UINT64_MAX)
            ? 0ull
            : (std::max)(rawMin, landedBlocksFloorEpoch);
    }

    // 1 bit per 4 KiB page indicating the page has been uploaded non-zero at least once.
    // Prevents skipping a subsequent CPU write that zeroes out previously non-zero GPU data,
    // while allowing initial upload / demand-zero pages to skip all-zero pages cleanly.
    std::vector<uint8_t> pageUploadedBits;

    // Caller-owned non-XMem VirtualAlloc(MEM_WRITE_WATCH) fallback (unit tests).
    pc_compat::ScarlettWriteWatchJournal* nativeWwJournal = nullptr;
    UINT64 nativeWwEpoch = 0ull;
    UINT64 nativeWwPreReadbackCleanEpoch = 0ull;

    // Baseline CPU hashes for strictly the GPU-written byte sub-intervals on
    // non-projected Partial 4 KiB boundary pages (e.g. PackInstances outputs sharing
    // a 4 KiB page with CPU frame data). Distinguishes sibling CPU-half writes
    // (preserve GPU half via AppendPageExcludingGpuWritten) from genuine ring-wraparound
    // writes into the GPU half (reclaim full 4 KiB page preserving 0.0f DWORDs).
    struct PartialGpuSubHashEntry {
        UINT64 rangeKey = 0ull;
        UINT64 subHash = 0ull;
    };
    static constexpr size_t kMaxPartialGpuSubHashes = 4096u;
    std::unordered_map<size_t, PartialGpuSubHashEntry> partialGpuSubHashes;

    // Baseline CPU hashes for at most 3 unaligned 4 KiB OS-page boundaries
    // (slot 0 = head page when titleBaseAddr is unaligned; slot 1 = tail page
    // when titleBaseAddr + effectiveSpan is unaligned; slot 2 = penultimate
    // buffer page lastBufferPage4k - 1 when an unaligned start causes it to
    // straddle the same shared tail OS 4 KiB page). Prevents WriteWatch false
    // positives from sibling allocations sharing an OS 4 KiB page from
    // clobbering GPU-written bytes on XmemWriteWatch / NativeWriteWatch buffers.
    std::array<UINT64, 3> boundaryPageHash{};
    std::array<bool, 3> hasBoundaryPageHash{};

    // RO-Guard + lazy 4 KiB CRC32C fallback (allocated ONLY for StreamingPool / SectionOrNoWw).
    UINT64 roBasePage = 0ull;
    std::vector<RoBlockState> roBlocks;
    std::vector<UINT64> subPageHashes;
    std::vector<uint8_t> subPageHashValidBits;
    // O(1) shared-lock clean summary for StreamingPool / SectionOrNoWw buffers whose blocks
    // are all RO-armed (armed == 1) or GpuOnly (armed == 2). Invalidated on any fault overlap,
    // radix epoch advance, or domain remap. Fault sequences advance monotonically under shared_lock
    // via HasFaultOverlapRangesSince(..., &obsSeq) to avoid re-scanning old faults or ring overflow.
    bool roSummaryAllCleanArmed = false;
    std::atomic<UINT64> roSummaryFaultSeq{0ull};
    UINT64 roSummarySyncedEpoch = 0ull;
    UINT64 roSummaryFirstPage = 0ull;
    UINT64 roSummaryLastPage = 0ull;
    UINT64 roSummaryPeerFirstPage = 0ull;
    UINT64 roSummaryPeerLastPage = 0ull;
    UINT64 roSummaryCanonFirstPage = 0ull;
    UINT64 roSummaryCanonLastPage = 0ull;
    UINT64 roSummaryAliasFirstPage = 0ull;
    UINT64 roSummaryAliasLastPage = 0ull;
    // Sub-range O(1) shared-lock clean summary for large or mixed-hotness buffers
    // where [roSubFirstBlk..roSubLastBlk] are all cleanly RO-armed or GpuOnly.
    bool roSubSummaryValid = false;
    size_t roSubFirstBlk = 0u;
    size_t roSubLastBlk = 0u;
    std::atomic<UINT64> roSubFaultSeq{0ull};
    UINT64 roSubSyncedEpoch = 0ull;
    UINT64 roSubFirstPage = 0ull;
    UINT64 roSubLastPage = 0ull;
    UINT64 roSubPeerFirstPage = 0ull;
    UINT64 roSubPeerLastPage = 0ull;
    UINT64 roSubCanonFirstPage = 0ull;
    UINT64 roSubCanonLastPage = 0ull;
    UINT64 roSubAliasFirstPage = 0ull;
    UINT64 roSubAliasLastPage = 0ull;
    // O(1) armed-subset summary for mixed hot/cold SectionOrNoWw buffers where most
    // blocks are cleanly RO-armed and a minority (roUnarmedBlocks, sorted) remain hot.
    bool roArmedSubsetValid = false;
    std::atomic<UINT64> roArmedSubsetFaultSeq{0ull};
    UINT64 roArmedSubsetMinEpoch = 0ull;
    UINT64 roArmedSubsetFirstPage = 0ull;
    UINT64 roArmedSubsetLastPage = 0ull;
    UINT64 roArmedSubsetPeerFirstPage = 0ull;
    UINT64 roArmedSubsetPeerLastPage = 0ull;
    UINT64 roArmedSubsetCanonFirstPage = 0ull;
    UINT64 roArmedSubsetCanonLastPage = 0ull;
    UINT64 roArmedSubsetAliasFirstPage = 0ull;
    UINT64 roArmedSubsetAliasLastPage = 0ull;
    std::vector<uint32_t> roUnarmedBlocks;

    void ClearRoSummariesLocked() noexcept
    {
        roSummaryAllCleanArmed = false;
        roSubSummaryValid = false;
        roArmedSubsetValid = false;
        roUnarmedBlocks.clear();
        fastCleanRadixEpoch.store(0ull, std::memory_order_relaxed);
    }

    [[nodiscard]] bool IsPageUploaded(size_t page4kIdx) const noexcept
    {
        const size_t byteIdx = page4kIdx >> 3u;
        return byteIdx < pageUploadedBits.size() &&
               ((pageUploadedBits[byteIdx] >> (page4kIdx & 7u)) & 1u) != 0u;
    }

    void SetPageUploaded(size_t page4kIdx) noexcept
    {
        const size_t byteIdx = page4kIdx >> 3u;
        if (byteIdx < pageUploadedBits.size()) {
            pageUploadedBits[byteIdx] |= static_cast<uint8_t>(1u << (page4kIdx & 7u));
        }
    }

    [[nodiscard]] bool HasSubPageHash(size_t page4kIdx) const noexcept
    {
        const size_t byteIdx = page4kIdx >> 3u;
        return page4kIdx < subPageHashes.size() &&
               byteIdx < subPageHashValidBits.size() &&
               ((subPageHashValidBits[byteIdx] >> (page4kIdx & 7u)) & 1u) != 0u;
    }

    void SetSubPageHash(size_t page4kIdx, UINT64 hash) noexcept
    {
        if (page4kIdx < subPageHashes.size()) {
            subPageHashes[page4kIdx] = hash;
            const size_t byteIdx = page4kIdx >> 3u;
            if (byteIdx < subPageHashValidBits.size()) {
                subPageHashValidBits[byteIdx] |= static_cast<uint8_t>(1u << (page4kIdx & 7u));
            }
        }
    }

    // Sparse per-4KiB-page CPU baseline snapshots for projected buffers so CPU
    // writes inside GPU-written intervals upload ONLY exact changed byte runs
    // and reclaim GpuWrittenResourceTracker ownership strictly for those runs,
    // preserving neighboring GPU-written bytes within the same 4 KiB page.
    // Zeroed/erased pages recycle slots via free-list, and full pools use clock
    // eviction under a strict global 128 MiB host RAM cap so active pages never
    // permanently lose changed_runs reclaim.
    static constexpr uint32_t kProjectedBaselineZeroSlot = UINT32_MAX - 1u;
    static constexpr size_t kMaxProjectedBaselineNonZeroPages = 24576u; // 96 MiB per-record cap (within 128 MiB global cap)
    std::unordered_map<size_t, uint32_t> projectedBaselineSlots;
    std::vector<std::array<std::byte, kSubPageBytes>> projectedBaselinePool;
    std::vector<size_t> projectedBaselineSlotOwner;
    std::vector<uint32_t> projectedBaselineFreeSlots;
    uint32_t projectedBaselineEvictCursor = 0u;
    // Tracks projected buffer's last observed GPU-written protection so RO-guard
    // clean skips stay O(1) across GPU MarkWritten and unrelated ClearWrittenRange,
    // while still detecting when THIS buffer's own GPU protection shrinks.
    UINT64 projectedLastReclaimEpoch = UINT64_MAX;
    UINT64 projectedLastGpuShardEpoch = UINT64_MAX;
    bool projectedLastGpuWhole = false;
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> projectedLastGpuRanges;

    ~BufferSyncRecord() noexcept
    {
        ClearProjectedBaselines();
    }

    void ClearProjectedBaselines() noexcept
    {
        const size_t ownedSlots = projectedBaselinePool.size();
        if (ownedSlots > 0u) {
            g_globalProjectedBaselinePages.fetch_sub(ownedSlots, std::memory_order_relaxed);
        }
        projectedBaselineSlots.clear();
        projectedBaselinePool.clear();
        projectedBaselineSlotOwner.clear();
        projectedBaselineFreeSlots.clear();
        projectedBaselineEvictCursor = 0u;
        projectedLastReclaimEpoch = UINT64_MAX;
        projectedLastGpuShardEpoch = UINT64_MAX;
        projectedLastGpuWhole = false;
        projectedLastGpuRanges.clear();
        partialGpuSubHashes.clear();
        nativeWwPreReadbackCleanEpoch = 0ull;
    }

    void EraseProjectedBaseline(size_t page4kIdx) noexcept
    {
        const auto it = projectedBaselineSlots.find(page4kIdx);
        if (it == projectedBaselineSlots.end()) {
            return;
        }
        const uint32_t slot = it->second;
        projectedBaselineSlots.erase(it);
        if (slot != kProjectedBaselineZeroSlot && slot < projectedBaselinePool.size()) {
            projectedBaselineSlotOwner[slot] = SIZE_MAX;
            try {
                projectedBaselineFreeSlots.push_back(slot);
            } catch (...) {
            }
        }
    }

    [[nodiscard]] const std::byte* GetProjectedBaselineBytes(size_t page4kIdx) const noexcept
    {
        const auto it = projectedBaselineSlots.find(page4kIdx);
        if (it == projectedBaselineSlots.end()) {
            return nullptr;
        }
        if (it->second == kProjectedBaselineZeroSlot) {
            alignas(64) static const std::byte kZeroPage[kSubPageBytes]{};
            return kZeroPage;
        }
        if (it->second < projectedBaselinePool.size()) {
            return projectedBaselinePool[it->second].data();
        }
        return nullptr;
    }

    void StoreProjectedBaseline(size_t page4kIdx, const std::byte* data, size_t len, bool isNonZero) noexcept
    {
        const size_t clampedLen = (std::min)(len, static_cast<size_t>(kSubPageBytes));
        try {
            const auto it = projectedBaselineSlots.find(page4kIdx);
            if (!isNonZero) {
                if (it != projectedBaselineSlots.end() &&
                    it->second != kProjectedBaselineZeroSlot &&
                    it->second < projectedBaselinePool.size()) {
                    const uint32_t oldSlot = it->second;
                    it->second = kProjectedBaselineZeroSlot;
                    projectedBaselineSlotOwner[oldSlot] = SIZE_MAX;
                    projectedBaselineFreeSlots.push_back(oldSlot);
                } else {
                    projectedBaselineSlots[page4kIdx] = kProjectedBaselineZeroSlot;
                }
                return;
            }
            if (!data || clampedLen == 0u) {
                return;
            }
            uint32_t slot = UINT32_MAX;
            if (it != projectedBaselineSlots.end() &&
                it->second != kProjectedBaselineZeroSlot &&
                it->second < projectedBaselinePool.size()) {
                slot = it->second;
            } else if (!projectedBaselineFreeSlots.empty()) {
                slot = projectedBaselineFreeSlots.back();
                projectedBaselineSlots[page4kIdx] = slot;
                projectedBaselineSlotOwner[slot] = page4kIdx;
                projectedBaselineFreeSlots.pop_back();
            } else {
                bool canGrow = false;
                if (projectedBaselinePool.size() < kMaxProjectedBaselineNonZeroPages) {
                    const size_t prevGlobal =
                        g_globalProjectedBaselinePages.fetch_add(1u, std::memory_order_relaxed);
                    if (prevGlobal < kMaxGlobalProjectedBaselinePages) {
                        canGrow = true;
                    } else {
                        g_globalProjectedBaselinePages.fetch_sub(1u, std::memory_order_relaxed);
                    }
                }
                if (canGrow) {
                    try {
                        slot = static_cast<uint32_t>(projectedBaselinePool.size());
                        projectedBaselinePool.emplace_back();
                        projectedBaselineSlotOwner.push_back(page4kIdx);
                        projectedBaselineSlots[page4kIdx] = slot;
                    } catch (...) {
                        if (projectedBaselinePool.size() > slot) {
                            projectedBaselinePool.pop_back();
                        }
                        if (projectedBaselineSlotOwner.size() > slot) {
                            projectedBaselineSlotOwner.pop_back();
                        }
                        g_globalProjectedBaselinePages.fetch_sub(1u, std::memory_order_relaxed);
                        throw;
                    }
                } else if (!projectedBaselinePool.empty()) {
                    // Pool or global cap reached: ring-evict one slot so hot active
                    // pages continue to support exact changed_runs CPU reclaim.
                    const uint32_t poolCount = static_cast<uint32_t>(projectedBaselinePool.size());
                    slot = projectedBaselineEvictCursor % poolCount;
                    projectedBaselineEvictCursor = (slot + 1u) % poolCount;
                    const size_t evictedPage = projectedBaselineSlotOwner[slot];
                    if (evictedPage != SIZE_MAX) {
                        const auto evIt = projectedBaselineSlots.find(evictedPage);
                        if (evIt != projectedBaselineSlots.end() && evIt->second == slot) {
                            projectedBaselineSlots.erase(evIt);
                        }
                    }
                    projectedBaselineSlotOwner[slot] = page4kIdx;
                    projectedBaselineSlots[page4kIdx] = slot;
                } else {
                    if (it != projectedBaselineSlots.end()) {
                        projectedBaselineSlots.erase(it);
                    }
                    return;
                }
            }
            auto& dst = projectedBaselinePool[slot];
            std::memcpy(dst.data(), data, clampedLen);
            if (clampedLen < dst.size()) {
                std::memset(dst.data() + clampedLen, 0, dst.size() - clampedLen);
            }
        } catch (...) {
            EraseProjectedBaseline(page4kIdx);
        }
    }
};

struct DirtySlice {
    // Destination relative to the title window. Apply the native binding offset
    // only when recording a copy or writing the native mapping.
    UINT64 dstOffset = 0ull;
    size_t payloadOffset = 0u;
    UINT64 bytes = 0ull;
};

struct DeferredBufferRef {
    std::weak_ptr<BufferSyncRecord> record;
    const BufferSyncRecord* recordRaw = nullptr;
    ID3D12Resource* nativeBuffer = nullptr;
    UINT64 titleBaseAddr = 0ull;
    UINT64 backingBytes = 0ull;
    UINT64 begin = 0ull;
    UINT64 end = 0ull;
    bool requireGpuReadOnlyUpload = false;
    UmaBufferBinding binding;
};

struct ThreadStagingBlock {
    std::mutex stateMutex;
    ID3D12Device* device = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::byte* mapped = nullptr;
    UINT64 capacity = 0ull;
    UINT64 used = 0ull;
    UINT64 resetEpoch = 0ull;
    UINT64 nextBlockBytes = 0ull;
    bool registered = false;

    ~ThreadStagingBlock() noexcept;
    void Reset() noexcept;
    bool Allocate(ID3D12Device& reqDevice, UINT64 bytes,
                  Microsoft::WRL::ComPtr<ID3D12Resource>& outResource, std::byte*& outPtr,
                  UINT64& outOffset, bool& outNeedsUnmap) noexcept;
};

extern RefreshStatsAtomics g_stats;

struct ThreadLocalScratch {
    struct CoalescedBufferSpan {
        ID3D12Resource* res = nullptr;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 begin = 0ull;
        UINT64 end = 0ull;
        UINT64 bindingToken = 0ull;
        UINT64 nativeBaseOffset = 0ull;
        bool isProjectedBuffer = false;

        [[nodiscard]] bool operator==(const CoalescedBufferSpan& other) const noexcept = default;
    };

    struct FastResAccumSlot {
        ID3D12Resource* res = nullptr;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 width = 0ull;
        UINT64 bindingToken = 0ull;
        uint32_t gen = 0u;
        uint32_t firstSpanIdx = 0u;
        uint32_t lastSpanIdx = 0u;
        uint16_t spanCount = 0u;
        uint8_t valid = 0u;
        uint8_t coversFullBuffer = 0u;
    };

    static constexpr size_t kSimpleTableCacheSets = 512u;
    static constexpr size_t kSimpleTableCacheWays = 4u;
    static constexpr size_t kSimpleTableCacheEntries = kSimpleTableCacheSets * kSimpleTableCacheWays;
    static_assert((kSimpleTableCacheSets & (kSimpleTableCacheSets - 1u)) == 0u);
    struct SimpleTableCacheEntry {
        struct RecordedListSlot {
            const void* listKey = nullptr;
            UINT64 listIdentity = 0ull;
            UINT64 listGen = 0ull;
            UINT64 forgetEpoch = 0ull;
            ID3D12Device* device = nullptr;
        };
        UINT64 resetEpoch = 0ull;
        UINT scanLimit = 0u;
        UINT srvTokenCount = 0u;
        UINT64 tokenDigestLo = 0ull;
        UINT64 tokenDigestHi = 0ull;
        UINT64 bridgeGeneration = 0ull;
        UINT64 registryMutationEpoch = 0ull;
        UINT64 pendingHistoryEpoch = 0ull;
        std::array<RecordedListSlot, 2u> lastRecorded{};
        uint8_t lastRecordedNext = 0u;
        std::vector<CoalescedBufferSpan> spans;
        std::vector<std::weak_ptr<const void>> lifetimes;
        bool hasPendingRaw = false;
        bool valid = false;
        // True only when every scanned SRV was fully accounted for at build
        // time (no unresolved or registration-less negative dependencies).
        bool proofEligible = false;

        void ClearLastRecorded() noexcept
        {
            lastRecorded = {};
            lastRecordedNext = 0u;
        }
    };

    static constexpr size_t kSummaryPlanCacheSets = 256u;
    static constexpr size_t kSummaryPlanCacheWays = 2u;
    static constexpr size_t kSummaryPlanCacheEntries = kSummaryPlanCacheSets * kSummaryPlanCacheWays;
    static_assert((kSummaryPlanCacheSets & (kSummaryPlanCacheSets - 1u)) == 0u);
    struct SummaryPlanCacheEntry {
        uint64_t summaryId = 0ull;
        UINT coveredLimit = 0u;
        UINT64 resetEpoch = 0ull;
        UINT64 registryInstanceGen = 0ull;
        UINT64 registryEpoch = 0ull;
        std::vector<CoalescedBufferSpan> spans;
        bool valid = false;
    };

    static constexpr size_t kTokenInspectCacheSets = 512u;
    static constexpr size_t kTokenInspectCacheWays = 2u;
    static constexpr size_t kTokenInspectCacheEntries = kTokenInspectCacheSets * kTokenInspectCacheWays;
    static_assert((kTokenInspectCacheSets & (kTokenInspectCacheSets - 1u)) == 0u);
    struct TokenInspectCacheEntry {
        pc_compat::ScarlettDescriptorBridge::CpuMirrorToken token{};
        UINT64 resetEpoch = 0ull;
        UINT64 bridgeGeneration = 0ull;
        UINT64 registryMutationEpoch = 0ull;
        UINT64 pendingHistoryEpoch = 0ull;
        ID3D12Resource* res = nullptr;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 bindingToken = 0ull;
        UINT64 width = 0ull;
        UINT64 byteOffset = 0ull;
        UINT64 byteEnd = 0ull;
        UINT64 nativeBaseOffset = 0ull;
        std::weak_ptr<const void> lifetime;
        uint8_t kind = 0u; // 0 = empty, 1 = non-buffer, 2 = resolved buffer
        bool isPending = false;
        bool isProjectedBuffer = false;
    };

    static constexpr size_t kFastResMapSlots = 256u;
    static_assert((kFastResMapSlots & (kFastResMapSlots - 1u)) == 0u);

    struct TlsRegistryInstanceTracker {
        const pc_compat::ScarlettResourceAddressRegistry* lastReg = nullptr;
        std::weak_ptr<const void> lastLifetime;
        UINT64 instanceGen = 0ull;

        [[nodiscard]] UINT64 InstanceGenFor(
            const pc_compat::ScarlettResourceAddressRegistry* reg) noexcept;
    };

    struct CmdListBindingCache {
        static constexpr size_t kSlots = 256u;
        static constexpr size_t kSummaryDedupSlots = 64u;
        static constexpr size_t kListSlots = 4u;
        static_assert((kSlots & (kSlots - 1u)) == 0u);
        static_assert((kSummaryDedupSlots & (kSummaryDedupSlots - 1u)) == 0u);
        static_assert((kListSlots & (kListSlots - 1u)) == 0u);
        struct Entry {
            ID3D12Resource* inputResource = nullptr;
            ID3D12Resource* nativeBuffer = nullptr;
            UINT64 titleBaseAddr = 0ull;
            UINT64 backingBytes = 0ull;
            UINT64 bindingToken = 0ull;
            UINT64 nativeBaseOffset = 0ull;
            UINT64 clampedSpan = 0ull;
            UINT64 coveredBegin = 0ull;
            UINT64 coveredEnd = 0ull;
            UINT64 registryInstanceGen = 0ull;
            UINT64 registryEpoch = 0ull;
            std::weak_ptr<BufferSyncRecord> record;
            uint8_t skipKind = 0u;
            bool isProjectedBuffer = false;
            bool requireGpuReadOnlyUpload = false;
        };
        struct SummaryDedupEntry {
            uint64_t summaryId = 0ull;
            UINT64 listGen = 0ull;
            UINT64 registryInstanceGen = 0ull;
            UINT64 registryEpoch = 0ull;
            UINT coveredLimit = 0u;
            uint32_t gen = 0u;
        };
        struct ListSlot {
            ID3D12Device* device = nullptr;
            const void* listKey = nullptr;
            UINT64 listIdentity = 0ull;
            UINT64 bucketGen = 0ull;
            UINT64 resetEpoch = 0ull;
            UINT64 forgetEpoch = 0ull;
            std::weak_ptr<void> bucketOpaque;
            uint32_t entryGen = 0u;
            std::array<uint32_t, kSlots> slotGen{};
            std::array<Entry, kSlots> entries{};
            std::array<SummaryDedupEntry, kSummaryDedupSlots> summaryDedup{};

            void ResetForList(
                ID3D12Device* dev, const void* key, UINT64 id, UINT64 gen,
                UINT64 curResetEp, UINT64 curForgetEp) noexcept
            {
                device = dev;
                listKey = key;
                listIdentity = id;
                bucketGen = gen;
                resetEpoch = curResetEp;
                forgetEpoch = curForgetEp;
                bucketOpaque.reset();
                ++entryGen;
                if (entryGen == 0u) {
                    slotGen.fill(0u);
                    for (auto& sd : summaryDedup) {
                        sd.gen = 0u;
                    }
                    entryGen = 1u;
                }
            }
        };
        std::array<ListSlot, kListSlots> lists{};
        size_t nextVictim = 0u;

        [[nodiscard]] ListSlot& AcquireListSlot(
            ID3D12Device* dev, const void* key, UINT64 id, UINT64 gen,
            UINT64 curResetEp, UINT64 curForgetEp) noexcept
        {
            for (auto& s : lists) {
                if (s.listKey == key && s.listIdentity == id &&
                    s.bucketGen == gen && s.device == dev) {
                    if (s.resetEpoch != curResetEp || s.forgetEpoch != curForgetEp) {
                        s.ResetForList(dev, key, id, gen, curResetEp, curForgetEp);
                    }
                    return s;
                }
            }
            auto& victim = lists[nextVictim++ & (kListSlots - 1u)];
            if (victim.listKey != nullptr) {
                g_stats.listSlotEvictions.fetch_add(1ull, std::memory_order_relaxed);
            }
            victim.ResetForList(dev, key, id, gen, curResetEp, curForgetEp);
            return victim;
        }
    };

    struct RootVaLookupCache {
        static constexpr size_t kSlots = 64u;
        static_assert((kSlots & (kSlots - 1u)) == 0u);
        struct Entry {
            const ID3D12Resource* nativeBuffer = nullptr;
            UINT64 titleVa = 0ull;
            UINT64 expectedBindingToken = 0ull;
            UINT64 registryInstanceGen = 0ull;
            UINT64 registryEpoch = 0ull;
            UINT64 resetEpoch = 0ull;
            UINT64 baseAddress = 0ull;
            UINT64 backingBytes = 0ull;
            UINT64 offset = 0ull;
            UINT64 token = 0ull;
            UINT64 nativeBaseOffset = 0ull;
            bool isProjectedBuffer = false;
            bool valid = false;
        };
        std::array<Entry, kSlots> entries{};
    };

    std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken, kMaxTableScanSlots> tableTokens{};
    std::array<uint16_t, kMaxTableScanSlots> tableSrvIndices{};
    std::array<uint16_t, kMaxTableScanSlots> inspectedSrvIndices{};
    std::array<uint32_t, kMaxTableScanSlots> inspectedSrvGen{};
    uint32_t inspectedSrvCurGen = 0u;
    std::array<FastResAccumSlot, kFastResMapSlots> fastResMap{};
    uint32_t fastResMapGen = 0u;
    std::array<SimpleTableCacheEntry, kSimpleTableCacheEntries> tableCache{};
    std::array<SummaryPlanCacheEntry, kSummaryPlanCacheEntries> summaryPlanCache{};
    std::array<TokenInspectCacheEntry, kTokenInspectCacheEntries> tokenInspectCache{};
    TlsRegistryInstanceTracker registryTracker{};
    CmdListBindingCache listBindingCache{};
    RootVaLookupCache rootVaCache{};
    std::vector<CoalescedBufferSpan> tableSpans;
    std::vector<std::shared_ptr<const void>> tablePinnedLifetimes;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> tableHeldResources;
    std::vector<std::weak_ptr<const void>> tablePlanLifetimes;
    std::vector<pc_compat::ScarlettDescriptorBridge::DirectBufferSrvEntry> bindlessEntries;

    ID3D12Device* cachedDescIncDevice = nullptr;
    UINT cachedDescIncStride = 0u;

    ThreadStagingBlock staging{};
    std::vector<std::byte> pageReadBuf;
    std::vector<std::byte> dirtyPayload;
    std::vector<DirtySlice> dirtySlices;
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> gpuWrittenRanges;
    std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange> nativeWwDirty;
    std::vector<std::pair<size_t, UINT64>> wwDirtyPages;
    std::vector<DeferredBufferRef> submitBatchRefs;

    uint32_t NextFastResMapGen() noexcept;
    FastResAccumSlot* FindOrInsertFastResSlot(
        ID3D12Resource* res, uint32_t gen, bool& outInserted) noexcept;
};

extern std::atomic<UINT64> g_resetEpoch;
extern std::atomic<UINT64> g_streamingPoolRemapEpoch;
extern std::atomic<UINT64> g_listForgetEpoch;

void EnsureDirectStorageNotifyConnected() noexcept;
pc_compat::ScarlettWriteWatchJournal& GetWriteWatchJournal() noexcept;
UINT64 QueryXMemMappingGenerationFast() noexcept;
bool QueryXMemSectionRangeEpochFast(
    UINT64 startVa, UINT64 byteSize, XmemMultiSectionRangeEpochToken& outToken) noexcept;
bool QueryXMemBufferSectionRangeEpochFast(
    UINT64 titleBaseAddr, UINT64 cpuBaseAddr, UINT64 byteSize,
    XmemMultiSectionRangeEpochToken& outToken) noexcept;
bool IsXMemSectionRangeUnchangedFast(const XmemMultiSectionRangeEpochToken& token) noexcept;
bool ReadTitleUmaRange(UINT64 titleVa, std::byte* dst, size_t bytes) noexcept;
bool ResolveContiguousCpuRange(UINT64 titleStart, UINT64 bytes, UINT64& outCpuStart) noexcept;
bool HasNonZeroBytes(const std::byte* data, size_t bytes) noexcept;
UINT64 HashAndProbePage(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept;
UINT64 HashAndProbePageFastWb(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept;
UINT64 HashAndProbePageWbAvx2(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept;
UINT64 HashAndProbePageForDomain(const std::byte* data, size_t bytes, bool& outHasNonZero, bool fastWb) noexcept;
bool HashAndProbeCpuUmaRangeGuarded(
    UINT64 cpuVa, size_t bytes, UINT64& outHash, bool& outHasNonZero, bool fastWb = false) noexcept;
// On full-hash success, also reports each page's all-zero flag in the same pass; outAllZero is optional (nullptr means not needed),
// valid only when returning true (whole-span full hash); callers must not read it on failure.
bool HashAndProbeBlockPagesGuarded(
    UINT64 baseCpuVa,
    size_t pageCount,
    UINT64 lastPageBytes,
    bool fastWb,
    UINT64* outHashes,
    bool* outAllZero = nullptr) noexcept;
bool CopyCpuUmaRangeGuarded(UINT64 cpuVa, std::byte* dst, size_t bytes) noexcept;
[[nodiscard]] bool ComputePartialGpuSubrangeHash(
    const std::byte* pageData,
    UINT64 pageOff,
    UINT64 pageLen,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& gpuRanges,
    UINT64& outRangeKey,
    UINT64& outSubHash) noexcept;

std::shared_ptr<BufferSyncRecord> AcquireBufferRecord(
    ID3D12Resource* nativeBuffer, const UmaBufferBinding& binding) noexcept;
std::shared_ptr<BufferSyncRecord> FindBufferRecord(ID3D12Resource* nativeBuffer) noexcept;
bool InitializeBufferRecordLocked(
    BufferSyncRecord& rec,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    const UmaBufferBinding& binding,
    bool isInPlaceHint,
    bool deferUntilReferenced,
    bool hasValidCmdListForDefault,
    bool forceRescan,
    bool& outDeferredLazy,
    bool& outWholeGpuWrittenSkip) noexcept;

// Deferred per-command-list reference recording (O(1) recording-time hot path).
[[nodiscard]] bool RecordListDeferredBufferRefWithBucket(
    std::weak_ptr<void>& ioBucketOpaque,
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    const std::shared_ptr<BufferSyncRecord>& record,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 begin,
    UINT64 end,
    bool requireGpuReadOnlyUpload,
    const UmaBufferBinding& binding) noexcept;

void CollectSubmissionBatchForLists(
    ID3D12Device* device,
    std::span<const UmaSubmittedListKey> submittedLists,
    std::vector<DeferredBufferRef>* outRefs,
    std::vector<DeferredGpuWriteRange>* outGpuWrites) noexcept;

void MergeGpuWriteRangesInPlace(std::vector<DeferredGpuWriteRange>& writes) noexcept;
void PublishMergedGpuWriteRanges(std::span<const DeferredGpuWriteRange> writes) noexcept;

void ForgetDeferredRefsForList(const void* listKey) noexcept;
void ForgetDeferredRefsForDevice(ID3D12Device* device) noexcept;

ThreadLocalScratch* TryGetTlsScratch() noexcept;
ThreadLocalScratch* PeekTlsScratch() noexcept;

bool EnqueueUmaBufferPrologueCopies(
    ID3D12Device* device,
    const std::shared_ptr<BufferSyncRecord>& record,
    const UmaBufferBinding& binding,
    ID3D12Resource* dstBuffer,
    ID3D12Resource* srcStaging,
    UINT64 stagingOffset,
    std::span<const DirtySlice> slices) noexcept;

void AccumulateCoalescedBufferSpan(
    std::vector<ThreadLocalScratch::CoalescedBufferSpan>& spans,
    bool& needsSpanSort,
    ThreadLocalScratch::FastResAccumSlot* slot,
    ID3D12Resource* resPtr,
    UINT64 baseAddr,
    UINT64 backingBytesVal,
    UINT64 widthVal,
    UINT64 byteOffset,
    UINT64 byteEnd,
    UINT64 bindingToken = 0ull,
    UINT64 nativeBaseOffset = 0ull,
    bool isProjectedBuffer = false);

size_t CoalesceBufferSpansInPlace(
    std::vector<ThreadLocalScratch::CoalescedBufferSpan>& spans,
    bool needsSpanSort) noexcept;

struct BatchSyncContext {
    UINT64 curXmemGen = 0ull;
    UINT64 curStreamRemapEpoch = 0ull;
    UINT64 quiescentRadixEpoch = 0ull;
    bool haveQuiescentRadixEpoch = false;
    bool phaseProfileEnabled = false;
};

struct BatchStatDelta {
    UINT64 writeWatchSkips = 0ull;
    UINT64 roGuardCleanSkips = 0ull;
    UINT64 sharedLockHits = 0ull;
};

// Appends any deferred GPU buffer writes recorded on listKey (expanded across
// WritableBufferTileLayout aliases when tiled, clipped and rebased to
// [0, effectiveSpan)) into outRanges/outWhole. Returns true iff any overlap was added.
[[nodiscard]] bool AppendListDeferredGpuWriteRanges(
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    const ID3D12Resource* nativeBuffer,
    UINT64 nativeBaseOffset,
    UINT64 effectiveSpan,
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& outRanges,
    bool& outWhole) noexcept;

// Core buffer sync engine shared by immediate RefreshUmaBufferRange and
// submission-grouped ExecuteSubmissionUmaPlan.
// When preDrainedRadixEpoch != 0, XMem WW was already bulk-drained once for the batch.
UmaBufferRefreshResult SyncBufferRangeNow(
    const UmaBufferRefreshContext& ctx,
    const std::shared_ptr<BufferSyncRecord>& rec,
    const UmaBufferBinding& binding,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    UINT64 preDrainedRadixEpoch,
    uint32_t* ioRoArmBudget = nullptr,
    const BatchSyncContext* batchSync = nullptr,
    BatchStatDelta* ioStats = nullptr) noexcept;

} // namespace pc_compat::d3d12_internal::uma_refresh_detail
