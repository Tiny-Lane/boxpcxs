#include "uma_buffer_refresh_internal.h"

#include "../../memory/scarlett_mapped_identity.h"
#include "../../scarlett_compute_binding.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <span>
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

void ResolveBlockAliasPages(
    const BufferSyncRecord& rec,
    bool isStreaming,
    UINT64 titlePage,
    UINT64& outCanonPage,
    UINT64& outCpuAliasPage) noexcept
{
    if (isStreaming) {
        outCanonPage = pc_compat::CanonicalizeStreamingPageAddress(titlePage);
        const UINT64 cpuAliasRaw = pc_compat::TranslateScarlettUmaAlias(titlePage);
        outCpuAliasPage = (cpuAliasRaw >= 0x10000ull)
            ? (cpuAliasRaw & ~(kTitlePageBytes - 1ull))
            : 0ull;
        return;
    }
    outCanonPage = titlePage;
    if (rec.cpuBaseAddr >= 0x10000ull) {
        if (rec.cpuBaseAddr == rec.titleBaseAddr) {
            outCpuAliasPage = titlePage;
            return;
        }
        if (titlePage >= rec.titleBaseAddr) {
            const UINT64 off = titlePage - rec.titleBaseAddr;
            if (off < rec.effectiveSpan && off <= UINT64_MAX - rec.cpuBaseAddr) {
                outCpuAliasPage = (rec.cpuBaseAddr + off) & ~(kTitlePageBytes - 1ull);
                return;
            }
        }
    }
    const UINT64 cpuAliasRaw = pc_compat::TranslateScarlettUmaAlias(titlePage);
    outCpuAliasPage = (cpuAliasRaw >= 0x10000ull)
        ? (cpuAliasRaw & ~(kTitlePageBytes - 1ull))
        : 0ull;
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
    if (rec.cpuBaseAddr >= 0x10000ull && rec.cpuBaseAddr != rec.titleBaseAddr) {
        ok = radix.EnsureRangeAllocated(rec.cpuBaseAddr, rec.effectiveSpan) && ok;
    }
    const bool isStreaming = (rec.domain == SyncDomain::StreamingPool);
    if ((isStreaming || (rec.domain == SyncDomain::SectionOrNoWw && rec.cpuBaseAddr == 0ull)) &&
        !rec.roBlocks.empty() && rec.roBasePage >= 0x10000ull) {
        UINT64 lastCanonLeaf = UINT64_MAX;
        UINT64 lastAliasLeaf = UINT64_MAX;
        for (size_t b = 0u; b < rec.roBlocks.size(); ++b) {
            const UINT64 titlePage = rec.roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
            UINT64 canonPage = titlePage;
            UINT64 aliasPage = 0ull;
            ResolveBlockAliasPages(rec, isStreaming, titlePage, canonPage, aliasPage);
            if (canonPage >= 0x10000ull && canonPage != titlePage) {
                const UINT64 canonLeaf = canonPage >> 22u;
                if (canonLeaf != lastCanonLeaf) {
                    lastCanonLeaf = canonLeaf;
                    ok = radix.EnsureRangeAllocated(canonPage, kTitlePageBytes) && ok;
                }
            }
            if (aliasPage >= 0x10000ull && aliasPage != titlePage && aliasPage != canonPage) {
                const UINT64 aliasLeaf = aliasPage >> 22u;
                if (aliasLeaf != lastAliasLeaf) {
                    lastAliasLeaf = aliasLeaf;
                    ok = radix.EnsureRangeAllocated(aliasPage, kTitlePageBytes) && ok;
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

// Revalidates armed single-alias XMem RO blocks across [beginIdx, endIdx) in
// batched 128-page single-lock XMem calls instead of per-page lock acquisitions.
// Returns true iff EVERY block in [beginIdx, endIdx) is armed (1) or GpuOnly (2)
// and verified clean at curXmemGen.
bool RevalidateRoBlocksBatch(
    std::vector<RoBlockState>& roBlocks,
    size_t beginIdx,
    size_t endIdx,
    const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
    UINT64 curXmemGen,
    bool stopOnNonClean) noexcept
{
    using RoGuard = pc_compat::ScarlettReadOnlyPageGuard;
    constexpr size_t kBatchMax = RoGuard::kMaxBatchArmPages;
    std::array<RoGuard::ContiguousXmemCheckBlock, kBatchMax> checkBatch{};
    std::array<uint8_t, kBatchMax> stillClean{};
    std::array<uint64_t, kBatchMax> newGen{};

    const size_t limit = (std::min)(endIdx, roBlocks.size());
    bool allClean = true;
    size_t b = beginIdx;
    while (b < limit) {
        auto& blk = roBlocks[b];
        if (blk.armed == 2u) {
            ++b;
            continue;
        }
        if (blk.armed != 1u || blk.primaryPage < 0x10000ull || blk.roEpoch == 0ull) {
            allClean = false;
            if (stopOnNonClean) return false;
            ++b;
            continue;
        }
        const bool batchableAlias =
            (blk.aliasCount == 1u && blk.peerPage == 0ull) ||
            (blk.aliasCount == 2u && blk.peerPage >= 0x10000ull);
        if (blk.physicalId != 0ull && curXmemGen != 0ull &&
            blk.observedGlobalMapGen < curXmemGen &&
            batchableAlias && blk.aliasSetHash != 0ull) {
            size_t runLen = 0u;
            const UINT64 runStartPage = blk.primaryPage;
            while (b + runLen < limit && runLen < kBatchMax) {
                const auto& nb = roBlocks[b + runLen];
                const bool nbBatchable =
                    (nb.aliasCount == 1u && nb.peerPage == 0ull) ||
                    (nb.aliasCount == 2u && nb.peerPage >= 0x10000ull);
                if (nb.armed != 1u || nb.physicalId == 0ull ||
                    !nbBatchable || nb.aliasSetHash == 0ull ||
                    nb.roEpoch == 0ull || nb.observedGlobalMapGen >= curXmemGen ||
                    nb.primaryPage != runStartPage + (static_cast<UINT64>(runLen) << kLargePageShift)) {
                    break;
                }
                checkBatch[runLen] = RoGuard::ContiguousXmemCheckBlock{
                    nb.primaryPage, nb.pfnSlot, nb.roEpoch,
                    nb.physicalId, nb.sectionMapEpoch, nb.aliasSetHash,
                    nb.observedGlobalMapGen, nb.peerPage, static_cast<uint32_t>(nb.aliasCount)};
                ++runLen;
            }
            if (runLen >= 2u) {
                const size_t checked = roGuard.VerifyContiguousXmemSingleAliasRunClean(
                    std::span<const RoGuard::ContiguousXmemCheckBlock>(checkBatch.data(), runLen),
                    curXmemGen,
                    std::span<uint8_t>(stillClean.data(), runLen),
                    std::span<uint64_t>(newGen.data(), runLen));
                for (size_t k = 0u; k < checked; ++k) {
                    if (stillClean[k] != 0u) {
                        if (newGen[k] > roBlocks[b + k].observedGlobalMapGen) {
                            roBlocks[b + k].observedGlobalMapGen = newGen[k];
                        }
                    } else {
                        allClean = false;
                        if (stopOnNonClean) return false;
                    }
                }
                if (checked < runLen) {
                    allClean = false;
                    if (stopOnNonClean) return false;
                }
                b += runLen;
                continue;
            }
        }
        if (!IsRoBlockStillClean(blk, roGuard, curXmemGen)) {
            allClean = false;
            if (stopOnNonClean) return false;
        }
        ++b;
    }
    return allClean;
}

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
        rec.roSubSummaryValid = false;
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
    // Lock-free 2ns SectionOrNoWw fast path on unrelated XMem texture streaming bumps:
    // if this buffer's own 4 MiB section chunks never remapped/unmapped/freed, advance
    // cachedXmemGen and armed blocks' observedGlobalMapGen in O(1) with ZERO XMem locks!
    if (xmemRemapped && rec.domain == SyncDomain::SectionOrNoWw &&
        rec.hasXmemSectionEpoch && IsXMemSectionRangeUnchangedFast(rec.xmemSectionEpoch)) {
        rec.cachedXmemGen = curXmemGen;
        for (auto& blk : rec.roBlocks) {
            if (blk.armed == 1u && blk.physicalId != 0ull && blk.observedGlobalMapGen < curXmemGen) {
                blk.observedGlobalMapGen = curXmemGen;
            }
        }
        outRoSummaryRevalidated = (rec.roSummaryAllCleanArmed || rec.roSubSummaryValid);
        static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
        return;
    }
    // Fast-path SectionOrNoWw revalidation on unrelated XMem texture streaming bumps:
    // verify per-section sectionMapEpoch in batched single-lock XMem calls without
    // re-probing XMem/VirtualQuery per 64 KiB page.
    if (xmemRemapped && rec.domain == SyncDomain::SectionOrNoWw && !rec.roBlocks.empty()) {
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        const bool profEnabled = IsUmaPhaseProfileEnabled();
        const UINT64 revalStart = profEnabled ? UmaQpcNow() : 0ull;
        if (rec.roSummaryAllCleanArmed) {
            const bool ok = RevalidateRoBlocksBatch(
                rec.roBlocks, 0u, rec.roBlocks.size(), roGuard, curXmemGen, /*stopOnNonClean=*/true);
            if (profEnabled) {
                g_stats.profRoRevalTicks.fetch_add(UmaQpcNow() - revalStart, std::memory_order_relaxed);
            }
            if (ok) {
                rec.cachedXmemGen = curXmemGen;
                if (rec.cpuBaseAddr == rec.titleBaseAddr) {
                    rec.hasXmemSectionEpoch = QueryXMemSectionRangeEpochFast(
                        rec.titleBaseAddr, rec.effectiveSpan, rec.xmemSectionEpoch);
                }
                outRoSummaryRevalidated = true;
                static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
                return;
            }
        } else if (rec.roSubSummaryValid && rec.roSubLastBlk < rec.roBlocks.size()) {
            const bool ok = RevalidateRoBlocksBatch(
                rec.roBlocks, rec.roSubFirstBlk, rec.roSubLastBlk + 1u,
                roGuard, curXmemGen, /*stopOnNonClean=*/true);
            if (profEnabled) {
                g_stats.profRoRevalTicks.fetch_add(UmaQpcNow() - revalStart, std::memory_order_relaxed);
            }
            if (ok) {
                rec.cachedXmemGen = curXmemGen;
                if (rec.cpuBaseAddr == rec.titleBaseAddr) {
                    rec.hasXmemSectionEpoch = QueryXMemSectionRangeEpochFast(
                        rec.titleBaseAddr, rec.effectiveSpan, rec.xmemSectionEpoch);
                }
                outRoSummaryRevalidated = true;
                static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
                return;
            }
            rec.roSubSummaryValid = false;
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
            // Bulk-mapped (>= 128 MiB) SEC_RESERVE physical pools can have uncommitted
            // pages that fail VirtualQuery-based ResolveContiguousCpuRange while XMem's
            // lock-free QueryUmaRange still knows their exact contiguous direct/peer base.
            UINT64 umaCpu = 0ull;
            if (rec.effectiveSpan <= SIZE_MAX &&
                pc_compat::mapped_identity::QueryUmaRange(
                    rec.titleBaseAddr, static_cast<SIZE_T>(rec.effectiveSpan), &umaCpu) == MEM_COMMIT &&
                umaCpu >= 0x10000ull) {
                rec.cpuBaseAddr = umaCpu;
            } else {
                rec.cpuBaseAddr = 0ull;
            }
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
            blk.faultBackoff = 0u;
        }
        rec.roSummaryAllCleanArmed = false;
        rec.roSubSummaryValid = false;
        rec.radixLeavesPreAllocated = false;
    }
    rec.cachedXmemGen = curXmemGen;
    if (rec.domain == SyncDomain::SectionOrNoWw && rec.cpuBaseAddr == rec.titleBaseAddr) {
        rec.hasXmemSectionEpoch = QueryXMemSectionRangeEpochFast(
            rec.titleBaseAddr, rec.effectiveSpan, rec.xmemSectionEpoch);
    } else {
        rec.hasXmemSectionEpoch = false;
        rec.xmemSectionEpoch = {};
    }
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
        if (curXmemGen != 0ull && blk.observedGlobalMapGen >= curXmemGen) {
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
        if (!rec->alive.load(std::memory_order_acquire) || rec->nativeBuffer != nativeBuffer) {
            result.status = UmaBufferRefreshStatus::SkippedInvalid;
            return result;
        }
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
                       rec->radixLeavesPreAllocated &&
                       offsetBytes < rec->effectiveSpan) {
                const bool domainEpochClean = (rec->domain == SyncDomain::StreamingPool)
                    ? (rec->cachedStreamRemapEpoch == curStreamRemapEpoch)
                    : (rec->cachedXmemGen == curXmemGen ||
                       (rec->hasXmemSectionEpoch && IsXMemSectionRangeUnchangedFast(rec->xmemSectionEpoch)));
                if (domainEpochClean) {
                    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
                    if (rec->roSummaryAllCleanArmed && rec->roSummarySyncedEpoch > 0ull) {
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
                    } else if (rec->roSubSummaryValid && rec->roSubSyncedEpoch > 0ull &&
                               rec->roBasePage >= 0x10000ull && !rec->roBlocks.empty()) {
                        const UINT64 clampedEnd = (rangeBytes <= rec->effectiveSpan - offsetBytes)
                            ? (offsetBytes + rangeBytes)
                            : rec->effectiveSpan;
                        const UINT64 reqStartVa = rec->titleBaseAddr + offsetBytes;
                        const UINT64 reqEndVa = rec->titleBaseAddr + clampedEnd;
                        const UINT64 firstPageVa = reqStartVa & ~(kTitlePageBytes - 1ull);
                        const UINT64 lastPageVa = (reqEndVa - 1ull) & ~(kTitlePageBytes - 1ull);
                        const size_t reqFirstBlk = (firstPageVa >= rec->roBasePage)
                            ? static_cast<size_t>((firstPageVa - rec->roBasePage) >> kLargePageShift)
                            : 0u;
                        const size_t reqLastBlk = (lastPageVa >= rec->roBasePage)
                            ? (std::min)(
                                  static_cast<size_t>((lastPageVa - rec->roBasePage) >> kLargePageShift),
                                  rec->roBlocks.size() - 1u)
                            : 0u;
                        if (reqFirstBlk >= rec->roSubFirstBlk && reqLastBlk <= rec->roSubLastBlk) {
                            const bool noRoFault = (rec->roSubFirstPage == 0ull) ||
                                !roGuard.HasFaultOverlapRangesSince(
                                    rec->roSubFaultSeq,
                                    rec->roSubFirstPage, rec->roSubLastPage,
                                    rec->roSubPeerFirstPage, rec->roSubPeerLastPage);
                            if (noRoFault) {
                                const UINT64 subStartPage =
                                    rec->roBasePage + (static_cast<UINT64>(rec->roSubFirstBlk) << kLargePageShift);
                                const UINT64 subEndPage =
                                    rec->roBasePage + (static_cast<UINT64>(rec->roSubLastBlk + 1u) << kLargePageShift);
                                const UINT64 subOff = (subStartPage > rec->titleBaseAddr)
                                    ? (subStartPage - rec->titleBaseAddr) : 0ull;
                                const UINT64 subEnd = (subEndPage > rec->titleBaseAddr)
                                    ? (std::min)(rec->effectiveSpan, subEndPage - rec->titleBaseAddr) : 0ull;
                                UINT64 maxEp = (subEnd > subOff)
                                    ? QueryRangeRadixMax(
                                          radix, rec->titleBaseAddr, rec->cpuBaseAddr, subOff, subEnd - subOff)
                                    : 0ull;
                                if (maxEp <= rec->roSubSyncedEpoch &&
                                    rec->roSubCanonFirstPage >= 0x10000ull &&
                                    rec->roSubCanonLastPage >= rec->roSubCanonFirstPage) {
                                    const UINT64 canonEp = radix.RangeMaxEpoch(
                                        rec->roSubCanonFirstPage,
                                        (rec->roSubCanonLastPage - rec->roSubCanonFirstPage) + kTitlePageBytes);
                                    if (canonEp > maxEp) {
                                        maxEp = canonEp;
                                    }
                                }
                                if (maxEp <= rec->roSubSyncedEpoch &&
                                    rec->roSubAliasFirstPage >= 0x10000ull &&
                                    rec->roSubAliasLastPage >= rec->roSubAliasFirstPage) {
                                    const UINT64 aliasEp = radix.RangeMaxEpoch(
                                        rec->roSubAliasFirstPage,
                                        (rec->roSubAliasLastPage - rec->roSubAliasFirstPage) + kTitlePageBytes);
                                    if (aliasEp > maxEp) {
                                        maxEp = aliasEp;
                                    }
                                }
                                if (maxEp <= rec->roSubSyncedEpoch) {
                                    g_stats.roGuardCleanSkips.fetch_add(
                                        static_cast<UINT64>(reqLastBlk - reqFirstBlk + 1u),
                                        std::memory_order_relaxed);
                                    g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
                                    result.status = UmaBufferRefreshStatus::UpToDate;
                                    return result;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    std::unique_lock<std::shared_mutex> exclLock(rec->syncMutex);
    if (!rec->alive.load(std::memory_order_acquire) || rec->nativeBuffer != nativeBuffer) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }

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
    if (roSummaryRevalidated && !ctx.forceRescan && rec->radixLeavesPreAllocated) {
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        if (rec->roSummaryAllCleanArmed && rec->roSummarySyncedEpoch > 0ull) {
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
        } else if (rec->roSubSummaryValid && rec->roSubSyncedEpoch > 0ull &&
                   rec->roBasePage >= 0x10000ull && !rec->roBlocks.empty()) {
            const UINT64 reqStartVa = rec->titleBaseAddr + reqBegin;
            const UINT64 reqEndVa = rec->titleBaseAddr + reqEnd;
            const UINT64 firstPageVa = reqStartVa & ~(kTitlePageBytes - 1ull);
            const UINT64 lastPageVa = (reqEndVa - 1ull) & ~(kTitlePageBytes - 1ull);
            const size_t reqFirstBlk = (firstPageVa >= rec->roBasePage)
                ? static_cast<size_t>((firstPageVa - rec->roBasePage) >> kLargePageShift)
                : 0u;
            const size_t reqLastBlk = (lastPageVa >= rec->roBasePage)
                ? (std::min)(
                      static_cast<size_t>((lastPageVa - rec->roBasePage) >> kLargePageShift),
                      rec->roBlocks.size() - 1u)
                : 0u;
            if (reqFirstBlk >= rec->roSubFirstBlk && reqLastBlk <= rec->roSubLastBlk) {
                const bool noRoFault = (rec->roSubFirstPage == 0ull) ||
                    !roGuard.HasFaultOverlapRangesSince(
                        rec->roSubFaultSeq,
                        rec->roSubFirstPage, rec->roSubLastPage,
                        rec->roSubPeerFirstPage, rec->roSubPeerLastPage);
                if (noRoFault) {
                    const UINT64 subStartPage =
                        rec->roBasePage + (static_cast<UINT64>(rec->roSubFirstBlk) << kLargePageShift);
                    const UINT64 subEndPage =
                        rec->roBasePage + (static_cast<UINT64>(rec->roSubLastBlk + 1u) << kLargePageShift);
                    const UINT64 subOff = (subStartPage > rec->titleBaseAddr)
                        ? (subStartPage - rec->titleBaseAddr) : 0ull;
                    const UINT64 subEnd = (subEndPage > rec->titleBaseAddr)
                        ? (std::min)(rec->effectiveSpan, subEndPage - rec->titleBaseAddr) : 0ull;
                    UINT64 maxEp = (subEnd > subOff)
                        ? QueryRangeRadixMax(
                              radix, rec->titleBaseAddr, rec->cpuBaseAddr, subOff, subEnd - subOff)
                        : 0ull;
                    if (maxEp <= rec->roSubSyncedEpoch &&
                        rec->roSubCanonFirstPage >= 0x10000ull &&
                        rec->roSubCanonLastPage >= rec->roSubCanonFirstPage) {
                        const UINT64 canonEp = radix.RangeMaxEpoch(
                            rec->roSubCanonFirstPage,
                            (rec->roSubCanonLastPage - rec->roSubCanonFirstPage) + kTitlePageBytes);
                        if (canonEp > maxEp) {
                            maxEp = canonEp;
                        }
                    }
                    if (maxEp <= rec->roSubSyncedEpoch &&
                        rec->roSubAliasFirstPage >= 0x10000ull &&
                        rec->roSubAliasLastPage >= rec->roSubAliasFirstPage) {
                        const UINT64 aliasEp = radix.RangeMaxEpoch(
                            rec->roSubAliasFirstPage,
                            (rec->roSubAliasLastPage - rec->roSubAliasFirstPage) + kTitlePageBytes);
                        if (aliasEp > maxEp) {
                            maxEp = aliasEp;
                        }
                    }
                    if (maxEp <= rec->roSubSyncedEpoch) {
                        g_stats.roGuardCleanSkips.fetch_add(
                            static_cast<UINT64>(reqLastBlk - reqFirstBlk + 1u),
                            std::memory_order_relaxed);
                        result.status = UmaBufferRefreshStatus::UpToDate;
                        return result;
                    }
                }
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
    bool anyRoReadFailed = false;
    bool anyRoUnarmedInLoop = false;
    size_t roLoopFirstBlk = 0u;
    size_t roLoopLastBlk = 0u;

    const auto scanInitial4kPage = [&](size_t p, bool& ioReadFailed, size_t* outSkipReservePages = nullptr) noexcept {
        if (outSkipReservePages) {
            *outSkipReservePages = 0u;
        }
        ++totalPagesInspected;
        const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
        if (respectGpuWritten &&
            ClassifyPageGpuWritten(pageOff, pageLen, gpuWhole, tls.gpuWrittenRanges) == PageGpuCoverage::Full) {
            ++gpuSkippedPages;
            return;
        }
        if (!ReadTitleUmaRange(rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
            // In partially committed MEM_WRITE_WATCH arenas, uncommitted MEM_RESERVE holes
            // are demand-zero and will be flagged automatically by GetWriteWatch once committed
            // and written by CPU; skip the entire reserved span without failing the scan.
            if (rec->domain == SyncDomain::XmemWriteWatch &&
                rec->cpuBaseAddr >= 0x10000ull &&
                pageOff <= UINT64_MAX - rec->cpuBaseAddr) {
                const UINT64 pageCpu = rec->cpuBaseAddr + pageOff;
                MEMORY_BASIC_INFORMATION mbi{};
                if (::VirtualQuery(
                        reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(pageCpu)),
                        &mbi, sizeof(mbi)) == sizeof(mbi) &&
                    mbi.State == MEM_RESERVE) {
                    g_stats.zeroPageSkips.fetch_add(1ull, std::memory_order_relaxed);
                    if (outSkipReservePages && mbi.RegionSize > 0u) {
                        const UINT64 regBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
                        if (regBase <= pageCpu && mbi.RegionSize <= UINT64_MAX - regBase) {
                            const UINT64 regEnd = regBase + static_cast<UINT64>(mbi.RegionSize);
                            if (regEnd > pageCpu) {
                                const UINT64 remPages = (regEnd - pageCpu) >> kSmallPageShift;
                                if (remPages > 1ull) {
                                    *outSkipReservePages = static_cast<size_t>(remPages - 1ull);
                                }
                            }
                        }
                    }
                    return;
                }
            }
            ioReadFailed = true;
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

    const auto uploadDirty4kPage = [&](size_t p, bool clearGpuWritten, bool& ioReadFailed) noexcept -> bool {
        ++totalPagesInspected;
        const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
        if (!ReadTitleUmaRange(rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
            ioReadFailed = true;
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
    UINT64 fallbackWwTicks = 0ull;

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
                uint64_t singleWwSyscalls = 0ull;
                bool singleDrainOk = true;
                effectiveDrainEpoch = GetWriteWatchJournal().DrainXmemRangesToRadix(
                    std::span<const pc_compat::ScarlettWriteWatchJournal::XmemPageRange>(&singleSpan, 1u),
                    &singleWwSyscalls, nullptr, &singleDrainOk);
                if (!singleDrainOk) {
                    // Backing MEM_PRIVATE WriteWatch region was freed/remapped: reclassify next pass.
                    rec->domain = SyncDomain::Unclassified;
                    rec->xmemVadBase = 0ull;
                }
                if (effectiveDrainEpoch == 0ull) {
                    effectiveDrainEpoch = radix.CurrentEpoch();
                }
                if (profEnabled) {
                    fallbackWwTicks = UmaQpcNow() - wwStart;
                    g_stats.profRangeWwTicks.fetch_add(fallbackWwTicks, std::memory_order_relaxed);
                    g_stats.profWwCalls.fetch_add(1ull, std::memory_order_relaxed);
                    g_stats.profWwSyscalls.fetch_add(singleWwSyscalls, std::memory_order_relaxed);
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
                bool anyReadFailed = false;
                for (size_t p : dirtyPages) {
                    if (uploadDirty4kPage(p, /*clearGpuWritten=*/true, anyReadFailed)) {
                        ++uploadedDirty;
                    }
                }
                if (uploadedDirty != 0ull) {
                    g_stats.writeWatchDirty.fetch_add(uploadedDirty, std::memory_order_relaxed);
                }
                if (!anyReadFailed) {
                    targetSyncedEpoch = (std::max)(rec->syncedEpoch, observedDirtyMax);
                    advanceWholeEpoch = true;
                }
            } else {
                // Initial upload (or forceRescan): sample radix max BEFORE reading CPU bytes.
                const UINT64 initMaxEp = QueryRangeRadixMax(
                    radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                bool anyReadFailed = false;
                for (size_t p = 0u; p < totalPages4k; ++p) {
                    size_t skipReserve = 0u;
                    scanInitial4kPage(p, anyReadFailed, &skipReserve);
                    if (skipReserve > 0u) {
                        p += (std::min)(skipReserve, totalPages4k - 1u - p);
                    }
                }
                if (!anyReadFailed) {
                    targetSyncedEpoch = (std::max)(initMaxEp, 1ull);
                    advanceWholeEpoch = true;
                }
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

            // Snapshot a linearizable quiescent radix epoch BEFORE walking blocks so
            // clean siblings can safely catch up to quiescentPreEp and restore the O(1)
            // shared-lock fast path on the very next submit (eliminating O(N_blocks) loops
            // whenever one block of a >4 MiB ring buffer is dirtied).
            uint64_t quiescentPreEp = 0ull;
            const bool haveQuiescentEp = !ctx.forceRescan && radix.TrySnapshotQuiescentEpoch(quiescentPreEp);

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
                    bool blkReadFailed = false;
                    for (size_t p = pFirst; p <= pLast; ++p) {
                        size_t skipReserve = 0u;
                        scanInitial4kPage(p, blkReadFailed, &skipReserve);
                        if (skipReserve > 0u) {
                            p += (std::min)(skipReserve, pLast - p);
                        }
                    }
                    if (!blkReadFailed) {
                        const UINT64 targetEp = (std::max)(
                            initBlkEp,
                            (std::max)(haveQuiescentEp ? static_cast<UINT64>(quiescentPreEp) : 0ull, 1ull));
                        try { pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, targetEp}); } catch (...) {}
                    }
                } else {
                    const UINT64 maxEp = QueryRangeRadixMax(
                        radix, rec->titleBaseAddr, rec->cpuBaseAddr, blkOff, blkLen);
                    if (maxEp <= blkEp) {
                        if (haveQuiescentEp && quiescentPreEp > blkEp) {
                            rec->blockSyncedEpoch[b] = quiescentPreEp;
                        }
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
                    bool blkReadFailed = false;
                    for (size_t p : dirtyPages) {
                        if (uploadDirty4kPage(p, /*clearGpuWritten=*/true, blkReadFailed)) {
                            ++uploadedDirty;
                        }
                    }
                    if (!blkReadFailed) {
                        const UINT64 targetEp = (std::max)(
                            blkEp,
                            (std::max)(observedBlkMax, haveQuiescentEp ? static_cast<UINT64>(quiescentPreEp) : 0ull));
                        try { pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, targetEp}); } catch (...) {}
                    }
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
            bool anyReadFailed = false;
            for (size_t p = 0u; p < totalPages4k; ++p) {
                scanInitial4kPage(p, anyReadFailed);
            }
            if (!anyReadFailed) {
                targetNativeWwEpoch = obsEpoch;
                targetSyncedEpoch = (std::max)(radix.CurrentEpoch(), 1ull);
                advanceWholeEpoch = true;
            }
        } else {
            const auto st = rec->nativeWwJournal->QueryDirtySubPagesDetailed(
                reinterpret_cast<const void*>(static_cast<uintptr_t>(rec->cpuBaseAddr)),
                static_cast<size_t>(rec->effectiveSpan),
                rec->nativeWwEpoch,
                tls.nativeWwDirty,
                obsEpoch);
            if (st == pc_compat::ScarlettWriteWatchJournal::QueryStatus::Ok) {
                if (tls.nativeWwDirty.empty()) {
                    rec->nativeWwEpoch = obsEpoch;
                    g_stats.writeWatchSkips.fetch_add(reqPage4kCount, std::memory_order_relaxed);
                    result.status = UmaBufferRefreshStatus::UpToDate;
                    return result;
                }
                UINT64 uploadedDirty = 0ull;
                bool anyReadFailed = false;
                for (const auto& dr : tls.nativeWwDirty) {
                    if (dr.sizeBytes == 0u || dr.offsetBytes >= rec->effectiveSpan) {
                        continue;
                    }
                    const UINT64 dEnd = (std::min)(rec->effectiveSpan, dr.offsetBytes + dr.sizeBytes);
                    const size_t pFirst = static_cast<size_t>(dr.offsetBytes >> kSmallPageShift);
                    const size_t pLast = static_cast<size_t>((dEnd - 1ull) >> kSmallPageShift);
                    for (size_t p = pFirst; p <= pLast; ++p) {
                        if (uploadDirty4kPage(p, /*clearGpuWritten=*/true, anyReadFailed)) {
                            ++uploadedDirty;
                        }
                    }
                }
                if (!anyReadFailed) {
                    targetNativeWwEpoch = obsEpoch;
                }
                if (uploadedDirty != 0ull) {
                    g_stats.writeWatchDirty.fetch_add(uploadedDirty, std::memory_order_relaxed);
                }
            } else {
                // Fallback to full scan if native WW unexpectedly failed.
                const size_t totalPages4k =
                    static_cast<size_t>((rec->effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
                bool anyReadFailed = false;
                for (size_t p = 0u; p < totalPages4k; ++p) {
                    scanInitial4kPage(p, anyReadFailed);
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
        rec->roSubSummaryValid = false;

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
        roLoopFirstBlk = firstBlk;
        roLoopLastBlk = lastBlk;

        // Pre-query radix max once across the entire referenced span for non-streaming
        // buffers so clean blocks skip per-block radix tree traversals (even for partially
        // committed pools where rec->cpuBaseAddr == 0ull).
        bool haveSpanRadixMax = false;
        bool haveSpanTitleRadixMax = false;
        UINT64 spanRadixMax = 0ull;
        if (!isStreaming && firstBlk <= lastBlk) {
            const UINT64 spanStartPage = rec->roBasePage + (static_cast<UINT64>(firstBlk) << kLargePageShift);
            const UINT64 spanEndPage = rec->roBasePage + (static_cast<UINT64>(lastBlk + 1u) << kLargePageShift);
            if (rec->cpuBaseAddr >= 0x10000ull) {
                const UINT64 spanBufBegin = (spanStartPage > rec->titleBaseAddr)
                    ? (spanStartPage - rec->titleBaseAddr) : 0ull;
                const UINT64 spanBufEnd = (spanEndPage > rec->titleBaseAddr)
                    ? (std::min)(rec->effectiveSpan, spanEndPage - rec->titleBaseAddr) : 0ull;
                if (spanBufEnd > spanBufBegin) {
                    spanRadixMax = QueryRangeRadixMax(
                        radix, rec->titleBaseAddr, rec->cpuBaseAddr, spanBufBegin, spanBufEnd - spanBufBegin);
                    haveSpanRadixMax = true;
                }
            } else if (spanEndPage > spanStartPage && spanStartPage >= 0x10000ull) {
                spanRadixMax = radix.RangeMaxEpoch(spanStartPage, spanEndPage - spanStartPage);
                haveSpanTitleRadixMax = true;
            }
        }

        // Batched contiguous VirtualProtect(PAGE_READONLY) scratch: up to 128 pages (8 MiB)
        // armed per single syscall so large static/GPU-written buffers never starve RO-arming.
        constexpr size_t kRoBatchMax = pc_compat::ScarlettReadOnlyPageGuard::kMaxBatchArmPages;
        size_t batchArmedBegin = 0u;
        size_t batchArmedEnd = 0u;
        std::array<RoBlockState, kRoBatchMax> batchArmedStates{};
        std::array<pc_compat::ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof, kRoBatchMax> batchProofs{};

        // Adaptive RO-guard stability policy on the submit-deferred production path:
        // - Any block that previously faulted or was disarmed by readback must survive
        //   exponentially increasing clean passes (2, 4, 8) before re-arming, balancing
        //   VirtualProtect avoidance on hot buffers against over-hashing cold-after-fault blocks.
        // - Small (<= 256 KiB) virgin CPU buffers require 1 clean pass.
        // - Large (> 256 KiB) virgin static & GPU-written buffers arm immediately in 8 MiB runs.
        const bool isGpuWholeProtected = (gpuWhole && respectGpuWritten && !ctx.forceRescan);
        const bool isDeferredSubmit = (ioRoArmBudget != nullptr || ctx.deferGpuCopyToPrologue);
        const auto requiredCleanStreakForBlock = [&](const RoBlockState& blk) noexcept -> uint8_t {
            if (!isDeferredSubmit) {
                return 0u;
            }
            if (blk.faultBackoff > 0u) {
                const uint32_t shift = (std::min<uint32_t>)(static_cast<uint32_t>(blk.faultBackoff - 1u), 2u);
                return static_cast<uint8_t>(2u << shift);
            }
            if (rec->roBlocks.size() <= 4u && !isGpuWholeProtected) {
                return 1u;
            }
            return 0u;
        };

        for (size_t b = firstBlk; b <= lastBlk; ++b) {
            const UINT64 titlePage = rec->roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
            auto& roBlk = rec->roBlocks[b];
            UINT64 canonPage = titlePage;
            UINT64 cpuAliasPage = 0ull;
            if (!isStreaming && roBlk.armed == 1u && roBlk.primaryPage >= 0x10000ull) {
                // Already-armed non-streaming block: reuse stored armed primary/peer pages
                // directly instead of calling TranslateScarlettUmaAlias (XMem query) per block.
                canonPage = titlePage;
                cpuAliasPage = roBlk.primaryPage;
            } else {
                ResolveBlockAliasPages(*rec, isStreaming, titlePage, canonPage, cpuAliasPage);
            }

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
            const bool spanDirectClean =
                (blkSynced > 0ull && spanRadixMax <= blkSynced) &&
                (haveSpanRadixMax ||
                 (haveSpanTitleRadixMax && !isStreaming && canonPage == titlePage &&
                  (cpuAliasPage == 0ull || cpuAliasPage == titlePage) &&
                  (roBlk.armed != 1u || roBlk.peerPage == 0ull)));
            UINT64 blkRadixMax = spanDirectClean
                ? spanRadixMax
                : QueryBlockRadixMax(radix, titlePage, canonPage, cpuAliasPage);
            if (!spanDirectClean && !isStreaming && roBlk.armed == 1u &&
                roBlk.peerPage >= 0x10000ull && roBlk.peerPage != titlePage &&
                roBlk.peerPage != canonPage && roBlk.peerPage != cpuAliasPage) {
                const UINT64 peerEp = radix.RangeMaxEpoch(roBlk.peerPage, kTitlePageBytes);
                if (peerEp > blkRadixMax) {
                    blkRadixMax = peerEp;
                }
            }

            // GpuOnly 0-cost skip (woken up ONLY by DirectStorage MarkDirectStorageDirtyRange).
            if (isStreaming) {
                const auto streamInfo = pc_compat::QueryStreamingPageInfo(titlePage);
                if (streamInfo.kind == pc_compat::StreamingPageKind::Unmapped) {
                    roBlk.armed = 0u;
                    anyRoUnarmedInLoop = true;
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
                    // upload and advance block epoch only if all 4 KiB page reads succeeded.
                    const size_t pFirst = static_cast<size_t>(blkBufBegin >> kSmallPageShift);
                    const size_t pLast = static_cast<size_t>((blkBufEnd - 1ull) >> kSmallPageShift);
                    bool gpuOnlyReadFailed = false;
                    for (size_t p = pFirst; p <= pLast; ++p) {
                        if (blkSynced == 0ull) {
                            scanInitial4kPage(p, gpuOnlyReadFailed);
                        } else {
                            static_cast<void>(uploadDirty4kPage(p, /*clearGpuWritten=*/true, gpuOnlyReadFailed));
                        }
                    }
                    if (!gpuOnlyReadFailed) {
                        try {
                            pendingBlocksToAdvance.push_back(
                                PendingBlockEpochCommit{b, (std::max)(blkRadixMax, 1ull)});
                        } catch (...) {
                        }
                    } else {
                        anyRoReadFailed = true;
                    }
                    continue;
                }
            }

            bool armedBeforeRead = false;
            bool wasAlreadyArmedBeforeBlock = false;
            bool roFaultedThisBlock = false;
            RoBlockState candidateRo{};
            if (roBlk.armed == 1u && !ctx.forceRescan) {
                const bool needsXmemReval =
                    (roBlk.physicalId != 0ull && curXmemGen != 0ull &&
                     roBlk.observedGlobalMapGen < curXmemGen);
                const bool batchableAlias =
                    (roBlk.aliasCount == 1u && roBlk.peerPage == 0ull) ||
                    (roBlk.aliasCount == 2u && roBlk.peerPage >= 0x10000ull);
                if (needsXmemReval && batchableAlias && roBlk.aliasSetHash != 0ull) {
                    const UINT64 revalStart = profEnabled ? UmaQpcNow() : 0ull;
                    static_cast<void>(RevalidateRoBlocksBatch(
                        rec->roBlocks, b, (std::min)(lastBlk + 1u, b + kRoBatchMax),
                        roGuard, curXmemGen, /*stopOnNonClean=*/false));
                    if (profEnabled) {
                        g_stats.profRoRevalTicks.fetch_add(UmaQpcNow() - revalStart, std::memory_order_relaxed);
                    }
                }
                const bool stillNeedsReval =
                    (roBlk.physicalId != 0ull && curXmemGen != 0ull &&
                     roBlk.observedGlobalMapGen < curXmemGen);
                const UINT64 singleRevalStart = (profEnabled && stillNeedsReval) ? UmaQpcNow() : 0ull;
                const bool roClean = IsRoBlockStillClean(roBlk, roGuard, curXmemGen);
                if (profEnabled && stillNeedsReval) {
                    g_stats.profRoRevalTicks.fetch_add(UmaQpcNow() - singleRevalStart, std::memory_order_relaxed);
                }
                const bool radixClean = (blkSynced > 0ull && blkRadixMax <= blkSynced);
                if (roClean && radixClean) {
                    g_stats.roGuardCleanSkips.fetch_add(1ull, std::memory_order_relaxed);
                    continue;
                }
                if (roClean) {
                    // Page is still PAGE_READONLY; keep guard armed without redundant VirtualProtect
                    // and re-verify sub-page hashes + advance block epoch cleanly.
                    armedBeforeRead = true;
                    wasAlreadyArmedBeforeBlock = true;
                    candidateRo = roBlk;
                } else {
                    // Only a real CPU write VEH fault since this block was armed proves
                    // CPU wrote to this 64 KiB page. Sibling readback DisarmRange() or
                    // XMem remaps must NEVER spoof a CPU reclaim event over GPU-written
                    // buffers (e.g. indirect-arg / count / hair VB buffers) sharing the page.
                    const auto primarySt = (roBlk.primaryPage >= 0x10000ull)
                        ? roGuard.QueryPageState(roBlk.primaryPage)
                        : pc_compat::ScarlettReadOnlyPageGuard::PageGuardState{};
                    const auto peerSt = (roBlk.peerPage >= 0x10000ull)
                        ? roGuard.QueryPageState(roBlk.peerPage)
                        : pc_compat::ScarlettReadOnlyPageGuard::PageGuardState{};
                    roFaultedThisBlock =
                        (primarySt.lastVehFaultEpoch > roBlk.roEpoch) ||
                        (peerSt.lastVehFaultEpoch > roBlk.roEpoch);
                    roBlk.armed = 0u;
                    roBlk.cleanHashStreak = 0u;
                    if (roBlk.faultBackoff < 8u) {
                        ++roBlk.faultBackoff;
                    }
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
            const uint8_t reqStreak = requiredCleanStreakForBlock(roBlk);
            const bool roStabilityReady = (roBlk.cleanHashStreak >= reqStreak);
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

                    const auto headPgState = roGuard.QueryPageState(armPage);
                    const bool headCanTryArm =
                        !headPgState.faultCooldownActive &&
                        (!headPgState.backedOff || headPgState.backoffCooldownElapsed);
                    if (!headCanTryArm) {
                        roBlk.cleanHashStreak = 0u;
                    } else {
                        const UINT64 armStartTicks = profEnabled ? UmaQpcNow() : 0ull;
                        bool batchHandled = false;
                        if (!isStreaming && b < lastBlk) {
                            const size_t maxLookahead = (std::min)(lastBlk - b + 1u, kRoBatchMax);
                            size_t contigRun = 1u;
                            for (size_t k = 1u; k < maxLookahead; ++k) {
                                const auto& nextBlk = rec->roBlocks[b + k];
                                if (nextBlk.armed != 0u ||
                                    nextBlk.cleanHashStreak < requiredCleanStreakForBlock(nextBlk)) {
                                    break;
                                }
                                const UINT64 nextTitle = rec->roBasePage + (static_cast<UINT64>(b + k) << kLargePageShift);
                                UINT64 nextCanon = nextTitle;
                                UINT64 nextAliasPage = 0ull;
                                ResolveBlockAliasPages(*rec, false, nextTitle, nextCanon, nextAliasPage);
                                const UINT64 nextArmPage = (nextAliasPage >= 0x10000ull) ? nextAliasPage : nextTitle;
                                if (nextArmPage != armPage + (static_cast<UINT64>(k) << kLargePageShift)) {
                                    break;
                                }
                                ++contigRun;
                            }
                            if (contigRun >= 2u) {
                                uint64_t batchEpoch = 0ull;
                                bool sawPrivateMem = false;
                                size_t skipUnarmablePages = 0u;
                                size_t armedRun = roGuard.TryArmContiguousXmemSingleAliasRun(
                                    armPage, contigRun,
                                    std::span<pc_compat::ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof>(
                                        batchProofs.data(), contigRun),
                                    batchEpoch, &sawPrivateMem, &skipUnarmablePages);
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
                                            st.faultBackoff = rec->roBlocks[b + k].faultBackoff;
                                        }
                                        batchArmedStates[k] = st;
                                    }
                                    if (batchArmedStates[0].armed == 1u) {
                                        armedBeforeRead = true;
                                        candidateRo = batchArmedStates[0];
                                    }
                                    batchHandled = true;
                                } else if (skipUnarmablePages > 0u) {
                                    // Contiguous uncommitted SEC_RESERVE / >2-alias / non-writable run:
                                    // back off all skipped blocks in O(1) without repeating single-page
                                    // VirtualQuery + XMem lock probes on every block of every submit.
                                    if (ioRoArmBudget && *ioRoArmBudget > 0u) {
                                        --(*ioRoArmBudget);
                                    }
                                    g_stats.profRoArmFails.fetch_add(1ull, std::memory_order_relaxed);
                                    const size_t skipCount = (std::min)(skipUnarmablePages, lastBlk - b + 1u);
                                    for (size_t k = 0u; k < skipCount; ++k) {
                                        auto& sb = rec->roBlocks[b + k];
                                        sb.cleanHashStreak = 0u;
                                        if (sb.faultBackoff < 5u) {
                                            ++sb.faultBackoff;
                                        }
                                    }
                                    batchHandled = true;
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
                                            st.faultBackoff = rec->roBlocks[b + k].faultBackoff;
                                            batchArmedStates[k] = st;
                                        }
                                        armedBeforeRead = true;
                                        candidateRo = batchArmedStates[0];
                                        batchHandled = true;
                                    }
                                }
                            }
                        }

                        if (!batchHandled) {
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
                                candidateRo.faultBackoff = roBlk.faultBackoff;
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
                                    candidateRo.faultBackoff = roBlk.faultBackoff;
                                    g_stats.profRoArmCalls.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                            if (!armedBeforeRead) {
                                g_stats.profRoArmFails.fetch_add(1ull, std::memory_order_relaxed);
                                roBlk.cleanHashStreak = 0u;
                                if (roBlk.faultBackoff < 5u) {
                                    ++roBlk.faultBackoff;
                                }
                            }
                        }
                        if (profEnabled) {
                            g_stats.profRoArmTicks.fetch_add(UmaQpcNow() - armStartTicks, std::memory_order_relaxed);
                        }
                    }
                }
            }

            // Sample post-arm radix watermark BEFORE reading bytes so any subsequent
            // DirectStorage write receives a strictly newer epoch.
            const UINT64 postArmRadixEpoch = (std::max)(
                (spanDirectClean && !armedBeforeRead)
                    ? spanRadixMax
                    : QueryBlockRadixMax(radix, titlePage, canonPage, cpuAliasPage),
                1ull);

            // Whole-buffer GPU-written fast skip with ZERO CPU reads & ZERO CPU hashes:
            // GPU owns all bytes of this block and no CPU VEH fault / DirectStorage write
            // occurred. Commit newly armed RO-guard (if armed above) so future CPU writes
            // still fault VEH and reclaim cleanly.
            if (skipGpuWholeReadHash) {
                const UINT64 blkPages4k =
                    ((blkBufEnd - 1ull) >> kSmallPageShift) - (blkBufBegin >> kSmallPageShift) + 1ull;
                totalPagesInspected += blkPages4k;
                gpuSkippedPages += blkPages4k;
                // Before arming RO-guard for the first time on <= 4 MiB GPU-written buffers
                // (indirect args, count buffers, hair VBs, frame scratch), seed baseline CPU
                // sub-page hashes WITHOUT uploading so a subsequent real CPU VEH write on a
                // sibling buffer sharing the same 64 KiB page never mistakes pre-existing
                // non-zero CPU template bytes for a CPU reclaim write.
                if (armedBeforeRead && !wasAlreadyArmedBeforeBlock &&
                    rec->effectiveSpan <= kWholeBufferSyncCapBytes &&
                    EnsureSubPageHashesAllocated(*rec)) {
                    const size_t seedFirst = static_cast<size_t>(blkBufBegin >> kSmallPageShift);
                    const size_t seedLast = static_cast<size_t>((blkBufEnd - 1ull) >> kSmallPageShift);
                    bool anyMissingSeed = false;
                    for (size_t p = seedFirst; p <= seedLast; ++p) {
                        if (!rec->HasSubPageHash(p)) {
                            anyMissingSeed = true;
                            break;
                        }
                    }
                    if (anyMissingSeed) {
                        const UINT64 seedStartOff = static_cast<UINT64>(seedFirst) << kSmallPageShift;
                        const UINT64 seedEndOff = (std::min)(
                            rec->effectiveSpan, static_cast<UINT64>(seedLast + 1u) << kSmallPageShift);
                        pc_compat::uma_upload::UmaRangeProbeResult seedProbe{};
                        if (seedEndOff > seedStartOff &&
                            (seedEndOff - seedStartOff) <= kTitlePageBytes &&
                            seedStartOff <= UINT64_MAX - rec->titleBaseAddr) {
                            seedProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                                rec->titleBaseAddr + seedStartOff,
                                static_cast<size_t>(seedEndOff - seedStartOff));
                        }
                        for (size_t p = seedFirst; p <= seedLast; ++p) {
                            if (rec->HasSubPageHash(p)) {
                                continue;
                            }
                            const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
                            const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
                            UINT64 seedHash = 0ull;
                            bool seedNonZero = false;
                            bool seeded = false;
                            if (seedProbe.readable && seedProbe.cpuVa >= 0x10000ull) {
                                seeded = HashAndProbeCpuUmaRangeGuarded(
                                    seedProbe.cpuVa + (pageOff - seedStartOff),
                                    static_cast<size_t>(pageLen), seedHash, seedNonZero);
                            }
                            if (!seeded &&
                                ReadTitleUmaRange(
                                    rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(),
                                    static_cast<size_t>(pageLen))) {
                                seedHash = HashAndProbePage(
                                    tls.pageReadBuf.data(), static_cast<size_t>(pageLen), seedNonZero);
                                seeded = true;
                            }
                            if (seeded) {
                                try {
                                    pendingSubHashes.push_back(PendingSubHashCommit{p, seedHash});
                                } catch (...) {
                                }
                            }
                        }
                    }
                }
                if (armedBeforeRead &&
                    roGuard.IsPageStillClean(candidateRo.primaryPage, candidateRo.pfnSlot, candidateRo.roEpoch) &&
                    (candidateRo.peerPage == 0ull ||
                     roGuard.IsPageStillClean(candidateRo.peerPage, candidateRo.pfnSlot, candidateRo.roEpoch))) {
                    try {
                        pendingRoBlocks.push_back(PendingRoCommit{b, candidateRo, postArmRadixEpoch});
                    } catch (...) {
                    }
                } else {
                    anyRoUnarmedInLoop = true;
                    try {
                        pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, postArmRadixEpoch});
                    } catch (...) {
                    }
                    if (!armedBeforeRead && roBlk.faultBackoff > 0u && roBlk.cleanHashStreak < 32u) {
                        ++roBlk.cleanHashStreak;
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
            bool blockReadFailed = false;
            size_t blockPagesHashed = 0u;
            const bool isRealVehRoFault = roFaultedThisBlock;
            // Single 64 KiB block probe instead of up to 16 per-4 KiB XMem/VirtualQuery
            // probes, paired with zero-copy direct streaming CRC32C on already-hashed
            // pages (copying into tls.pageReadBuf ONLY when a page's hash actually changed).
            const UINT64 scanSpanStartOff = static_cast<UINT64>(pFirst) << kSmallPageShift;
            const UINT64 scanSpanEndOff = (std::min)(
                rec->effectiveSpan, static_cast<UINT64>(pLast + 1u) << kSmallPageShift);
            pc_compat::uma_upload::UmaRangeProbeResult blockProbe{};
            if (scanSpanEndOff > scanSpanStartOff &&
                (scanSpanEndOff - scanSpanStartOff) <= kTitlePageBytes &&
                scanSpanStartOff <= UINT64_MAX - rec->titleBaseAddr) {
                blockProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                    rec->titleBaseAddr + scanSpanStartOff,
                    static_cast<size_t>(scanSpanEndOff - scanSpanStartOff));
            }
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
                // must NEVER be overwritten with stale CPU bytes. When first arming RO-guard
                // on <= 4 MiB buffers, record its baseline CPU hash once without uploading.
                if (gpuCov == PageGpuCoverage::Full && !pageHasCpuReclaimEvent && !ctx.forceRescan) {
                    if (armedBeforeRead && !wasAlreadyArmedBeforeBlock &&
                        rec->effectiveSpan <= kWholeBufferSyncCapBytes && !rec->HasSubPageHash(p)) {
                        UINT64 seedHash = 0ull;
                        bool seedNonZero = false;
                        bool seeded = false;
                        if (blockProbe.readable && blockProbe.cpuVa >= 0x10000ull) {
                            seeded = HashAndProbeCpuUmaRangeGuarded(
                                blockProbe.cpuVa + (pageOff - scanSpanStartOff),
                                static_cast<size_t>(pageLen), seedHash, seedNonZero);
                        }
                        if (!seeded &&
                            ReadTitleUmaRange(
                                rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(),
                                static_cast<size_t>(pageLen))) {
                            seedHash = HashAndProbePage(
                                tls.pageReadBuf.data(), static_cast<size_t>(pageLen), seedNonZero);
                            seeded = true;
                        }
                        if (seeded) {
                            try {
                                pendingSubHashes.push_back(PendingSubHashCommit{p, seedHash});
                            } catch (...) {
                            }
                        }
                    }
                    ++gpuSkippedPages;
                    continue;
                }
                const bool hadHash = rec->HasSubPageHash(p);
                const bool overlapsGpu = (gpuCov != PageGpuCoverage::None);
                // Explicit per-4K DirectStorage / readback write over a GPU-written page
                // must upload even if CPU RAM happens to match an older baseline hash.
                const bool explicitDirectStorageOverGpu = overlapsGpu && pageRadixDirty && !isRealVehRoFault;
                bool hasNonZero = false;
                UINT64 h = 0ull;
                bool readAndHashed = false;
                if (blockProbe.readable && blockProbe.cpuVa >= 0x10000ull) {
                    const UINT64 pageCpuVa = blockProbe.cpuVa + (pageOff - scanSpanStartOff);
                    if (hadHash && !ctx.forceRescan && !explicitDirectStorageOverGpu) {
                        if (HashAndProbeCpuUmaRangeGuarded(
                                pageCpuVa, static_cast<size_t>(pageLen), h, hasNonZero)) {
                            if (rec->subPageHashes[p] == h) {
                                ++blockPagesHashed;
                                if (isStreaming) {
                                    g_stats.hashFullStreamPages.fetch_add(1ull, std::memory_order_relaxed);
                                } else {
                                    g_stats.hashHotSubPages.fetch_add(1ull, std::memory_order_relaxed);
                                    g_stats.hashFullNonStreamPages.fetch_add(1ull, std::memory_order_relaxed);
                                }
                                g_stats.hashSkips.fetch_add(1ull, std::memory_order_relaxed);
                                continue;
                            }
                            // Hash changed: snapshot exact bytes into tls.pageReadBuf and hash
                            // the staged snapshot so pendingSubHashes always matches uploaded bytes.
                            if (CopyCpuUmaRangeGuarded(
                                    pageCpuVa, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
                                h = HashAndProbePage(
                                    tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero);
                                readAndHashed = true;
                            } else {
                                pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(
                                    rec->titleBaseAddr + pageOff);
                                if (pageCpuVa != rec->titleBaseAddr + pageOff) {
                                    pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(pageCpuVa);
                                }
                                blockProbe.readable = false;
                            }
                        } else {
                            pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(
                                rec->titleBaseAddr + pageOff);
                            if (pageCpuVa != rec->titleBaseAddr + pageOff) {
                                pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(pageCpuVa);
                            }
                            blockProbe.readable = false;
                        }
                    } else {
                        if (CopyCpuUmaRangeGuarded(
                                pageCpuVa, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
                            h = HashAndProbePage(
                                tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero);
                            readAndHashed = true;
                        } else {
                            pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(
                                rec->titleBaseAddr + pageOff);
                            if (pageCpuVa != rec->titleBaseAddr + pageOff) {
                                pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(pageCpuVa);
                            }
                            blockProbe.readable = false;
                        }
                    }
                }
                if (!readAndHashed) {
                    if (!ReadTitleUmaRange(
                            rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
                        blockReadFailed = true;
                        anyRoReadFailed = true;
                        continue;
                    }
                    h = HashAndProbePage(
                        tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero);
                }
                ++blockPagesHashed;
                if (isStreaming) {
                    g_stats.hashFullStreamPages.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    g_stats.hashHotSubPages.fetch_add(1ull, std::memory_order_relaxed);
                    g_stats.hashFullNonStreamPages.fetch_add(1ull, std::memory_order_relaxed);
                }
                if (hadHash && rec->subPageHashes[p] == h && !ctx.forceRescan && !explicitDirectStorageOverGpu) {
                    g_stats.hashSkips.fetch_add(1ull, std::memory_order_relaxed);
                    continue;
                }
                blockHadHashChange = true;
                try {
                    pendingSubHashes.push_back(PendingSubHashCommit{p, h});
                } catch (...) {
                }
                // Allow CPU zero-writes to overwrite a GPU-written virgin page ONLY on an
                // explicit per-4K DirectStorage radix dirty mark (not a coarse 64 KiB VEH fault,
                // which stamps all 16 4-KiB subpages of the faulted 64 KiB block).
                const bool allowVirginZeroReclaim = explicitDirectStorageOverGpu;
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

            // Never advance blockSyncedEpoch or commit RO-guard if any 4 KiB page read
            // in this block failed so transiently unreadable pages retry on next submit.
            if (blockReadFailed) {
                anyRoUnarmedInLoop = true;
                roBlk.armed = 0u;
                roBlk.cleanHashStreak = 0u;
                if (armedBeforeRead && !wasAlreadyArmedBeforeBlock && candidateRo.primaryPage >= 0x10000ull) {
                    roGuard.DisarmRange(candidateRo.primaryPage, kTitlePageBytes);
                }
            } else if (armedBeforeRead &&
                       roGuard.IsPageStillClean(candidateRo.primaryPage, candidateRo.pfnSlot, candidateRo.roEpoch) &&
                       (candidateRo.peerPage == 0ull ||
                        roGuard.IsPageStillClean(candidateRo.peerPage, candidateRo.pfnSlot, candidateRo.roEpoch))) {
                try {
                    pendingRoBlocks.push_back(PendingRoCommit{b, candidateRo, postArmRadixEpoch});
                } catch (...) {
                }
            } else {
                anyRoUnarmedInLoop = true;
                // Always advance blockSyncedEpoch to the pre-read radix watermark (even
                // when RO-guard did not arm) so future DirectStorage marks wake this block.
                try {
                    pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, postArmRadixEpoch});
                } catch (...) {
                }
                if (!armedBeforeRead) {
                    if (!blockHadHashChange && blockPagesHashed > 0u) {
                        if (roBlk.cleanHashStreak < 32u) {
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
        const UINT64 rawLoopTicks = UmaQpcNow() - loopStartTicks;
        const UINT64 netLoopTicks = (rawLoopTicks >= fallbackWwTicks) ? (rawLoopTicks - fallbackWwTicks) : 0ull;
        g_stats.profRangeLoopTicks.fetch_add(netLoopTicks, std::memory_order_relaxed);
        if (!ranRoDomain) {
            g_stats.profRangeLoopWwTicks.fetch_add(netLoopTicks, std::memory_order_relaxed);
        }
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
        // (up to 256 MiB / 4096 blocks whole-buffer, or clean sub-range [roLoopFirstBlk..roLoopLastBlk]
        // when the whole buffer is larger or has hot blocks outside this referenced span).
        constexpr size_t kMaxRoSummaryBlocks = 4096u;
        if (ranRoDomain && !ctx.forceRescan && !anyRoReadFailed && rec->radixLeavesPreAllocated &&
            !rec->roBlocks.empty() && rec->roBlocks.size() <= rec->blockSyncedEpoch.size()) {
            auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
            const bool isStreamDom = (rec->domain == SyncDomain::StreamingPool);

            struct BuiltSummary {
                bool ok = false;
                UINT64 minBlkEp = UINT64_MAX;
                UINT64 primFirst = 0ull;
                UINT64 primLast = 0ull;
                UINT64 peerFirst = 0ull;
                UINT64 peerLast = 0ull;
                UINT64 canonFirst = 0ull;
                UINT64 canonLast = 0ull;
                UINT64 aliasFirst = 0ull;
                UINT64 aliasLast = 0ull;
            };
            const auto buildSummaryForRange = [&](size_t sFirst, size_t sLast) noexcept -> BuiltSummary {
                BuiltSummary out{};
                if (sFirst > sLast || sLast >= rec->roBlocks.size() ||
                    (sLast - sFirst + 1u) > kMaxRoSummaryBlocks) {
                    return out;
                }
                // Fast pre-pass: reject immediately if any block is unarmed or unsynced
                // before invoking any XMem/RO checks.
                for (size_t b = sFirst; b <= sLast; ++b) {
                    const auto& blk = rec->roBlocks[b];
                    if (rec->blockSyncedEpoch[b] == 0ull || (blk.armed != 1u && blk.armed != 2u)) {
                        return out;
                    }
                }
                const bool summarySectionUnchanged =
                    !isStreamDom &&
                    rec->hasXmemSectionEpoch &&
                    IsXMemSectionRangeUnchangedFast(rec->xmemSectionEpoch);
                if (summarySectionUnchanged) {
                    for (size_t b = sFirst; b <= sLast; ++b) {
                        auto& blk = rec->roBlocks[b];
                        if (blk.armed == 1u && blk.physicalId != 0ull && blk.observedGlobalMapGen < curXmemGen) {
                            blk.observedGlobalMapGen = curXmemGen;
                        }
                    }
                }
                if (!RevalidateRoBlocksBatch(
                        rec->roBlocks, sFirst, sLast + 1u, roGuard, curXmemGen, /*stopOnNonClean=*/true)) {
                    return out;
                }
                UINT64 minBlkEp = UINT64_MAX;
                UINT64 minPrim = UINT64_MAX;
                UINT64 maxPrim = 0ull;
                UINT64 minPeer = UINT64_MAX;
                UINT64 maxPeer = 0ull;
                UINT64 minCanon = UINT64_MAX;
                UINT64 maxCanon = 0ull;
                UINT64 minAlias = UINT64_MAX;
                UINT64 maxAlias = 0ull;
                for (size_t b = sFirst; b <= sLast; ++b) {
                    const auto& blk = rec->roBlocks[b];
                    const UINT64 ep = rec->blockSyncedEpoch[b];
                    if (blk.armed == 1u) {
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
                    if (isStreamDom || rec->cpuBaseAddr == 0ull) {
                        const UINT64 titlePage = rec->roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
                        UINT64 canonPage = titlePage;
                        UINT64 aliasPage = 0ull;
                        if (!isStreamDom && blk.armed == 1u && blk.primaryPage >= 0x10000ull) {
                            aliasPage = blk.primaryPage;
                        } else {
                            ResolveBlockAliasPages(*rec, isStreamDom, titlePage, canonPage, aliasPage);
                        }
                        if (canonPage >= 0x10000ull && canonPage != titlePage) {
                            if (canonPage < minCanon) minCanon = canonPage;
                            if (canonPage > maxCanon) maxCanon = canonPage;
                        }
                        if (aliasPage >= 0x10000ull && aliasPage != titlePage && aliasPage != canonPage) {
                            if (aliasPage < minAlias) minAlias = aliasPage;
                            if (aliasPage > maxAlias) maxAlias = aliasPage;
                        }
                    }
                }
                constexpr UINT64 kMaxRoSummarySpanBytes = 256ull * 1024ull * 1024ull;
                const bool canonCompact =
                    (maxCanon == 0ull) || (maxCanon >= minCanon && (maxCanon - minCanon) <= kMaxRoSummarySpanBytes);
                const bool aliasCompact =
                    (maxAlias == 0ull) || (maxAlias >= minAlias && (maxAlias - minAlias) <= kMaxRoSummarySpanBytes);
                if (minBlkEp == UINT64_MAX || !canonCompact || !aliasCompact) {
                    return out;
                }
                const UINT64 sPrimFirst = (maxPrim != 0ull) ? minPrim : 0ull;
                const UINT64 sPrimLast = (maxPrim != 0ull) ? maxPrim : 0ull;
                const UINT64 sPeerFirst = (maxPeer != 0ull) ? minPeer : 0ull;
                const UINT64 sPeerLast = (maxPeer != 0ull) ? maxPeer : 0ull;
                if (sPrimFirst != 0ull &&
                    roGuard.HasFaultOverlapRangesSince(
                        preRoLoopFaultSeq, sPrimFirst, sPrimLast, sPeerFirst, sPeerLast)) {
                    return out;
                }
                out.ok = true;
                out.minBlkEp = minBlkEp;
                out.primFirst = sPrimFirst;
                out.primLast = sPrimLast;
                out.peerFirst = sPeerFirst;
                out.peerLast = sPeerLast;
                out.canonFirst = (maxCanon != 0ull) ? minCanon : 0ull;
                out.canonLast = (maxCanon != 0ull) ? maxCanon : 0ull;
                out.aliasFirst = (maxAlias != 0ull) ? minAlias : 0ull;
                out.aliasLast = (maxAlias != 0ull) ? maxAlias : 0ull;
                return out;
            };

            bool builtWhole = false;
            const bool wholeBlockedByLoop =
                anyRoUnarmedInLoop && roLoopFirstBlk == 0u && (roLoopLastBlk + 1u) == rec->roBlocks.size();
            if (!wholeBlockedByLoop && rec->roBlocks.size() <= kMaxRoSummaryBlocks) {
                const auto whole = buildSummaryForRange(0u, rec->roBlocks.size() - 1u);
                if (whole.ok) {
                    rec->roSummaryFaultSeq = preRoLoopFaultSeq;
                    rec->roSummarySyncedEpoch = whole.minBlkEp;
                    rec->roSummaryFirstPage = whole.primFirst;
                    rec->roSummaryLastPage = whole.primLast;
                    rec->roSummaryPeerFirstPage = whole.peerFirst;
                    rec->roSummaryPeerLastPage = whole.peerLast;
                    rec->roSummaryCanonFirstPage = whole.canonFirst;
                    rec->roSummaryCanonLastPage = whole.canonLast;
                    rec->roSummaryAliasFirstPage = whole.aliasFirst;
                    rec->roSummaryAliasLastPage = whole.aliasLast;
                    rec->roSummaryAllCleanArmed = true;
                    rec->roSubSummaryValid = false;
                    builtWhole = true;
                }
            }
            if (!builtWhole && !anyRoUnarmedInLoop && roLoopFirstBlk <= roLoopLastBlk &&
                ((roLoopLastBlk - roLoopFirstBlk + 1u) < rec->roBlocks.size() ||
                 rec->roBlocks.size() > kMaxRoSummaryBlocks)) {
                const auto sub = buildSummaryForRange(roLoopFirstBlk, roLoopLastBlk);
                if (sub.ok) {
                    rec->roSubFirstBlk = roLoopFirstBlk;
                    rec->roSubLastBlk = roLoopLastBlk;
                    rec->roSubFaultSeq = preRoLoopFaultSeq;
                    rec->roSubSyncedEpoch = sub.minBlkEp;
                    rec->roSubFirstPage = sub.primFirst;
                    rec->roSubLastPage = sub.primLast;
                    rec->roSubPeerFirstPage = sub.peerFirst;
                    rec->roSubPeerLastPage = sub.peerLast;
                    rec->roSubCanonFirstPage = sub.canonFirst;
                    rec->roSubCanonLastPage = sub.canonLast;
                    rec->roSubAliasFirstPage = sub.aliasFirst;
                    rec->roSubAliasLastPage = sub.aliasLast;
                    rec->roSubSummaryValid = true;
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
                device, rec, nativeBuffer, stagingRes.Get(), stagingOffset, tls.dirtySlices)) {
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
        if (!rec->alive.load(std::memory_order_acquire) ||
            rec->nativeBuffer != ref.nativeBuffer ||
            rec->domain != SyncDomain::XmemWriteWatch ||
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
        uint64_t batchWwSyscalls = 0ull;
        drainEpoch = GetWriteWatchJournal().DrainXmemRangesToRadix(
            tlXmemRanges, &batchWwSyscalls, nullptr, nullptr, tlXmemSpanOk);
        if (drainEpoch == 0ull) {
            drainEpoch = pc_compat::UmaPageEpochRadix::SharedInstance().CurrentEpoch();
        }
        if (profEnabled) {
            g_stats.profRangeWwTicks.fetch_add(UmaQpcNow() - wwStart, std::memory_order_relaxed);
            g_stats.profWwCalls.fetch_add(1ull, std::memory_order_relaxed);
            g_stats.profWwSyscalls.fetch_add(batchWwSyscalls, std::memory_order_relaxed);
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
