#include "uma_buffer_refresh_internal.h"

#include "../../scarlett_compute_binding.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::uma_refresh_detail {
namespace {

using Microsoft::WRL::ComPtr;

void AppendDirtySlice(
    std::vector<DirtySlice>& slices,
    std::vector<std::byte>& payload,
    UINT64 dstOffset,
    const std::byte* data,
    UINT64 bytes)
{
    if (!data || bytes == 0ull) {
        return;
    }
    const size_t payloadOffset = payload.size();
    payload.insert(payload.end(), data, data + static_cast<size_t>(bytes));
    if (!slices.empty()) {
        auto& prev = slices.back();
        if (prev.dstOffset + prev.bytes == dstOffset &&
            prev.payloadOffset + prev.bytes == payloadOffset) {
            prev.bytes += bytes;
            return;
        }
    }
    slices.push_back(DirtySlice{dstOffset, payloadOffset, bytes});
}

// Appends CPU-owned sub-spans of [pageOff, pageOff + pageLen) after subtracting
// GPU-written intervals. Returns true if at least one byte was appended.
bool AppendPageExcludingGpuWritten(
    std::vector<DirtySlice>& slices,
    std::vector<std::byte>& payload,
    UINT64 pageOff,
    const std::byte* pageData,
    UINT64 pageLen,
    bool gpuWhole,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& gpuRanges,
    UINT64& ioGpuSkippedPages)
{
    if (gpuWhole) {
        ++ioGpuSkippedPages;
        return false;
    }
    if (gpuRanges.empty()) {
        AppendDirtySlice(slices, payload, pageOff, pageData, pageLen);
        return true;
    }
    const UINT64 pageEnd = pageOff + pageLen;
    UINT64 cursor = pageOff;
    bool appendedAny = false;
    const auto first = std::upper_bound(
        gpuRanges.begin(), gpuRanges.end(), pageOff,
        [](UINT64 value, const pc_compat::GpuWrittenResourceTracker::ByteRange& r) noexcept {
            return value < r.end;
        });
    for (auto it = first; it != gpuRanges.end() && it->begin < pageEnd; ++it) {
        if (it->begin > cursor) {
            const UINT64 segEnd = (std::min)(it->begin, pageEnd);
            const UINT64 segLen = segEnd - cursor;
            AppendDirtySlice(slices, payload, cursor, pageData + (cursor - pageOff), segLen);
            appendedAny = true;
        }
        if (it->end >= pageEnd) {
            cursor = pageEnd;
            break;
        }
        if (it->end > cursor) {
            cursor = it->end;
        }
    }
    if (cursor < pageEnd) {
        AppendDirtySlice(slices, payload, cursor, pageData + (cursor - pageOff), pageEnd - cursor);
        appendedAny = true;
    }
    if (!appendedAny) {
        ++ioGpuSkippedPages;
    }
    return appendedAny;
}

enum class PageGpuCoverage : uint8_t {
    None = 0u,
    Partial = 1u,
    Full = 2u,
};

PageGpuCoverage ClassifyPageGpuWritten(
    UINT64 pageOff,
    UINT64 pageLen,
    bool gpuWhole,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& gpuRanges) noexcept
{
    if (gpuWhole) {
        return PageGpuCoverage::Full;
    }
    if (gpuRanges.empty() || pageLen == 0ull) {
        return PageGpuCoverage::None;
    }
    const UINT64 pageEnd = pageOff + pageLen;
    const auto it = std::upper_bound(
        gpuRanges.begin(), gpuRanges.end(), pageOff,
        [](UINT64 value, const pc_compat::GpuWrittenResourceTracker::ByteRange& r) noexcept {
            return value < r.end;
        });
    if (it == gpuRanges.end() || it->begin >= pageEnd) {
        return PageGpuCoverage::None;
    }
    if (it->begin <= pageOff && it->end >= pageEnd) {
        return PageGpuCoverage::Full;
    }
    return PageGpuCoverage::Partial;
}

UINT64 QueryRangeRadixMax(
    const pc_compat::UmaPageEpochRadix& radix,
    UINT64 titleBase,
    UINT64 cpuBase,
    UINT64 offset,
    UINT64 bytes) noexcept
{
    if (bytes == 0ull) {
        return 0ull;
    }
    UINT64 maxEp = 0ull;
    if (cpuBase >= 0x10000ull && offset <= UINT64_MAX - cpuBase) {
        maxEp = radix.RangeMaxEpoch(cpuBase + offset, bytes);
    }
    if (titleBase >= 0x10000ull && offset <= UINT64_MAX - titleBase &&
        ((titleBase & ~(kSubPageBytes - 1ull)) != (cpuBase & ~(kSubPageBytes - 1ull)))) {
        const UINT64 titleEp = radix.RangeMaxEpoch(titleBase + offset, bytes);
        if (titleEp > maxEp) {
            maxEp = titleEp;
        }
    }
    return maxEp;
}

UINT64 QueryBlockRadixMax(
    const pc_compat::UmaPageEpochRadix& radix,
    UINT64 titlePage,
    UINT64 canonPage,
    UINT64 cpuAliasPage) noexcept
{
    UINT64 maxEp = radix.RangeMaxEpoch(titlePage, kTitlePageBytes);
    if (canonPage >= 0x10000ull && canonPage != titlePage) {
        const UINT64 canonEp = radix.RangeMaxEpoch(canonPage, kTitlePageBytes);
        if (canonEp > maxEp) {
            maxEp = canonEp;
        }
    }
    if (cpuAliasPage >= 0x10000ull && cpuAliasPage != titlePage && cpuAliasPage != canonPage) {
        const UINT64 aliasEp = radix.RangeMaxEpoch(cpuAliasPage, kTitlePageBytes);
        if (aliasEp > maxEp) {
            maxEp = aliasEp;
        }
    }
    return maxEp;
}

UINT64 GetBlockSyncedEpoch(const BufferSyncRecord& rec, size_t blockIdx) noexcept
{
    if (!rec.blockSyncedEpoch.empty()) {
        return (blockIdx < rec.blockSyncedEpoch.size()) ? rec.blockSyncedEpoch[blockIdx] : 0ull;
    }
    return rec.syncedEpoch;
}

bool EnsureRoBlocksAllocated(BufferSyncRecord& rec) noexcept
{
    if (!rec.roBlocks.empty()) {
        return true;
    }
    if (rec.titleBaseAddr < 0x10000ull || rec.effectiveSpan == 0ull) {
        return false;
    }
    const UINT64 baseAligned = rec.titleBaseAddr & ~(kTitlePageBytes - 1ull);
    const UINT64 endMinusOne = (rec.effectiveSpan - 1ull <= UINT64_MAX - rec.titleBaseAddr)
        ? (rec.titleBaseAddr + rec.effectiveSpan - 1ull)
        : UINT64_MAX;
    const UINT64 lastAligned = endMinusOne & ~(kTitlePageBytes - 1ull);
    const UINT64 blockCount64 = ((lastAligned - baseAligned) >> kLargePageShift) + 1ull;
    if (blockCount64 == 0ull || blockCount64 > 262144ull) {
        return false;
    }
    try {
        rec.roBlocks.assign(static_cast<size_t>(blockCount64), RoBlockState{});
        rec.roBasePage = baseAligned;
        if (rec.blockSyncedEpoch.empty()) {
            rec.blockSyncedEpoch.assign(static_cast<size_t>(blockCount64), rec.syncedEpoch);
        } else if (rec.blockSyncedEpoch.size() < static_cast<size_t>(blockCount64)) {
            rec.blockSyncedEpoch.resize(static_cast<size_t>(blockCount64), 0ull);
        }
        return true;
    } catch (...) {
        rec.roBlocks.clear();
        rec.roBasePage = 0ull;
        return false;
    }
}

bool EnsureSubPageHashesAllocated(BufferSyncRecord& rec) noexcept
{
    const size_t numPages4k =
        static_cast<size_t>((rec.effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
    if (rec.subPageHashes.size() >= numPages4k) {
        return true;
    }
    try {
        rec.subPageHashes.resize(numPages4k, 0ull);
        rec.subPageHashValidBits.resize((numPages4k + 7u) >> 3u, 0u);
        return true;
    } catch (...) {
        return false;
    }
}

bool EnsureRadixLeavesPreAllocatedLocked(
    BufferSyncRecord& rec,
    pc_compat::UmaPageEpochRadix& radix) noexcept
{
    if (rec.radixLeavesPreAllocated) {
        return true;
    }
    if (rec.titleBaseAddr < 0x10000ull || rec.effectiveSpan == 0ull) {
        return false;
    }
    bool ok = radix.EnsureRangeAllocated(rec.titleBaseAddr, rec.effectiveSpan);
    if (rec.cpuBaseAddr >= 0x10000ull) {
        ok = radix.EnsureRangeAllocated(rec.cpuBaseAddr, rec.effectiveSpan) && ok;
    }
    if ((rec.domain == SyncDomain::StreamingPool || rec.domain == SyncDomain::SectionOrNoWw) &&
        !rec.roBlocks.empty() && rec.roBasePage >= 0x10000ull) {
        UINT64 lastCanonLeaf = UINT64_MAX;
        UINT64 lastAliasLeaf = UINT64_MAX;
        for (size_t b = 0u; b < rec.roBlocks.size(); ++b) {
            const UINT64 titlePage = rec.roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
            const UINT64 canonPage = pc_compat::CanonicalizeStreamingPageAddress(titlePage);
            if (canonPage >= 0x10000ull && canonPage != titlePage) {
                const UINT64 canonLeaf = canonPage >> 22u;
                if (canonLeaf != lastCanonLeaf) {
                    lastCanonLeaf = canonLeaf;
                    ok = radix.EnsureRangeAllocated(canonPage, kTitlePageBytes) && ok;
                }
            }
            const UINT64 cpuAliasRaw = pc_compat::TranslateScarlettUmaAlias(titlePage);
            if (cpuAliasRaw >= 0x10000ull) {
                const UINT64 aliasPage = cpuAliasRaw & ~(kTitlePageBytes - 1ull);
                if (aliasPage != titlePage && aliasPage != canonPage) {
                    const UINT64 aliasLeaf = aliasPage >> 22u;
                    if (aliasLeaf != lastAliasLeaf) {
                        lastAliasLeaf = aliasLeaf;
                        ok = radix.EnsureRangeAllocated(aliasPage, kTitlePageBytes) && ok;
                    }
                }
            }
        }
    }
    rec.radixLeavesPreAllocated = ok;
    return ok;
}

bool IsRoBlockStillClean(
    RoBlockState& blk,
    const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
    UINT64 curXmemGen) noexcept;

void ClassifyBufferDomainLocked(
    BufferSyncRecord& rec,
    const UmaBufferRefreshContext& ctx,
    ThreadLocalScratch& tls,
    UINT64 curXmemGen,
    UINT64 curStreamRemapEpoch,
    pc_compat::UmaPageEpochRadix& radix,
    UINT64& outInitialNativeWwEpoch,
    bool& outRoSummaryRevalidated) noexcept
{
    outInitialNativeWwEpoch = 0ull;
    outRoSummaryRevalidated = false;
    if (rec.domain == SyncDomain::InPlaceOrReadback) {
        return;
    }
    if (rec.domain == SyncDomain::StreamingPool) {
        if (rec.cachedStreamRemapEpoch == curStreamRemapEpoch) {
            static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
            return;
        }
        // Streaming pool addresses remain inside Pool A / Pool B, but a pool remap
        // invalidates cached RO summary/leaves; per-block RO proofs & radix re-validate.
        rec.cachedStreamRemapEpoch = curStreamRemapEpoch;
        rec.roSummaryAllCleanArmed = false;
        rec.radixLeavesPreAllocated = false;
        static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
        return;
    }
    // XmemWriteWatch buffers live in MEM_PRIVATE XMemVirtualAlloc reservations whose VA
    // never moves on unrelated physical texture mapping bumps (curXmemGen). Only an explicit
    // domain invalidation (e.g. failed WriteWatch probe after VirtualFree) reclassifies them.
    if (rec.domain == SyncDomain::XmemWriteWatch) {
        rec.cachedXmemGen = curXmemGen;
        static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
        return;
    }
    const bool xmemRemapped =
        (rec.domain != SyncDomain::Unclassified &&
         curXmemGen != 0ull &&
         rec.cachedXmemGen != 0ull &&
         rec.cachedXmemGen != curXmemGen);
    if (rec.domain != SyncDomain::Unclassified && !xmemRemapped) {
        static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
        return;
    }
    // Fast-path SectionOrNoWw revalidation on unrelated XMem texture streaming bumps:
    // verify per-section sectionMapEpoch via IsRoBlockStillClean without re-probing XMem/VirtualQuery.
    if (xmemRemapped && rec.domain == SyncDomain::SectionOrNoWw &&
        rec.roSummaryAllCleanArmed && !rec.roBlocks.empty()) {
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        bool allStillValid = true;
        for (auto& blk : rec.roBlocks) {
            if (blk.armed != 1u || !IsRoBlockStillClean(blk, roGuard, curXmemGen)) {
                allStillValid = false;
                break;
            }
        }
        if (allStillValid) {
            rec.cachedXmemGen = curXmemGen;
            outRoSummaryRevalidated = true;
            static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
            return;
        }
    }

    const SyncDomain prevDomain = rec.domain;
    const UINT64 prevCpuBase = rec.cpuBaseAddr;

    if (pc_compat::IsAddressInStreamingPagePool(rec.titleBaseAddr, rec.effectiveSpan)) {
        rec.domain = SyncDomain::StreamingPool;
        rec.cpuBaseAddr = 0ull;
        rec.xmemVadBase = 0ull;
        rec.nativeWwJournal = nullptr;
        rec.cachedStreamRemapEpoch = curStreamRemapEpoch;
        static_cast<void>(EnsureRoBlocksAllocated(rec));
    } else {
        UINT64 cpuStart = 0ull;
        if (ResolveContiguousCpuRange(rec.titleBaseAddr, rec.effectiveSpan, cpuStart) &&
            cpuStart >= 0x10000ull) {
            rec.cpuBaseAddr = cpuStart;
            auto& sharedJournal = GetWriteWatchJournal();
            if (sharedJournal.HasXmemWriteWatch(
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuStart)),
                    static_cast<size_t>(rec.effectiveSpan))) {
                rec.domain = SyncDomain::XmemWriteWatch;
                rec.nativeWwJournal = nullptr;
                MEMORY_BASIC_INFORMATION mbi{};
                if (::VirtualQuery(
                        reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(cpuStart)),
                        &mbi, sizeof(mbi)) == sizeof(mbi) &&
                    mbi.AllocationBase != nullptr) {
                    rec.xmemVadBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.AllocationBase));
                } else {
                    rec.xmemVadBase = 0ull;
                }
            } else if (ctx.writeWatchJournal != nullptr) {
                rec.xmemVadBase = 0ull;
                tls.nativeWwDirty.clear();
                uint64_t obsEpoch = 0ull;
                const auto st = ctx.writeWatchJournal->QueryDirtySubPagesDetailed(
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuStart)),
                    static_cast<size_t>(rec.effectiveSpan),
                    0ull,
                    tls.nativeWwDirty,
                    obsEpoch);
                if (st == pc_compat::ScarlettWriteWatchJournal::QueryStatus::Ok) {
                    rec.domain = SyncDomain::NativeWriteWatch;
                    rec.nativeWwJournal = ctx.writeWatchJournal;
                    outInitialNativeWwEpoch = obsEpoch;
                } else {
                    rec.domain = SyncDomain::SectionOrNoWw;
                    rec.nativeWwJournal = nullptr;
                    static_cast<void>(EnsureRoBlocksAllocated(rec));
                }
            } else {
                rec.xmemVadBase = 0ull;
                rec.domain = SyncDomain::SectionOrNoWw;
                rec.nativeWwJournal = nullptr;
                static_cast<void>(EnsureRoBlocksAllocated(rec));
            }
        } else {
            rec.cpuBaseAddr = 0ull;
            rec.xmemVadBase = 0ull;
            rec.domain = SyncDomain::SectionOrNoWw;
            rec.nativeWwJournal = nullptr;
            static_cast<void>(EnsureRoBlocksAllocated(rec));
        }
    }

    // If an XMem remap changed the backing VA or sync domain, invalidate synced epochs
    // so the new physical backing is cleanly landed on the next pass.
    if (xmemRemapped && (rec.domain != prevDomain || rec.cpuBaseAddr != prevCpuBase)) {
        rec.syncedEpoch = 0ull;
        std::fill(rec.blockSyncedEpoch.begin(), rec.blockSyncedEpoch.end(), 0ull);
        for (auto& blk : rec.roBlocks) {
            blk.armed = 0u;
            blk.cleanHashStreak = 0u;
        }
        rec.roSummaryAllCleanArmed = false;
        rec.radixLeavesPreAllocated = false;
    }
    rec.cachedXmemGen = curXmemGen;
    static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
}

bool IsRoBlockStillClean(
    RoBlockState& blk,
    const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
    UINT64 curXmemGen) noexcept
{
    if (blk.armed == 0u || blk.primaryPage < 0x10000ull || blk.roEpoch == 0ull) {
        return false;
    }
    if (blk.physicalId != 0ull) {
        if (curXmemGen != 0ull && blk.observedGlobalMapGen == curXmemGen) {
            return roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                   (blk.peerPage == 0ull ||
                    roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch));
        }
        uint64_t obsGen = blk.observedGlobalMapGen;
        const bool clean = (blk.aliasCount != 0u && blk.aliasSetHash != 0ull)
            ? roGuard.IsXmemMappedPageStillClean(
                  blk.primaryPage, blk.pfnSlot, blk.roEpoch,
                  blk.physicalId, blk.sectionMapEpoch,
                  static_cast<uint32_t>(blk.aliasCount), blk.aliasSetHash, obsGen)
            : roGuard.IsXmemMappedPageStillClean(
                  blk.primaryPage, blk.pfnSlot, blk.roEpoch,
                  blk.physicalId, blk.sectionMapEpoch, blk.peerPage, obsGen);
        if (clean && obsGen > blk.observedGlobalMapGen) {
            blk.observedGlobalMapGen = obsGen;
        }
        return clean;
    }
    return roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
           (blk.peerPage == 0ull ||
            roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch));
}

} // namespace

UmaBufferRefreshResult SyncBufferRangeNow(
    const UmaBufferRefreshContext& ctx,
    const std::shared_ptr<BufferSyncRecord>& rec,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    UINT64 preDrainedRadixEpoch,
    uint32_t* ioRoArmBudget) noexcept
{
    UmaBufferRefreshResult result{};
    if (!rec || !nativeBuffer || titleBaseAddr < 0x10000ull || rangeBytes == 0ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }

    const bool profEnabled = IsUmaPhaseProfileEnabled();
    ThreadLocalScratch* const tlsPtr = TryGetTlsScratch();
    if (!tlsPtr) {
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }
    auto& tls = *tlsPtr;

    // Lock-free / shared-lock clean fast path for already-landed buffers across
    // XmemWriteWatch (<=4 MiB and >4 MiB rings) and StreamingPool / SectionOrNoWw
    // (avoiding exclusive lock contention and per-block loops on clean buffers).
    auto& radix = pc_compat::UmaPageEpochRadix::SharedInstance();
    const UINT64 curXmemGen = QueryXMemMappingGenerationFast();
    const UINT64 curStreamRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    UINT64 effectiveDrainEpoch = preDrainedRadixEpoch;

    if (!ctx.forceRescan) {
        std::shared_lock<std::shared_mutex> sharedLock(rec->syncMutex);
        if (rec->initialized.load(std::memory_order_acquire) &&
            rec->titleBaseAddr == titleBaseAddr &&
            rec->backingBytes == backingBytes) {
            if (rec->domain == SyncDomain::InPlaceOrReadback) {
                result.status = (rec->heapType == D3D12_HEAP_TYPE_READBACK)
                    ? UmaBufferRefreshStatus::SkippedReadbackHeap
                    : UmaBufferRefreshStatus::UpToDate;
                return result;
            }
            if (rec->landed &&
                rec->domain == SyncDomain::XmemWriteWatch &&
                effectiveDrainEpoch != 0ull &&
                offsetBytes < rec->effectiveSpan) {
                const UINT64 clampedEnd = (rangeBytes <= rec->effectiveSpan - offsetBytes)
                    ? (offsetBytes + rangeBytes)
                    : rec->effectiveSpan;
                const UINT64 numPages = (clampedEnd > offsetBytes)
                    ? (((clampedEnd - 1ull) >> kSmallPageShift) - (offsetBytes >> kSmallPageShift) + 1ull)
                    : 0ull;
                if (rec->blockSyncedEpoch.empty()) {
                    if (rec->syncedEpoch > 0ull) {
                        const UINT64 maxEp = QueryRangeRadixMax(
                            radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                        if (maxEp <= rec->syncedEpoch) {
                            g_stats.writeWatchSkips.fetch_add(numPages, std::memory_order_relaxed);
                            g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
                            result.status = UmaBufferRefreshStatus::UpToDate;
                            return result;
                        }
                    }
                } else {
                    const size_t firstBlk = static_cast<size_t>(offsetBytes >> kLargePageShift);
                    const size_t lastBlk = (std::min)(
                        static_cast<size_t>((clampedEnd - 1ull) >> kLargePageShift),
                        rec->blockSyncedEpoch.size() - 1u);
                    UINT64 minBlkEp = UINT64_MAX;
                    for (size_t b = firstBlk; b <= lastBlk; ++b) {
                        if (rec->blockSyncedEpoch[b] < minBlkEp) {
                            minBlkEp = rec->blockSyncedEpoch[b];
                        }
                    }
                    if (minBlkEp > 0ull && minBlkEp != UINT64_MAX) {
                        const UINT64 blkBegin = static_cast<UINT64>(firstBlk) << kLargePageShift;
                        const UINT64 blkEnd = (std::min)(
                            rec->effectiveSpan, static_cast<UINT64>(lastBlk + 1u) << kLargePageShift);
                        const UINT64 maxEp = QueryRangeRadixMax(
                            radix, rec->titleBaseAddr, rec->cpuBaseAddr, blkBegin, blkEnd - blkBegin);
                        if (maxEp <= minBlkEp) {
                            g_stats.writeWatchSkips.fetch_add(numPages, std::memory_order_relaxed);
                            g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
                            result.status = UmaBufferRefreshStatus::UpToDate;
                            return result;
                        }
                    }
                }
            } else if (rec->landed &&
                       (rec->domain == SyncDomain::StreamingPool ||
                        rec->domain == SyncDomain::SectionOrNoWw) &&
                       rec->roSummaryAllCleanArmed &&
                       rec->radixLeavesPreAllocated &&
                       rec->roSummarySyncedEpoch > 0ull) {
                const bool domainEpochClean = (rec->domain == SyncDomain::StreamingPool)
                    ? (rec->cachedStreamRemapEpoch == curStreamRemapEpoch)
                    : (rec->cachedXmemGen == curXmemGen);
                if (domainEpochClean) {
                    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
                    const bool noRoFault = (rec->roSummaryFirstPage == 0ull) ||
                        !roGuard.HasFaultOverlapRangesSince(
                            rec->roSummaryFaultSeq,
                            rec->roSummaryFirstPage, rec->roSummaryLastPage,
                            rec->roSummaryPeerFirstPage, rec->roSummaryPeerLastPage);
                    if (noRoFault) {
                        UINT64 maxEp = QueryRangeRadixMax(
                            radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                        if (maxEp <= rec->roSummarySyncedEpoch &&
                            rec->roSummaryCanonFirstPage >= 0x10000ull &&
                            rec->roSummaryCanonLastPage >= rec->roSummaryCanonFirstPage) {
                            const UINT64 canonEp = radix.RangeMaxEpoch(
                                rec->roSummaryCanonFirstPage,
                                (rec->roSummaryCanonLastPage - rec->roSummaryCanonFirstPage) + kTitlePageBytes);
                            if (canonEp > maxEp) {
                                maxEp = canonEp;
                            }
                        }
                        if (maxEp <= rec->roSummarySyncedEpoch &&
                            rec->roSummaryAliasFirstPage >= 0x10000ull &&
                            rec->roSummaryAliasLastPage >= rec->roSummaryAliasFirstPage) {
                            const UINT64 aliasEp = radix.RangeMaxEpoch(
                                rec->roSummaryAliasFirstPage,
                                (rec->roSummaryAliasLastPage - rec->roSummaryAliasFirstPage) + kTitlePageBytes);
                            if (aliasEp > maxEp) {
                                maxEp = aliasEp;
                            }
                        }
                        if (maxEp <= rec->roSummarySyncedEpoch) {
                            g_stats.roGuardCleanSkips.fetch_add(
                                static_cast<UINT64>(rec->roBlocks.size()), std::memory_order_relaxed);
                            g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
                            result.status = UmaBufferRefreshStatus::UpToDate;
                            return result;
                        }
                    }
                }
            }
        }
    }

    std::unique_lock<std::shared_mutex> exclLock(rec->syncMutex);

    const bool hasValidCmdListForDefault =
        ctx.deferGpuCopyToPrologue ||
        (ctx.cmdList != nullptr && ctx.transferResources != nullptr &&
         ctx.cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_BUNDLE);

    if (!rec->initialized.load(std::memory_order_acquire)) {
        // Immediate callers never went through RecordListDeferredBufferRef; respect existing
        // GPU-written ranges during initial landing.
        rec->initialWasGpuWritten = true;
    }
    const bool wasLandedBeforeSync =
        rec->initialized.load(std::memory_order_acquire) &&
        rec->titleBaseAddr == titleBaseAddr &&
        rec->backingBytes == backingBytes &&
        rec->landed;

    bool deferredLazy = false;
    bool wholeGpuSkip = false;
    if (!InitializeBufferRecordLocked(
            *rec, nativeBuffer, titleBaseAddr, backingBytes,
            ctx.isInPlace, ctx.deferUntilReferenced, hasValidCmdListForDefault,
            ctx.forceRescan, deferredLazy, wholeGpuSkip)) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (rec->domain == SyncDomain::InPlaceOrReadback) {
        result.status = (rec->heapType == D3D12_HEAP_TYPE_READBACK)
            ? UmaBufferRefreshStatus::SkippedReadbackHeap
            : UmaBufferRefreshStatus::UpToDate;
        return result;
    }
    if (deferredLazy) {
        g_stats.lazyLandDeferred.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::DeferredLazyLanding;
        return result;
    }
    if (wholeGpuSkip) {
        g_stats.gpuWrittenSkips.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
        return result;
    }
    if (!rec->isCpuWritableHeap && !hasValidCmdListForDefault) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }

    if (offsetBytes >= rec->effectiveSpan) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    const UINT64 reqBegin = offsetBytes;
    const UINT64 reqEnd = (rangeBytes <= rec->effectiveSpan - reqBegin)
        ? (reqBegin + rangeBytes)
        : rec->effectiveSpan;
    const size_t reqFirstPage4k = static_cast<size_t>(reqBegin >> kSmallPageShift);
    const size_t reqLastPage4k = static_cast<size_t>((reqEnd - 1ull) >> kSmallPageShift);
    const UINT64 reqPage4kCount = static_cast<UINT64>(reqLastPage4k - reqFirstPage4k + 1u);

    UINT64 initialNativeWwEpoch = 0ull;
    bool roSummaryRevalidated = false;
    ClassifyBufferDomainLocked(
        *rec, ctx, tls, curXmemGen, curStreamRemapEpoch, radix,
        initialNativeWwEpoch, roSummaryRevalidated);

    // If SectionOrNoWw merely revalidated its per-section RO proofs across an unrelated
    // XMem texture streaming bump, return UpToDate immediately if fault log & radix are clean.
    if (roSummaryRevalidated && !ctx.forceRescan &&
        rec->roSummaryAllCleanArmed && rec->radixLeavesPreAllocated &&
        rec->roSummarySyncedEpoch > 0ull) {
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        const bool noRoFault = (rec->roSummaryFirstPage == 0ull) ||
            !roGuard.HasFaultOverlapRangesSince(
                rec->roSummaryFaultSeq,
                rec->roSummaryFirstPage, rec->roSummaryLastPage,
                rec->roSummaryPeerFirstPage, rec->roSummaryPeerLastPage);
        if (noRoFault) {
            UINT64 maxEp = QueryRangeRadixMax(
                radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
            if (maxEp <= rec->roSummarySyncedEpoch &&
                rec->roSummaryCanonFirstPage >= 0x10000ull &&
                rec->roSummaryCanonLastPage >= rec->roSummaryCanonFirstPage) {
                const UINT64 canonEp = radix.RangeMaxEpoch(
                    rec->roSummaryCanonFirstPage,
                    (rec->roSummaryCanonLastPage - rec->roSummaryCanonFirstPage) + kTitlePageBytes);
                if (canonEp > maxEp) {
                    maxEp = canonEp;
                }
            }
            if (maxEp <= rec->roSummarySyncedEpoch &&
                rec->roSummaryAliasFirstPage >= 0x10000ull &&
                rec->roSummaryAliasLastPage >= rec->roSummaryAliasFirstPage) {
                const UINT64 aliasEp = radix.RangeMaxEpoch(
                    rec->roSummaryAliasFirstPage,
                    (rec->roSummaryAliasLastPage - rec->roSummaryAliasFirstPage) + kTitlePageBytes);
                if (aliasEp > maxEp) {
                    maxEp = aliasEp;
                }
            }
            if (maxEp <= rec->roSummarySyncedEpoch) {
                g_stats.roGuardCleanSkips.fetch_add(
                    static_cast<UINT64>(rec->roBlocks.size()), std::memory_order_relaxed);
                result.status = UmaBufferRefreshStatus::UpToDate;
                return result;
            }
        }
    }

    // Prepare reusable TLS scratch buffers.
    tls.dirtyPayload.clear();
    tls.dirtySlices.clear();
    tls.gpuWrittenRanges.clear();
    if (tls.pageReadBuf.size() < kSubPageBytes) {
        try {
            tls.pageReadBuf.resize(kSubPageBytes);
        } catch (...) {
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
    }

    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    bool gpuWhole = false;
    HRESULT gpuSnapHr = S_FALSE;
    const bool checkGpuWritten =
        (!rec->isCpuWritableHeap || rec->heapType == D3D12_HEAP_TYPE_GPU_UPLOAD);
    if (checkGpuWritten) {
        const UINT64 curGpuShardEpoch = gpuTracker.ShardWriteEpoch(nativeBuffer);
        if (rec->cachedNoGpuWriteEpoch.load(std::memory_order_acquire) != curGpuShardEpoch) {
            gpuSnapHr = gpuTracker.GetRangeSnapshot(nativeBuffer, tls.gpuWrittenRanges, gpuWhole);
            if (gpuSnapHr == S_FALSE && curGpuShardEpoch != UINT64_MAX) {
                rec->cachedNoGpuWriteEpoch.store(curGpuShardEpoch, std::memory_order_release);
            } else if (gpuSnapHr == S_OK) {
                rec->cachedNoGpuWriteEpoch.store(UINT64_MAX, std::memory_order_release);
            }
        }
    }
    const bool hasAnyGpuWritten = (gpuSnapHr == S_OK);
    if (FAILED(gpuSnapHr)) {
        // Conservative fail-safe on OOM.
        gpuWhole = true;
    }
    // Only the VERY FIRST landing of a CPU-initialized buffer (before it ever landed once)
    // overrides a MarkWritten recorded in the same initial deferred command list (PHASE7A-DS-01).
    // On ALL subsequent submits (including later unlanded blocks of >4 MiB shared buffers),
    // GPU-written ranges are ALWAYS respected so GPU output is never clobbered by stale CPU RAM.
    const bool isFirstLandingOfCpuInitBuffer = (!wasLandedBeforeSync && !rec->initialWasGpuWritten);
    const bool respectGpuWritten = hasAnyGpuWritten && !isFirstLandingOfCpuInitBuffer;

    UINT64 gpuSkippedPages = 0ull;
    UINT64 totalPagesInspected = 0ull;

    // Pending state mutations committed ONLY after the upload succeeds.
    struct PendingSubHashCommit {
        size_t page4kIdx = 0u;
        UINT64 hash = 0ull;
    };
    struct PendingRoCommit {
        size_t blockIdx = 0u;
        RoBlockState state{};
        UINT64 blockEpoch = 0ull;
    };
    struct PendingBlockEpochCommit {
        size_t blockIdx = 0u;
        UINT64 epoch = 0ull;
    };
    std::vector<size_t> pendingUploadedPageBits;
    std::vector<PendingSubHashCommit> pendingSubHashes;
    std::vector<PendingRoCommit> pendingRoBlocks;
    std::vector<PendingBlockEpochCommit> pendingBlocksToAdvance;
    bool advanceWholeEpoch = false;
    UINT64 targetSyncedEpoch = 0ull;
    UINT64 targetNativeWwEpoch = rec->nativeWwEpoch;
    UINT64 preRoLoopFaultSeq = 0ull;
    bool ranRoDomain = false;

    const auto scanInitial4kPage = [&](size_t p) noexcept {
        ++totalPagesInspected;
        const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
        if (respectGpuWritten &&
            ClassifyPageGpuWritten(pageOff, pageLen, gpuWhole, tls.gpuWrittenRanges) == PageGpuCoverage::Full) {
            ++gpuSkippedPages;
            return;
        }
        if (!ReadTitleUmaRange(rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
            return;
        }
        bool hasNonZero = false;
        static_cast<void>(HashAndProbePage(tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero));
        if (!hasNonZero && !rec->IsPageUploaded(p)) {
            g_stats.zeroPageSkips.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        try {
            const bool appended = respectGpuWritten
                ? AppendPageExcludingGpuWritten(
                      tls.dirtySlices, tls.dirtyPayload, pageOff,
                      tls.pageReadBuf.data(), pageLen, gpuWhole, tls.gpuWrittenRanges, gpuSkippedPages)
                : (AppendDirtySlice(tls.dirtySlices, tls.dirtyPayload, pageOff, tls.pageReadBuf.data(), pageLen),
                   true);
            if (appended) {
                pendingUploadedPageBits.push_back(p);
            }
        } catch (...) {
        }
    };

    const auto uploadDirty4kPage = [&](size_t p, bool clearGpuWritten) noexcept -> bool {
        ++totalPagesInspected;
        const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
        if (!ReadTitleUmaRange(rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
            return false;
        }
        bool hasNonZero = false;
        static_cast<void>(HashAndProbePage(tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero));
        const bool overlapsGpu = hasAnyGpuWritten &&
            (ClassifyPageGpuWritten(pageOff, pageLen, gpuWhole, tls.gpuWrittenRanges) != PageGpuCoverage::None);
        if (!hasNonZero && !rec->IsPageUploaded(p) && !overlapsGpu) {
            g_stats.zeroPageSkips.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        try {
            AppendDirtySlice(tls.dirtySlices, tls.dirtyPayload, pageOff, tls.pageReadBuf.data(), pageLen);
            pendingUploadedPageBits.push_back(p);
            if (clearGpuWritten && overlapsGpu) {
                static_cast<void>(gpuTracker.ClearWrittenRange(
                    nativeBuffer, pageOff, pageOff + pageLen, rec->effectiveSpan));
            }
            return true;
        } catch (...) {
            return false;
        }
    };

    const UINT64 loopStartTicks = profEnabled ? UmaQpcNow() : 0ull;

    // -----------------------------------------------------------------------
    // Domain 1: XMem MEM_WRITE_WATCH -> UmaPageEpochRadix
    // -----------------------------------------------------------------------
    if (rec->domain == SyncDomain::XmemWriteWatch) {
        if (effectiveDrainEpoch == 0ull && rec->cpuBaseAddr >= 0x10000ull) {
            // Range-scoped fallback drain covering ONLY this buffer's referenced span
            // (used by immediate callers or a newly-classified buffer's first submit).
            UINT64 drainStartOff = 0ull;
            UINT64 drainEndOff = rec->effectiveSpan;
            if (!rec->blockSyncedEpoch.empty()) {
                const size_t dFirstBlk = static_cast<size_t>(reqBegin >> kLargePageShift);
                const size_t dLastBlk = (std::min)(
                    static_cast<size_t>((reqEnd - 1ull) >> kLargePageShift),
                    rec->blockSyncedEpoch.size() - 1u);
                drainStartOff = static_cast<UINT64>(dFirstBlk) << kLargePageShift;
                drainEndOff = (std::min)(
                    rec->effectiveSpan, static_cast<UINT64>(dLastBlk + 1u) << kLargePageShift);
            }
            if (drainEndOff > drainStartOff && drainStartOff <= UINT64_MAX - rec->cpuBaseAddr) {
                const UINT64 spanStart = rec->cpuBaseAddr + drainStartOff;
                const UINT64 spanLen = drainEndOff - drainStartOff;
                const UINT64 spanEnd = (spanLen <= UINT64_MAX - spanStart)
                    ? (spanStart + spanLen)
                    : UINT64_MAX;
                const pc_compat::ScarlettWriteWatchJournal::XmemPageRange singleSpan{
                    static_cast<uintptr_t>(spanStart),
                    static_cast<uintptr_t>(spanEnd),
                    static_cast<uintptr_t>(rec->xmemVadBase)};
                const UINT64 wwStart = profEnabled ? UmaQpcNow() : 0ull;
                bool singleDrainOk = true;
                effectiveDrainEpoch = GetWriteWatchJournal().DrainXmemRangesToRadix(
                    std::span<const pc_compat::ScarlettWriteWatchJournal::XmemPageRange>(&singleSpan, 1u),
                    nullptr, nullptr, &singleDrainOk);
                if (!singleDrainOk) {
                    // Backing MEM_PRIVATE WriteWatch region was freed/remapped: reclassify next pass.
                    rec->domain = SyncDomain::Unclassified;
                    rec->xmemVadBase = 0ull;
                }
                if (effectiveDrainEpoch == 0ull) {
                    effectiveDrainEpoch = radix.CurrentEpoch();
                }
                if (profEnabled) {
                    g_stats.profRangeWwTicks.fetch_add(UmaQpcNow() - wwStart, std::memory_order_relaxed);
                    g_stats.profWwCalls.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }

        if (rec->blockSyncedEpoch.empty()) {
            // Buffer <= 4 MiB: whole-buffer epoch tracking.
            const size_t totalPages4k =
                static_cast<size_t>((rec->effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
            if (rec->syncedEpoch > 0ull && !ctx.forceRescan) {
                const UINT64 maxEp = QueryRangeRadixMax(
                    radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                if (maxEp <= rec->syncedEpoch) {
                    // Leave rec->syncedEpoch untouched on clean return so concurrent
                    // cross-stripe epoch advances can never skip a pending dirty stamp.
                    g_stats.writeWatchSkips.fetch_add(reqPage4kCount, std::memory_order_relaxed);
                    result.status = UmaBufferRefreshStatus::UpToDate;
                    return result;
                }
                UINT64 observedDirtyMax = maxEp;
                std::vector<size_t> dirtyPages;
                const auto collectDirty = [&](UINT64 queryBase) noexcept {
                    if (queryBase < 0x10000ull) {
                        return;
                    }
                    const UINT64 baseAligned = queryBase & ~(kSubPageBytes - 1ull);
                    radix.ForEachDirtyPageSince(
                        queryBase, rec->effectiveSpan, rec->syncedEpoch,
                        [&](uint64_t dirtyPageVa, uint64_t pageEp) noexcept {
                            if (pageEp > observedDirtyMax) {
                                observedDirtyMax = pageEp;
                            }
                            if (dirtyPageVa >= baseAligned) {
                                const size_t p = static_cast<size_t>((dirtyPageVa - baseAligned) >> kSmallPageShift);
                                if (p < totalPages4k) {
                                    try { dirtyPages.push_back(p); } catch (...) {}
                                }
                            }
                        });
                };
                collectDirty(rec->cpuBaseAddr);
                if ((rec->titleBaseAddr & ~(kSubPageBytes - 1ull)) !=
                    (rec->cpuBaseAddr & ~(kSubPageBytes - 1ull))) {
                    collectDirty(rec->titleBaseAddr);
                }
                if (dirtyPages.size() > 1u) {
                    std::sort(dirtyPages.begin(), dirtyPages.end());
                    dirtyPages.erase(std::unique(dirtyPages.begin(), dirtyPages.end()), dirtyPages.end());
                }
                UINT64 uploadedDirty = 0ull;
                for (size_t p : dirtyPages) {
                    if (uploadDirty4kPage(p, /*clearGpuWritten=*/true)) {
                        ++uploadedDirty;
                    }
                }
                if (uploadedDirty != 0ull) {
                    g_stats.writeWatchDirty.fetch_add(uploadedDirty, std::memory_order_relaxed);
                }
                targetSyncedEpoch = (std::max)(rec->syncedEpoch, observedDirtyMax);
                advanceWholeEpoch = true;
            } else {
                // Initial upload (or forceRescan): sample radix max BEFORE reading CPU bytes.
                const UINT64 initMaxEp = QueryRangeRadixMax(
                    radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                for (size_t p = 0u; p < totalPages4k; ++p) {
                    scanInitial4kPage(p);
                }
                targetSyncedEpoch = (std::max)(initMaxEp, 1ull);
                advanceWholeEpoch = true;
            }
        } else {
            // Buffer > 4 MiB (ring buffer / giant arena): per-64KiB-block partial-range epochs!
            const size_t firstBlk = static_cast<size_t>(reqBegin >> kLargePageShift);
            const size_t lastBlk = (std::min)(
                static_cast<size_t>((reqEnd - 1ull) >> kLargePageShift),
                rec->blockSyncedEpoch.size() - 1u);
            UINT64 minBlkEp = UINT64_MAX;
            for (size_t b = firstBlk; b <= lastBlk; ++b) {
                if (rec->blockSyncedEpoch[b] < minBlkEp) {
                    minBlkEp = rec->blockSyncedEpoch[b];
                }
            }
            if (minBlkEp > 0ull && !ctx.forceRescan) {
                const UINT64 blkBegin = static_cast<UINT64>(firstBlk) << kLargePageShift;
                const UINT64 blkEnd = (std::min)(
                    rec->effectiveSpan, static_cast<UINT64>(lastBlk + 1u) << kLargePageShift);
                const UINT64 maxEp = QueryRangeRadixMax(
                    radix, rec->titleBaseAddr, rec->cpuBaseAddr, blkBegin, blkEnd - blkBegin);
                if (maxEp <= minBlkEp) {
                    g_stats.writeWatchSkips.fetch_add(reqPage4kCount, std::memory_order_relaxed);
                    result.status = UmaBufferRefreshStatus::UpToDate;
                    return result;
                }
            }

            UINT64 uploadedDirty = 0ull;
            UINT64 cleanPagesSkipped = 0ull;
            for (size_t b = firstBlk; b <= lastBlk; ++b) {
                const UINT64 blkOff = static_cast<UINT64>(b) << kLargePageShift;
                const UINT64 blkEnd = (std::min)(rec->effectiveSpan, blkOff + kTitlePageBytes);
                if (blkEnd <= blkOff) {
                    continue;
                }
                const UINT64 blkLen = blkEnd - blkOff;
                const size_t pFirst = static_cast<size_t>(blkOff >> kSmallPageShift);
                const size_t pLast = static_cast<size_t>((blkEnd - 1ull) >> kSmallPageShift);
                const UINT64 blkEp = rec->blockSyncedEpoch[b];
                if (blkEp == 0ull || ctx.forceRescan) {
                    const UINT64 initBlkEp = QueryRangeRadixMax(
                        radix, rec->titleBaseAddr, rec->cpuBaseAddr, blkOff, blkLen);
                    for (size_t p = pFirst; p <= pLast; ++p) {
                        scanInitial4kPage(p);
                    }
                    try { pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, (std::max)(initBlkEp, 1ull)}); } catch (...) {}
                } else {
                    const UINT64 maxEp = QueryRangeRadixMax(
                        radix, rec->titleBaseAddr, rec->cpuBaseAddr, blkOff, blkLen);
                    if (maxEp <= blkEp) {
                        cleanPagesSkipped += static_cast<UINT64>(pLast - pFirst + 1u);
                        continue;
                    }
                    UINT64 observedBlkMax = maxEp;
                    std::vector<size_t> dirtyPages;
                    const auto collectBlkDirty = [&](UINT64 baseVa) noexcept {
                        if (baseVa < 0x10000ull || blkOff > UINT64_MAX - baseVa) {
                            return;
                        }
                        const UINT64 baseAligned = baseVa & ~(kSubPageBytes - 1ull);
                        radix.ForEachDirtyPageSince(
                            baseVa + blkOff, blkLen, blkEp,
                            [&](uint64_t dirtyPageVa, uint64_t pageEp) noexcept {
                                if (pageEp > observedBlkMax) {
                                    observedBlkMax = pageEp;
                                }
                                if (dirtyPageVa >= baseAligned) {
                                    const size_t p = static_cast<size_t>((dirtyPageVa - baseAligned) >> kSmallPageShift);
                                    if (p >= pFirst && p <= pLast) {
                                        try { dirtyPages.push_back(p); } catch (...) {}
                                    }
                                }
                            });
                    };
                    collectBlkDirty(rec->cpuBaseAddr);
                    if ((rec->titleBaseAddr & ~(kSubPageBytes - 1ull)) !=
                        (rec->cpuBaseAddr & ~(kSubPageBytes - 1ull))) {
                        collectBlkDirty(rec->titleBaseAddr);
                    }
                    if (dirtyPages.size() > 1u) {
                        std::sort(dirtyPages.begin(), dirtyPages.end());
                        dirtyPages.erase(std::unique(dirtyPages.begin(), dirtyPages.end()), dirtyPages.end());
                    }
                    for (size_t p : dirtyPages) {
                        if (uploadDirty4kPage(p, /*clearGpuWritten=*/true)) {
                            ++uploadedDirty;
                        }
                    }
                    try { pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, (std::max)(blkEp, observedBlkMax)}); } catch (...) {}
                }
            }
            if (cleanPagesSkipped != 0ull) {
                g_stats.writeWatchSkips.fetch_add(cleanPagesSkipped, std::memory_order_relaxed);
            }
            if (uploadedDirty != 0ull) {
                g_stats.writeWatchDirty.fetch_add(uploadedDirty, std::memory_order_relaxed);
            }
        }
    }
    // -----------------------------------------------------------------------
    // Domain 2: Caller-owned Native VirtualAlloc(MEM_WRITE_WATCH)
    // -----------------------------------------------------------------------
    else if (rec->domain == SyncDomain::NativeWriteWatch && rec->nativeWwJournal != nullptr) {
        tls.nativeWwDirty.clear();
        uint64_t obsEpoch = initialNativeWwEpoch;
        if (rec->syncedEpoch == 0ull || ctx.forceRescan) {
            if (obsEpoch == 0ull) {
                static_cast<void>(rec->nativeWwJournal->QueryDirtySubPagesDetailed(
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(rec->cpuBaseAddr)),
                    static_cast<size_t>(rec->effectiveSpan),
                    0ull,
                    tls.nativeWwDirty,
                    obsEpoch));
            }
            const size_t totalPages4k =
                static_cast<size_t>((rec->effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
            for (size_t p = 0u; p < totalPages4k; ++p) {
                scanInitial4kPage(p);
            }
            targetNativeWwEpoch = obsEpoch;
            targetSyncedEpoch = (std::max)(radix.CurrentEpoch(), 1ull);
            advanceWholeEpoch = true;
        } else {
            const auto st = rec->nativeWwJournal->QueryDirtySubPagesDetailed(
                reinterpret_cast<const void*>(static_cast<uintptr_t>(rec->cpuBaseAddr)),
                static_cast<size_t>(rec->effectiveSpan),
                rec->nativeWwEpoch,
                tls.nativeWwDirty,
                obsEpoch);
            if (st == pc_compat::ScarlettWriteWatchJournal::QueryStatus::Ok) {
                targetNativeWwEpoch = obsEpoch;
                if (tls.nativeWwDirty.empty()) {
                    rec->nativeWwEpoch = obsEpoch;
                    g_stats.writeWatchSkips.fetch_add(reqPage4kCount, std::memory_order_relaxed);
                    result.status = UmaBufferRefreshStatus::UpToDate;
                    return result;
                }
                UINT64 uploadedDirty = 0ull;
                for (const auto& dr : tls.nativeWwDirty) {
                    if (dr.sizeBytes == 0u || dr.offsetBytes >= rec->effectiveSpan) {
                        continue;
                    }
                    const UINT64 dEnd = (std::min)(rec->effectiveSpan, dr.offsetBytes + dr.sizeBytes);
                    const size_t pFirst = static_cast<size_t>(dr.offsetBytes >> kSmallPageShift);
                    const size_t pLast = static_cast<size_t>((dEnd - 1ull) >> kSmallPageShift);
                    for (size_t p = pFirst; p <= pLast; ++p) {
                        if (uploadDirty4kPage(p, /*clearGpuWritten=*/true)) {
                            ++uploadedDirty;
                        }
                    }
                }
                if (uploadedDirty != 0ull) {
                    g_stats.writeWatchDirty.fetch_add(uploadedDirty, std::memory_order_relaxed);
                }
            } else {
                // Fallback to full scan if native WW unexpectedly failed.
                const size_t totalPages4k =
                    static_cast<size_t>((rec->effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
                for (size_t p = 0u; p < totalPages4k; ++p) {
                    scanInitial4kPage(p);
                }
            }
        }
    }
    // -----------------------------------------------------------------------
    // Domain 3 & 4: StreamingPool (GpuOnly 0-cost skip + DualMapped RO) & SectionOrNoWw
    // -----------------------------------------------------------------------
    else {
        if (!EnsureRoBlocksAllocated(*rec)) {
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        const bool roEnabled = roGuard.IsEnabled();
        const bool isStreaming = (rec->domain == SyncDomain::StreamingPool);
        ranRoDomain = true;
        preRoLoopFaultSeq = roGuard.CurrentFaultLogSeq();
        rec->roSummaryAllCleanArmed = false;

        const UINT64 reqStartVa = rec->titleBaseAddr + reqBegin;
        const UINT64 reqEndVa = rec->titleBaseAddr + reqEnd;
        const UINT64 firstPageVa = reqStartVa & ~(kTitlePageBytes - 1ull);
        const UINT64 lastPageVa = (reqEndVa - 1ull) & ~(kTitlePageBytes - 1ull);
        const size_t firstBlk = (firstPageVa >= rec->roBasePage)
            ? static_cast<size_t>((firstPageVa - rec->roBasePage) >> kLargePageShift)
            : 0u;
        const size_t lastBlk = (lastPageVa >= rec->roBasePage)
            ? (std::min)(
                  static_cast<size_t>((lastPageVa - rec->roBasePage) >> kLargePageShift),
                  rec->roBlocks.size() - 1u)
            : 0u;

        // Batched contiguous VirtualProtect(PAGE_READONLY) scratch: up to 128 pages (8 MiB)
        // armed per single syscall so large static/GPU-written buffers never starve RO-arming.
        constexpr size_t kRoBatchMax = pc_compat::ScarlettReadOnlyPageGuard::kMaxBatchArmPages;
        size_t batchArmedBegin = 0u;
        size_t batchArmedEnd = 0u;
        std::array<RoBlockState, kRoBatchMax> batchArmedStates{};
        std::array<pc_compat::ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof, kRoBatchMax> batchProofs{};

        // Small CPU buffers (<= 256 KiB) wait 1 clean pass on the deferred path so one-shot
        // and write-every-frame small buffers never waste VirtualProtect or VEH-fault.
        // Large (> 256 KiB) static buffers and GPU-written buffers arm immediately in batched
        // contiguous runs (1 syscall per 8 MiB -> eliminates 11M+ CPU page hashes).
        const bool isGpuWholeProtected = (gpuWhole && respectGpuWritten && !ctx.forceRescan);
        const bool requireSmallStabilityStreak =
            (ioRoArmBudget != nullptr || ctx.deferGpuCopyToPrologue) &&
            (rec->roBlocks.size() <= 4u) &&
            !isGpuWholeProtected;

        for (size_t b = firstBlk; b <= lastBlk; ++b) {
            const UINT64 titlePage = rec->roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
            const UINT64 canonPage = pc_compat::CanonicalizeStreamingPageAddress(titlePage);
            const UINT64 cpuAliasRaw = pc_compat::TranslateScarlettUmaAlias(titlePage);
            const UINT64 cpuAliasPage = (cpuAliasRaw >= 0x10000ull)
                ? (cpuAliasRaw & ~(kTitlePageBytes - 1ull))
                : 0ull;

            const UINT64 blkBufBegin = (titlePage > rec->titleBaseAddr)
                ? (titlePage - rec->titleBaseAddr)
                : 0ull;
            const UINT64 blkEndVa = (titlePage <= UINT64_MAX - kTitlePageBytes)
                ? (titlePage + kTitlePageBytes)
                : UINT64_MAX;
            const UINT64 blkBufEnd = (blkEndVa > rec->titleBaseAddr)
                ? (std::min)(rec->effectiveSpan, blkEndVa - rec->titleBaseAddr)
                : 0ull;
            if (blkBufEnd <= blkBufBegin) {
                continue;
            }

            const UINT64 blkSynced = GetBlockSyncedEpoch(*rec, b);
            const UINT64 blkRadixMax = QueryBlockRadixMax(radix, titlePage, canonPage, cpuAliasPage);
            auto& roBlk = rec->roBlocks[b];

            // GpuOnly 0-cost skip (woken up ONLY by DirectStorage MarkDirectStorageDirtyRange).
            if (isStreaming) {
                const auto streamInfo = pc_compat::QueryStreamingPageInfo(titlePage);
                if (streamInfo.kind == pc_compat::StreamingPageKind::Unmapped) {
                    roBlk.armed = 0u;
                    continue;
                }
                if (streamInfo.kind == pc_compat::StreamingPageKind::GpuOnly) {
                    roBlk.armed = 2u;
                    roBlk.primaryPage = 0ull;
                    roBlk.peerPage = 0ull;
                    if (blkSynced > 0ull && blkRadixMax <= blkSynced && !ctx.forceRescan) {
                        g_stats.gpuOnlySkips.fetch_add(1ull, std::memory_order_relaxed);
                        continue;
                    }
                    // Initial landing or DirectStorage write to this GpuOnly page:
                    // upload and advance block epoch to blkRadixMax captured before reading.
                    const size_t pFirst = static_cast<size_t>(blkBufBegin >> kSmallPageShift);
                    const size_t pLast = static_cast<size_t>((blkBufEnd - 1ull) >> kSmallPageShift);
                    for (size_t p = pFirst; p <= pLast; ++p) {
                        if (blkSynced == 0ull) {
                            scanInitial4kPage(p);
                        } else {
                            static_cast<void>(uploadDirty4kPage(p, /*clearGpuWritten=*/true));
                        }
                    }
                    try {
                        pendingBlocksToAdvance.push_back(
                            PendingBlockEpochCommit{b, (std::max)(blkRadixMax, 1ull)});
                    } catch (...) {
                    }
                    continue;
                }
            }

            bool armedBeforeRead = false;
            bool roFaultedThisBlock = false;
            RoBlockState candidateRo{};
            if (roBlk.armed == 1u && !ctx.forceRescan) {
                const bool roClean = IsRoBlockStillClean(roBlk, roGuard, curXmemGen);
                const bool radixClean = (blkSynced > 0ull && blkRadixMax <= blkSynced);
                if (roClean && radixClean) {
                    g_stats.roGuardCleanSkips.fetch_add(1ull, std::memory_order_relaxed);
                    continue;
                }
                if (roClean) {
                    // Page is still PAGE_READONLY; keep guard armed without redundant VirtualProtect
                    // and re-verify sub-page hashes + advance block epoch cleanly.
                    armedBeforeRead = true;
                    candidateRo = roBlk;
                } else {
                    roFaultedThisBlock = true;
                    roBlk.armed = 0u;
                    roBlk.cleanHashStreak = 0u;
                }
            } else if (roBlk.armed == 2u) {
                // Transitioned from GpuOnly to CPU-writable: clear sentinel before arming.
                roBlk.armed = 0u;
                roBlk.cleanHashStreak = 0u;
            }

            const bool radixWakeupThisBlock = (blkSynced > 0ull && blkRadixMax > blkSynced);
            const bool blockHasCpuReclaimEvent = roFaultedThisBlock || radixWakeupThisBlock;
            const bool skipGpuWholeReadHash = isGpuWholeProtected && !blockHasCpuReclaimEvent;

            if (!skipGpuWholeReadHash && !EnsureSubPageHashesAllocated(*rec)) {
                g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                result.status = UmaBufferRefreshStatus::Error;
                return result;
            }

            // Linearizable RO-Guard arming (batched contiguous VirtualProtect for runs >= 2
            // non-streaming blocks, single-page fallback otherwise):
            const bool roStabilityReady = (!requireSmallStabilityStreak || roBlk.cleanHashStreak >= 1u);
            const bool roBudgetAllows = (!ioRoArmBudget || *ioRoArmBudget > 0u);
            if (!armedBeforeRead && roEnabled && !ctx.forceRescan && roStabilityReady) {
                if (b >= batchArmedBegin && b < batchArmedEnd) {
                    const auto& preArmed = batchArmedStates[b - batchArmedBegin];
                    if (preArmed.armed == 1u) {
                        armedBeforeRead = true;
                        candidateRo = preArmed;
                    }
                } else if (roBudgetAllows) {
                    UINT64 armPage = titlePage;
                    UINT64 streamPeer = 0ull;
                    uint32_t streamPfn = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                    if (isStreaming) {
                        uint64_t poolA = 0ull;
                        uint64_t poolB = 0ull;
                        if (pc_compat::ResolveStreamingPoolPeerPages(titlePage, poolA, poolB)) {
                            armPage = poolA;
                            streamPeer = (poolB != poolA) ? poolB : 0ull;
                        }
                        const auto si = pc_compat::QueryStreamingPageInfo(titlePage);
                        streamPfn = si.pfnSlot;
                    } else if (cpuAliasPage >= 0x10000ull) {
                        armPage = cpuAliasPage;
                    }

                    bool batchTriedAndSucceeded = false;
                    if (!isStreaming && b < lastBlk) {
                        const size_t maxLookahead = (std::min)(lastBlk - b + 1u, kRoBatchMax);
                        size_t contigRun = 1u;
                        for (size_t k = 1u; k < maxLookahead; ++k) {
                            const auto& nextBlk = rec->roBlocks[b + k];
                            if (nextBlk.armed != 0u ||
                                (requireSmallStabilityStreak && nextBlk.cleanHashStreak < 1u)) {
                                break;
                            }
                            const UINT64 nextTitle = rec->roBasePage + (static_cast<UINT64>(b + k) << kLargePageShift);
                            const UINT64 nextAliasRaw = pc_compat::TranslateScarlettUmaAlias(nextTitle);
                            const UINT64 nextArmPage = (nextAliasRaw >= 0x10000ull)
                                ? (nextAliasRaw & ~(kTitlePageBytes - 1ull))
                                : nextTitle;
                            if (nextArmPage != armPage + (static_cast<UINT64>(k) << kLargePageShift)) {
                                break;
                            }
                            ++contigRun;
                        }
                        if (contigRun >= 2u) {
                            uint64_t batchEpoch = 0ull;
                            bool sawPrivateMem = false;
                            size_t armedRun = roGuard.TryArmContiguousXmemSingleAliasRun(
                                armPage, contigRun,
                                std::span<pc_compat::ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof>(
                                    batchProofs.data(), contigRun),
                                batchEpoch, &sawPrivateMem);
                            if (armedRun >= 2u) {
                                if (ioRoArmBudget && *ioRoArmBudget > 0u) {
                                    --(*ioRoArmBudget);
                                }
                                g_stats.profRoArmCalls.fetch_add(1ull, std::memory_order_relaxed);
                                batchArmedBegin = b;
                                batchArmedEnd = b + armedRun;
                                for (size_t k = 0u; k < armedRun; ++k) {
                                    RoBlockState st{};
                                    const auto& xp = batchProofs[k];
                                    if (xp.primaryPage >= 0x10000ull) {
                                        st.primaryPage = xp.primaryPage;
                                        st.peerPage = xp.peerPage;
                                        st.aliasSetHash = xp.aliasSetHash;
                                        st.physicalId = xp.physicalId;
                                        st.sectionMapEpoch = xp.sectionMapEpoch;
                                        st.observedGlobalMapGen = xp.observedGlobalMapGen;
                                        st.roEpoch = batchEpoch;
                                        st.pfnSlot = xp.pfnSlot;
                                        st.aliasCount = static_cast<uint8_t>(xp.writableAliasCount);
                                        st.armed = 1u;
                                        st.cleanHashStreak = (std::max<uint8_t>)(rec->roBlocks[b + k].cleanHashStreak, 1u);
                                    }
                                    batchArmedStates[k] = st;
                                }
                                if (batchArmedStates[0].armed == 1u) {
                                    armedBeforeRead = true;
                                    candidateRo = batchArmedStates[0];
                                }
                                batchTriedAndSucceeded = true;
                            } else if (sawPrivateMem) {
                                uint64_t privAllocBase = 0ull;
                                armedRun = roGuard.TryArmContiguousPrivateRun(
                                    armPage, contigRun, privAllocBase, batchEpoch);
                                if (armedRun >= 2u && privAllocBase != 0ull) {
                                    if (ioRoArmBudget && *ioRoArmBudget > 0u) {
                                        --(*ioRoArmBudget);
                                    }
                                    g_stats.profRoArmCalls.fetch_add(1ull, std::memory_order_relaxed);
                                    batchArmedBegin = b;
                                    batchArmedEnd = b + armedRun;
                                    for (size_t k = 0u; k < armedRun; ++k) {
                                        RoBlockState st{};
                                        st.primaryPage = armPage + (static_cast<UINT64>(k) << kLargePageShift);
                                        st.peerPage = 0ull;
                                        st.roEpoch = batchEpoch;
                                        st.pfnSlot = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                                        st.armed = 1u;
                                        st.cleanHashStreak = (std::max<uint8_t>)(rec->roBlocks[b + k].cleanHashStreak, 1u);
                                        batchArmedStates[k] = st;
                                    }
                                    armedBeforeRead = true;
                                    candidateRo = batchArmedStates[0];
                                    batchTriedAndSucceeded = true;
                                }
                            }
                        }
                    }

                    if (!batchTriedAndSucceeded) {
                        const auto pgState = roGuard.QueryPageState(armPage);
                        const bool canTryArm =
                            !pgState.faultCooldownActive &&
                            (!pgState.backedOff || pgState.backoffCooldownElapsed);
                        if (canTryArm) {
                            if (ioRoArmBudget && *ioRoArmBudget > 0u) {
                                --(*ioRoArmBudget);
                            }
                            pc_compat::ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof xProof{};
                            uint64_t armedEp = 0ull;
                            pc_compat::ScarlettReadOnlyPageGuard::XmemArmStatus xStatus =
                                pc_compat::ScarlettReadOnlyPageGuard::XmemArmStatus::Failed;
                            if (roGuard.TryArmXmemMappedPage(armPage, xProof, armedEp, &xStatus)) {
                                armedBeforeRead = true;
                                candidateRo.primaryPage = xProof.primaryPage;
                                candidateRo.peerPage = xProof.peerPage;
                                candidateRo.aliasSetHash = xProof.aliasSetHash;
                                candidateRo.physicalId = xProof.physicalId;
                                candidateRo.sectionMapEpoch = xProof.sectionMapEpoch;
                                candidateRo.observedGlobalMapGen = xProof.observedGlobalMapGen;
                                candidateRo.roEpoch = armedEp;
                                candidateRo.pfnSlot = xProof.pfnSlot;
                                candidateRo.aliasCount = static_cast<uint8_t>(xProof.writableAliasCount);
                                candidateRo.armed = 1u;
                                candidateRo.cleanHashStreak = (std::max<uint8_t>)(roBlk.cleanHashStreak, 1u);
                                g_stats.profRoArmCalls.fetch_add(1ull, std::memory_order_relaxed);
                            } else if (xStatus == pc_compat::ScarlettReadOnlyPageGuard::XmemArmStatus::NotXmemMapped) {
                                const uint64_t privBase =
                                    pc_compat::ScarlettReadOnlyPageGuard::QueryPrivateWritableAllocationBase(armPage);
                                if ((isStreaming || privBase != 0ull) &&
                                    roGuard.TryArmPage(armPage, streamPeer, streamPfn, armedEp)) {
                                    armedBeforeRead = true;
                                    candidateRo.primaryPage = armPage;
                                    candidateRo.peerPage = streamPeer;
                                    candidateRo.roEpoch = armedEp;
                                    candidateRo.pfnSlot = streamPfn;
                                    candidateRo.armed = 1u;
                                    candidateRo.cleanHashStreak = (std::max<uint8_t>)(roBlk.cleanHashStreak, 1u);
                                    g_stats.profRoArmCalls.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                        }
                    }
                }
            }

            // Sample post-arm radix watermark BEFORE reading bytes so any subsequent
            // DirectStorage write receives a strictly newer epoch.
            const UINT64 postArmRadixEpoch = (std::max)(
                QueryBlockRadixMax(radix, titlePage, canonPage, cpuAliasPage), 1ull);

            // Whole-buffer GPU-written fast skip with ZERO CPU reads & ZERO CPU hashes:
            // GPU owns all bytes of this block and no CPU VEH fault / DirectStorage write
            // occurred. Commit newly armed RO-guard (if armed above) so future CPU writes
            // still fault VEH and reclaim cleanly.
            if (skipGpuWholeReadHash) {
                const UINT64 blkPages4k =
                    ((blkBufEnd - 1ull) >> kSmallPageShift) - (blkBufBegin >> kSmallPageShift) + 1ull;
                totalPagesInspected += blkPages4k;
                gpuSkippedPages += blkPages4k;
                if (armedBeforeRead &&
                    roGuard.IsPageStillClean(candidateRo.primaryPage, candidateRo.pfnSlot, candidateRo.roEpoch) &&
                    (candidateRo.peerPage == 0ull ||
                     roGuard.IsPageStillClean(candidateRo.peerPage, candidateRo.pfnSlot, candidateRo.roEpoch))) {
                    try {
                        pendingRoBlocks.push_back(PendingRoCommit{b, candidateRo, postArmRadixEpoch});
                    } catch (...) {
                    }
                } else {
                    try {
                        pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, postArmRadixEpoch});
                    } catch (...) {
                    }
                }
                continue;
            }

            const UINT64 scanBegin = armedBeforeRead ? blkBufBegin : (std::max)(blkBufBegin, reqBegin);
            const UINT64 scanEnd = armedBeforeRead ? blkBufEnd : (std::min)(blkBufEnd, reqEnd);
            if (scanEnd <= scanBegin) {
                continue;
            }
            const size_t pFirst = static_cast<size_t>(scanBegin >> kSmallPageShift);
            const size_t pLast = static_cast<size_t>((scanEnd - 1ull) >> kSmallPageShift);
            const UINT64 hashStart = profEnabled ? UmaQpcNow() : 0ull;
            bool blockHadHashChange = false;
            size_t blockPagesHashed = 0u;
            const bool isRealVehRoFault =
                roFaultedThisBlock &&
                (roBlk.primaryPage >= 0x10000ull) &&
                roGuard.QueryPageState(roBlk.primaryPage).faultCooldownActive;
            for (size_t p = pFirst; p <= pLast; ++p) {
                ++totalPagesInspected;
                const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
                const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
                const PageGpuCoverage gpuCov = respectGpuWritten
                    ? ClassifyPageGpuWritten(pageOff, pageLen, gpuWhole, tls.gpuWrittenRanges)
                    : PageGpuCoverage::None;
                const bool pageRadixDirty = radixWakeupThisBlock &&
                    (QueryRangeRadixMax(radix, rec->titleBaseAddr, rec->cpuBaseAddr, pageOff, pageLen) > blkSynced);
                const bool pageHasCpuReclaimEvent = roFaultedThisBlock || pageRadixDirty;
                // Without a verified CPU reclaim event on THIS page (VEH RO fault on this
                // block or per-4K DirectStorage radix mark), a fully GPU-written 4 KiB page
                // must NEVER be hashed or overwritten with stale CPU bytes.
                if (gpuCov == PageGpuCoverage::Full && !pageHasCpuReclaimEvent && !ctx.forceRescan) {
                    ++gpuSkippedPages;
                    continue;
                }
                if (!ReadTitleUmaRange(
                        rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
                    continue;
                }
                ++blockPagesHashed;
                bool hasNonZero = false;
                const UINT64 h = HashAndProbePage(
                    tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero);
                if (isStreaming) {
                    g_stats.hashFullStreamPages.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    g_stats.hashHotSubPages.fetch_add(1ull, std::memory_order_relaxed);
                    g_stats.hashFullNonStreamPages.fetch_add(1ull, std::memory_order_relaxed);
                }
                const bool hadHash = rec->HasSubPageHash(p);
                if (hadHash && rec->subPageHashes[p] == h && !ctx.forceRescan) {
                    g_stats.hashSkips.fetch_add(1ull, std::memory_order_relaxed);
                    continue;
                }
                blockHadHashChange = true;
                try {
                    pendingSubHashes.push_back(PendingSubHashCommit{p, h});
                } catch (...) {
                }
                const bool overlapsGpu = (gpuCov != PageGpuCoverage::None);
                // Allow CPU zero-writes to overwrite a GPU-written virgin page ONLY on an
                // explicit per-4K DirectStorage radix dirty mark (not a coarse 64 KiB VEH fault,
                // which stamps all 16 4-KiB subpages of the faulted 64 KiB block).
                const bool allowVirginZeroReclaim = overlapsGpu && pageRadixDirty && !isRealVehRoFault;
                if (!hadHash && !hasNonZero && !rec->IsPageUploaded(p) && !allowVirginZeroReclaim) {
                    g_stats.zeroPageSkips.fetch_add(1ull, std::memory_order_relaxed);
                    continue;
                }
                try {
                    if (pageHasCpuReclaimEvent || !respectGpuWritten) {
                        // Verified CPU mutation (VEH fault / per-4K DirectStorage wakeup) or CPU-only:
                        // upload full page and surgically reclaim GPU ownership if overlapped.
                        AppendDirtySlice(
                            tls.dirtySlices, tls.dirtyPayload, pageOff, tls.pageReadBuf.data(), pageLen);
                        pendingUploadedPageBits.push_back(p);
                        if (hasAnyGpuWritten && (overlapsGpu || gpuWhole)) {
                            static_cast<void>(gpuTracker.ClearWrittenRange(
                                nativeBuffer, pageOff, pageOff + pageLen, rec->effectiveSpan));
                        }
                    } else {
                        // Respect partial GPU-written intervals when no reclaim event fired.
                        const bool appended = AppendPageExcludingGpuWritten(
                            tls.dirtySlices, tls.dirtyPayload, pageOff,
                            tls.pageReadBuf.data(), pageLen, gpuWhole, tls.gpuWrittenRanges, gpuSkippedPages);
                        if (appended) {
                            pendingUploadedPageBits.push_back(p);
                        }
                    }
                } catch (...) {
                }
            }
            if (profEnabled) {
                g_stats.profRangeHashTicks.fetch_add(UmaQpcNow() - hashStart, std::memory_order_relaxed);
            }

            // Commit RO-Guard state ONLY if the page remained untouched during the read.
            if (armedBeforeRead &&
                roGuard.IsPageStillClean(candidateRo.primaryPage, candidateRo.pfnSlot, candidateRo.roEpoch) &&
                (candidateRo.peerPage == 0ull ||
                 roGuard.IsPageStillClean(candidateRo.peerPage, candidateRo.pfnSlot, candidateRo.roEpoch))) {
                try {
                    pendingRoBlocks.push_back(PendingRoCommit{b, candidateRo, postArmRadixEpoch});
                } catch (...) {
                }
            } else {
                // Always advance blockSyncedEpoch to the pre-read radix watermark (even
                // when RO-guard did not arm) so future DirectStorage marks wake this block.
                try {
                    pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, postArmRadixEpoch});
                } catch (...) {
                }
                if (!armedBeforeRead) {
                    if (!blockHadHashChange && blockPagesHashed > 0u) {
                        if (roBlk.cleanHashStreak < 2u) {
                            ++roBlk.cleanHashStreak;
                        }
                    } else {
                        roBlk.cleanHashStreak = 0u;
                    }
                }
            }
        }
    }

    if (profEnabled) {
        g_stats.profRangeLoopTicks.fetch_add(UmaQpcNow() - loopStartTicks, std::memory_order_relaxed);
    }

    const auto commitState = [&]() noexcept {
        for (size_t p : pendingUploadedPageBits) {
            rec->SetPageUploaded(p);
        }
        for (const auto& sh : pendingSubHashes) {
            rec->SetSubPageHash(sh.page4kIdx, sh.hash);
        }
        for (const auto& rc : pendingRoBlocks) {
            if (rc.blockIdx < rec->roBlocks.size()) {
                rec->roBlocks[rc.blockIdx] = rc.state;
            }
            if (rc.blockIdx < rec->blockSyncedEpoch.size() &&
                rc.blockEpoch > rec->blockSyncedEpoch[rc.blockIdx]) {
                rec->blockSyncedEpoch[rc.blockIdx] = rc.blockEpoch;
            }
        }
        for (const auto& bc : pendingBlocksToAdvance) {
            if (bc.blockIdx < rec->blockSyncedEpoch.size() &&
                bc.epoch > rec->blockSyncedEpoch[bc.blockIdx]) {
                rec->blockSyncedEpoch[bc.blockIdx] = bc.epoch;
            }
        }
        if (advanceWholeEpoch && targetSyncedEpoch > rec->syncedEpoch) {
            rec->syncedEpoch = targetSyncedEpoch;
        }
        if (rec->domain == SyncDomain::NativeWriteWatch && targetNativeWwEpoch > rec->nativeWwEpoch) {
            rec->nativeWwEpoch = targetNativeWwEpoch;
        }
        // Refresh O(1) shared-lock clean summary for StreamingPool / SectionOrNoWw buffers
        // (up to 64 MiB / 1024 blocks) when every block is verified armed (1) or GpuOnly (2).
        constexpr size_t kMaxRoSummaryBlocks = 1024u;
        constexpr UINT64 kMaxRoSummarySpanBytes = 64ull * 1024ull * 1024ull;
        if (ranRoDomain && !ctx.forceRescan && rec->radixLeavesPreAllocated &&
            !rec->roBlocks.empty() && rec->roBlocks.size() <= kMaxRoSummaryBlocks &&
            rec->roBlocks.size() <= rec->blockSyncedEpoch.size()) {
            auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
            bool allClean = true;
            UINT64 minBlkEp = UINT64_MAX;
            UINT64 minPrim = UINT64_MAX;
            UINT64 maxPrim = 0ull;
            UINT64 minPeer = UINT64_MAX;
            UINT64 maxPeer = 0ull;
            UINT64 minCanon = UINT64_MAX;
            UINT64 maxCanon = 0ull;
            UINT64 minAlias = UINT64_MAX;
            UINT64 maxAlias = 0ull;
            for (size_t b = 0u; b < rec->roBlocks.size(); ++b) {
                auto& blk = rec->roBlocks[b];
                const UINT64 ep = rec->blockSyncedEpoch[b];
                if (ep == 0ull || (blk.armed != 1u && blk.armed != 2u)) {
                    allClean = false;
                    break;
                }
                if (blk.armed == 1u) {
                    if (!IsRoBlockStillClean(blk, roGuard, curXmemGen)) {
                        blk.armed = 0u;
                        allClean = false;
                        break;
                    }
                    if (blk.primaryPage < minPrim) minPrim = blk.primaryPage;
                    if (blk.primaryPage > maxPrim) maxPrim = blk.primaryPage;
                    if (blk.peerPage >= 0x10000ull) {
                        if (blk.peerPage < minPeer) minPeer = blk.peerPage;
                        if (blk.peerPage > maxPeer) maxPeer = blk.peerPage;
                    }
                }
                if (ep < minBlkEp) {
                    minBlkEp = ep;
                }
                const UINT64 titlePage = rec->roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
                const UINT64 canonPage = pc_compat::CanonicalizeStreamingPageAddress(titlePage);
                if (canonPage >= 0x10000ull && canonPage != titlePage) {
                    if (canonPage < minCanon) minCanon = canonPage;
                    if (canonPage > maxCanon) maxCanon = canonPage;
                }
                const UINT64 cpuAliasRaw = pc_compat::TranslateScarlettUmaAlias(titlePage);
                if (cpuAliasRaw >= 0x10000ull) {
                    const UINT64 aliasPage = cpuAliasRaw & ~(kTitlePageBytes - 1ull);
                    if (aliasPage != titlePage && aliasPage != canonPage) {
                        if (aliasPage < minAlias) minAlias = aliasPage;
                        if (aliasPage > maxAlias) maxAlias = aliasPage;
                    }
                }
            }
            const bool canonCompact =
                (maxCanon == 0ull) || (maxCanon >= minCanon && (maxCanon - minCanon) <= kMaxRoSummarySpanBytes);
            const bool aliasCompact =
                (maxAlias == 0ull) || (maxAlias >= minAlias && (maxAlias - minAlias) <= kMaxRoSummarySpanBytes);
            if (allClean && minBlkEp != UINT64_MAX && canonCompact && aliasCompact) {
                const UINT64 sPrimFirst = (maxPrim != 0ull) ? minPrim : 0ull;
                const UINT64 sPrimLast = (maxPrim != 0ull) ? maxPrim : 0ull;
                const UINT64 sPeerFirst = (maxPeer != 0ull) ? minPeer : 0ull;
                const UINT64 sPeerLast = (maxPeer != 0ull) ? maxPeer : 0ull;
                if (sPrimFirst == 0ull ||
                    !roGuard.HasFaultOverlapRangesSince(
                        preRoLoopFaultSeq, sPrimFirst, sPrimLast, sPeerFirst, sPeerLast)) {
                    rec->roSummaryFaultSeq = preRoLoopFaultSeq;
                    rec->roSummarySyncedEpoch = minBlkEp;
                    rec->roSummaryFirstPage = sPrimFirst;
                    rec->roSummaryLastPage = sPrimLast;
                    rec->roSummaryPeerFirstPage = sPeerFirst;
                    rec->roSummaryPeerLastPage = sPeerLast;
                    rec->roSummaryCanonFirstPage = (maxCanon != 0ull) ? minCanon : 0ull;
                    rec->roSummaryCanonLastPage = (maxCanon != 0ull) ? maxCanon : 0ull;
                    rec->roSummaryAliasFirstPage = (maxAlias != 0ull) ? minAlias : 0ull;
                    rec->roSummaryAliasLastPage = (maxAlias != 0ull) ? maxAlias : 0ull;
                    rec->roSummaryAllCleanArmed = true;
                }
            }
        }
        if (gpuSkippedPages > 0ull) {
            g_stats.gpuWrittenSkips.fetch_add(gpuSkippedPages, std::memory_order_relaxed);
        }
        // Once initial sync completes, future dirty writes always override GPU-written ranges.
        rec->initialWasGpuWritten = true;
    };

    if (tls.dirtySlices.empty() || tls.dirtyPayload.empty()) {
        commitState();
        if (gpuSkippedPages > 0ull && gpuSkippedPages == totalPagesInspected) {
            result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
        } else {
            result.status = UmaBufferRefreshStatus::UpToDate;
        }
        return result;
    }

    const UINT64 uploadStartTicks = profEnabled ? UmaQpcNow() : 0ull;
    const UINT64 totalDirtyBytes = static_cast<UINT64>(tls.dirtyPayload.size());

    if (rec->isCpuWritableHeap) {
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
                s.dstOffset > rec->bufferWidth ||
                s.bytes > rec->bufferWidth - s.dstOffset ||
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

        commitState();
        g_stats.uploadHeapSyncs.fetch_add(1ull, std::memory_order_relaxed);
        g_stats.uploadHeapBytes.fetch_add(totalDirtyBytes, std::memory_order_relaxed);
        if (profEnabled) {
            g_stats.profRangeUploadTicks.fetch_add(UmaQpcNow() - uploadStartTicks, std::memory_order_relaxed);
        }
        result.status = UmaBufferRefreshStatus::SyncedUploadHeap;
        result.recordedGpuCopy = false;
        return result;
    }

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
        const bool needsTransition =
            !copyQueueImplicitCommon && previousState != D3D12_RESOURCE_STATE_COPY_DEST;
        if (needsTransition) {
            D3D12_RESOURCE_BARRIER toCopy{};
            toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCopy.Transition = {nativeBuffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 previousState, D3D12_RESOURCE_STATE_COPY_DEST};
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

    commitState();
    g_stats.defaultHeapSyncs.fetch_add(1ull, std::memory_order_relaxed);
    g_stats.defaultHeapBytes.fetch_add(totalDirtyBytes, std::memory_order_relaxed);
    if (profEnabled) {
        g_stats.profRangeUploadTicks.fetch_add(UmaQpcNow() - uploadStartTicks, std::memory_order_relaxed);
    }
    if (ctx.outRecordedGpuCopy) {
        *ctx.outRecordedGpuCopy = true;
    }
    result.status = UmaBufferRefreshStatus::SyncedDefaultHeap;
    result.recordedGpuCopy = true;
    return result;
}

} // namespace pc_compat::d3d12_internal::uma_refresh_detail

namespace pc_compat::d3d12_internal {

using namespace uma_refresh_detail;

UmaBufferRefreshResult RefreshUmaBufferRange(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes) noexcept
{
    UmaBufferRefreshResult result{};
    if (!UmaBufferRefreshEnabled()) {
        result.status = UmaBufferRefreshStatus::Disabled;
        return result;
    }
    EnsureDirectStorageNotifyConnected();
    if (!nativeBuffer || titleBaseAddr < 0x10000ull || rangeBytes == 0ull) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    g_stats.calls.fetch_add(1ull, std::memory_order_relaxed);
    if (ctx.isInPlace) {
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    auto rec = AcquireBufferRecord(nativeBuffer);
    if (!rec) {
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }
    if (rec->bindlessSkipKind.load(std::memory_order_acquire) != 0u) {
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    // Phase 7A Submission-Grouped Deferred Recording Path:
    // Record (nativeBuffer, offset, end) into listKey's O(1) dedup bucket and defer
    // WriteWatch draining, radix checks, and upload staging until ExecuteCommandLists.
    if (ctx.deferSyncToSubmit && !ctx.forceRescan && ctx.listKey != nullptr) {
        if (!rec->initialized.load(std::memory_order_acquire)) {
            std::unique_lock<std::shared_mutex> initLock(rec->syncMutex);
            if (!rec->initialized.load(std::memory_order_relaxed)) {
                // Snapshot GPU-written ownership NOW (before any subsequent MarkWritten on
                // this draw/dispatch) so CPU-initialized RW UAV buffers land cleanly at submit.
                const auto own = pc_compat::GpuWrittenResourceTracker::Instance().QueryOwnership(nativeBuffer);
                rec->initialWasGpuWritten =
                    (own.ownership != pc_compat::GpuWrittenResourceTracker::ResourceOwnership::CpuOwned);
                bool deferredLazy = false;
                bool wholeGpuSkip = false;
                static_cast<void>(InitializeBufferRecordLocked(
                    *rec, nativeBuffer, titleBaseAddr, backingBytes,
                    ctx.isInPlace, /*deferUntilReferenced=*/true, /*hasValidCmdListForDefault=*/false,
                    /*forceRescan=*/false, deferredLazy, wholeGpuSkip));
            }
        }
        if (rec->bindlessSkipKind.load(std::memory_order_acquire) != 0u) {
            result.status = UmaBufferRefreshStatus::UpToDate;
            return result;
        }
        const UINT64 clampedSpan = (rec->effectiveSpan > 0ull) ? rec->effectiveSpan : backingBytes;
        if (clampedSpan == 0ull || offsetBytes >= clampedSpan) {
            result.status = UmaBufferRefreshStatus::SkippedInvalid;
            return result;
        }
        const UINT64 endBytes = (rangeBytes <= clampedSpan - offsetBytes)
            ? (offsetBytes + rangeBytes)
            : clampedSpan;
        RecordListDeferredBufferRef(
            ctx.device, ctx.listKey, ctx.listIdentity, ctx.listGeneration,
            rec, nativeBuffer, titleBaseAddr, backingBytes, offsetBytes, endBytes);
        g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::UpToDate;
        result.recordedGpuCopy = false;
        return result;
    }

    // Immediate path (unit tests, forceRescan, or callers without listKey).
    return SyncBufferRangeNow(
        ctx, rec, nativeBuffer, titleBaseAddr, backingBytes, offsetBytes, rangeBytes,
        /*preDrainedRadixEpoch=*/0ull);
}

void SyncDeferredUmaBuffersForLists(
    ID3D12Device* desktopDevice,
    std::span<const UmaSubmittedListKey> submittedLists) noexcept
{
    if (!desktopDevice || !UmaBufferRefreshEnabled() || submittedLists.empty()) {
        return;
    }
    EnsureDirectStorageNotifyConnected();
    ThreadLocalScratch* const tlsPtr = TryGetTlsScratch();
    if (!tlsPtr) {
        return;
    }
    auto& tls = *tlsPtr;
    CollectDeferredBufferRefsForLists(desktopDevice, submittedLists, tls.submitBatchRefs);
    if (tls.submitBatchRefs.empty()) {
        return;
    }

    // Sort and coalesce duplicate/overlapping buffer ranges across all lists in the batch.
    if (tls.submitBatchRefs.size() > 1u) {
        std::sort(
            tls.submitBatchRefs.begin(), tls.submitBatchRefs.end(),
            [](const DeferredBufferRef& a, const DeferredBufferRef& b) noexcept {
                if (a.nativeBuffer != b.nativeBuffer) {
                    return a.nativeBuffer < b.nativeBuffer;
                }
                if (a.begin != b.begin) {
                    return a.begin < b.begin;
                }
                return a.end < b.end;
            });
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < tls.submitBatchRefs.size(); ) {
            auto merged = std::move(tls.submitBatchRefs[i++]);
            while (i < tls.submitBatchRefs.size() &&
                   tls.submitBatchRefs[i].nativeBuffer == merged.nativeBuffer &&
                   tls.submitBatchRefs[i].titleBaseAddr == merged.titleBaseAddr &&
                   tls.submitBatchRefs[i].backingBytes == merged.backingBytes &&
                   (merged.backingBytes <= kWholeBufferSyncCapBytes ||
                    tls.submitBatchRefs[i].begin <= merged.end)) {
                merged.begin = (std::min)(merged.begin, tls.submitBatchRefs[i].begin);
                merged.end = (std::max)(merged.end, tls.submitBatchRefs[i].end);
                ++i;
            }
            if (merged.end > merged.begin) {
                tls.submitBatchRefs[writeIdx++] = std::move(merged);
            }
        }
        tls.submitBatchRefs.resize(writeIdx);
    }

    // Snapshot batch list locally so SyncBufferRangeNow cannot clobber tls.submitBatchRefs.
    std::vector<DeferredBufferRef> batch;
    batch.swap(tls.submitBatchRefs);

    // Phase 9A Range-Scoped Same-VAD (<= 2 MiB) Coalesced XMem WriteWatch Drain:
    // Collect ONLY CPU VA spans belonging to SyncDomain::XmemWriteWatch buffers in this
    // batch (0 XmemWriteWatch buffers => 0 kernel WriteWatch syscalls!), tagging each
    // span with its cached xmemVadBase and tracking per-span drain success so a single
    // freed buffer never forces healthy siblings into individual fallback GetWriteWatch calls.
    static thread_local std::vector<pc_compat::ScarlettWriteWatchJournal::XmemPageRange> tlXmemRanges;
    static thread_local std::vector<uint8_t> tlXmemSpanOk;
    static thread_local std::vector<size_t> tlBatchToXmemIdx;
    tlXmemRanges.clear();
    bool hasDrainMask = false;
    try {
        tlBatchToXmemIdx.assign(batch.size(), SIZE_MAX);
        hasDrainMask = true;
    } catch (...) {
        tlBatchToXmemIdx.clear();
    }
    for (size_t i = 0u; hasDrainMask && i < batch.size(); ++i) {
        const auto& ref = batch[i];
        auto rec = ref.record.lock();
        if (!rec || !rec->alive.load(std::memory_order_acquire) ||
            rec->nativeBuffer != ref.nativeBuffer || ref.end <= ref.begin) {
            continue;
        }
        std::shared_lock<std::shared_mutex> sl(rec->syncMutex);
        if (rec->domain != SyncDomain::XmemWriteWatch ||
            rec->cpuBaseAddr < 0x10000ull ||
            rec->effectiveSpan == 0ull) {
            continue;
        }
        UINT64 drainBegin = 0ull;
        UINT64 drainEnd = rec->effectiveSpan;
        if (!rec->blockSyncedEpoch.empty()) {
            const UINT64 reqBegin = (std::min)(ref.begin, rec->effectiveSpan);
            const UINT64 reqEnd = (std::min)(ref.end, rec->effectiveSpan);
            if (reqEnd <= reqBegin) {
                continue;
            }
            const size_t firstBlk = static_cast<size_t>(reqBegin >> kLargePageShift);
            const size_t lastBlk = (std::min)(
                static_cast<size_t>((reqEnd - 1ull) >> kLargePageShift),
                rec->blockSyncedEpoch.size() - 1u);
            drainBegin = static_cast<UINT64>(firstBlk) << kLargePageShift;
            drainEnd = (std::min)(rec->effectiveSpan, static_cast<UINT64>(lastBlk + 1u) << kLargePageShift);
        }
        if (drainEnd > drainBegin && drainBegin <= UINT64_MAX - rec->cpuBaseAddr) {
            const UINT64 spanStart = rec->cpuBaseAddr + drainBegin;
            const UINT64 spanLen = drainEnd - drainBegin;
            const UINT64 spanEnd = (spanLen <= UINT64_MAX - spanStart)
                ? (spanStart + spanLen)
                : UINT64_MAX;
            try {
                const size_t xIdx = tlXmemRanges.size();
                tlXmemRanges.push_back(pc_compat::ScarlettWriteWatchJournal::XmemPageRange{
                    static_cast<uintptr_t>(spanStart),
                    static_cast<uintptr_t>(spanEnd),
                    static_cast<uintptr_t>(rec->xmemVadBase)});
                tlBatchToXmemIdx[i] = xIdx;
            } catch (...) {
            }
        }
    }

    uint64_t drainEpoch = 0ull;
    if (!tlXmemRanges.empty()) {
        const bool profEnabled = IsUmaPhaseProfileEnabled();
        const UINT64 wwStart = profEnabled ? UmaQpcNow() : 0ull;
        try {
            tlXmemSpanOk.assign(tlXmemRanges.size(), 0u);
        } catch (...) {
            tlXmemSpanOk.clear();
        }
        drainEpoch = GetWriteWatchJournal().DrainXmemRangesToRadix(
            tlXmemRanges, nullptr, nullptr, nullptr, tlXmemSpanOk);
        if (drainEpoch == 0ull) {
            drainEpoch = pc_compat::UmaPageEpochRadix::SharedInstance().CurrentEpoch();
        }
        if (profEnabled) {
            g_stats.profRangeWwTicks.fetch_add(UmaQpcNow() - wwStart, std::memory_order_relaxed);
            g_stats.profWwCalls.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    UmaBufferRefreshContext batchCtx{};
    batchCtx.device = desktopDevice;
    batchCtx.deferGpuCopyToPrologue = true;
    // Budget counts VirtualProtect SYSCALLS (each batched contiguous syscall arms up to
    // 128 64-KiB pages = 8 MiB -> up to 256 MiB/submit with <= 32 syscalls!).
    constexpr uint32_t kMaxRoArmSyscallsPerSubmit = 32u;
    uint32_t submitRoArmBudget = kMaxRoArmSyscallsPerSubmit;
    for (size_t i = 0u; i < batch.size(); ++i) {
        const auto& ref = batch[i];
        auto rec = ref.record.lock();
        if (!rec || !rec->alive.load(std::memory_order_acquire) ||
            rec->nativeBuffer != ref.nativeBuffer || ref.end <= ref.begin) {
            continue;
        }
        // Pass preDrainedRadixEpoch for EVERY individual XMem span that drained cleanly
        // above; only newly-classified or failed-probe spans pass 0 to re-drain/reclassify.
        uint64_t preDrained = 0ull;
        if (drainEpoch != 0ull && hasDrainMask && i < tlBatchToXmemIdx.size()) {
            const size_t xIdx = tlBatchToXmemIdx[i];
            if (xIdx < tlXmemSpanOk.size() && tlXmemSpanOk[xIdx] != 0u) {
                preDrained = drainEpoch;
            }
        }
        static_cast<void>(SyncBufferRangeNow(
            batchCtx, rec, ref.nativeBuffer, ref.titleBaseAddr, ref.backingBytes,
            ref.begin, ref.end - ref.begin, preDrained, &submitRoArmBudget));
    }
}

HRESULT PrepareUmaBufferPrologueUploadForLists(
    ID3D12Device* desktopDevice,
    D3D12_COMMAND_LIST_TYPE queueType,
    std::span<const UmaSubmittedListKey> submittedLists,
    UmaBufferPrologueUpload& outUpload) noexcept
{
    outUpload = {};
    if (!desktopDevice) {
        return E_INVALIDARG;
    }
    SyncDeferredUmaBuffersForLists(desktopDevice, submittedLists);
    return PrepareUmaBufferPrologueUpload(desktopDevice, queueType, outUpload);
}

} // namespace pc_compat::d3d12_internal
