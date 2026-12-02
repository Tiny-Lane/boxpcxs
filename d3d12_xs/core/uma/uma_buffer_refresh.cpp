#include "uma_buffer_refresh_internal.h"

#include "../../scarlett_compute_binding.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::uma_refresh_detail {
namespace {

using Microsoft::WRL::ComPtr;

constexpr size_t kMaxHotSubPageEntriesPerBuffer = 2048u;
constexpr size_t kMaxPiece16kEntriesPerBuffer = 4096u;
constexpr UINT32 kQuiescentCleanRounds = 2u;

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

UINT16 CoarseTickSec(UINT64 tickMs) noexcept
{
    return static_cast<UINT16>((tickMs >> 10u) & 0xFFFFu);
}

bool IsCoarseTickReached(UINT16 nowSec, UINT16 targetSec) noexcept
{
    return static_cast<int16_t>(nowSec - targetSec) >= 0;
}

} // namespace

UmaBufferRefreshResult RefreshUmaBufferRangeInternal(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    bool* outInStreamingPool,
    bool* outUsedRoGuard,
    uint32_t* outWwStripeMask,
    uint8_t* outCleanClass,
    std::shared_ptr<const BufferState>* outBufferState) noexcept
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
    if (outCleanClass) {
        *outCleanClass = 0u;
    }
    if (outBufferState) {
        outBufferState->reset();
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
        if (outCleanClass) {
            *outCleanClass = 2u;
        }
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    auto& tls = GetTlsScratch();
    const bool profEnabled = IsUmaPhaseProfileEnabled();
    enum class RangeProfStage : uint8_t {
        Memo = 0u,
        Shared = 1u,
        Clean = 2u,
        Loop = 3u,
        Upload = 4u,
    };
    struct RangeProfTracker {
        bool enabled = false;
        RangeProfStage stage = RangeProfStage::Memo;
        UINT64 stageStart = 0ull;
        UINT64 memoTicks = 0ull;
        UINT64 lockTicks = 0ull;
        UINT64 sharedTicks = 0ull;
        UINT64 cleanTicks = 0ull;
        UINT64 wwTicks = 0ull;
        UINT64 loopTicks = 0ull;
        UINT64 hashTicks = 0ull;
        UINT64 uploadTicks = 0ull;
        UINT64 exclCalls = 0ull;
        UINT64 wwCalls = 0ull;
        UINT64 roArmCalls = 0ull;
        UINT64 roLoopCleanPages = 0ull;
        UINT64 revalCalls = 0ull;

        void SwitchTo(RangeProfStage next) noexcept
        {
            if (!enabled) {
                return;
            }
            const UINT64 now = UmaQpcNow();
            const UINT64 dt = now - stageStart;
            Accum(stage, dt);
            stage = next;
            stageStart = now;
        }
        void AddSub(UINT64& bucket, UINT64 dt) noexcept
        {
            if (!enabled || dt == 0ull) {
                return;
            }
            bucket += dt;
            stageStart += dt;
        }
        void Accum(RangeProfStage s, UINT64 dt) noexcept
        {
            switch (s) {
            case RangeProfStage::Memo: memoTicks += dt; break;
            case RangeProfStage::Shared: sharedTicks += dt; break;
            case RangeProfStage::Clean: cleanTicks += dt; break;
            case RangeProfStage::Loop: loopTicks += dt; break;
            case RangeProfStage::Upload: uploadTicks += dt; break;
            }
        }
        ~RangeProfTracker() noexcept
        {
            if (!enabled) {
                return;
            }
            const UINT64 now = UmaQpcNow();
            if (now > stageStart) {
                Accum(stage, now - stageStart);
            }
            if (memoTicks) g_stats.profRangeMemoTicks.fetch_add(memoTicks, std::memory_order_relaxed);
            if (lockTicks) g_stats.profRangeLockTicks.fetch_add(lockTicks, std::memory_order_relaxed);
            if (sharedTicks) g_stats.profRangeSharedTicks.fetch_add(sharedTicks, std::memory_order_relaxed);
            if (cleanTicks) g_stats.profRangeCleanTicks.fetch_add(cleanTicks, std::memory_order_relaxed);
            if (wwTicks) g_stats.profRangeWwTicks.fetch_add(wwTicks, std::memory_order_relaxed);
            if (loopTicks) g_stats.profRangeLoopTicks.fetch_add(loopTicks, std::memory_order_relaxed);
            if (hashTicks) g_stats.profRangeHashTicks.fetch_add(hashTicks, std::memory_order_relaxed);
            if (uploadTicks) g_stats.profRangeUploadTicks.fetch_add(uploadTicks, std::memory_order_relaxed);
            if (exclCalls) g_stats.profExclCalls.fetch_add(exclCalls, std::memory_order_relaxed);
            if (wwCalls) g_stats.profWwCalls.fetch_add(wwCalls, std::memory_order_relaxed);
            if (roArmCalls) g_stats.profRoArmCalls.fetch_add(roArmCalls, std::memory_order_relaxed);
            if (roLoopCleanPages) g_stats.profRoLoopCleanPages.fetch_add(roLoopCleanPages, std::memory_order_relaxed);
            if (revalCalls) g_stats.profRevalCalls.fetch_add(revalCalls, std::memory_order_relaxed);
        }
    } rprof;
    if (profEnabled) {
        rprof.enabled = true;
        rprof.stageStart = UmaQpcNow();
    }
    auto& dsTracker = GetDirectStorageDirtyTracker();
    auto& remapTracker = GetStreamingRemapTracker();
    auto& roDisarmTracker = GetRoDisarmTracker();
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    const UINT64 curResetEpoch = g_resetEpoch.load(std::memory_order_acquire);
    const UINT64 curDsGlobalSeq = dsTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curDsNonStreamSeq = dsTracker.nonStreamingSeq.load(std::memory_order_acquire);
    const UINT64 curPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    const UINT64 curRoDisarmSeq = roDisarmTracker.globalSeq.load(std::memory_order_acquire);
    const UINT64 curGpuOwnershipEpoch = pc_compat::GpuWrittenResourceTracker::Instance().CpuReclaimEpoch();
    UINT64 cachedXmemMapGen = UINT64_MAX;
    const auto getXmemMapGen = [&]() noexcept -> UINT64 {
        if (cachedXmemMapGen == UINT64_MAX) {
            cachedXmemMapGen = QueryXMemMappingGenerationFast();
        }
        return cachedXmemMapGen;
    };
    bool memoInStreaming = false;
    bool memoUsesRoGuard = false;
    bool memoEventProtected = false;
    bool memoHasGpuWritten = false;
    std::shared_ptr<const BufferState> memoBufferState;
    if (auto* memo = (!ctx.forceRescan && ctx.listKey != nullptr) ? tls.EnsureMemo() : nullptr;
        memo != nullptr &&
        memo->Contains(nativeBuffer, titleBaseAddr,
                          offsetBytes, rangeBytes, curResetEpoch,
                          curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, cachedXmemMapGen,
                          curRoDisarmSeq, curGpuOwnershipEpoch, roGuard,
                          dsTracker, remapTracker, roDisarmTracker,
                          &memoInStreaming, &memoUsesRoGuard, &memoEventProtected,
                          &memoHasGpuWritten, outBufferState ? &memoBufferState : nullptr)) {
        if (outInStreamingPool) {
            *outInStreamingPool = memoInStreaming;
        }
        if (outUsedRoGuard) {
            *outUsedRoGuard = memoUsesRoGuard;
        }
        if (outCleanClass) {
            *outCleanClass = memoEventProtected
                ? (memoHasGpuWritten ? uint8_t{3u} : uint8_t{2u})
                : uint8_t{0u};
        }
        if (outBufferState) {
            *outBufferState = std::move(memoBufferState);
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
    const auto setOutState = [&]() noexcept {
        if (outBufferState) {
            *outBufferState = state;
        }
    };

    // Concurrent reader fast path under std::shared_lock: validate already-landed clean
    // states (inPlace, readback, CleanSpanEntry, wholeBufferUniformWw, wholeGpuWritten)
    // without serializing multiple compute threads reading the same shared buffer.
    // Never mutate non-atomic BufferState or CleanSpanEntry fields here; upgrade to
    // std::unique_lock below on any miss, mixed span, dirty page, or state installation.
    bool sharedHasGpuSnapshot = false;
    UINT64 sharedGpuShardEpoch = UINT64_MAX;
    bool sharedWholeGpuWritten = false;
    HRESULT sharedGpuSnapshotHr = S_FALSE;
    {
        const UINT64 tShLock0 = profEnabled ? UmaQpcNow() : 0ull;
        std::shared_lock<std::shared_mutex> readLock(state->syncMutex);
        if (profEnabled) {
            rprof.AddSub(rprof.lockTicks, UmaQpcNow() - tShLock0);
            rprof.SwitchTo(RangeProfStage::Shared);
        }
        const bool identityMatches =
            state->initialized &&
            state->titleBaseAddr == titleBaseAddr &&
            state->backingBytes == backingBytes &&
            state->alive.load(std::memory_order_acquire);
        if (identityMatches) {
            if (state->isInPlace) {
                if (!ctx.forceRescan && ctx.listKey != nullptr) {
                    if (auto* memo = tls.EnsureMemo()) {
                        memo->Record(state, nativeBuffer, titleBaseAddr,
                                    offsetBytes, rangeBytes, curResetEpoch,
                                    curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, 0ull,
                                    0ull, curRoDisarmSeq, curGpuOwnershipEpoch,
                                    false, false, /*eventProtected=*/true, /*hasGpuWritten=*/false);
                    }
                }
                if (outCleanClass) {
                    *outCleanClass = 2u;
                }
                setOutState();
                g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
                result.status = UmaBufferRefreshStatus::UpToDate;
                return result;
            }
            if (state->isReadbackHeap) {
                setOutState();
                g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
                result.status = UmaBufferRefreshStatus::SkippedReadbackHeap;
                return result;
            }
            if (state->landed) {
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
                const size_t firstPage = static_cast<size_t>(offsetBytes >> pageShift);
                const size_t lastPage = static_cast<size_t>((offsetBytes + clampedLen - 1ull) >> pageShift);
                if (firstPage >= state->pages.size() || lastPage >= state->pages.size()) {
                    result.status = UmaBufferRefreshStatus::SkippedInvalid;
                    return result;
                }
                if (!state->isCpuWritableHeap) {
                    if (!ctx.cmdList || (!ctx.deferGpuCopyToPrologue && !ctx.transferResources) ||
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
                const bool checkGpuWritten =
                    (!state->isCpuWritableHeap || state->heapType == D3D12_HEAP_TYPE_GPU_UPLOAD);
                auto& gpuWritten = pc_compat::GpuWrittenResourceTracker::Instance();
                bool wholeGpuWritten = false;
                HRESULT gpuSnapshot = S_FALSE;
                if (checkGpuWritten) {
                    const UINT64 curGpuShardEpoch = gpuWritten.ShardWriteEpoch(nativeBuffer);
                    if (state->cachedNoGpuWriteEpoch.load(std::memory_order_acquire) == curGpuShardEpoch) {
                        tls.gpuWrittenRanges.clear();
                        gpuSnapshot = S_FALSE;
                    } else {
                        gpuSnapshot = gpuWritten.GetRangeSnapshot(nativeBuffer, tls.gpuWrittenRanges, wholeGpuWritten);
                        if (gpuSnapshot == S_FALSE && curGpuShardEpoch != UINT64_MAX) {
                            state->cachedNoGpuWriteEpoch.store(curGpuShardEpoch, std::memory_order_release);
                        } else if (gpuSnapshot == S_OK) {
                            state->cachedNoGpuWriteEpoch.store(UINT64_MAX, std::memory_order_release);
                        }
                    }
                    if (SUCCEEDED(gpuSnapshot) && curGpuShardEpoch != UINT64_MAX) {
                        sharedHasGpuSnapshot = true;
                        sharedGpuShardEpoch = curGpuShardEpoch;
                        sharedWholeGpuWritten = wholeGpuWritten;
                        sharedGpuSnapshotHr = gpuSnapshot;
                    }
                }
                if (FAILED(gpuSnapshot)) {
                    g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                    result.status = UmaBufferRefreshStatus::Error;
                    return result;
                }
                const bool hasGpuWrittenRanges = (gpuSnapshot == S_OK);
                const UINT64 bufferTitleEnd = (effectiveSpan <= UINT64_MAX - titleBaseAddr)
                    ? (titleBaseAddr + effectiveSpan)
                    : UINT64_MAX;
                const bool roGuardGlobalEnabled = pc_compat::ScarlettReadOnlyPageGuard::IsEnabled();
                const UINT64 spanStartVa = titleBaseAddr + spanStart;
                const UINT64 spanEndVa = titleBaseAddr + spanEnd;
                const UINT64 spanFirstRoPage = spanStartVa & ~(kTitlePageBytes - 1ull);
                const UINT64 spanLastRoPage = (spanEndVa - 1ull) & ~(kTitlePageBytes - 1ull);
                const bool spanAllPagesRoGuardable =
                    spanFirstRoPage >= titleBaseAddr &&
                    spanLastRoPage < bufferTitleEnd &&
                    (bufferTitleEnd - spanLastRoPage) >= kTitlePageBytes;
                const UINT64 firstInteriorRoPage = (spanStartVa <= UINT64_MAX - (kTitlePageBytes - 1ull))
                    ? ((spanStartVa + (kTitlePageBytes - 1ull)) & ~(kTitlePageBytes - 1ull))
                    : 0ull;
                const bool largeSpanHasInteriorRoPages =
                    (pageShift == kLargePageShift) &&
                    firstInteriorRoPage >= titleBaseAddr &&
                    firstInteriorRoPage < spanEndVa &&
                    firstInteriorRoPage < bufferTitleEnd &&
                    (bufferTitleEnd - firstInteriorRoPage) >= kTitlePageBytes;
                constexpr UINT64 kSmallBidirectionalWwThreshold = 256ull * 1024ull;
                const bool hasPartialGpuWrittenRanges = hasGpuWrittenRanges && !wholeGpuWritten;
                const bool smallPartialGpuWw =
                    hasPartialGpuWrittenRanges &&
                    !inStreamingPool &&
                    !state->wwUnsupported &&
                    effectiveSpan <= kSmallBidirectionalWwThreshold;
                const bool preferRoGuardOverWw =
                    !inStreamingPool &&
                    roGuardGlobalEnabled &&
                    !state->preferWriteWatchOverRo &&
                    !smallPartialGpuWw &&
                    (spanAllPagesRoGuardable || largeSpanHasInteriorRoPages);

                bool hasSpanCanon = false;
                UINT64 spanCanonFirst = 0ull;
                UINT64 spanCanonLast = UINT64_MAX;
                UINT64 spanAltFirst = 0ull;
                UINT64 spanAltLast = 0ull;
                const auto ensureSpanCanon = [&]() noexcept {
                    if (!hasSpanCanon) {
                        CanonicalizeTitleRangePages(titleBaseAddr + spanStart, spanBytes, spanCanonFirst, spanCanonLast);
                        ComputeTitleRangeAltAliasPages(
                            titleBaseAddr + spanStart, spanBytes, inStreamingPool, spanAltFirst, spanAltLast);
                        hasSpanCanon = true;
                    }
                };

                // Shared-lock Fast Path 1: fully clean CleanSpanEntry hit via FaultLogRing.
                const UINT64 streamXmemMapGen = inStreamingPool ? getXmemMapGen() : 0ull;
                if (!ctx.forceRescan && !smallPartialGpuWw &&
                    (!inStreamingPool || streamXmemMapGen != 0ull)) {
                    const uint8_t wantStream = inStreamingPool ? uint8_t{1u} : uint8_t{0u};
                    const UINT64 expectedDsSeq = inStreamingPool ? curDsGlobalSeq : curDsNonStreamSeq;
                    for (auto& cs : state->cleanSpans) {
                        if (cs.valid == 0u ||
                            cs.inStreamingPool != wantStream ||
                            firstPage < cs.firstPage ||
                            lastPage > cs.lastPage) {
                            continue;
                        }
                        if ((cs.gpuWrittenPages != 0u && cs.gpuOwnershipEpoch != curGpuOwnershipEpoch) ||
                            (hasGpuWrittenRanges && cs.gpuWrittenPages == 0u)) {
                            continue;
                        }
                        if (cs.eventProtected == 0u &&
                            (cs.unprotectedCount == 0u ||
                             cs.unprotectedCount > BufferState::CleanSpanEntry::kMaxUnprotectedPages)) {
                            continue;
                        }
                        if (inStreamingPool && cs.xmemMapGen != streamXmemMapGen) {
                            continue;
                        }
                        bool hasIntersectingUnprot = false;
                        for (uint8_t ui = 0u; ui < cs.unprotectedCount; ++ui) {
                            const size_t up = static_cast<size_t>(cs.unprotectedPages[ui]);
                            if (up >= firstPage && up <= lastPage) {
                                hasIntersectingUnprot = true;
                                break;
                            }
                        }
                        if (hasIntersectingUnprot) {
                            continue;
                        }

                        const bool exactSpan = (firstPage == cs.firstPage && lastPage == cs.lastPage);
                        const UINT64 curCsDsSeq = cs.dsSeq.load(std::memory_order_acquire);
                        const UINT64 curCsRemapEpoch = cs.remapEpoch.load(std::memory_order_acquire);
                        const UINT64 curCsRoDisarmSeq = cs.roDisarmSeq.load(std::memory_order_acquire);
                        const UINT64 curCsRoFaultSeq = cs.roFaultLogSeq.load(std::memory_order_acquire);
                        const bool dsChanged = (curCsDsSeq != expectedDsSeq);
                        const bool remapChanged = (inStreamingPool && curCsRemapEpoch != curPoolRemapEpoch);
                        const bool roDisarmChanged = (cs.anyRoGuard != 0u && curCsRoDisarmSeq != curRoDisarmSeq);
                        UINT64 qFirst = cs.canonFirst;
                        UINT64 qLast = cs.canonLast;
                        UINT64 qAltFirst = cs.altFirst;
                        UINT64 qAltLast = cs.altLast;
                        if (!exactSpan && (dsChanged || remapChanged || roDisarmChanged || cs.anyRoGuard != 0u)) {
                            ensureSpanCanon();
                            qFirst = spanCanonFirst;
                            qLast = spanCanonLast;
                            qAltFirst = spanAltFirst;
                            qAltLast = spanAltLast;
                        }
                        if (dsChanged) {
                            const bool dsOverlap = inStreamingPool
                                ? dsTracker.HasRangeOverlapSince(curCsDsSeq, expectedDsSeq, qFirst, qLast)
                                : dsTracker.HasNonStreamingRangeOverlapSince(
                                      curCsDsSeq, expectedDsSeq,
                                      cs.dsGlobalSeq.load(std::memory_order_acquire),
                                      qFirst, qLast);
                            if (dsOverlap) {
                                continue;
                            }
                        }
                        if (remapChanged &&
                            remapTracker.HasRangeOverlapSince(curCsRemapEpoch, curPoolRemapEpoch, qFirst, qLast)) {
                            continue;
                        }
                        bool roDisarmOverlapped = false;
                        if (roDisarmChanged) {
                            roDisarmOverlapped =
                                roDisarmTracker.HasRangeOverlapSince(curCsRoDisarmSeq, curRoDisarmSeq, qFirst, qLast);
                        }
                        UINT64 memoRoFaultSeq = 0ull;
                        UINT64 memoRoDisarmSeq = curRoDisarmSeq;
                        if (cs.anyRoGuard != 0u) {
                            uint64_t obsRoFaultSeq = curCsRoFaultSeq;
                            bool roFaultOverlap = false;
                            bool wholeCsRoClean = false;
                            if (!exactSpan &&
                                roGuard.CurrentFaultLogSeq() > curCsRoFaultSeq + 64ull &&
                                !roGuard.HasFaultOverlapRangesSince(
                                    curCsRoFaultSeq, cs.canonFirst, cs.canonLast,
                                    cs.altFirst, cs.altLast, &obsRoFaultSeq)) {
                                wholeCsRoClean = true;
                            } else {
                                roFaultOverlap = roGuard.HasFaultOverlapRangesSince(
                                    curCsRoFaultSeq, qFirst, qLast, qAltFirst, qAltLast, &obsRoFaultSeq);
                            }
                            if (roFaultOverlap || roDisarmOverlapped) {
                                const uint64_t preRevalFaultSeq = roGuard.CurrentFaultLogSeq();
                                const uint64_t preRevalDisarmSeq =
                                    roDisarmTracker.globalSeq.load(std::memory_order_acquire);
                                ++rprof.revalCalls;
                                if (state->RevalidateCleanSpanRoBlocks(cs, roGuard)) {
                                    // RevalidateCleanSpanRoBlocks validates the entire CleanSpanEntry.
                                    AtomicAdvanceMax(cs.roFaultLogSeq, preRevalFaultSeq);
                                    AtomicAdvanceMax(cs.roDisarmSeq, preRevalDisarmSeq);
                                    memoRoFaultSeq = preRevalFaultSeq;
                                    memoRoDisarmSeq = preRevalDisarmSeq;
                                } else {
                                    continue;
                                }
                            } else {
                                if (exactSpan || wholeCsRoClean) {
                                    if (obsRoFaultSeq > curCsRoFaultSeq) {
                                        AtomicAdvanceMax(cs.roFaultLogSeq, obsRoFaultSeq);
                                    }
                                    if (exactSpan && roDisarmChanged) {
                                        AtomicAdvanceMax(cs.roDisarmSeq, curRoDisarmSeq);
                                    }
                                }
                                memoRoFaultSeq = obsRoFaultSeq;
                            }
                        }
                        if (exactSpan) {
                            if (dsChanged) {
                                AtomicAdvanceMax(cs.dsSeq, expectedDsSeq);
                                AtomicAdvanceMax(cs.dsGlobalSeq, curDsGlobalSeq);
                            }
                            if (remapChanged) {
                                AtomicAdvanceMax(cs.remapEpoch, curPoolRemapEpoch);
                            }
                        }
                        if (outInStreamingPool) {
                            *outInStreamingPool = inStreamingPool;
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
                        const bool spanHasGpuWr = (cs.gpuWrittenPages != 0u);
                        if (outCleanClass) {
                            *outCleanClass = spanHasGpuWr ? uint8_t{3u} : uint8_t{2u};
                        }
                        setOutState();
                        g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
                        if (ctx.listKey != nullptr) {
                            if (auto* memo = tls.EnsureMemo()) {
                                memo->Record(state, nativeBuffer, titleBaseAddr,
                                            offsetBytes, rangeBytes, curResetEpoch,
                                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, streamXmemMapGen,
                                            (cs.anyRoGuard != 0u) ? memoRoFaultSeq : 0ull,
                                            memoRoDisarmSeq, curGpuOwnershipEpoch,
                                            inStreamingPool, cs.anyRoGuard != 0u,
                                            /*eventProtected=*/true, spanHasGpuWr);
                            }
                        }
                        if (exactSpan && cs.gpuWrittenPages == pageCount) {
                            result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
                        } else if (!exactSpan &&
                                   cs.anyGpuOnly == 0u && cs.anyRoGuard == 0u && cs.unmappedPages == 0u) {
                            result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
                        } else {
                            result.status = UmaBufferRefreshStatus::UpToDate;
                        }
                        return result;
                    }
                }

                // Shared-lock Fast Path 2: wholeBufferUniformWw clean WriteWatch hit (full or sub-range).
                if (!inStreamingPool && !ctx.forceRescan && !preferRoGuardOverWw &&
                    !state->wwUnsupported && state->wholeBufferUniformWw) {
                    auto& journal = ctx.writeWatchJournal ? *ctx.writeWatchJournal : GetWriteWatchJournal();
                    if (state->wholeBufferWwJournal == &journal) {
                        const UINT64 curVerDsSeq = state->verifiedNonStreamDsSeq.load(std::memory_order_acquire);
                        bool nonStreamDsClean = (curDsNonStreamSeq == 0ull);
                        if (!nonStreamDsClean) {
                            const bool prevCovers =
                                (curVerDsSeq != 0ull &&
                                 state->verifiedNonStreamFirst <= firstPage &&
                                 state->verifiedNonStreamLast >= lastPage);
                            if (prevCovers && curVerDsSeq == curDsNonStreamSeq) {
                                nonStreamDsClean = true;
                            } else {
                                ensureSpanCanon();
                                const UINT64 prevNsSeq = prevCovers ? curVerDsSeq : 0ull;
                                const UINT64 prevDsGlobal = prevCovers
                                    ? state->verifiedNonStreamDsGlobalSeq.load(std::memory_order_acquire)
                                    : 0ull;
                                if (!dsTracker.HasNonStreamingRangeOverlapSince(
                                        prevNsSeq, curDsNonStreamSeq, prevDsGlobal, spanCanonFirst, spanCanonLast)) {
                                    nonStreamDsClean = true;
                                    if (prevCovers &&
                                        firstPage == state->verifiedNonStreamFirst &&
                                        lastPage == state->verifiedNonStreamLast) {
                                        AtomicAdvanceMax(state->verifiedNonStreamDsSeq, curDsNonStreamSeq);
                                        AtomicAdvanceMax(state->verifiedNonStreamDsGlobalSeq, curDsGlobalSeq);
                                    }
                                }
                            }
                        }
                        UINT64 fastCpuBase = 0ull;
                        bool cpuOk = false;
                        if (nonStreamDsClean) {
                            const UINT64 curXmemGen = getXmemMapGen();
                            if (curXmemGen != 0ull && state->cachedContigValid &&
                                state->cachedContigXmemGen == curXmemGen &&
                                spanStart <= UINTPTR_MAX - state->cachedContigCpuBase &&
                                spanBytes <= UINTPTR_MAX - (state->cachedContigCpuBase + spanStart)) {
                                fastCpuBase = state->cachedContigCpuBase + spanStart;
                                cpuOk = true;
                            } else {
                                cpuOk = ResolveContiguousCpuRange(titleBaseAddr + spanStart, spanBytes, fastCpuBase);
                            }
                        }
                        if (cpuOk) {
                            const UINT64 uniformWwEpoch =
                                state->wholeBufferWwEpoch.load(std::memory_order_acquire);
                            UINT64 querySinceEpoch = uniformWwEpoch;
                            const bool isFullBuf = (firstPage == 0u && lastPage + 1u == state->pages.size());
                            if (!isFullBuf && state->wholeBufferSubRangeAdvanced) {
                                UINT64 subMin = UINT64_MAX;
                                for (size_t p = firstPage; p <= lastPage; ++p) {
                                    const UINT64 eff = (std::max)(state->pages[p].wwEpoch, uniformWwEpoch);
                                    if (eff < subMin) {
                                        subMin = eff;
                                    }
                                }
                                if (subMin != UINT64_MAX) {
                                    querySinceEpoch = subMin;
                                }
                            }
                            const auto* cpuPtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(fastCpuBase));
                            tls.wwRanges.clear();
                            UINT64 fastObsEpoch = 0ull;
                            const UINT64 tWw0 = profEnabled ? UmaQpcNow() : 0ull;
                            ++rprof.wwCalls;
                            if (journal.QueryDirtySubPages(cpuPtr, static_cast<size_t>(spanBytes),
                                                           querySinceEpoch, tls.wwRanges, fastObsEpoch) &&
                                tls.wwRanges.empty()) {
                                if (profEnabled) {
                                    rprof.AddSub(rprof.wwTicks, UmaQpcNow() - tWw0);
                                }
                                const uint32_t fastWwMask = pc_compat::ScarlettWriteWatchJournal::ComputeStripeMask(
                                    static_cast<uintptr_t>(fastCpuBase), static_cast<size_t>(spanBytes));
                                if (outWwStripeMask && fastWwMask != 0u) {
                                    *outWwStripeMask |= fastWwMask;
                                }
                                if (outInStreamingPool) {
                                    *outInStreamingPool = false;
                                }
                                UINT64 fastGpuOnly = 0ull;
                                if (isFullBuf) {
                                    AtomicAdvanceMax(state->wholeBufferWwEpoch, fastObsEpoch);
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
                                if (fastGpuOnly != 0ull) {
                                    g_stats.gpuOnlySkips.fetch_add(fastGpuOnly, std::memory_order_relaxed);
                                }
                                if (static_cast<UINT64>(pageCount) > fastGpuOnly) {
                                    g_stats.writeWatchSkips.fetch_add(
                                        static_cast<UINT64>(pageCount) - fastGpuOnly, std::memory_order_relaxed);
                                }
                                setOutState();
                                g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
                                result.status = UmaBufferRefreshStatus::UpToDate;
                                return result;
                            } else if (profEnabled) {
                                rprof.AddSub(rprof.wwTicks, UmaQpcNow() - tWw0);
                            }
                        }
                    }
                }

                // Shared-lock Fast Path 3: wholeGpuWritten clean hit via FaultLogRing.
                if (wholeGpuWritten && !ctx.forceRescan &&
                    (inStreamingPool || preferRoGuardOverWw || state->wwUnsupported || !state->anyWwTracked)) {
                    const bool wholeWatchesRo = !inStreamingPool && state->anyRoArmed && roGuardGlobalEnabled;
                    bool wholeRoClean = !wholeWatchesRo;
                    UINT64 memoRoFaultSeq = 0ull;
                    if (wholeWatchesRo &&
                        state->wholeGpuRoVerifiedValid &&
                        firstPage >= state->wholeGpuRoVerifiedFirst &&
                        lastPage <= state->wholeGpuRoVerifiedLast) {
                        const bool exactWhole =
                            (firstPage == state->wholeGpuRoVerifiedFirst &&
                             lastPage == state->wholeGpuRoVerifiedLast);
                        UINT64 qFirst = state->wholeGpuRoVerifiedCanonFirst;
                        UINT64 qLast = state->wholeGpuRoVerifiedCanonLast;
                        UINT64 qAltFirst = state->wholeGpuRoVerifiedAltFirst;
                        UINT64 qAltLast = state->wholeGpuRoVerifiedAltLast;
                        if (!exactWhole) {
                            ensureSpanCanon();
                            qFirst = spanCanonFirst;
                            qLast = spanCanonLast;
                            qAltFirst = spanAltFirst;
                            qAltLast = spanAltLast;
                        }
                        const UINT64 curVerFaultSeq =
                            state->wholeGpuRoVerifiedFaultLogSeq.load(std::memory_order_acquire);
                        const UINT64 curVerDisarmSeq =
                            state->wholeGpuRoVerifiedDisarmSeq.load(std::memory_order_acquire);
                        uint64_t obsWholeFaultSeq = curVerFaultSeq;
                        const bool roFaultOverlap = roGuard.HasFaultOverlapRangesSince(
                            curVerFaultSeq, qFirst, qLast, qAltFirst, qAltLast, &obsWholeFaultSeq);
                        const bool roDisarmOverlap =
                            (curVerDisarmSeq != curRoDisarmSeq) &&
                            roDisarmTracker.HasRangeOverlapSince(curVerDisarmSeq, curRoDisarmSeq, qFirst, qLast);
                        if (!roFaultOverlap && !roDisarmOverlap) {
                            wholeRoClean = true;
                            memoRoFaultSeq = obsWholeFaultSeq;
                            if (exactWhole) {
                                if (obsWholeFaultSeq > curVerFaultSeq) {
                                    AtomicAdvanceMax(state->wholeGpuRoVerifiedFaultLogSeq, obsWholeFaultSeq);
                                }
                                if (curVerDisarmSeq != curRoDisarmSeq) {
                                    AtomicAdvanceMax(state->wholeGpuRoVerifiedDisarmSeq, curRoDisarmSeq);
                                }
                            }
                        }
                    }
                    if (wholeRoClean) {
                        if (outInStreamingPool) {
                            *outInStreamingPool = inStreamingPool;
                        }
                        g_stats.gpuWrittenSkips.fetch_add(static_cast<UINT64>(pageCount), std::memory_order_relaxed);
                        if (ctx.listKey != nullptr) {
                            if (auto* memo = tls.EnsureMemo()) {
                                memo->Record(state, nativeBuffer, titleBaseAddr,
                                            offsetBytes, rangeBytes, curResetEpoch,
                                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, 0ull,
                                            wholeWatchesRo ? memoRoFaultSeq : 0ull,
                                            curRoDisarmSeq, curGpuOwnershipEpoch,
                                            false, wholeWatchesRo,
                                            /*eventProtected=*/true, /*hasGpuWritten=*/true);
                            }
                        }
                        if (outUsedRoGuard && wholeWatchesRo) {
                            *outUsedRoGuard = true;
                        }
                        if (outCleanClass) {
                            *outCleanClass = 3u;
                        }
                        setOutState();
                        g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
                        result.status = UmaBufferRefreshStatus::UpToDate;
                        return result;
                    }
                }
            }
        }
    }

    // Exclusive path: re-verify everything under unique_lock (zero TOCTOU).
    const UINT64 tExLock0 = profEnabled ? UmaQpcNow() : 0ull;
    std::unique_lock<std::shared_mutex> stateLock(state->syncMutex);
    ++rprof.exclCalls;
    if (profEnabled) {
        rprof.AddSub(rprof.lockTicks, UmaQpcNow() - tExLock0);
        rprof.SwitchTo(RangeProfStage::Clean);
    }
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
                memo->Record(state, nativeBuffer, titleBaseAddr,
                            offsetBytes, rangeBytes, curResetEpoch,
                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, 0ull,
                            0ull, curRoDisarmSeq, curGpuOwnershipEpoch,
                            false, false, /*eventProtected=*/true, /*hasGpuWritten=*/true);
            }
        }
        if (outCleanClass) {
            *outCleanClass = 3u;
        }
        setOutState();
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }
    if (state->isInPlace) {
        if (!ctx.forceRescan && ctx.listKey != nullptr) {
            if (auto* memo = tls.EnsureMemo()) {
                memo->Record(state, nativeBuffer, titleBaseAddr,
                            offsetBytes, rangeBytes, curResetEpoch,
                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, 0ull,
                            0ull, curRoDisarmSeq, curGpuOwnershipEpoch,
                            false, false, /*eventProtected=*/true, /*hasGpuWritten=*/false);
            }
        }
        if (outCleanClass) {
            *outCleanClass = 2u;
        }
        setOutState();
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }
    if (state->isReadbackHeap) {
        setOutState();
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
        if (!ctx.cmdList || (!ctx.deferGpuCopyToPrologue && !ctx.transferResources) ||
            ctx.cmdList->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
            result.status = UmaBufferRefreshStatus::SkippedInvalid;
            return result;
        }
    }

    const size_t pageCount = lastPage - firstPage + 1u;
    const UINT64 spanStart = static_cast<UINT64>(firstPage) << pageShift;
    const UINT64 spanEnd = (std::min)(effectiveSpan, static_cast<UINT64>(lastPage + 1u) << pageShift);
    const UINT64 spanBytes = spanEnd - spanStart;
    const UINT64 preSpanRoFaultLogSeq = roGuard.CurrentFaultLogSeq();
    const bool inStreamingPool =
        pc_compat::IsAddressInStreamingPagePool(titleBaseAddr + spanStart, spanBytes);
    if (outInStreamingPool) {
        *outInStreamingPool = inStreamingPool;
    }
    const bool checkGpuWritten =
        (!state->isCpuWritableHeap || state->heapType == D3D12_HEAP_TYPE_GPU_UPLOAD);
    auto& gpuWritten = pc_compat::GpuWrittenResourceTracker::Instance();
    bool wholeGpuWritten = false;
    HRESULT gpuSnapshot = S_FALSE;
    if (checkGpuWritten) {
        const UINT64 curGpuShardEpoch = gpuWritten.ShardWriteEpoch(nativeBuffer);
        if (sharedHasGpuSnapshot && sharedGpuShardEpoch == curGpuShardEpoch) {
            wholeGpuWritten = sharedWholeGpuWritten;
            gpuSnapshot = sharedGpuSnapshotHr;
        } else if (state->cachedNoGpuWriteEpoch.load(std::memory_order_acquire) == curGpuShardEpoch) {
            tls.gpuWrittenRanges.clear();
            gpuSnapshot = S_FALSE;
        } else {
            gpuSnapshot = gpuWritten.GetRangeSnapshot(nativeBuffer, tls.gpuWrittenRanges, wholeGpuWritten);
            if (gpuSnapshot == S_FALSE && curGpuShardEpoch != UINT64_MAX) {
                state->cachedNoGpuWriteEpoch.store(curGpuShardEpoch, std::memory_order_release);
            } else if (gpuSnapshot == S_OK) {
                state->cachedNoGpuWriteEpoch.store(UINT64_MAX, std::memory_order_release);
            }
        }
    }
    if (FAILED(gpuSnapshot)) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }
    bool hasGpuWrittenRanges = (gpuSnapshot == S_OK);
    const UINT64 bufferTitleEnd = (effectiveSpan <= UINT64_MAX - titleBaseAddr)
        ? (titleBaseAddr + effectiveSpan)
        : UINT64_MAX;
    const bool roGuardGlobalEnabled = pc_compat::ScarlettReadOnlyPageGuard::IsEnabled();
    const UINT64 spanStartVa = titleBaseAddr + spanStart;
    const UINT64 spanEndVa = titleBaseAddr + spanEnd;
    const UINT64 spanFirstRoPage = spanStartVa & ~(kTitlePageBytes - 1ull);
    const UINT64 spanLastRoPage = (spanEndVa - 1ull) & ~(kTitlePageBytes - 1ull);
    const bool spanAllPagesRoGuardable =
        spanFirstRoPage >= titleBaseAddr &&
        spanLastRoPage < bufferTitleEnd &&
        (bufferTitleEnd - spanLastRoPage) >= kTitlePageBytes;
    const UINT64 firstInteriorRoPage = (spanStartVa <= UINT64_MAX - (kTitlePageBytes - 1ull))
        ? ((spanStartVa + (kTitlePageBytes - 1ull)) & ~(kTitlePageBytes - 1ull))
        : 0ull;
    const bool largeSpanHasInteriorRoPages =
        (pageShift == kLargePageShift) &&
        firstInteriorRoPage >= titleBaseAddr &&
        firstInteriorRoPage < spanEndVa &&
        firstInteriorRoPage < bufferTitleEnd &&
        (bufferTitleEnd - firstInteriorRoPage) >= kTitlePageBytes;
    // Prefer event-driven 64 KiB PAGE_READONLY guard over GetWriteWatch polling
    // on eligible non-streaming buffers so clean spans build CleanSpanEntry and
    // unlock TableMemo Layer 3 / ListRefreshMemo without per-dispatch syscalls.
    // Small buffers (<= 256 KiB) with split/partial GPU-written ownership ranges
    // use 4 KiB WriteWatch for sub-page bidirectional precision at ~1 us cost,
    // while large shared buffers keep RO-Guard + CleanSpanEntry active so clean
    // dispatches never fall back to multi-MiB GetWriteWatch polling.
    constexpr UINT64 kSmallBidirectionalWwThreshold = 256ull * 1024ull;
    const bool hasPartialGpuWrittenRanges = hasGpuWrittenRanges && !wholeGpuWritten;
    const bool smallPartialGpuWw =
        hasPartialGpuWrittenRanges &&
        !inStreamingPool &&
        !state->wwUnsupported &&
        effectiveSpan <= kSmallBidirectionalWwThreshold;
    const bool preferRoGuardOverWw =
        !inStreamingPool &&
        roGuardGlobalEnabled &&
        !state->preferWriteWatchOverRo &&
        !smallPartialGpuWw &&
        (spanAllPagesRoGuardable || largeSpanHasInteriorRoPages);

    bool hasSpanCanon = false;
    UINT64 spanCanonFirst = 0ull;
    UINT64 spanCanonLast = UINT64_MAX;
    UINT64 spanAltFirst = 0ull;
    UINT64 spanAltLast = 0ull;
    const auto ensureSpanCanon = [&]() noexcept {
        if (!hasSpanCanon) {
            CanonicalizeTitleRangePages(titleBaseAddr + spanStart, spanBytes, spanCanonFirst, spanCanonLast);
            ComputeTitleRangeAltAliasPages(
                titleBaseAddr + spanStart, spanBytes, inStreamingPool, spanAltFirst, spanAltLast);
            hasSpanCanon = true;
        }
    };

    // Cross-command-list O(1) clean-span fast path for fully event-monitored spans
    // (Streaming GpuOnly / Unmapped, RO-guarded pages, and full-page GPU-written spans),
    // fast 64 KiB roBlocks revalidation across unrelated global RO faults/disarms, and
    // sparse mixed-span skipping when only 1..16 pages in a large span are unprotected.
    BufferState::CleanSpanEntry* matchedMixedCleanSpan = nullptr;
    bool matchedMixedExactSpan = false;
    std::array<uint32_t, BufferState::CleanSpanEntry::kMaxUnprotectedPages> activeUnprotected{};
    uint8_t activeUnprotectedCount = 0u;
    const UINT64 streamXmemMapGen = inStreamingPool ? getXmemMapGen() : 0ull;
    const bool skipCleanSpanForBidirectionalWw = smallPartialGpuWw;
    if (!ctx.forceRescan && !skipCleanSpanForBidirectionalWw &&
        (!inStreamingPool || streamXmemMapGen != 0ull)) {
        const uint8_t wantStream = inStreamingPool ? uint8_t{1u} : uint8_t{0u};
        for (auto& cs : state->cleanSpans) {
            if (cs.valid == 0u ||
                cs.inStreamingPool != wantStream ||
                firstPage < cs.firstPage ||
                lastPage > cs.lastPage) {
                continue;
            }
            if ((cs.gpuWrittenPages != 0u && cs.gpuOwnershipEpoch != curGpuOwnershipEpoch) ||
                (hasGpuWrittenRanges && cs.gpuWrittenPages == 0u)) {
                cs.valid = 0u;
                continue;
            }
            // Only trust CleanSpanEntry when every protected page in the span is
            // hardware/event-monitored and any unprotected pages are explicitly listed.
            if (cs.eventProtected == 0u &&
                (cs.unprotectedCount == 0u ||
                 cs.unprotectedCount > BufferState::CleanSpanEntry::kMaxUnprotectedPages)) {
                cs.valid = 0u;
                continue;
            }
            if (inStreamingPool && cs.xmemMapGen != streamXmemMapGen) {
                cs.valid = 0u;
                continue;
            }
            const UINT64 expectedDsSeq = inStreamingPool ? curDsGlobalSeq : curDsNonStreamSeq;
            const UINT64 curCsDsSeq = cs.dsSeq.load(std::memory_order_acquire);
            const UINT64 curCsRemapEpoch = cs.remapEpoch.load(std::memory_order_acquire);
            const UINT64 curCsRoDisarmSeq = cs.roDisarmSeq.load(std::memory_order_acquire);
            const UINT64 curCsRoFaultSeq = cs.roFaultLogSeq.load(std::memory_order_acquire);
            const bool dsChanged = (curCsDsSeq != expectedDsSeq);
            const bool remapChanged = (inStreamingPool && curCsRemapEpoch != curPoolRemapEpoch);
            const bool roDisarmChanged = (cs.anyRoGuard != 0u && curCsRoDisarmSeq != curRoDisarmSeq);
            const bool exactSpan = (firstPage == cs.firstPage && lastPage == cs.lastPage);
            UINT64 qFirst = cs.canonFirst;
            UINT64 qLast = cs.canonLast;
            UINT64 qAltFirst = cs.altFirst;
            UINT64 qAltLast = cs.altLast;
            if (!exactSpan && (dsChanged || remapChanged || roDisarmChanged || cs.anyRoGuard != 0u)) {
                ensureSpanCanon();
                qFirst = spanCanonFirst;
                qLast = spanCanonLast;
                qAltFirst = spanAltFirst;
                qAltLast = spanAltLast;
            }
            bool roDisarmOverlapped = false;
            if (dsChanged || remapChanged || roDisarmChanged) {
                if (dsChanged) {
                    const bool dsOverlap = inStreamingPool
                        ? dsTracker.HasRangeOverlapSince(curCsDsSeq, expectedDsSeq, qFirst, qLast)
                        : dsTracker.HasNonStreamingRangeOverlapSince(
                              curCsDsSeq, expectedDsSeq,
                              cs.dsGlobalSeq.load(std::memory_order_acquire),
                              qFirst, qLast);
                    if (dsOverlap) {
                        if (exactSpan) {
                            cs.valid = 0u;
                        }
                        continue;
                    }
                }
                if (remapChanged &&
                    remapTracker.HasRangeOverlapSince(curCsRemapEpoch, curPoolRemapEpoch, qFirst, qLast)) {
                    if (exactSpan) {
                        cs.valid = 0u;
                    }
                    continue;
                }
                if (roDisarmChanged) {
                    roDisarmOverlapped =
                        roDisarmTracker.HasRangeOverlapSince(curCsRoDisarmSeq, curRoDisarmSeq, qFirst, qLast);
                }
            }
            UINT64 memoRoFaultSeq = 0ull;
            UINT64 memoRoDisarmSeq = curRoDisarmSeq;
            if (cs.anyRoGuard != 0u) {
                uint64_t obsRoFaultSeq = curCsRoFaultSeq;
                bool roFaultOverlap = false;
                bool wholeCsRoClean = false;
                if (!exactSpan &&
                    roGuard.CurrentFaultLogSeq() > curCsRoFaultSeq + 64ull &&
                    !roGuard.HasFaultOverlapRangesSince(
                        curCsRoFaultSeq, cs.canonFirst, cs.canonLast,
                        cs.altFirst, cs.altLast, &obsRoFaultSeq)) {
                    wholeCsRoClean = true;
                } else {
                    roFaultOverlap = roGuard.HasFaultOverlapRangesSince(
                        curCsRoFaultSeq, qFirst, qLast, qAltFirst, qAltLast, &obsRoFaultSeq);
                }
                if (roFaultOverlap || roDisarmOverlapped) {
                    const uint64_t preRevalFaultSeq = roGuard.CurrentFaultLogSeq();
                    const uint64_t preRevalDisarmSeq =
                        roDisarmTracker.globalSeq.load(std::memory_order_acquire);
                    ++rprof.revalCalls;
                    if (state->RevalidateCleanSpanRoBlocks(cs, roGuard)) {
                        // RevalidateCleanSpanRoBlocks validates the entire CleanSpanEntry.
                        cs.roFaultLogSeq.store(preRevalFaultSeq, std::memory_order_release);
                        cs.roDisarmSeq.store(preRevalDisarmSeq, std::memory_order_release);
                        memoRoFaultSeq = preRevalFaultSeq;
                        memoRoDisarmSeq = preRevalDisarmSeq;
                    } else {
                        cs.valid = 0u;
                        continue;
                    }
                } else {
                    if (exactSpan || wholeCsRoClean) {
                        if (obsRoFaultSeq > curCsRoFaultSeq) {
                            cs.roFaultLogSeq.store(obsRoFaultSeq, std::memory_order_release);
                        }
                        if (exactSpan && roDisarmChanged) {
                            cs.roDisarmSeq.store(curRoDisarmSeq, std::memory_order_release);
                        }
                    }
                    memoRoFaultSeq = obsRoFaultSeq;
                }
            }
            if (exactSpan) {
                if (dsChanged) {
                    cs.dsSeq.store(expectedDsSeq, std::memory_order_release);
                    cs.dsGlobalSeq.store(curDsGlobalSeq, std::memory_order_release);
                }
                if (remapChanged) {
                    cs.remapEpoch.store(curPoolRemapEpoch, std::memory_order_release);
                }
            }

            std::array<uint32_t, BufferState::CleanSpanEntry::kMaxUnprotectedPages> localUnprot{};
            uint8_t localUnprotCount = 0u;
            if (cs.unprotectedCount > 0u) {
                for (uint8_t ui = 0u; ui < cs.unprotectedCount; ++ui) {
                    const size_t up = static_cast<size_t>(cs.unprotectedPages[ui]);
                    if (up >= firstPage && up <= lastPage) {
                        localUnprot[localUnprotCount++] = cs.unprotectedPages[ui];
                    }
                }
            }
            if (localUnprotCount == 0u) {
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
                const bool spanHasGpuWr = (cs.gpuWrittenPages != 0u);
                if (outCleanClass) {
                    *outCleanClass = spanHasGpuWr ? uint8_t{3u} : uint8_t{2u};
                }
                setOutState();
                if (ctx.listKey != nullptr) {
                    if (auto* memo = tls.EnsureMemo()) {
                        memo->Record(state, nativeBuffer, titleBaseAddr,
                                    offsetBytes, rangeBytes, curResetEpoch,
                                    curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, streamXmemMapGen,
                                    (cs.anyRoGuard != 0u) ? memoRoFaultSeq : 0ull,
                                    memoRoDisarmSeq, curGpuOwnershipEpoch,
                                    inStreamingPool, cs.anyRoGuard != 0u,
                                    /*eventProtected=*/true, spanHasGpuWr);
                    }
                }
                if (exactSpan && cs.gpuWrittenPages == pageCount) {
                    result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
                } else if (!exactSpan &&
                           cs.anyGpuOnly == 0u && cs.anyRoGuard == 0u && cs.unmappedPages == 0u) {
                    result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
                } else {
                    result.status = UmaBufferRefreshStatus::UpToDate;
                }
                return result;
            }
            if (localUnprotCount < pageCount &&
                (matchedMixedCleanSpan == nullptr ||
                 (exactSpan && !matchedMixedExactSpan) ||
                 (!matchedMixedExactSpan && localUnprotCount < activeUnprotectedCount))) {
                matchedMixedCleanSpan = &cs;
                matchedMixedExactSpan = exactSpan;
                activeUnprotected = localUnprot;
                activeUnprotectedCount = localUnprotCount;
            }
        }
    }

    const bool poolRemappedSinceFullPass =
        inStreamingPool && (state->streamingPoolRemapEpoch != curPoolRemapEpoch);
    bool spanNeedsPerPageStreamDsQuery = false;
    bool spanNeedsPerPageStreamRemapQuery = false;
    if (inStreamingPool && matchedMixedCleanSpan == nullptr) {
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
        const UINT64 curXmemGen = getXmemMapGen();
        if (curXmemGen != 0ull && state->cachedContigValid && state->cachedContigXmemGen == curXmemGen) {
            if (spanStart <= UINTPTR_MAX - state->cachedContigCpuBase &&
                spanBytes <= UINTPTR_MAX - (state->cachedContigCpuBase + spanStart)) {
                outCpuBase = state->cachedContigCpuBase + spanStart;
                return true;
            }
        }
        if (!ResolveContiguousCpuRange(titleBaseAddr + spanStart, spanBytes, outCpuBase)) {
            return false;
        }
        if (curXmemGen != 0ull && firstPage == 0u && lastPage + 1u == state->pages.size()) {
            state->cachedContigCpuBase = outCpuBase;
            state->cachedContigXmemGen = curXmemGen;
            state->cachedContigValid = true;
        }
        return true;
    };

    // O(1) whole-buffer uniform WriteWatch fast path (avoids per-page pre-scan, per-page epoch
    // writes, and ResolveContiguousCpuRange page walks when nothing in the buffer was written).
    // On dirty sub-ranges, reuse the WriteWatch query result directly instead of destroying
    // wholeBufferUniformWw or looping over all pages in the buffer.
    bool uniformWwHandled = false;
    bool uniformWwNeedBuildFlags = false;
    UINT64 uniformWwFastCpuBase = 0ull;
    UINT64 uniformWwFastObsEpoch = 0ull;
    bool uniformWwNonStreamDsClean = false;
    if (matchedMixedCleanSpan == nullptr && !inStreamingPool && !ctx.forceRescan &&
        !preferRoGuardOverWw && !state->wwUnsupported && state->wholeBufferUniformWw) {
        auto& journal = ctx.writeWatchJournal ? *ctx.writeWatchJournal : GetWriteWatchJournal();
        if (state->wholeBufferWwJournal == &journal) {
            bool nonStreamDsClean = (curDsNonStreamSeq == 0ull);
            if (!nonStreamDsClean) {
                const UINT64 curVerDsSeq = state->verifiedNonStreamDsSeq.load(std::memory_order_acquire);
                if (curVerDsSeq == curDsNonStreamSeq &&
                    state->verifiedNonStreamFirst <= firstPage &&
                    state->verifiedNonStreamLast >= lastPage) {
                    nonStreamDsClean = true;
                } else {
                    ensureSpanCanon();
                    const UINT64 prevNsSeq =
                        (curVerDsSeq != 0ull &&
                         state->verifiedNonStreamFirst <= firstPage &&
                         state->verifiedNonStreamLast >= lastPage)
                        ? curVerDsSeq
                        : 0ull;
                    const UINT64 prevDsGlobal =
                        (prevNsSeq != 0ull)
                            ? state->verifiedNonStreamDsGlobalSeq.load(std::memory_order_acquire)
                            : 0ull;
                    if (!dsTracker.HasNonStreamingRangeOverlapSince(
                            prevNsSeq, curDsNonStreamSeq, prevDsGlobal, spanCanonFirst, spanCanonLast)) {
                        nonStreamDsClean = true;
                        if (firstPage == 0u && lastPage + 1u == state->pages.size()) {
                            state->verifiedNonStreamDsSeq.store(curDsNonStreamSeq, std::memory_order_release);
                            state->verifiedNonStreamDsGlobalSeq.store(curDsGlobalSeq, std::memory_order_release);
                            state->verifiedNonStreamFirst = 0u;
                            state->verifiedNonStreamLast = state->pages.size() - 1u;
                        }
                    }
                }
            }
            UINT64 fastCpuBase = 0ull;
            if (resolveSpanCpuRange(fastCpuBase)) {
                const UINT64 uniformWwEpoch =
                    state->wholeBufferWwEpoch.load(std::memory_order_acquire);
                UINT64 querySinceEpoch = uniformWwEpoch;
                const bool isFullBuf = (firstPage == 0u && lastPage + 1u == state->pages.size());
                if (!isFullBuf && state->wholeBufferSubRangeAdvanced) {
                    UINT64 subMin = UINT64_MAX;
                    for (size_t p = firstPage; p <= lastPage; ++p) {
                        const UINT64 eff = (std::max)(state->pages[p].wwEpoch, uniformWwEpoch);
                        if (eff < subMin) {
                            subMin = eff;
                        }
                    }
                    if (subMin != UINT64_MAX) {
                        querySinceEpoch = subMin;
                    }
                }
                const auto* cpuPtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(fastCpuBase));
                tls.wwRanges.clear();
                UINT64 fastObsEpoch = 0ull;
                const UINT64 tWw0 = profEnabled ? UmaQpcNow() : 0ull;
                ++rprof.wwCalls;
                if (journal.QueryDirtySubPages(cpuPtr, static_cast<size_t>(spanBytes),
                                               querySinceEpoch, tls.wwRanges, fastObsEpoch)) {
                    if (profEnabled) {
                        rprof.AddSub(rprof.wwTicks, UmaQpcNow() - tWw0);
                    }
                    if (nonStreamDsClean && tls.wwRanges.empty()) {
                        const uint32_t fastWwMask = pc_compat::ScarlettWriteWatchJournal::ComputeStripeMask(
                            static_cast<uintptr_t>(fastCpuBase), static_cast<size_t>(spanBytes));
                        if (outWwStripeMask && fastWwMask != 0u) {
                            *outWwStripeMask |= fastWwMask;
                        }
                        if (outInStreamingPool) {
                            *outInStreamingPool = false;
                        }
                        UINT64 fastGpuOnly = 0ull;
                        if (isFullBuf) {
                            state->wholeBufferWwEpoch.store(fastObsEpoch, std::memory_order_release);
                            state->wholeBufferSubRangeAdvanced = false;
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
                        if (fastGpuOnly != 0ull) {
                            g_stats.gpuOnlySkips.fetch_add(fastGpuOnly, std::memory_order_relaxed);
                        }
                        if (static_cast<UINT64>(pageCount) > fastGpuOnly) {
                            g_stats.writeWatchSkips.fetch_add(
                                static_cast<UINT64>(pageCount) - fastGpuOnly, std::memory_order_relaxed);
                        }
                        setOutState();
                        result.status = UmaBufferRefreshStatus::UpToDate;
                        return result;
                    } else {
                        // Dirty sub-range or DS overlap: keep wholeBufferUniformWw intact and
                        // reuse tls.wwRanges directly without O(total_pages) materialization.
                        uniformWwHandled = true;
                        uniformWwNeedBuildFlags = true;
                        uniformWwFastCpuBase = fastCpuBase;
                        uniformWwFastObsEpoch = fastObsEpoch;
                        uniformWwNonStreamDsClean = nonStreamDsClean;
                    }
                } else if (profEnabled) {
                    rprof.AddSub(rprof.wwTicks, UmaQpcNow() - tWw0);
                }
            }
        }
        if (!uniformWwHandled) {
            state->MaterializeUniformWwEpoch();
        }
    } else if (state->wholeBufferUniformWw) {
        state->MaterializeUniformWwEpoch();
    }

    bool allPagesUploaded = true;
    bool allWwTracked = true;
    bool anyWwTracked = false;
    bool allWwUnsupported = true;
    UINT64 minTrackedWwEpoch = UINT64_MAX;
    UINT64 minNonStreamDsEpoch = UINT64_MAX;
    if (uniformWwHandled) {
        allPagesUploaded = true;
        allWwTracked = true;
        anyWwTracked = true;
        allWwUnsupported = false;
        minTrackedWwEpoch = state->wholeBufferWwEpoch.load(std::memory_order_acquire);
        minNonStreamDsEpoch = state->verifiedNonStreamDsGlobalSeq.load(std::memory_order_acquire);
    } else if (matchedMixedCleanSpan == nullptr && !inStreamingPool && !preferRoGuardOverWw && !state->wwUnsupported) {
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
    if (uniformWwHandled) {
        spanHasNonStreamDsOverlap = !uniformWwNonStreamDsClean;
    } else if (matchedMixedCleanSpan == nullptr && !inStreamingPool && curDsNonStreamSeq != 0ull) {
        const UINT64 curVerDsSeq = state->verifiedNonStreamDsSeq.load(std::memory_order_acquire);
        if (curVerDsSeq == curDsNonStreamSeq &&
            state->verifiedNonStreamFirst <= firstPage &&
            state->verifiedNonStreamLast >= lastPage) {
            spanHasNonStreamDsOverlap = false;
        } else {
            ensureSpanCanon();
            const bool prevCovers =
                (curVerDsSeq != 0ull &&
                 state->verifiedNonStreamFirst <= firstPage &&
                 state->verifiedNonStreamLast >= lastPage);
            const UINT64 prevNsSeq = prevCovers ? curVerDsSeq : 0ull;
            const UINT64 prevDsGlobal = prevCovers
                ? state->verifiedNonStreamDsGlobalSeq.load(std::memory_order_acquire)
                : minNonStreamDsEpoch;
            spanHasNonStreamDsOverlap = dsTracker.HasNonStreamingRangeOverlapSince(
                prevNsSeq, curDsNonStreamSeq, prevDsGlobal, spanCanonFirst, spanCanonLast);
            if (!spanHasNonStreamDsOverlap &&
                (prevCovers || (firstPage == 0u && lastPage + 1u == state->pages.size()) ||
                 curVerDsSeq == 0ull)) {
                state->verifiedNonStreamDsSeq.store(curDsNonStreamSeq, std::memory_order_release);
                state->verifiedNonStreamDsGlobalSeq.store(curDsGlobalSeq, std::memory_order_release);
                state->verifiedNonStreamFirst = firstPage;
                state->verifiedNonStreamLast = lastPage;
            }
        }
    }

    if (ctx.forceRescan || spanNeedsPerPageStreamRemapQuery) {
        state->wwUnsupported = false;
        state->preferWriteWatchOverRo = false;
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
    if (uniformWwNeedBuildFlags) {
        cpuSpanBase = uniformWwFastCpuBase;
        observedWwEpoch = uniformWwFastObsEpoch;
        wwSampleOk = true;
        wwRangesEmpty = tls.wwRanges.empty();
        spanWwStripeMask |= pc_compat::ScarlettWriteWatchJournal::ComputeStripeMask(
            static_cast<uintptr_t>(cpuSpanBase), static_cast<size_t>(spanBytes));
        if (outWwStripeMask && spanWwStripeMask != 0u) {
            *outWwStripeMask |= spanWwStripeMask;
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
    } else if (matchedMixedCleanSpan == nullptr && !inStreamingPool && !preferRoGuardOverWw &&
        !state->wwUnsupported && !allWwUnsupported) {
        const UINT64 tWwBlock0 = profEnabled ? UmaQpcNow() : 0ull;
        auto& journal = ctx.writeWatchJournal ? *ctx.writeWatchJournal : GetWriteWatchJournal();
        const bool wholeSpanCpuOk = resolveSpanCpuRange(cpuSpanBase);
        if (wholeSpanCpuOk) {
            const auto* cpuPtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuSpanBase));
            if (anyWwTracked) {
                tls.wwRanges.clear();
                ++rprof.wwCalls;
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
                        for (size_t p = firstPage; p <= lastPage; ++p) {
                            state->pages[p].wwEpoch = observedWwEpoch;
                            state->pages[p].wwTracked = 1u;
                            if (state->pages[p].IsAutoGpuOnly()) {
                                ++fastGpuOnly;
                            }
                        }
                        state->anyWwTracked = true;
                        if (firstPage == 0u && lastPage + 1u == state->pages.size()) {
                            state->wholeBufferUniformWw = true;
                            state->wholeBufferSubRangeAdvanced = false;
                            state->wholeBufferWwJournal = &journal;
                            state->wholeBufferWwEpoch.store(observedWwEpoch, std::memory_order_release);
                            state->wholeBufferAutoGpuOnlyCount = fastGpuOnly;
                            state->verifiedNonStreamDsSeq.store(curDsNonStreamSeq, std::memory_order_release);
                            state->verifiedNonStreamDsGlobalSeq.store(curDsGlobalSeq, std::memory_order_release);
                            state->verifiedNonStreamFirst = 0u;
                            state->verifiedNonStreamLast = state->pages.size() - 1u;
                        }
                        if (fastGpuOnly != 0ull) {
                            g_stats.gpuOnlySkips.fetch_add(fastGpuOnly, std::memory_order_relaxed);
                        }
                        if (static_cast<UINT64>(pageCount) > fastGpuOnly) {
                            g_stats.writeWatchSkips.fetch_add(
                                static_cast<UINT64>(pageCount) - fastGpuOnly, std::memory_order_relaxed);
                        }
                        setOutState();
                        result.status = UmaBufferRefreshStatus::UpToDate;
                        if (profEnabled) {
                            rprof.AddSub(rprof.wwTicks, UmaQpcNow() - tWwBlock0);
                        }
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
                ++rprof.wwCalls;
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
                        state->preferWriteWatchOverRo = false;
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
                            state->preferWriteWatchOverRo = false;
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
                            for (size_t p = firstPage; p <= lastPage; ++p) {
                                state->pages[p].wwEpoch = tls.wwPageEpochs[p - firstPage];
                                state->pages[p].wwTracked = 1u;
                                if (state->pages[p].IsAutoGpuOnly()) {
                                    ++fastGpuOnly;
                                }
                            }
                            state->anyWwTracked = true;
                            if (fastGpuOnly != 0ull) {
                                g_stats.gpuOnlySkips.fetch_add(fastGpuOnly, std::memory_order_relaxed);
                            }
                            if (static_cast<UINT64>(pageCount) > fastGpuOnly) {
                                g_stats.writeWatchSkips.fetch_add(
                                    static_cast<UINT64>(pageCount) - fastGpuOnly, std::memory_order_relaxed);
                            }
                            setOutState();
                            result.status = UmaBufferRefreshStatus::UpToDate;
                            if (profEnabled) {
                                rprof.AddSub(rprof.wwTicks, UmaQpcNow() - tWwBlock0);
                            }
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
        if (profEnabled) {
            rprof.AddSub(rprof.wwTicks, UmaQpcNow() - tWwBlock0);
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

    // If a whole-resource GPU-written buffer has WriteWatch-verified CPU writes on
    // previously tracked pages, or a previously RO-guarded page faulted on a CPU
    // write, fall into the per-page loop so only the CPU-written pages reclaim
    // ownership while untouched pages remain GPU-owned.
    if (wholeGpuWritten) {
        bool anyTrackedCpuReclaim = false;
        if (useWwFilter && !tls.wwDirtyFlags.empty()) {
            for (size_t p = firstPage; p <= lastPage; ++p) {
                const size_t relIdx = p - firstPage;
                const bool pWwValid = wwSampleOk && (!wwPerPageValid || tls.wwPageValid[relIdx] != 0u);
                if (pWwValid && state->pages[p].wwTracked == 1u && tls.wwDirtyFlags[relIdx] != 0u) {
                    anyTrackedCpuReclaim = true;
                    break;
                }
            }
        }
        UINT64 verifiedWholeRoFaultSeq = preSpanRoFaultLogSeq;
        if (!anyTrackedCpuReclaim && !inStreamingPool && state->anyRoArmed && roGuardGlobalEnabled) {
            bool wholeRoClean = false;
            if (!ctx.forceRescan &&
                state->wholeGpuRoVerifiedValid &&
                firstPage >= state->wholeGpuRoVerifiedFirst &&
                lastPage <= state->wholeGpuRoVerifiedLast) {
                const bool exactWhole =
                    (firstPage == state->wholeGpuRoVerifiedFirst &&
                     lastPage == state->wholeGpuRoVerifiedLast);
                UINT64 qFirst = state->wholeGpuRoVerifiedCanonFirst;
                UINT64 qLast = state->wholeGpuRoVerifiedCanonLast;
                UINT64 qAltFirst = state->wholeGpuRoVerifiedAltFirst;
                UINT64 qAltLast = state->wholeGpuRoVerifiedAltLast;
                if (!exactWhole) {
                    ensureSpanCanon();
                    qFirst = spanCanonFirst;
                    qLast = spanCanonLast;
                    qAltFirst = spanAltFirst;
                    qAltLast = spanAltLast;
                }
                const UINT64 curVerFaultSeq =
                    state->wholeGpuRoVerifiedFaultLogSeq.load(std::memory_order_acquire);
                const UINT64 curVerDisarmSeq =
                    state->wholeGpuRoVerifiedDisarmSeq.load(std::memory_order_acquire);
                uint64_t obsWholeFaultSeq = curVerFaultSeq;
                const bool roFaultOverlap = roGuard.HasFaultOverlapRangesSince(
                    curVerFaultSeq, qFirst, qLast, qAltFirst, qAltLast, &obsWholeFaultSeq);
                const bool roDisarmOverlap =
                    (curVerDisarmSeq != curRoDisarmSeq) &&
                    roDisarmTracker.HasRangeOverlapSince(curVerDisarmSeq, curRoDisarmSeq, qFirst, qLast);
                if (!roFaultOverlap && !roDisarmOverlap) {
                    wholeRoClean = true;
                    verifiedWholeRoFaultSeq = obsWholeFaultSeq;
                    if (exactWhole) {
                        if (obsWholeFaultSeq > curVerFaultSeq) {
                            state->wholeGpuRoVerifiedFaultLogSeq.store(obsWholeFaultSeq, std::memory_order_release);
                        }
                        if (curVerDisarmSeq != curRoDisarmSeq) {
                            state->wholeGpuRoVerifiedDisarmSeq.store(curRoDisarmSeq, std::memory_order_release);
                        }
                    }
                }
            }
            if (!wholeRoClean) {
                UINT64 lastCheckedRoPage = 0ull;
                bool lastCheckedFaulted = false;
                for (size_t p = firstPage; p <= lastPage; ++p) {
                    const auto& ps = state->pages[p];
                    if (!ps.RoGuardTracked()) {
                        continue;
                    }
                    const UINT64 pTitleVa = titleBaseAddr + (static_cast<UINT64>(p) << pageShift);
                    const UINT64 alignedRo = pTitleVa & ~(kTitlePageBytes - 1ull);
                    if (alignedRo < titleBaseAddr || alignedRo > bufferTitleEnd ||
                        (bufferTitleEnd - alignedRo) < kTitlePageBytes) {
                        continue;
                    }
                    if (alignedRo != lastCheckedRoPage) {
                        lastCheckedRoPage = alignedRo;
                        lastCheckedFaulted = !roGuard.IsPageStillClean(
                            alignedRo, pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot, ps.roGuardEpoch);
                    }
                    if (lastCheckedFaulted) {
                        anyTrackedCpuReclaim = true;
                        break;
                    }
                }
                if (!anyTrackedCpuReclaim) {
                    ensureSpanCanon();
                    state->wholeGpuRoVerifiedValid = true;
                    state->wholeGpuRoVerifiedFirst = firstPage;
                    state->wholeGpuRoVerifiedLast = lastPage;
                    state->wholeGpuRoVerifiedCanonFirst = spanCanonFirst;
                    state->wholeGpuRoVerifiedCanonLast = spanCanonLast;
                    state->wholeGpuRoVerifiedAltFirst = spanAltFirst;
                    state->wholeGpuRoVerifiedAltLast = spanAltLast;
                    state->wholeGpuRoVerifiedFaultLogSeq.store(preSpanRoFaultLogSeq, std::memory_order_release);
                    state->wholeGpuRoVerifiedDisarmSeq.store(curRoDisarmSeq, std::memory_order_release);
                    verifiedWholeRoFaultSeq = preSpanRoFaultLogSeq;
                } else {
                    state->wholeGpuRoVerifiedValid = false;
                }
            }
        }
        if (anyTrackedCpuReclaim) {
            try {
                tls.gpuWrittenRanges.assign(1u, pc_compat::GpuWrittenResourceTracker::ByteRange{0ull, effectiveSpan});
                wholeGpuWritten = false;
                hasGpuWrittenRanges = true;
            } catch (...) {
            }
        }
        if (wholeGpuWritten) {
            g_stats.gpuWrittenSkips.fetch_add(static_cast<UINT64>(pageCount), std::memory_order_relaxed);
            const bool wholeWatchesRo = !inStreamingPool && state->anyRoArmed && roGuardGlobalEnabled;
            if (!ctx.forceRescan && ctx.listKey != nullptr) {
                if (auto* memo = tls.EnsureMemo()) {
                    memo->Record(state, nativeBuffer, titleBaseAddr,
                                offsetBytes, rangeBytes, curResetEpoch,
                                curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, 0ull,
                                wholeWatchesRo ? verifiedWholeRoFaultSeq : 0ull,
                                curRoDisarmSeq, curGpuOwnershipEpoch,
                                false, wholeWatchesRo,
                                /*eventProtected=*/true, /*hasGpuWritten=*/true);
                }
            }
            if (outUsedRoGuard && wholeWatchesRo) {
                *outUsedRoGuard = true;
            }
            if (outCleanClass) {
                *outCleanClass = 3u;
            }
            setOutState();
            result.status = UmaBufferRefreshStatus::UpToDate;
            return result;
        }
    }
    const size_t startLoopPage = (matchedMixedCleanSpan != nullptr)
        ? static_cast<size_t>(activeUnprotected[0])
        : firstPage;
    const UINT64 firstPageOffset = static_cast<UINT64>(startLoopPage) << pageShift;
    size_t gpuRangeCursor = hasGpuWrittenRanges ? static_cast<size_t>(
        std::upper_bound(tls.gpuWrittenRanges.begin(), tls.gpuWrittenRanges.end(), firstPageOffset,
            [](UINT64 offset, const auto& range) noexcept { return offset < range.end; }) -
        tls.gpuWrittenRanges.begin()) : 0u;
    UINT64 gpuSkippedPages = 0ull;
    UINT64 zeroSkippedPages = 0ull;
    UINT64 hashSkippedPages = 0ull;
    UINT64 hashHotSubPages = 0ull;
    UINT64 hashHotSubNoRoPages = 0ull;
    UINT64 hashHotSubArmFailPages = 0ull;
    UINT64 hashHotSubStreamPages = 0ull;
    UINT64 hashFullNonStreamPages = 0ull;
    UINT64 hashFullStreamPages = 0ull;
    UINT64 hashPartialGpuPages = 0ull;
    UINT64 hashBackedOffRoPages = 0ull;
    UINT64 wwSkippedPages = 0ull;
    UINT64 gpuOnlySkippedPages = 0ull;
    UINT64 roGuardCleanSkippedPages = 0ull;
    UINT64 cardPeriodicSkippedPages = 0ull;
    UINT64 autoGpuOnlyPromotedPages = 0ull;
    UINT64 subPieceDiffUploadCount = 0ull;
    UINT64 subPieceSavedByteCount = 0ull;
    bool rangeAnyRoArmed = false;
    bool allEventProtected = !ctx.forceRescan && (!inStreamingPool || streamXmemMapGen != 0ull);
    bool anyPageSkippedWwAdvance = false;
    UINT32 cleanSpanGpuOnlyPages = 0u;
    UINT32 cleanSpanRoCleanPages = 0u;
    UINT32 cleanSpanGpuWrittenPages = 0u;
    UINT32 cleanSpanUnmappedPages = 0u;
    std::array<uint32_t, BufferState::CleanSpanEntry::kMaxUnprotectedPages> newUnprotectedPages{};
    uint8_t newUnprotectedCount = 0u;
    bool newUnprotectedOverflow = false;
    const auto noteUnprotectedPage = [&](size_t pageIdx) noexcept {
        allEventProtected = false;
        if (!newUnprotectedOverflow) {
            const uint32_t idx32 = static_cast<uint32_t>(pageIdx);
            if (newUnprotectedCount == 0u || newUnprotectedPages[newUnprotectedCount - 1u] != idx32) {
                if (newUnprotectedCount < BufferState::CleanSpanEntry::kMaxUnprotectedPages) {
                    newUnprotectedPages[newUnprotectedCount++] = idx32;
                } else {
                    newUnprotectedOverflow = true;
                }
            }
        }
    };
    if (matchedMixedCleanSpan != nullptr) {
        const auto& mcs = *matchedMixedCleanSpan;
        if (mcs.anyRoGuard != 0u) {
            rangeAnyRoArmed = true;
        }
        if (matchedMixedExactSpan) {
            gpuOnlySkippedPages = mcs.gpuOnlyPages;
            roGuardCleanSkippedPages = mcs.roCleanPages;
            gpuSkippedPages = mcs.gpuWrittenPages;
            cleanSpanGpuOnlyPages = mcs.gpuOnlyPages;
            cleanSpanRoCleanPages = mcs.roCleanPages;
            cleanSpanGpuWrittenPages = mcs.gpuWrittenPages;
            cleanSpanUnmappedPages = mcs.unmappedPages;
        } else {
            const UINT64 skippedProtected = static_cast<UINT64>(pageCount - activeUnprotectedCount);
            if (mcs.anyRoGuard == 0u && mcs.gpuWrittenPages == 0u && mcs.unmappedPages == 0u) {
                gpuOnlySkippedPages = skippedProtected;
            } else if (mcs.anyGpuOnly == 0u && mcs.gpuWrittenPages == 0u && mcs.unmappedPages == 0u) {
                roGuardCleanSkippedPages = skippedProtected;
            } else if (mcs.anyGpuOnly == 0u && mcs.anyRoGuard == 0u && mcs.unmappedPages == 0u) {
                gpuSkippedPages = skippedProtected;
            } else {
                g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }
    const UINT64 preSeededRoCleanPages = roGuardCleanSkippedPages;
    bool spanCpuBaseAttempted = (cpuSpanBase != 0ull);
    bool spanCpuBaseValid = (cpuSpanBase != 0ull);
    const auto getPageKnownCpuVa = [&](UINT64 pageOff) noexcept -> UINT64 {
        if (!spanCpuBaseAttempted) {
            spanCpuBaseAttempted = true;
            spanCpuBaseValid = resolveSpanCpuRange(cpuSpanBase);
        }
        if (!spanCpuBaseValid || pageOff < spanStart) {
            return 0ull;
        }
        const UINT64 delta = pageOff - spanStart;
        if (delta > UINTPTR_MAX - cpuSpanBase) {
            return 0ull;
        }
        return cpuSpanBase + delta;
    };

    const UINT32 cardCompareEvery = UmaBufferCardCompareEvery();
    const UINT32 gpuOnlyPromoteRounds = UmaBufferGpuOnlyPromoteRounds();
    const bool bufferAutoGpuOnlyEligible =
        !state->isCpuWritableHeap && !state->isReadbackHeap &&
        (hasGpuWrittenRanges || state->explicitTitleGpuWrite) &&
        (gpuOnlyPromoteRounds > 0u);
    const bool anyDsNonStreamMarks = spanHasNonStreamDsOverlap;
    const auto setPageAutoGpuOnly = [&](PageState& pageSt, bool v) noexcept {
        const bool prev = pageSt.IsAutoGpuOnly();
        if (prev == v) {
            return;
        }
        pageSt.SetAutoGpuOnly(v);
        if (state->wholeBufferUniformWw) {
            if (v) {
                ++state->wholeBufferAutoGpuOnlyCount;
            } else if (state->wholeBufferAutoGpuOnlyCount > 0ull) {
                --state->wholeBufferAutoGpuOnlyCount;
            }
        }
    };
    auto advanceQuiescentAndMaybePromote = [&](PageState& pageSt, bool allowPeriodicArm) noexcept {
        if (pageSt.cleanRounds < 255u) {
            ++pageSt.cleanRounds;
        }
        // Only arm periodic skips when explicitly opted in via PC_COMPAT_UMA_CARD_COMPARE_EVERY > 1,
        // and never re-arm or clear WasMutated on pages that have ever been observed mutating on CPU.
        if (allowPeriodicArm && cardCompareEvery > 1u && !pageSt.WasMutated() &&
            pageSt.cleanRounds >= kQuiescentCleanRounds) {
            pageSt.periodicSkipRemain = static_cast<UINT16>(cardCompareEvery - 1u);
        }
        // Only auto-promote pages that have never been observed mutating on CPU and are
        // actively write-monitored (WriteWatch or armed RO guard); unguarded pages must
        // never permanently stop checking for CPU writes.
        const bool hasActiveWriteMonitor = !allowPeriodicArm || pageSt.RoGuardTracked();
        if (bufferAutoGpuOnlyEligible && hasActiveWriteMonitor &&
            !pageSt.WasMutated() && !pageSt.IsAutoGpuOnly() && pageSt.uploaded == 1u) {
            if (pageSt.cleanRounds >= gpuOnlyPromoteRounds) {
                setPageAutoGpuOnly(pageSt, true);
                ++autoGpuOnlyPromotedPages;
            }
        }
    };

    const bool streamingRoGuardEnabled = inStreamingPool && roGuardGlobalEnabled;
    const bool nonStreamingRoGuardEnabled = !inStreamingPool && !wwSampleOk && roGuardGlobalEnabled;
    size_t nonStreamRoUnarmablePages = 0u;
    size_t nonStreamRoBackedOffPages = 0u;
    UINT64 cachedStreamPageBase = 0ull;
    pc_compat::StreamingPageQueryResult cachedStreamInfo{};
    UINT64 cachedDsEpoch = 0ull;
    UINT64 cachedRemapEpoch = 0ull;
    UINT64 cachedPoolAPage = 0ull;
    UINT64 cachedPoolBPage = 0ull;
    bool cachedRoArmAttempted = false;
    bool cachedRoArmed = false;
    UINT64 cachedRoArmedEpoch = 0ull;
    bool cachedStreamRoVerifiedClean = false;
    UINT64 cachedStreamRoVerifiedEpoch = 0ull;
    UINT32 cachedStreamRoVerifiedPfn = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    bool cachedStreamRoBlockNoted = false;
    UINT64 cachedNonStreamRoPageBase = 0ull;
    UINT64 cachedNonStreamRoPrimary = 0ull;
    UINT64 cachedNonStreamRoPeer = 0ull;
    UINT64 cachedNonStreamDsEpoch = 0ull;
    UINT64 cachedNonStreamDsPageBase = 0ull;
    UINT64 cachedNonStreamDsOnlyEpoch = 0ull;
    bool cachedNonStreamRoArmAttempted = false;
    bool cachedNonStreamRoArmed = false;
    UINT64 cachedNonStreamRoArmedEpoch = 0ull;
    bool cachedNonStreamRoVerifiedClean = false;
    UINT64 cachedNonStreamRoVerifiedEpoch = 0ull;
    bool cachedNonStreamRoBlockNoted = false;
    bool hasCallNowSec = false;
    UINT16 callNowSec = 0u;
    auto getCallNowSec = [&]() noexcept -> UINT16 {
        if (!hasCallNowSec) {
            callNowSec = CoarseTickSec(::GetTickCount64());
            hasCallNowSec = true;
        }
        return callNowSec;
    };

    const size_t loopCount = (matchedMixedCleanSpan != nullptr)
        ? static_cast<size_t>(activeUnprotectedCount)
        : pageCount;
    rprof.SwitchTo(RangeProfStage::Loop);
    for (size_t loopIdx = 0u; loopIdx < loopCount; ++loopIdx) {
        const size_t p = (matchedMixedCleanSpan != nullptr)
            ? static_cast<size_t>(activeUnprotected[loopIdx])
            : (firstPage + loopIdx);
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
                state->anyWwTracked = true;
                if (state->wholeBufferUniformWw &&
                    !(firstPage == 0u && lastPage + 1u == state->pages.size())) {
                    state->wholeBufferSubRangeAdvanced = true;
                }
                noteUnprotectedPage(p);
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
        bool pageReclaimedFromGpu = false;
        if (hasGpuWrittenRanges) {
            const UINT64 pageEnd = pageOff + pageLen;
            while (gpuRangeCursor < tls.gpuWrittenRanges.size() &&
                   tls.gpuWrittenRanges[gpuRangeCursor].end <= pageOff) {
                ++gpuRangeCursor;
            }
            // Bidirectional UMA ownership: when WriteWatch or an armed RO-guard fault
            // proves the CPU wrote to a previously tracked page (or 4 KiB sub-pages)
            // overlapping a GPU-written range, reclaim ONLY those CPU-written bytes so
            // new CPU data uploads without clobbering untouched GPU-owned bytes.
            bool roReclaimFaulted = false;
            if (!inStreamingPool && ps.RoGuardTracked() && roGuardGlobalEnabled &&
                !(useWwFilter && pageWwValid && pageWwDirty && ps.wwTracked == 1u)) {
                const UINT64 alignedRo = pageTitleVa & ~(kTitlePageBytes - 1ull);
                if (alignedRo >= titleBaseAddr && alignedRo <= bufferTitleEnd &&
                    (bufferTitleEnd - alignedRo) >= kTitlePageBytes &&
                    !roGuard.IsPageStillClean(
                        alignedRo, pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot, ps.roGuardEpoch)) {
                    roReclaimFaulted = true;
                    state->wholeGpuRoVerifiedValid = false;
                    if (!state->wwUnsupported && effectiveSpan <= (1024ull * 1024ull)) {
                        state->preferWriteWatchOverRo = true;
                    }
                }
            }
            if (((useWwFilter && pageWwValid && pageWwDirty && ps.wwTracked == 1u) || roReclaimFaulted) &&
                gpuRangeCursor < tls.gpuWrittenRanges.size() &&
                tls.gpuWrittenRanges[gpuRangeCursor].begin < pageEnd) {
                bool clearedAny = false;
                const auto tryReclaimSubRange = [&](UINT64 subBegin, UINT64 subEnd, bool requireContentDiff) noexcept {
                    if (subBegin >= subEnd) {
                        return;
                    }
                    const UINT64 subLen = subEnd - subBegin;
                    const bool exclusive4k =
                        (((titleBaseAddr + subBegin) & 4095ull) == 0ull) &&
                        (subLen >= 4096ull);
                    if (exclusive4k && !requireContentDiff) {
                        if (gpuWritten.ClearWrittenRange(nativeBuffer, subBegin, subEnd, state->bufferWidth)) {
                            clearedAny = true;
                        }
                    } else if (ps.uploaded == 1u) {
                        // Sub-4 KiB / unaligned buffer sharing an OS page with another allocation:
                        // verify CPU bytes actually changed before reclaiming GPU ownership.
                        UINT64 probeHash = 0ull;
                        bool probeNonZero = false;
                        bool probeScratch = false;
                        if (HashAndProbeTitleUmaPage(
                                titleBaseAddr + pageOff, tls.pageBuf.data(), static_cast<size_t>(pageLen),
                                probeHash, probeNonZero, probeScratch, (pageShift == kLargePageShift),
                                0ull, nullptr) &&
                            probeHash != ps.hash) {
                            if (gpuWritten.ClearWrittenRange(nativeBuffer, subBegin, subEnd, state->bufferWidth)) {
                                clearedAny = true;
                            }
                        }
                    }
                };
                if (!roReclaimFaulted &&
                    pageShift == kLargePageShift &&
                    relIdx < tls.wwSubPageMasks.size() &&
                    tls.wwSubPageMasks[relIdx] != 0u &&
                    tls.wwSubPageMasks[relIdx] != 0xFFFFu) {
                    const uint16_t mask = tls.wwSubPageMasks[relIdx];
                    const size_t totalSubs = static_cast<size_t>((pageLen + 4095ull) >> kSmallPageShift);
                    size_t s = 0u;
                    while (s < totalSubs && s < 16u) {
                        if ((mask & (1u << s)) == 0u) {
                            ++s;
                            continue;
                        }
                        const size_t runStart = s;
                        while (s < totalSubs && s < 16u && (mask & (1u << s)) != 0u) {
                            ++s;
                        }
                        const UINT64 subBegin = pageOff + (static_cast<UINT64>(runStart) << kSmallPageShift);
                        const UINT64 subEnd = (std::min)(pageEnd, pageOff + (static_cast<UINT64>(s) << kSmallPageShift));
                        tryReclaimSubRange(subBegin, subEnd, false);
                    }
                } else {
                    // When reclaiming via a 64 KiB RO-guard fault on a 4 KiB-paged buffer,
                    // verify each 4 KiB page actually changed if the 64 KiB block is shared.
                    const bool requireDiff = roReclaimFaulted && (pageShift == kSmallPageShift);
                    tryReclaimSubRange(pageOff, pageEnd, requireDiff);
                }
                if (clearedAny) {
                    pageReclaimedFromGpu = true;
                    bool wholeNow = false;
                    const HRESULT snapHr = gpuWritten.GetRangeSnapshot(nativeBuffer, tls.gpuWrittenRanges, wholeNow);
                    hasGpuWrittenRanges = (snapHr == S_OK && !tls.gpuWrittenRanges.empty());
                    gpuRangeCursor = hasGpuWrittenRanges ? static_cast<size_t>(
                        std::upper_bound(tls.gpuWrittenRanges.begin(), tls.gpuWrittenRanges.end(), pageOff,
                            [](UINT64 offset, const auto& range) noexcept { return offset < range.end; }) -
                        tls.gpuWrittenRanges.begin()) : 0u;
                }
            }
            if (hasGpuWrittenRanges &&
                gpuRangeCursor < tls.gpuWrittenRanges.size() &&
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
                    // Entire page is GPU-written and had no verified CPU reclaim:
                    // skip CPU sync so GPU-owned VRAM bytes are preserved.
                    if (ps.uploaded == 0u) {
                        ps.uploaded = 2u;
                        if (state->wholeBufferUniformWw) {
                            state->MaterializeUniformWwEpoch();
                        }
                    }
                    if (pageWwValid) {
                        ps.wwEpoch = pageObservedWwEpoch;
                        ps.wwTracked = 1u;
                        state->anyWwTracked = true;
                        if (state->wholeBufferUniformWw &&
                            !(firstPage == 0u && lastPage + 1u == state->pages.size())) {
                            state->wholeBufferSubRangeAdvanced = true;
                        }
                        noteUnprotectedPage(p);
                    }
                    ++gpuSkippedPages;
                    ++cleanSpanGpuWrittenPages;
                    continue;
                }
                // Only part of the page is GPU-written: upload only CPU-owned sub-intervals.
                partialGpuOverlap = true;
            }
        }

        pc_compat::StreamingPageKind pageKind = pc_compat::StreamingPageKind::Unknown;
        UINT32 pagePfnSlot = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
        UINT64 pageDsEpoch = 0ull;
        UINT64 pageRemapEpoch = 0ull;
        bool pageRemapped = false;
        UINT64 pageRoPrimary = 0ull;
        bool pageRoArmed = false;
        UINT64 pageRoArmedEpoch = 0ull;
        bool roGuardFaultedOnThisPage = false;
        bool pageRoBackedOff = false;
        bool pageRoInCooldown = false;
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
                cachedStreamRoVerifiedClean = false;
                cachedStreamRoVerifiedEpoch = 0ull;
                cachedStreamRoVerifiedPfn = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                cachedStreamRoBlockNoted = false;
            }
            pageKind = cachedStreamInfo.kind;
            pagePfnSlot = cachedStreamInfo.pfnSlot;
            pageDsEpoch = spanNeedsPerPageStreamDsQuery ? cachedDsEpoch : ps.dsEpoch;
            pageRemapEpoch = spanNeedsPerPageStreamRemapQuery ? cachedRemapEpoch : ps.remapEpoch;
            pageRemapped = (pageRemapEpoch > ps.remapEpoch);
            if (pageRemapped) {
                if (ps.RoGuardTracked()) {
                    ps.SetRoGuardTracked(false);
                    state->ClearRoBlockForPage(p);
                    state->InvalidateCleanSpansCovering(p);
                }
                ps.roGuardPfn = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                ps.roArmFailCount = 0u;
                ps.cleanRounds = 0u;
                ps.periodicSkipRemain = 0u;
                setPageAutoGpuOnly(ps, false);
            }
            ps.streamKind = static_cast<uint8_t>(pageKind);

            if (pageKind == pc_compat::StreamingPageKind::GpuOnly) {
                if (ps.RoGuardTracked()) {
                    ps.SetRoGuardTracked(false);
                    state->ClearRoBlockForPage(p);
                    state->InvalidateCleanSpansCovering(p);
                }
                if (!ctx.forceRescan && !pageRemapped &&
                    ps.uploaded == 1u &&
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
                    ((cachedStreamRoVerifiedClean &&
                      ps.roGuardEpoch == cachedStreamRoVerifiedEpoch &&
                      pagePfnSlot == cachedStreamRoVerifiedPfn) ||
                     roGuard.IsPageStillClean(pageRoPrimary, pagePfnSlot, ps.roGuardEpoch))) {
                    cachedStreamRoVerifiedClean = true;
                    cachedStreamRoVerifiedEpoch = ps.roGuardEpoch;
                    cachedStreamRoVerifiedPfn = pagePfnSlot;
                    if (!cachedStreamRoBlockNoted) {
                        (void)state->NoteRoBlockArmed(p, pageRoPrimary, pagePfnSlot, ps.roGuardEpoch);
                        cachedStreamRoBlockNoted = true;
                    }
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
                        state->ClearRoBlockForPage(p);
                        state->InvalidateCleanSpansCovering(p);
                    }
                    if ((rgSt.faulted || rgSt.backedOff) && rgSt.epoch != 0ull) {
                        observedRoFaultEpoch = rgSt.epoch;
                        if (rgSt.epoch != ps.roGuardEpoch) {
                            roGuardFaultedOnThisPage = true;
                        }
                    }
                    if (rgSt.faulted && rgSt.pfnSlot == pagePfnSlot && rgSt.faultCooldownActive) {
                        pageRoInCooldown = true;
                    }
                    if (rgSt.backedOff && rgSt.pfnSlot == pagePfnSlot) {
                        if (!rgSt.backoffCooldownElapsed) {
                            roSlotBackedOff = true;
                            pageRoBackedOff = true;
                        }
                        if (roGuardFaultedOnThisPage || ps.roGuardEpoch == 0ull) {
                            ps.SetWasMutated(true);
                        }
                    }
                } else if (ps.RoGuardTracked()) {
                    ps.SetRoGuardTracked(false);
                    state->ClearRoBlockForPage(p);
                    state->InvalidateCleanSpansCovering(p);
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
                    !roSlotBackedOff && !pageRoInCooldown && !skipRoArmForQuiescentCard) {
                    const bool roArmAllowed =
                        (ps.roArmFailCount == 0u) ||
                        IsCoarseTickReached(getCallNowSec(), ps.roRetryTickSec);
                    if (roArmAllowed && !cachedRoArmAttempted) {
                        cachedRoArmAttempted = true;
                        ++rprof.roArmCalls;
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
                if (ps.RoGuardTracked()) {
                    ps.SetRoGuardTracked(false);
                    state->ClearRoBlockForPage(p);
                    state->InvalidateCleanSpansCovering(p);
                }
                setPageAutoGpuOnly(ps, false);
                ps.cleanRounds = 0u;
                ps.periodicSkipRemain = 0u;
                if (!ctx.forceRescan) {
                    ps.uploaded = 3u;
                    if (state->wholeBufferUniformWw) {
                        state->MaterializeUniformWwEpoch();
                    }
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
                state->ClearRoBlockForPage(p);
                state->InvalidateCleanSpansCovering(p);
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
                    cachedNonStreamRoVerifiedClean = false;
                    cachedNonStreamRoVerifiedEpoch = 0ull;
                    cachedNonStreamRoBlockNoted = false;
                }
                pageDsEpoch = cachedNonStreamDsEpoch;
                pageRoPrimary = cachedNonStreamRoPrimary;
                const UINT64 pageRoPeer = cachedNonStreamRoPeer;
                if (ps.uploaded == 1u &&
                    ps.RoGuardTracked() &&
                    pageDsEpoch <= ps.dsEpoch &&
                    pageRoPrimary != 0ull &&
                    ((cachedNonStreamRoVerifiedClean &&
                      ps.roGuardEpoch == cachedNonStreamRoVerifiedEpoch) ||
                     roGuard.IsPageStillClean(pageRoPrimary, pagePfnSlot, ps.roGuardEpoch))) {
                    cachedNonStreamRoVerifiedClean = true;
                    cachedNonStreamRoVerifiedEpoch = ps.roGuardEpoch;
                    if (!cachedNonStreamRoBlockNoted) {
                        (void)state->NoteRoBlockArmed(p, pageRoPrimary, pagePfnSlot, ps.roGuardEpoch);
                        cachedNonStreamRoBlockNoted = true;
                    }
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
                        state->ClearRoBlockForPage(p);
                        state->InvalidateCleanSpansCovering(p);
                    }
                    if ((rgSt.faulted || rgSt.backedOff) && rgSt.epoch != 0ull) {
                        observedRoFaultEpoch = rgSt.epoch;
                        if (rgSt.epoch != ps.roGuardEpoch) {
                            roGuardFaultedOnThisPage = true;
                        }
                    }
                    if (rgSt.faulted && rgSt.faultCooldownActive) {
                        pageRoInCooldown = true;
                    }
                    if (rgSt.backedOff) {
                        if (!rgSt.backoffCooldownElapsed) {
                            roSlotBackedOff = true;
                            pageRoBackedOff = true;
                            ++nonStreamRoBackedOffPages;
                        }
                        if (roGuardFaultedOnThisPage || ps.roGuardEpoch == 0ull) {
                            ps.SetWasMutated(true);
                        }
                    }
                } else if (ps.RoGuardTracked()) {
                    ps.SetRoGuardTracked(false);
                    state->ClearRoBlockForPage(p);
                    state->InvalidateCleanSpansCovering(p);
                }
                if (pageDsEpoch > ps.dsEpoch) {
                    ps.roArmFailCount = 0u;
                }
                const bool skipRoArmForQuiescentCard =
                    !ctx.forceRescan && !pageRemapped && !pageWwDirty &&
                    !roGuardFaultedOnThisPage && pageDsEpoch <= ps.dsEpoch &&
                    ps.uploaded == 1u && !partialGpuOverlap &&
                    (!ps.WasMutated() && cardCompareEvery > 1u && ps.periodicSkipRemain > 0u);
                if (pageRoPrimary != 0ull &&
                    !roSlotBackedOff && !pageRoInCooldown && !skipRoArmForQuiescentCard) {
                    const bool roArmAllowed =
                        (ps.roArmFailCount == 0u) ||
                        IsCoarseTickReached(getCallNowSec(), ps.roRetryTickSec);
                    if (roArmAllowed && !cachedNonStreamRoArmAttempted) {
                        cachedNonStreamRoArmAttempted = true;
                        ++rprof.roArmCalls;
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
                        if (!pageRoArmed && ps.roArmFailCount >= 2u) {
                            ++nonStreamRoUnarmablePages;
                        }
                    }
                }
            } else if (ps.RoGuardTracked()) {
                ps.SetRoGuardTracked(false);
                state->ClearRoBlockForPage(p);
                state->InvalidateCleanSpansCovering(p);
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
            setPageAutoGpuOnly(ps, false);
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
                    setPageAutoGpuOnly(ps, false);
                }
                if (!ps.WasMutated() && cardCompareEvery > 1u && ps.periodicSkipRemain > 0u) {
                    --ps.periodicSkipRemain;
                    if (pageWwValid) {
                        if (ps.wwTracked == 0u || pageObservedWwEpoch > ps.wwEpoch) {
                            ps.wwEpoch = pageObservedWwEpoch;
                        }
                        ps.wwTracked = 1u;
                        state->anyWwTracked = true;
                        if (state->wholeBufferUniformWw &&
                            !(firstPage == 0u && lastPage + 1u == state->pages.size())) {
                            state->wholeBufferSubRangeAdvanced = true;
                        }
                    }
                    ++cardPeriodicSkippedPages;
                    noteUnprotectedPage(p);
                    continue;
                }
            }
        }
        // Streaming classification is a dirty-tracking hint, not an address
        // translation. All payload reads retain the original guest VA.
        const UINT64 effectiveReadVa = pageTitleVa;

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
                state->anyWwTracked = true;
                if (state->wholeBufferUniformWw &&
                    !(firstPage == 0u && lastPage + 1u == state->pages.size())) {
                    state->wholeBufferSubRangeAdvanced = true;
                }
            }
            if (pageRoArmed && pageRoPrimary != 0ull &&
                roGuard.IsPageStillClean(pageRoPrimary, pagePfnSlot, pageRoArmedEpoch)) {
                ps.SetRoGuardTracked(true);
                ps.roGuardEpoch = pageRoArmedEpoch;
                ps.roGuardPfn = pagePfnSlot;
                (void)state->NoteRoBlockArmed(p, pageRoPrimary, pagePfnSlot, pageRoArmedEpoch);
                state->anyRoArmed = true;
                rangeAnyRoArmed = true;
                ++cleanSpanRoCleanPages;
            } else {
                if (ps.RoGuardTracked()) {
                    ps.SetRoGuardTracked(false);
                    state->ClearRoBlockForPage(p);
                    state->InvalidateCleanSpansCovering(p);
                }
                if (observedRoFaultEpoch != 0ull) {
                    ps.roGuardEpoch = observedRoFaultEpoch;
                }
                if (pageKind == pc_compat::StreamingPageKind::GpuOnly) {
                    ps.roGuardPfn = pagePfnSlot;
                    ++cleanSpanGpuOnlyPages;
                } else {
                    noteUnprotectedPage(p);
                }
            }
        };

        const auto markUnreadablePage = [&]() noexcept {
            ps.uploaded = 3u;
            ps.SetPartialHash(false);
            setPageAutoGpuOnly(ps, false);
            if (state->wholeBufferUniformWw) {
                state->MaterializeUniformWwEpoch();
            }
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
            if (ps.RoGuardTracked()) {
                ps.SetRoGuardTracked(false);
                state->ClearRoBlockForPage(p);
                state->InvalidateCleanSpansCovering(p);
            }
            if (pageKind == pc_compat::StreamingPageKind::GpuOnly) {
                ps.roGuardPfn = pagePfnSlot;
                ++cleanSpanGpuOnlyPages;
            } else {
                noteUnprotectedPage(p);
            }
            if (pageWwValid) {
                ps.wwEpoch = pageObservedWwEpoch;
                ps.wwTracked = 1u;
                state->anyWwTracked = true;
            }
        };

        // Hot 64 KiB page fast path: check and upload ONLY the 4 KiB sub-pages intersecting
        // [offsetBytes, offsetBytes + clampedLen) (and marked dirty by WriteWatch if tracked).
        if (pageShift == kLargePageShift &&
            !partialGpuOverlap &&
            !pageReclaimedFromGpu &&
            ps.uploaded == 1u &&
            !ps.PartialHash() &&
            ps.HasSubPageHashes() &&
            !pageRemapped &&
            !ctx.forceRescan) {
            const auto subIt = state->hotSubPageHashes.find(p);
            if (subIt != state->hotSubPageHashes.end()) {
                const UINT64 tHash0 = profEnabled ? UmaQpcNow() : 0ull;
                const auto& prevSubHashes = subIt->second;
                const UINT64 reqStart = (std::max)(pageOff, offsetBytes);
                const UINT64 reqEnd = (std::min)(pageOff + pageLen, offsetBytes + clampedLen);
                const size_t totalSubs = static_cast<size_t>((pageLen + 4095ull) >> kSmallPageShift);
                const bool filterWwSubs =
                    (useWwFilter && pageWwValid && ps.wwTracked == 1u &&
                     pageDsEpoch <= ps.dsEpoch && relIdx < tls.wwSubPageMasks.size());
                // When RO-Guard just armed this 64 KiB page (or WriteWatch needs an initial
                // full-page baseline before tracking), scan all 4 KiB sub-pages once so
                // every sub-page is synced with VRAM and hardware protection can take over.
                const bool expandHotSubForProtection =
                    !filterWwSubs &&
                    (pageRoArmed || (pageWwValid && ps.wwTracked == 0u));
                const size_t firstSub = expandHotSubForProtection
                    ? size_t{0u}
                    : static_cast<size_t>((reqStart - pageOff) >> kSmallPageShift);
                const size_t lastSub = expandHotSubForProtection
                    ? (totalSubs > 0u ? (totalSubs - 1u) : size_t{0u})
                    : static_cast<size_t>((reqEnd - 1ull - pageOff) >> kSmallPageShift);
                const uint16_t wwSubMask = filterWwSubs ? tls.wwSubPageMasks[relIdx] : uint16_t{0xFFFFu};
                uint16_t checkedMask = 0u;
                bool anySubDirty = false;
                bool anySubUnreadable = false;
                bool anySubHashed = false;
                UINT64 subUploadedBytes = 0ull;
                std::array<UINT64, 16u> batchSubHashes{};
                bool usedBatchSubHash = false;
                const UINT64 knownHotCpu = getPageKnownCpuVa(pageOff);
                if (knownHotCpu >= 0x10000ull) {
                    if (HashSubPagesContiguousSeh(
                            knownHotCpu, pageLen, firstSub, lastSub, totalSubs,
                            filterWwSubs, wwSubMask, batchSubHashes)) {
                        usedBatchSubHash = true;
                    } else {
                        spanCpuBaseValid = false;
                        state->cachedContigValid = false;
                    }
                }
                if (!usedBatchSubHash) {
                    const size_t pageRemainForBatch =
                        static_cast<size_t>(kTitlePageBytes - (effectiveReadVa % kTitlePageBytes));
                    if (effectiveReadVa >= 0x10000ull && pageLen <= pageRemainForBatch) {
                        UINT64 cpuBase = 0;
                        if (pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(
                                effectiveReadVa, static_cast<size_t>(pageLen), &cpuBase) &&
                            HashSubPagesContiguousSeh(
                                cpuBase, pageLen, firstSub, lastSub, totalSubs,
                                filterWwSubs, wwSubMask, batchSubHashes)) {
                            usedBatchSubHash = true;
                        }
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
                        if (!ReadTitleUmaRange(subReadVa, tls.pageBuf.data(), static_cast<size_t>(subLen))) {
                            anySubUnreadable = true;
                            continue;
                        }
                        subHash = HashAndProbePage(tls.pageBuf.data(), static_cast<size_t>(subLen), subNonZero);
                        if (subHash == prevSubHashes[s]) {
                            continue;
                        }
                    } else {
                        const bool subProbeOk = HashAndProbeTitleUmaPage(
                            subReadVa, tls.pageBuf.data(), static_cast<size_t>(subLen),
                            subHash, subNonZero, subCopied);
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
                                state->anyWwTracked = true;
                                if (state->wholeBufferUniformWw &&
                                    !(firstPage == 0u && lastPage + 1u == state->pages.size())) {
                                    state->wholeBufferSubRangeAdvanced = true;
                                }
                            }
                            if (coveredAllSubs) {
                                const UINT64 cleanDsEpoch =
                                    (inStreamingPool && !spanNeedsPerPageStreamDsQuery &&
                                     curDsGlobalSeq > pageDsEpoch)
                                        ? curDsGlobalSeq
                                        : pageDsEpoch;
                                if (cleanDsEpoch > ps.dsEpoch || !inStreamingPool) {
                                    ps.dsEpoch = cleanDsEpoch;
                                }
                                const UINT64 cleanRemapEpoch =
                                    (inStreamingPool && !spanNeedsPerPageStreamRemapQuery &&
                                     curPoolRemapEpoch > pageRemapEpoch)
                                        ? curPoolRemapEpoch
                                        : pageRemapEpoch;
                                if (cleanRemapEpoch > ps.remapEpoch) {
                                    ps.remapEpoch = cleanRemapEpoch;
                                }
                            }
                            if (coveredAllSubs && pageRoArmed && pageRoPrimary != 0ull &&
                                roGuard.IsPageStillClean(pageRoPrimary, pagePfnSlot, pageRoArmedEpoch)) {
                                ps.SetRoGuardTracked(true);
                                ps.roGuardEpoch = pageRoArmedEpoch;
                                ps.roGuardPfn = pagePfnSlot;
                                (void)state->NoteRoBlockArmed(p, pageRoPrimary, pagePfnSlot, pageRoArmedEpoch);
                                state->anyRoArmed = true;
                                rangeAnyRoArmed = true;
                                ++cleanSpanRoCleanPages;
                            } else if (coveredAllSubs && pageKind == pc_compat::StreamingPageKind::GpuOnly) {
                                ps.roGuardPfn = pagePfnSlot;
                                ++cleanSpanGpuOnlyPages;
                            } else if (coveredAllSubs && observedRoFaultEpoch != 0ull) {
                                ps.roGuardEpoch = observedRoFaultEpoch;
                                noteUnprotectedPage(p);
                            } else {
                                noteUnprotectedPage(p);
                            }
                            if (coveredAllSubs) {
                                advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                            }
                        } else {
                            anyPageSkippedWwAdvance = true;
                            noteUnprotectedPage(p);
                        }
                        if (filterWwSubs && !anySubHashed) {
                            ++wwSkippedPages;
                        } else {
                            ++hashSkippedPages;
                            ++hashHotSubPages;
                            if (pageRoPrimary == 0ull) {
                                ++hashHotSubNoRoPages;
                            } else if (!pageRoBackedOff && !pageRoInCooldown && !pageRoArmed) {
                                ++hashHotSubArmFailPages;
                            }
                            if (inStreamingPool) {
                                ++hashHotSubStreamPages;
                            }
                            if (pageRoBackedOff) {
                                ++hashBackedOffRoPages;
                            }
                        }
                    } else {
                        anyPageSkippedWwAdvance = true;
                        noteUnprotectedPage(p);
                    }
                    if (profEnabled) {
                        rprof.AddSub(rprof.hashTicks, UmaQpcNow() - tHash0);
                    }
                    continue;
                }
                if (subUploadedBytes > 0ull && subUploadedBytes < pageLen) {
                    ++subPieceDiffUploadCount;
                    subPieceSavedByteCount += (pageLen - subUploadedBytes);
                }
                ps.cleanRounds = 0u;
                ps.periodicSkipRemain = 0u;
                setPageAutoGpuOnly(ps, false);
                ps.SetWasMutated(true);
                if (!anySubUnreadable && (coveredAllSubs || coveredAllWwDirty)) {
                    const UINT64 commitDsEpoch =
                        (inStreamingPool && !spanNeedsPerPageStreamDsQuery &&
                         curDsGlobalSeq > pageDsEpoch)
                            ? curDsGlobalSeq
                            : pageDsEpoch;
                    const UINT64 commitRemapEpoch =
                        (inStreamingPool && !spanNeedsPerPageStreamRemapQuery &&
                         curPoolRemapEpoch > pageRemapEpoch)
                            ? curPoolRemapEpoch
                            : pageRemapEpoch;
                    try {
                        tls.pageCommits.push_back(PageCommitRecord{
                            p,
                            0ull,
                            0ull,
                            0ull,
                            0u,
                            pageObservedWwEpoch,
                            pageWwValid ? uint8_t{1u} : uint8_t{0u},
                            coveredAllSubs ? commitDsEpoch : ps.dsEpoch,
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
                            coveredAllSubs ? commitRemapEpoch : ps.remapEpoch});
                    } catch (...) {
                        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                        result.status = UmaBufferRefreshStatus::Error;
                        return result;
                    }
                } else {
                    anyPageSkippedWwAdvance = true;
                    noteUnprotectedPage(p);
                }
                if (profEnabled) {
                    rprof.AddSub(rprof.hashTicks, UmaQpcNow() - tHash0);
                }
                continue;
            }
            ps.SetHasSubPageHashes(false);
        }

        const UINT64 tFullHash0 = profEnabled ? UmaQpcNow() : 0ull;
        struct FullHashProfGuard {
            bool enabled;
            UINT64 start;
            RangeProfTracker& tracker;
            ~FullHashProfGuard() noexcept
            {
                if (enabled) {
                    tracker.AddSub(tracker.hashTicks, UmaQpcNow() - start);
                }
            }
        } fullHashProfGuard{profEnabled, tFullHash0, rprof};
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
        Page64kHashes snap64kHashes{};
        bool hasSnap64kHashes = false;
        uint16_t wwUploadSubMask = 0xFFFFu;
        const bool isLargePage = (pageShift == kLargePageShift);
        const UINT64 knownPageCpuVa = getPageKnownCpuVa(pageOff);

        if (!partialGpuOverlap) {
            if (ps.uploaded == 0u) {
                // Initial page landing: copy straight into TLS scratch once and compute the
                // hierarchical hash (full page + 4x16 KiB + 16x4 KiB) in a single pass.
                bool readOk = false;
                if (knownPageCpuVa >= 0x10000ull) {
                    readOk = ReadCpuDirectSeh(knownPageCpuVa, tls.pageBuf.data(), static_cast<size_t>(pageLen));
                    if (!readOk) {
                        spanCpuBaseValid = false;
                        state->cachedContigValid = false;
                    }
                }
                if (!readOk) {
                    readOk = ReadTitleUmaRange(effectiveReadVa, tls.pageBuf.data(), static_cast<size_t>(pageLen));
                }
                if (!readOk) {
                    markUnreadablePage();
                    continue;
                }
                copiedToScratch = true;
                if (isLargePage) {
                    ComputePage64kHashes(tls.pageBuf.data(), static_cast<size_t>(pageLen), snap64kHashes);
                    hasSnap64kHashes = true;
                    curHash = snap64kHashes.pageHash;
                    hasNonZero = snap64kHashes.hasNonZero;
                } else {
                    curHash = HashAndProbePage(tls.pageBuf.data(), static_cast<size_t>(pageLen), hasNonZero);
                }
                if (!hasNonZero && !pageReclaimedFromGpu) {
                    // Fresh D3D12 committed buffers are zero-initialized; skip redundant initial zero uploads
                    // while storing the exact zero-page hash so future non-zero writes are detected.
                    ps.uploaded = 1u;
                    ps.SetPartialHash(false);
                    ps.subSpanDigest = 0ull;
                    ps.hash = curHash;
                    if (isLargePage && pageLen > kPiece16kBytes &&
                        state->piece16kHashes.size() < kMaxPiece16kEntriesPerBuffer) {
                        try {
                            state->piece16kHashes[p] = snap64kHashes.pieceHashes;
                            ps.SetHasPiece16kHashes(true);
                        } catch (...) {
                        }
                    }
                    finalizeCleanPage();
                    ++zeroSkippedPages;
                    continue;
                }
            } else {
                bool knownCpuFailed = false;
                const bool probeOk = HashAndProbeTitleUmaPage(
                    effectiveReadVa, tls.pageBuf.data(), static_cast<size_t>(pageLen),
                    curHash, hasNonZero, copiedToScratch, isLargePage, knownPageCpuVa, &knownCpuFailed);
                if (knownCpuFailed) {
                    spanCpuBaseValid = false;
                    state->cachedContigValid = false;
                }
                if (!probeOk) {
                    // Mark sparse/unmapped hole as probed (3) so remaps, DS writes, or future
                    // re-probes can still detect subsequent commits.
                    markUnreadablePage();
                    continue;
                }
                if (!pageReclaimedFromGpu &&
                    ps.uploaded == 1u && !ps.PartialHash() && !ps.HasSubPageHashes() && ps.hash == curHash) {
                    finalizeCleanPage();
                    advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                    ++hashSkippedPages;
                    if (inStreamingPool) {
                        ++hashFullStreamPages;
                    } else {
                        ++hashFullNonStreamPages;
                    }
                    if (pageRoBackedOff) {
                        ++hashBackedOffRoPages;
                    }
                    continue;
                }
                if (!copiedToScratch) {
                    bool readOk = false;
                    if (knownPageCpuVa >= 0x10000ull && !knownCpuFailed) {
                        readOk = ReadCpuDirectSeh(knownPageCpuVa, tls.pageBuf.data(), static_cast<size_t>(pageLen));
                        if (!readOk) {
                            spanCpuBaseValid = false;
                            state->cachedContigValid = false;
                        }
                    }
                    if (!readOk) {
                        readOk = ReadTitleUmaRange(effectiveReadVa, tls.pageBuf.data(), static_cast<size_t>(pageLen));
                    }
                    if (!readOk) {
                        markUnreadablePage();
                        continue;
                    }
                    copiedToScratch = true;
                    // Re-hash the copied snapshot so ps.hash matches the staged bytes exactly (zero TOCTOU).
                    if (isLargePage) {
                        ComputePage64kHashes(tls.pageBuf.data(), static_cast<size_t>(pageLen), snap64kHashes);
                        hasSnap64kHashes = true;
                        curHash = snap64kHashes.pageHash;
                        hasNonZero = snap64kHashes.hasNonZero;
                    } else {
                        curHash = HashAndProbePage(tls.pageBuf.data(), static_cast<size_t>(pageLen), hasNonZero);
                    }
                    if (!pageReclaimedFromGpu &&
                        ps.uploaded == 1u && !ps.PartialHash() && !ps.HasSubPageHashes() && ps.hash == curHash) {
                        finalizeCleanPage();
                        advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                        ++hashSkippedPages;
                        if (inStreamingPool) {
                            ++hashFullStreamPages;
                        } else {
                            ++hashFullNonStreamPages;
                        }
                        if (pageRoBackedOff) {
                            ++hashBackedOffRoPages;
                        }
                        continue;
                    }
                } else if (isLargePage) {
                    ComputePage64kHashes(tls.pageBuf.data(), static_cast<size_t>(pageLen), snap64kHashes);
                    hasSnap64kHashes = true;
                    curHash = snap64kHashes.pageHash;
                    hasNonZero = snap64kHashes.hasNonZero;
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
                if (!pageReclaimedFromGpu &&
                    ps.uploaded == 1u && !ps.PartialHash() && !ps.HasSubPageHashes() && ps.HasPiece16kHashes()) {
                    if (!hasSnap64kHashes) {
                        ComputePage64kHashes(tls.pageBuf.data(), static_cast<size_t>(pageLen), snap64kHashes);
                        hasSnap64kHashes = true;
                    }
                    curPiece16kHashes = snap64kHashes.pieceHashes;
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
                    if (!hasSnap64kHashes) {
                        ComputePage64kHashes(tls.pageBuf.data(), static_cast<size_t>(pageLen), snap64kHashes);
                        hasSnap64kHashes = true;
                    }
                    curPiece16kHashes = snap64kHashes.pieceHashes;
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
            if (!pageReclaimedFromGpu && hasPrevFullHash &&
                ps.subSpanDigest == curSubSpanDigest && curCpuSubSpanBytes <= prevCpuSubBytes) {
                UINT64 fullHash = 0ull;
                bool fullHasNonZero = false;
                bool knownCpuFailed = false;
                const bool probeOk = HashAndProbeTitleUmaPage(
                    effectiveReadVa, tls.pageBuf.data(), static_cast<size_t>(pageLen),
                    fullHash, fullHasNonZero, copiedToScratch, isLargePage, knownPageCpuVa, &knownCpuFailed);
                if (knownCpuFailed) {
                    spanCpuBaseValid = false;
                    state->cachedContigValid = false;
                }
                if (!probeOk) {
                    markUnreadablePage();
                    continue;
                }
                if (fullHash == prevFullHash) {
                    finalizeCleanPage();
                    advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                    ++hashSkippedPages;
                    ++hashPartialGpuPages;
                    if (pageRoBackedOff) {
                        ++hashBackedOffRoPages;
                    }
                    continue;
                }
            }
            if (!copiedToScratch) {
                const bool readOk = ReadTitleUmaRange(
                    effectiveReadVa, tls.pageBuf.data(), static_cast<size_t>(pageLen));
                if (!readOk) {
                    markUnreadablePage();
                    continue;
                }
                copiedToScratch = true;
            }
            bool snapFullNonZero = false;
            if (isLargePage) {
                Page64kHashes partialFullSnap{};
                ComputePage64kHashes(tls.pageBuf.data(), static_cast<size_t>(pageLen), partialFullSnap);
                curFullPageHash = partialFullSnap.pageHash;
                snapFullNonZero = partialFullSnap.hasNonZero;
            } else {
                curFullPageHash = HashAndProbePage(
                    tls.pageBuf.data(), static_cast<size_t>(pageLen), snapFullNonZero);
            }
            curHasFullPageHash = 1u;
            if (!pageReclaimedFromGpu && hasPrevFullHash &&
                ps.subSpanDigest == curSubSpanDigest && curCpuSubSpanBytes <= prevCpuSubBytes &&
                curFullPageHash == prevFullHash) {
                finalizeCleanPage();
                advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                ++hashSkippedPages;
                ++hashPartialGpuPages;
                if (pageRoBackedOff) {
                    ++hashBackedOffRoPages;
                }
                continue;
            }
            // Hash and zero-probe ONLY CPU-owned sub-spans so bytes inside GPU-written sub-ranges
            // never trigger spurious uploads or clobber untracked GPU writes.
            curHash = HashAndProbeCpuSubSpans(
                tls.pageBuf.data(), pageOff, pageLen, tls.cpuSubSpans, hasNonZero);
            if (!pageReclaimedFromGpu && ps.uploaded == 0u && !hasNonZero) {
                ps.uploaded = 1u;
                ps.SetPartialHash(true);
                ps.subSpanDigest = curSubSpanDigest;
                ps.hash = curHash;
                try {
                    state->partialMeta[p] = PartialPageMeta{curFullPageHash, curCpuSubSpanBytes};
                } catch (...) {
                }
                finalizeCleanPage();
                ++zeroSkippedPages;
                continue;
            }
            if (!pageReclaimedFromGpu && ps.uploaded == 1u && ps.PartialHash() &&
                ps.subSpanDigest == curSubSpanDigest && ps.hash == curHash) {
                try {
                    state->partialMeta[p] = PartialPageMeta{curFullPageHash, curCpuSubSpanBytes};
                } catch (...) {
                }
                finalizeCleanPage();
                advanceQuiescentAndMaybePromote(ps, /*allowPeriodicArm=*/true);
                ++hashSkippedPages;
                ++hashPartialGpuPages;
                if (pageRoBackedOff) {
                    ++hashBackedOffRoPages;
                }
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
                    if (hasSnap64kHashes) {
                        promo.subHashes = snap64kHashes.subHashes;
                    } else {
                        ComputePage64kHashes(tls.pageBuf.data(), static_cast<size_t>(pageLen), snap64kHashes);
                        hasSnap64kHashes = true;
                        promo.subHashes = snap64kHashes.subHashes;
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
    if (hashHotSubPages != 0ull) {
        g_stats.hashHotSubPages.fetch_add(hashHotSubPages, std::memory_order_relaxed);
    }
    if (hashHotSubNoRoPages != 0ull) {
        g_stats.hashHotSubNoRoPages.fetch_add(hashHotSubNoRoPages, std::memory_order_relaxed);
    }
    if (hashHotSubArmFailPages != 0ull) {
        g_stats.hashHotSubArmFailPages.fetch_add(hashHotSubArmFailPages, std::memory_order_relaxed);
    }
    if (hashHotSubStreamPages != 0ull) {
        g_stats.hashHotSubStreamPages.fetch_add(hashHotSubStreamPages, std::memory_order_relaxed);
    }
    if (hashFullNonStreamPages != 0ull) {
        g_stats.hashFullNonStreamPages.fetch_add(hashFullNonStreamPages, std::memory_order_relaxed);
    }
    if (hashFullStreamPages != 0ull) {
        g_stats.hashFullStreamPages.fetch_add(hashFullStreamPages, std::memory_order_relaxed);
    }
    if (hashPartialGpuPages != 0ull) {
        g_stats.hashPartialGpuPages.fetch_add(hashPartialGpuPages, std::memory_order_relaxed);
    }
    if (hashBackedOffRoPages != 0ull) {
        g_stats.hashBackedOffRoPages.fetch_add(hashBackedOffRoPages, std::memory_order_relaxed);
    }
    if (gpuOnlySkippedPages != 0ull) {
        g_stats.gpuOnlySkips.fetch_add(gpuOnlySkippedPages, std::memory_order_relaxed);
    }
    if (roGuardCleanSkippedPages != 0ull) {
        g_stats.roGuardCleanSkips.fetch_add(roGuardCleanSkippedPages, std::memory_order_relaxed);
        if (roGuardCleanSkippedPages > preSeededRoCleanPages) {
            rprof.roLoopCleanPages += (roGuardCleanSkippedPages - preSeededRoCleanPages);
        }
    }
    rprof.SwitchTo(RangeProfStage::Upload);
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
        if (eventProtectedSpan && !ctx.forceRescan && ctx.listKey != nullptr) {
            if (auto* memo = tls.EnsureMemo()) {
                memo->Record(state, nativeBuffer, titleBaseAddr,
                            offsetBytes, rangeBytes, curResetEpoch,
                            curDsGlobalSeq, curDsNonStreamSeq, curPoolRemapEpoch, streamXmemMapGen,
                            usesRoGuard ? preSpanRoFaultLogSeq : 0ull,
                            curRoDisarmSeq, curGpuOwnershipEpoch,
                            inStreamingPool, usesRoGuard,
                            /*eventProtected=*/true, /*hasGpuWritten=*/(gpuSkippedPages > 0ull));
            }
        }
    };

    const bool anyWwTrackedInSpan = (wwSkippedPages != 0ull) || useWwFilter || wwSampleOk;
    const auto installCleanSpanEntry = [&](
        const std::array<uint32_t, BufferState::CleanSpanEntry::kMaxUnprotectedPages>& unprotPages,
        uint8_t unprotCount,
        UINT32 gpuOnlyCnt,
        UINT32 roCleanCnt,
        UINT32 gpuWrittenCnt,
        UINT32 unmappedCnt) noexcept {
        if (ctx.forceRescan || anyWwTrackedInSpan || cardPeriodicSkippedPages != 0ull ||
            (inStreamingPool && streamXmemMapGen == 0ull)) {
            return;
        }
        if (unprotCount > BufferState::CleanSpanEntry::kMaxUnprotectedPages ||
            (unprotCount > 0u && static_cast<size_t>(unprotCount) >= pageCount)) {
            return;
        }
        if (static_cast<size_t>(gpuOnlyCnt) + static_cast<size_t>(roCleanCnt) +
                static_cast<size_t>(gpuWrittenCnt) + static_cast<size_t>(unmappedCnt) +
                static_cast<size_t>(unprotCount) != pageCount) {
            return;
        }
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
        const bool spanHasRo = (rangeAnyRoArmed || roCleanCnt > 0u);
        UINT32 expectedBlocks = 0u;
        UINT64 roSigHash = 0ull;
        const bool roRevalidatable =
            spanHasRo && state->BuildCleanSpanRoSignature(firstPage, lastPage, expectedBlocks, roSigHash);
        auto& dst = state->cleanSpans[slotIdx];
        dst.valid = 0u;
        dst.firstPage = firstPage;
        dst.lastPage = lastPage;
        dst.canonFirst = spanCanonFirst;
        dst.canonLast = spanCanonLast;
        dst.altFirst = spanAltFirst;
        dst.altLast = spanAltLast;
        dst.dsSeq.store(inStreamingPool ? curDsGlobalSeq : curDsNonStreamSeq, std::memory_order_release);
        dst.dsGlobalSeq.store(curDsGlobalSeq, std::memory_order_release);
        dst.remapEpoch.store(curPoolRemapEpoch, std::memory_order_release);
        dst.xmemMapGen = streamXmemMapGen;
        dst.roFaultLogSeq.store(spanHasRo ? preSpanRoFaultLogSeq : 0ull, std::memory_order_release);
        dst.roDisarmSeq.store(curRoDisarmSeq, std::memory_order_release);
        dst.roBlockHash = roRevalidatable ? roSigHash : 0ull;
        dst.wwStripeEpochSum = 0ull;
        dst.gpuOwnershipEpoch = pc_compat::GpuWrittenResourceTracker::Instance().CpuReclaimEpoch();
        dst.wwStripeMask = 0u;
        dst.expectedArmedBlocks = roRevalidatable ? expectedBlocks : 0u;
        dst.gpuOnlyPages = gpuOnlyCnt;
        dst.roCleanPages = roCleanCnt;
        dst.gpuWrittenPages = gpuWrittenCnt;
        dst.unmappedPages = unmappedCnt;
        dst.inStreamingPool = inStreamingPool ? uint8_t{1u} : uint8_t{0u};
        dst.anyRoGuard = spanHasRo ? uint8_t{1u} : uint8_t{0u};
        dst.anyGpuOnly = (gpuOnlyCnt > 0u) ? uint8_t{1u} : uint8_t{0u};
        dst.eventProtected = (unprotCount == 0u) ? uint8_t{1u} : uint8_t{0u};
        dst.roBlockRevalidatable = roRevalidatable ? uint8_t{1u} : uint8_t{0u};
        dst.unprotectedCount = unprotCount;
        dst.unprotectedPages = unprotPages;
        dst.valid = 1u;
    };

    // Demote a non-streaming buffer to WriteWatch if RO-Guard cannot protect it
    // (WC/NC memory with zero armed pages) or if hot CPU writes exceed mixed
    // CleanSpan capacity (> kMaxUnprotectedPages backed-off pages).
    const auto maybeDemoteToWriteWatch = [&]() noexcept {
        if (!preferRoGuardOverWw || state->wwUnsupported || ctx.forceRescan) {
            return;
        }
        const bool broadlyHot =
            newUnprotectedOverflow &&
            (nonStreamRoBackedOffPages > BufferState::CleanSpanEntry::kMaxUnprotectedPages);
        const bool structurallyUnarmable =
            (nonStreamRoUnarmablePages > 0u) && !rangeAnyRoArmed && (cleanSpanRoCleanPages == 0u);
        if (broadlyHot || structurallyUnarmable) {
            state->preferWriteWatchOverRo = true;
            state->InvalidateCleanSpans();
        }
    };

    if (tls.dirtySlices.empty()) {
        if (inStreamingPool && firstPage == 0u && lastPage + 1u == state->pages.size()) {
            state->streamingPoolRemapEpoch = curPoolRemapEpoch;
        }
        if (state->wholeBufferUniformWw && uniformWwHandled &&
            !anyPageSkippedWwAdvance &&
            firstPage == 0u && lastPage + 1u == state->pages.size() &&
            !spanHasNonStreamDsOverlap && !ctx.forceRescan) {
            state->wholeBufferWwEpoch.store(observedWwEpoch, std::memory_order_release);
            state->wholeBufferSubRangeAdvanced = false;
        }
        bool isFullyEventProtected = false;
        if (matchedMixedCleanSpan != nullptr) {
            if (matchedMixedExactSpan) {
                // Update the matched mixed CleanSpanEntry in place, graduating newly
                // protected pages (e.g. after RO backoff cooldown expires).
                if (!newUnprotectedOverflow &&
                    static_cast<size_t>(cleanSpanGpuOnlyPages) + static_cast<size_t>(cleanSpanRoCleanPages) +
                        static_cast<size_t>(cleanSpanGpuWrittenPages) + static_cast<size_t>(cleanSpanUnmappedPages) +
                        static_cast<size_t>(newUnprotectedCount) == pageCount) {
                    auto& mcs = *matchedMixedCleanSpan;
                    mcs.gpuOnlyPages = cleanSpanGpuOnlyPages;
                    mcs.roCleanPages = cleanSpanRoCleanPages;
                    mcs.gpuWrittenPages = cleanSpanGpuWrittenPages;
                    mcs.unmappedPages = cleanSpanUnmappedPages;
                    mcs.anyRoGuard = (rangeAnyRoArmed || cleanSpanRoCleanPages > 0u) ? uint8_t{1u} : uint8_t{0u};
                    mcs.anyGpuOnly = (cleanSpanGpuOnlyPages > 0u) ? uint8_t{1u} : uint8_t{0u};
                    mcs.unprotectedCount = newUnprotectedCount;
                    mcs.unprotectedPages = newUnprotectedPages;
                    mcs.eventProtected = (newUnprotectedCount == 0u) ? uint8_t{1u} : uint8_t{0u};
                    mcs.dsSeq.store(inStreamingPool ? curDsGlobalSeq : curDsNonStreamSeq, std::memory_order_release);
                    mcs.dsGlobalSeq.store(curDsGlobalSeq, std::memory_order_release);
                    mcs.remapEpoch.store(curPoolRemapEpoch, std::memory_order_release);
                    mcs.roFaultLogSeq.store(
                        (mcs.anyRoGuard != 0u) ? preSpanRoFaultLogSeq : 0ull, std::memory_order_release);
                    mcs.roDisarmSeq.store(curRoDisarmSeq, std::memory_order_release);
                    if (mcs.anyRoGuard != 0u) {
                        UINT32 expectedBlocks = 0u;
                        UINT64 roSigHash = 0ull;
                        if (state->BuildCleanSpanRoSignature(firstPage, lastPage, expectedBlocks, roSigHash)) {
                            mcs.roBlockRevalidatable = 1u;
                            mcs.expectedArmedBlocks = expectedBlocks;
                            mcs.roBlockHash = roSigHash;
                        } else {
                            mcs.roBlockRevalidatable = 0u;
                            mcs.expectedArmedBlocks = 0u;
                            mcs.roBlockHash = 0ull;
                        }
                    }
                    isFullyEventProtected = (mcs.eventProtected != 0u);
                }
            } else if (!newUnprotectedOverflow && newUnprotectedCount == 0u && allEventProtected) {
                // Every previously unprotected page inside this sub-span just became event-protected.
                isFullyEventProtected = true;
            }
        } else {
            isFullyEventProtected =
                allEventProtected && !ctx.forceRescan && (!inStreamingPool || streamXmemMapGen != 0ull) &&
                (cleanSpanGpuOnlyPages + cleanSpanRoCleanPages + cleanSpanGpuWrittenPages + cleanSpanUnmappedPages ==
                 pageCount);
            if (isFullyEventProtected) {
                installCleanSpanEntry(
                    newUnprotectedPages, 0u,
                    cleanSpanGpuOnlyPages, cleanSpanRoCleanPages, cleanSpanGpuWrittenPages, cleanSpanUnmappedPages);
            } else if (!newUnprotectedOverflow && newUnprotectedCount > 0u) {
                installCleanSpanEntry(
                    newUnprotectedPages, newUnprotectedCount,
                    cleanSpanGpuOnlyPages, cleanSpanRoCleanPages, cleanSpanGpuWrittenPages, cleanSpanUnmappedPages);
            }
        }
        maybeDemoteToWriteWatch();
        recordListMemo(isFullyEventProtected);
        if (outCleanClass) {
            *outCleanClass = isFullyEventProtected
                ? ((gpuSkippedPages > 0ull) ? uint8_t{3u} : uint8_t{2u})
                : uint8_t{0u};
        }
        setOutState();
        if (gpuSkippedPages == pageCount) {
            result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
        } else {
            result.status = UmaBufferRefreshStatus::UpToDate;
        }
        return result;
    }

    auto commitSyncedPages = [&]() noexcept {
        if (auto* memo = tls.memoPtr.get()) {
            memo->InvalidateResource(nativeBuffer);
        }
        bool anyArmedRoBlockChanged = false;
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
            setPageAutoGpuOnly(ps, false);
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
                state->anyWwTracked = true;
                if (state->wholeBufferUniformWw &&
                    !(firstPage == 0u && lastPage + 1u == state->pages.size())) {
                    state->wholeBufferSubRangeAdvanced = true;
                }
            }
            if (c.roGuardArmed != 0u &&
                c.roGuardPrimaryPage != 0ull &&
                roGuard.IsPageStillClean(c.roGuardPrimaryPage, c.roGuardPfn, c.roGuardEpoch)) {
                ps.SetRoGuardTracked(true);
                ps.roGuardEpoch = c.roGuardEpoch;
                ps.roGuardPfn = c.roGuardPfn;
                if (state->NoteRoBlockArmed(c.pageIndex, c.roGuardPrimaryPage, c.roGuardPfn, c.roGuardEpoch)) {
                    anyArmedRoBlockChanged = true;
                }
                state->anyRoArmed = true;
                rangeAnyRoArmed = true;
            } else {
                if (ps.RoGuardTracked()) {
                    ps.SetRoGuardTracked(false);
                    state->ClearRoBlockForPage(c.pageIndex);
                    anyArmedRoBlockChanged = true;
                }
                if (c.observedRoFaultEpoch != 0ull) {
                    ps.roGuardEpoch = c.observedRoFaultEpoch;
                }
                if (c.streamKind == static_cast<uint8_t>(pc_compat::StreamingPageKind::GpuOnly)) {
                    ps.roGuardPfn = c.roGuardPfn;
                }
            }
        }
        // Preserve unaffected CleanSpanEntries (and mixed CleanSpans whose dirty pages were
        // already in unprotectedPages and stayed unprotected) instead of nuking all spans.
        if (!tls.pageCommits.empty()) {
            state->InvalidateCleanSpansForCommittedPages(tls.pageCommits, anyArmedRoBlockChanged);
        }
        if (!tls.subPageCommits.empty()) {
            for (auto& cs : state->cleanSpans) {
                if (cs.valid == 0u) {
                    continue;
                }
                bool invalidate = false;
                for (const auto& sc : tls.subPageCommits) {
                    if (sc.pageIndex < cs.firstPage || sc.pageIndex > cs.lastPage) {
                        continue;
                    }
                    bool inUnprot = false;
                    for (uint8_t ui = 0u; ui < cs.unprotectedCount; ++ui) {
                        if (cs.unprotectedPages[ui] == static_cast<uint32_t>(sc.pageIndex)) {
                            inUnprot = true;
                            break;
                        }
                    }
                    if (!inUnprot) {
                        invalidate = true;
                        break;
                    }
                }
                if (invalidate) {
                    cs.valid = 0u;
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
        // If we ran a full scan and uploaded only a few dirty pages while the rest of the
        // span is event-protected, install a CleanSpanEntry immediately so the next dispatch
        // skips the clean majority even if the hot pages mutate every dispatch.
        if (matchedMixedCleanSpan == nullptr && !ctx.forceRescan && !anyWwTrackedInSpan &&
            cardPeriodicSkippedPages == 0ull && !newUnprotectedOverflow &&
            (!inStreamingPool || streamXmemMapGen != 0ull)) {
            std::array<uint32_t, BufferState::CleanSpanEntry::kMaxUnprotectedPages> mergedUnprot = newUnprotectedPages;
            uint8_t mergedCount = newUnprotectedCount;
            bool overflow = false;
            UINT32 finalGpuOnly = cleanSpanGpuOnlyPages;
            UINT32 finalRoClean = cleanSpanRoCleanPages;
            for (const auto& c : tls.pageCommits) {
                if (c.pageIndex < firstPage || c.pageIndex > lastPage || c.pageIndex >= state->pages.size()) {
                    continue;
                }
                const auto& ps = state->pages[c.pageIndex];
                if (c.partialHash == 0u && ps.RoGuardTracked()) {
                    ++finalRoClean;
                } else if (c.subPageOnly == 0u && c.partialHash == 0u &&
                           c.streamKind == static_cast<uint8_t>(pc_compat::StreamingPageKind::GpuOnly)) {
                    ++finalGpuOnly;
                } else {
                    const uint32_t idx32 = static_cast<uint32_t>(c.pageIndex);
                    bool alreadyListed = false;
                    for (uint8_t ui = 0u; ui < mergedCount; ++ui) {
                        if (mergedUnprot[ui] == idx32) {
                            alreadyListed = true;
                            break;
                        }
                    }
                    if (!alreadyListed) {
                        if (mergedCount < BufferState::CleanSpanEntry::kMaxUnprotectedPages) {
                            mergedUnprot[mergedCount++] = idx32;
                        } else {
                            overflow = true;
                            break;
                        }
                    }
                }
            }
            if (!overflow) {
                if (mergedCount > 1u) {
                    std::sort(mergedUnprot.begin(), mergedUnprot.begin() + mergedCount);
                }
                installCleanSpanEntry(
                    mergedUnprot, mergedCount,
                    finalGpuOnly, finalRoClean, cleanSpanGpuWrittenPages, cleanSpanUnmappedPages);
            }
        }
        maybeDemoteToWriteWatch();
        if (state->wholeBufferUniformWw && uniformWwHandled &&
            !anyPageSkippedWwAdvance &&
            firstPage == 0u && lastPage + 1u == state->pages.size() &&
            !spanHasNonStreamDsOverlap && !ctx.forceRescan) {
            state->wholeBufferWwEpoch.store(observedWwEpoch, std::memory_order_release);
            state->wholeBufferSubRangeAdvanced = false;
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

        g_stats.uploadHeapSyncs.fetch_add(1ull, std::memory_order_relaxed);
        g_stats.uploadHeapBytes.fetch_add(totalDirtyBytes, std::memory_order_relaxed);

        setOutState();
        result.status = UmaBufferRefreshStatus::SyncedUploadHeap;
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

    if (ctx.deferGpuCopyToPrologue) {
        if (!EnqueueUmaBufferPrologueCopies(
                device, nativeBuffer, stagingRes.Get(), stagingOffset, tls.dirtySlices)) {
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
        if (ctx.onGpuBufferCopy && ctx.listKey) {
            ctx.onGpuBufferCopy(ctx.listKey, nativeBuffer);
        }
    } else {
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
    }

    commitSyncedPages();
    if (inStreamingPool && firstPage == 0u && lastPage + 1u == state->pages.size()) {
        state->streamingPoolRemapEpoch = curPoolRemapEpoch;
    }

    g_stats.defaultHeapSyncs.fetch_add(1ull, std::memory_order_relaxed);
    g_stats.defaultHeapBytes.fetch_add(totalDirtyBytes, std::memory_order_relaxed);

    if (ctx.outRecordedGpuCopy) {
        *ctx.outRecordedGpuCopy = true;
    }
    setOutState();
    result.status = UmaBufferRefreshStatus::SyncedDefaultHeap;
    result.recordedGpuCopy = true;
    return result;
}

} // namespace pc_compat::d3d12_internal::uma_refresh_detail

namespace pc_compat::d3d12_internal {

UmaBufferRefreshResult RefreshUmaBufferRange(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes) noexcept
{
    return uma_refresh_detail::RefreshUmaBufferRangeInternal(
        ctx, nativeBuffer, titleBaseAddr, backingBytes, offsetBytes, rangeBytes, nullptr, nullptr);
}

} // namespace pc_compat::d3d12_internal
