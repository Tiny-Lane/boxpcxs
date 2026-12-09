#include "xmem_internal.h"

#include <intrin.h>

#include <cstring>
#include <algorithm>
#include <functional>

namespace pc_compat::xmem {

bool MapContiguousRunLocked(
    XMemState& state,
    uintptr_t targetAddr,
    const PhysicalPageRecord& firstPage,
    ULONG_PTR runPages,
    const MapRequest* request,
    MapFailure& outFailure,
    bool commitOnMap,
    PlaceholderRegion* knownRegion,
    bool bumpMappingGen) noexcept {
    const auto& api = Api();
    if (runPages == 0 || firstPage.pageSize == 0 ||
        runPages > (std::numeric_limits<SIZE_T>::max)() / firstPage.pageSize) {
        outFailure = {"validate-run-size", ERROR_INVALID_PARAMETER};
        if (request) {
            TracePhysicalMapFailure(state, *request, targetAddr, &firstPage, outFailure);
        }
        SetLastError(outFailure.error);
        return false;
    }

    const SIZE_T slotSize = static_cast<SIZE_T>(runPages) * firstPage.pageSize;
    MapFailure earlier{};
    const auto fail = [&](const MapFailure& failure) {
        outFailure = failure;
        if (request) {
            TracePhysicalMapFailure(state, *request, targetAddr, &firstPage, failure, earlier);
        }
        SetLastError(failure.error);
        return false;
    };

    if (targetAddr == 0 || (targetAddr % api.allocationGranularity) != 0 ||
        targetAddr > (std::numeric_limits<uintptr_t>::max)() - slotSize) {
        return fail({"validate-alignment", ERROR_INVALID_ADDRESS});
    }

    const auto finalizeDemandCommitView = [&]() noexcept -> bool {
        if (!firstPage.section || !firstPage.section->demandCommit) {
            return false;
        }
        bool fullyCommitted =
            firstPage.section->AreSectionPagesCommitted(firstPage.sectionOffset, slotSize);
        if (!fullyCommitted && commitOnMap && (firstPage.win32Protect & 0xFFu) != PAGE_NOACCESS) {
            fullyCommitted = firstPage.section->CommitViewRange(
                targetAddr,
                slotSize,
                firstPage.sectionOffset,
                targetAddr,
                slotSize,
                firstPage.win32Protect);
        }
        if (!fullyCommitted) {
            return RegisterDemandCommitViewLocked(
                targetAddr,
                slotSize,
                firstPage.sectionOffset,
                firstPage.win32Protect,
                firstPage.section.get());
        }
        return false;
    };

    if (api.HasPlaceholderSupport()) {
        PlaceholderRegion* region = nullptr;
        if (knownRegion &&
            targetAddr >= knownRegion->baseAddr &&
            targetAddr + slotSize <= knownRegion->baseAddr + knownRegion->totalSize) {
            region = knownRegion;
        } else {
            region = FindEnclosingPlaceholderRegionLocked(state, targetAddr, slotSize);
        }
        if (region && region->usesPlaceholders) {
            if (IsXMemAuditEnabled() && runPages == 1 && IsInPoolA(targetAddr)) {
                const auto prevIt = state.activeMappings.find(targetAddr);
                if (prevIt != state.activeMappings.end()) {
                    const uint64_t oldPfn = static_cast<uint64_t>(prevIt->second.pfn);
                    uint64_t prevHead8 = 0ull;
                    const bool prevReadable =
                        !prevIt->second.section ||
                        prevIt->second.section->AreSectionPagesCommitted(
                            prevIt->second.sectionOffset, sizeof(prevHead8));
                    if (prevReadable && prevIt->second.viewSize >= sizeof(prevHead8)) {
                        std::memcpy(&prevHead8, reinterpret_cast<const void*>(targetAddr), sizeof(prevHead8));
                    }
                    const uint64_t cnt =
                        g_xmemPageAuditRing.overwriteMappedPoolACount.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                    RecordXMemAudit(
                        pc_compat::kXMemOpOverwriteMappedPoolA,
                        static_cast<uint64_t>(targetAddr),
                        static_cast<uint64_t>(firstPage.pfn),
                        oldPfn,
                        request ? static_cast<uint32_t>(request->index) : 0u,
                        request ? static_cast<uint32_t>(request->count) : 0u);
                    if (IsXMemTraceEnabled() && (cnt <= 32ull || (cnt & (cnt - 1ull)) == 0ull)) {
                        pc_compat::Trace(
                            "[pc_compat][xmem] OVERWRITE_MAPPED_POOLA #%llu va=0x%llX oldPfn=0x%llX newPfn=0x%llX oldHead8=0x%016llX idx=%llu/%llu rva=0x%llX",
                            static_cast<unsigned long long>(cnt),
                            static_cast<unsigned long long>(targetAddr),
                            static_cast<unsigned long long>(oldPfn),
                            static_cast<unsigned long long>(firstPage.pfn),
                            static_cast<unsigned long long>(prevHead8),
                            static_cast<unsigned long long>(request ? request->index : 0u),
                            static_cast<unsigned long long>(request ? request->count : 0u),
                            static_cast<unsigned long long>(CurrentAuditCallerRvas()));
                    }
                }
            }
            MapFailure failure{};
            std::map<uintptr_t, PlaceholderSegment>::iterator preparedSegIt = region->segments.end();
            if (!PreparePlaceholderSlotInRegionLocked(
                    state, *region, targetAddr, slotSize, failure, &preparedSegIt)) {
                return fail(failure);
            }

            void* mapped = api.mapViewOfFile3(
                firstPage.section->handle,
                GetCurrentProcess(),
                reinterpret_cast<void*>(targetAddr),
                firstPage.sectionOffset,
                slotSize,
                MEM_REPLACE_PLACEHOLDER,
                firstPage.win32Protect,
                nullptr,
                0);
            if (!mapped) {
                const MapFailure mapFailure{"MapViewOfFile3.managed", GetLastError()};
                // Re-coalesce if split failed to map.
                if (preparedSegIt != region->segments.end()) {
                    CoalesceAdjacentFreeSegmentsLocked(*region, preparedSegIt);
                }
                return fail(mapFailure);
            }

            if (preparedSegIt != region->segments.end()) {
                if (!preparedSegIt->second.isMapped) {
                    preparedSegIt->second.isMapped = true;
                    ++region->mappedSegmentCount;
                }
                preparedSegIt->second.pfn = firstPage.pfn;
            }

            const bool demandViewRegistered = finalizeDemandCommitView();
            auto& mapping = RecordActiveMappingLocked(state, ActiveMappingRecord{
                    targetAddr,
                    slotSize,
                    firstPage.pageSize,
                    runPages,
                    firstPage.pfn,
                    region->baseAddr,
                    true,
                    demandViewRegistered,
                    region->fastPoolSlot,
                    firstPage.section,
                    firstPage.sectionOffset,
                    firstPage.allocationCaller,
                    firstPage.originalFlags,
                    firstPage.win32Protect,
                });
            state.activeMappedPages.fetch_add(runPages, std::memory_order_relaxed);
            if (firstPage.section) {
                firstPage.section->BumpPageMapEpoch(firstPage.sectionOffset, slotSize);
            }
            // Publish lock-free mapped-page bits AFTER MapViewOfFile3 succeeds.
            if (IsCpuReadableProtect(firstPage.win32Protect)) {
                SetFastPoolMappedBitsLocked(region->baseAddr, targetAddr, slotSize, region->fastPoolSlot);
            }
            if (bumpMappingGen) {
                BumpMappingGeneration();
            }
            if (IsXMemAuditEnabled()) {
                const bool isScatter = (request && request->api && std::strcmp(request->api, "scatter") == 0);
                RecordXMemAudit(
                    isScatter ? pc_compat::kXMemOpMapScatter : pc_compat::kXMemOpMapPhysical,
                    static_cast<uint64_t>(targetAddr),
                    static_cast<uint64_t>(firstPage.pfn),
                    0ull,
                    static_cast<uint32_t>(runPages),
                    static_cast<uint32_t>(slotSize));
                if (runPages == 1 && IsInPoolA(targetAddr)) {
                    auto [pIt, inserted] = state.poolAPfnToVa.emplace(firstPage.pfn, targetAddr);
                    if (!inserted && pIt->second != targetAddr) {
                        const uintptr_t otherVa = pIt->second;
                        const uint64_t cnt =
                            g_xmemPageAuditRing.doubleAliasPoolACount.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                        RecordXMemAudit(
                            pc_compat::kXMemOpDoubleAliasPoolA,
                            static_cast<uint64_t>(targetAddr),
                            static_cast<uint64_t>(firstPage.pfn),
                            static_cast<uint64_t>(otherVa),
                            1u,
                            static_cast<uint32_t>(cnt));
                        if (IsXMemTraceEnabled() && (cnt <= 32ull || (cnt & (cnt - 1ull)) == 0ull)) {
                            pc_compat::Trace(
                                "[pc_compat][xmem] DOUBLE_ALIAS_POOLA #%llu pfn=0x%llX newVa=0x%llX existingVa=0x%llX",
                                static_cast<unsigned long long>(cnt),
                                static_cast<unsigned long long>(firstPage.pfn),
                                static_cast<unsigned long long>(targetAddr),
                                static_cast<unsigned long long>(otherVa));
                        }
                        pIt->second = targetAddr;
                    }
                }
            }
            if (request && IsXMemTraceEnabled()) {
                TracePhysicalMappingLocked(state, "map", mapping, request);
            }
            return true;
        }

        // External placeholder created directly by caller with VirtualAlloc2.
        ExternalPlaceholderSplitInfo splitInfo{};
        const ExternalPrepResult extPrep =
            PrepareExternalPlaceholderSlotLocked(state, targetAddr, slotSize, splitInfo, earlier);
        if (extPrep == ExternalPrepResult::Ready) {
            void* mapped = api.mapViewOfFile3(
                firstPage.section->handle,
                GetCurrentProcess(),
                reinterpret_cast<void*>(targetAddr),
                firstPage.sectionOffset,
                slotSize,
                MEM_REPLACE_PLACEHOLDER,
                firstPage.win32Protect,
                nullptr,
                0);
            if (mapped) {
                const bool demandViewRegistered = finalizeDemandCommitView();
                auto& mapping = RecordActiveMappingLocked(state, ActiveMappingRecord{
                        targetAddr,
                        slotSize,
                        firstPage.pageSize,
                        runPages,
                        firstPage.pfn,
                        0,
                        true,
                        demandViewRegistered,
                        -1,
                        firstPage.section,
                        firstPage.sectionOffset,
                        firstPage.allocationCaller,
                        firstPage.originalFlags,
                        firstPage.win32Protect,
                    });
                state.activeMappedPages.fetch_add(runPages, std::memory_order_relaxed);
                if (firstPage.section) {
                    firstPage.section->BumpPageMapEpoch(firstPage.sectionOffset, slotSize);
                }
                if (bumpMappingGen) {
                    BumpMappingGeneration();
                }
                if (request && IsXMemTraceEnabled()) {
                    TracePhysicalMappingLocked(state, "map", mapping, request);
                }
                return true;
            }
            const MapFailure mapFailure{"MapViewOfFile3.external", GetLastError()};
            if (splitInfo.splitPerformed) {
                VirtualFree(reinterpret_cast<void*>(splitInfo.origStart),
                            splitInfo.origSize,
                            MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
            }
            // Do not fall through to MapViewOfFileEx on a MEM_RESERVE placeholder:
            // MapViewOfFileEx always fails with ERROR_INVALID_ADDRESS and would clobber
            // the real MapViewOfFile3 error (e.g. ERROR_COMMITMENT_LIMIT).
            return fail(mapFailure);
        }
        if (extPrep == ExternalPrepResult::Failed) {
            return fail(earlier);
        }
    }

    // Safe fallback for systems without MapViewOfFile3 placeholder APIs:
    // unmap any existing view and map directly via MapViewOfFileEx at the requested address.
    DrainDeferredUnmapsRangeLocked(state, targetAddr, targetAddr + slotSize);
    MapFailure unmapFailure{};
    if (!UnmapRangeLocked(state, targetAddr, targetAddr + slotSize, unmapFailure, /*coalesceFreed=*/true, /*allowDefer=*/false)) {
        return fail(unmapFailure);
    }

    void* mapped = MapViewOfFileEx(
        firstPage.section->handle,
        FileMapAccessFromProtect(firstPage.win32Protect),
        static_cast<DWORD>(firstPage.sectionOffset >> 32u),
        static_cast<DWORD>(firstPage.sectionOffset & 0xFFFFFFFFu),
        slotSize,
        reinterpret_cast<void*>(targetAddr));
    if (!mapped) {
        return fail({"MapViewOfFileEx", GetLastError()});
    }

    const bool demandViewRegistered = finalizeDemandCommitView();
    auto& mapping = RecordActiveMappingLocked(state, ActiveMappingRecord{
            targetAddr,
            slotSize,
            firstPage.pageSize,
            runPages,
            firstPage.pfn,
            0,
            false,
            demandViewRegistered,
            -1,
            firstPage.section,
            firstPage.sectionOffset,
            firstPage.allocationCaller,
            firstPage.originalFlags,
            firstPage.win32Protect,
        });
    state.activeMappedPages.fetch_add(runPages, std::memory_order_relaxed);
    if (firstPage.section) {
        firstPage.section->BumpPageMapEpoch(firstPage.sectionOffset, slotSize);
    }
    if (bumpMappingGen) {
        BumpMappingGeneration();
    }
    if (request && IsXMemTraceEnabled()) {
        TracePhysicalMappingLocked(state, "map", mapping, request);
    }
    return true;
}

} // namespace pc_compat::xmem

using namespace pc_compat::xmem;

namespace {

uint32_t PinSectionInList(
    std::vector<std::shared_ptr<SectionBlock>>& pinnedSections,
    const std::shared_ptr<SectionBlock>& section) {
    const SectionBlock* raw = section.get();
    for (size_t i = 0u; i < pinnedSections.size(); ++i) {
        if (pinnedSections[i].get() == raw) {
            return static_cast<uint32_t>(i);
        }
    }
    pinnedSections.push_back(section);
    return static_cast<uint32_t>(pinnedSections.size() - 1u);
}

bool HasDuplicatePfns(const ULONG_PTR* pageArray, ULONG_PTR count) {
    if (count <= 1u) {
        return false;
    }
    bool strictlyAscending = true;
    for (ULONG_PTR i = 1u; i < count; ++i) {
        if (pageArray[i] <= pageArray[i - 1u]) {
            strictlyAscending = false;
            break;
        }
    }
    if (strictlyAscending) {
        return false;
    }
    if (count <= 32u) {
        for (ULONG_PTR i = 0u; i < count; ++i) {
            const ULONG_PTR v = pageArray[i];
            for (ULONG_PTR j = i + 1u; j < count; ++j) {
                if (pageArray[j] == v) {
                    return true;
                }
            }
        }
        return false;
    }
    std::vector<ULONG_PTR> sorted(pageArray, pageArray + count);
    std::sort(sorted.begin(), sorted.end());
    for (size_t i = 1u; i < sorted.size(); ++i) {
        if (sorted[i] == sorted[i - 1u]) {
            return true;
        }
    }
    return false;
}

// Collapse multiple internal BumpMappingGeneration() calls within one
// XMemMapPhysicalPages / XMemMapPhysicalPagesScatter call (under mappingLock
// exclusive) into a single release increment on scope exit.
struct ScopedBatchGenBump {
    uint64_t mappedRuns = 0ull;

    ScopedBatchGenBump() noexcept = default;

    void NoteMappedRun() noexcept {
        ++mappedRuns;
    }

    void Flush() noexcept {
        if (mappedRuns > 0ull) {
            BumpMappingGeneration();
            mappedRuns = 0ull;
        }
    }

    ~ScopedBatchGenBump() noexcept {
        Flush();
    }

    ScopedBatchGenBump(const ScopedBatchGenBump&) = delete;
    ScopedBatchGenBump& operator=(const ScopedBatchGenBump&) = delete;
};

// physicalLock serializes free transactions. A stable public-generation
// reader must not treat the old generation as proof while PFNs are changing.
struct ScopedPhysicalFreePublication {
    ScopedPhysicalFreePublication() noexcept {
        g_xmemPhysicalFreeSeq.fetch_add(1ull, std::memory_order_seq_cst);
    }
    ~ScopedPhysicalFreePublication() noexcept {
        BumpMappingGeneration();
        g_xmemPhysicalFreeSeq.fetch_add(1ull, std::memory_order_release);
    }
    ScopedPhysicalFreePublication(const ScopedPhysicalFreePublication&) = delete;
    ScopedPhysicalFreePublication& operator=(const ScopedPhysicalFreePublication&) = delete;
};

struct VaInterval {
    uintptr_t start = 0;
    uintptr_t end = 0;
};

void DrainMergedVaIntervalsUnlocked(
    XMemState& state,
    VaInterval* intervals,
    size_t count) noexcept {
    if (count == 0u) {
        return;
    }
    bool sorted = true;
    for (size_t i = 1u; i < count; ++i) {
        if (intervals[i].start < intervals[i - 1u].start) {
            sorted = false;
            break;
        }
    }
    if (!sorted) {
        std::sort(
            intervals,
            intervals + count,
            [](const VaInterval& a, const VaInterval& b) noexcept {
                return (a.start < b.start) || (a.start == b.start && a.end < b.end);
            });
    }

    uintptr_t runStart = intervals[0].start;
    uintptr_t runEnd = intervals[0].end;
    for (size_t i = 1u; i < count; ++i) {
        if (intervals[i].start <= runEnd) {
            if (intervals[i].end > runEnd) {
                runEnd = intervals[i].end;
            }
        } else {
            state.deferredUnmap.DrainRange(runStart, runEnd);
            runStart = intervals[i].start;
            runEnd = intervals[i].end;
        }
    }
    state.deferredUnmap.DrainRange(runStart, runEnd);
}

void DrainMergedVaIntervalsLocked(
    XMemState& state,
    VaInterval* intervals,
    size_t count) noexcept {
    if (count == 0u) {
        return;
    }
    DrainMergedVaIntervalsUnlocked(state, intervals, count);
    ReapCompletedDeferredUnmapsLocked(state);
}

void PreDrainDeferredUnmapsForContiguousLocked(
    XMemState& state,
    uintptr_t baseAddr,
    const ResolvedPhysPage* pages,
    ULONG_PTR count) noexcept {
    if (count < 2u || !state.deferredUnmap.HasPendingCount()) {
        return;
    }
    uintptr_t cur = baseAddr;
    ULONG_PTR leadingMapped = 0u;
    for (ULONG_PTR i = 0u; i < count; ++i) {
        const ResolvedPhysPage& p = pages[static_cast<size_t>(i)];
        if (!p.section || p.pageSize == 0u ||
            cur > (std::numeric_limits<uintptr_t>::max)() - p.pageSize) {
            break;
        }
        cur += p.pageSize;
        ++leadingMapped;
    }
    if (leadingMapped >= 2u && cur > baseAddr &&
        !state.deferredUnmap.IsOutsidePendingBoundsLockFree(baseAddr, cur)) {
        DrainDeferredUnmapsRangeLocked(state, baseAddr, cur);
    }
}

void PreDrainDeferredUnmapsForScatterLocked(
    XMemState& state,
    PVOID* virtualAddresses,
    const ResolvedPhysPage* pages,
    ULONG_PTR count) noexcept {
    if (count < 2u || !state.deferredUnmap.HasPendingCount()) {
        return;
    }
    constexpr size_t kSmallIntervalCap = 64u;
    VaInterval smallIntervals[kSmallIntervalCap]{};
    size_t smallCount = 0u;
    std::vector<VaInterval> heapIntervals;

    for (ULONG_PTR i = 0u; i < count; ++i) {
        const ResolvedPhysPage& p = pages[static_cast<size_t>(i)];
        if (!p.section || p.pageSize == 0u) {
            continue;
        }
        const uintptr_t va = reinterpret_cast<uintptr_t>(virtualAddresses[i]);
        if (va == 0u || va > (std::numeric_limits<uintptr_t>::max)() - p.pageSize) {
            continue;
        }
        const uintptr_t end = va + p.pageSize;
        if (state.deferredUnmap.IsOutsidePendingBoundsLockFree(va, end)) {
            continue;
        }
        if (heapIntervals.empty() && smallCount < kSmallIntervalCap) {
            smallIntervals[smallCount++] = VaInterval{va, end};
        } else {
            try {
                if (heapIntervals.empty()) {
                    heapIntervals.reserve(kSmallIntervalCap * 2u);
                    heapIntervals.assign(smallIntervals, smallIntervals + smallCount);
                    smallCount = 0u;
                }
                heapIntervals.push_back(VaInterval{va, end});
            } catch (...) {
                // Best-effort pre-drain; MapContiguousRunLocked still drains per page.
                return;
            }
        }
    }

    VaInterval* ptr = heapIntervals.empty() ? smallIntervals : heapIntervals.data();
    const size_t total = heapIntervals.empty() ? smallCount : heapIntervals.size();
    if (total >= 2u) {
        DrainMergedVaIntervalsLocked(state, ptr, total);
    }
}

struct DemandCommitSpan {
    SectionBlock* section = nullptr;
    UINT64 startOff = 0ull;
    UINT64 endOff = 0ull;
};

// Batch-commit contiguous runs of uncommitted pages inside demand-commit (SEC_RESERVE)
// writable sections via the section's persistent view before per-page MapViewOfFile3 calls.
// This collapses N per-page VirtualAlloc(MEM_COMMIT) syscalls into 1 syscall per contiguous
// section run while keeping each scatter target view independent and immediately MEM_COMMIT.
void BatchCommitDemandSectionsLocked(
    const ResolvedPhysPage* pages,
    PVOID* scatterAddresses,
    ULONG_PTR count) noexcept {
    if (count < 2u) {
        return;
    }
    const SIZE_T gran = Api().allocationGranularity;
    constexpr size_t kSmallSpanCap = 64u;
    DemandCommitSpan smallSpans[kSmallSpanCap]{};
    size_t smallCount = 0u;
    std::vector<DemandCommitSpan> heapSpans;

    for (ULONG_PTR i = 0u; i < count; ++i) {
        const ResolvedPhysPage& p = pages[static_cast<size_t>(i)];
        if (!p.section || !p.section->demandCommit || p.pageSize == 0u) {
            continue;
        }
        if ((p.win32Protect & 0xFFu) != PAGE_READWRITE) {
            continue;
        }
        if (p.sectionOffset > static_cast<UINT64>(p.section->totalBytes) ||
            p.pageSize > p.section->totalBytes - static_cast<SIZE_T>(p.sectionOffset)) {
            continue;
        }
        if (scatterAddresses) {
            const uintptr_t va = reinterpret_cast<uintptr_t>(scatterAddresses[i]);
            if (va == 0u || (va % gran) != 0u ||
                va > (std::numeric_limits<uintptr_t>::max)() - p.pageSize) {
                continue;
            }
        }
        if (p.section->AreSectionPagesCommitted(p.sectionOffset, p.pageSize)) {
            continue;
        }
        const DemandCommitSpan span{
            p.section,
            p.sectionOffset,
            p.sectionOffset + static_cast<UINT64>(p.pageSize),
        };
        if (heapSpans.empty() && smallCount < kSmallSpanCap) {
            smallSpans[smallCount++] = span;
        } else {
            try {
                if (heapSpans.empty()) {
                    heapSpans.reserve(kSmallSpanCap * 2u);
                    heapSpans.assign(smallSpans, smallSpans + smallCount);
                    smallCount = 0u;
                }
                heapSpans.push_back(span);
            } catch (...) {
                // Best-effort pre-commit; MapContiguousRunLocked commits per view.
                return;
            }
        }
    }

    DemandCommitSpan* spans = heapSpans.empty() ? smallSpans : heapSpans.data();
    const size_t spanCount = heapSpans.empty() ? smallCount : heapSpans.size();
    if (spanCount < 2u) {
        return;
    }

    const std::less<const SectionBlock*> secLess{};
    bool sorted = true;
    for (size_t i = 1u; i < spanCount; ++i) {
        if (secLess(spans[i].section, spans[i - 1u].section) ||
            (spans[i].section == spans[i - 1u].section &&
             spans[i].startOff < spans[i - 1u].startOff)) {
            sorted = false;
            break;
        }
    }
    if (!sorted) {
        std::sort(
            spans,
            spans + spanCount,
            [&](const DemandCommitSpan& a, const DemandCommitSpan& b) noexcept {
                if (a.section != b.section) {
                    return secLess(a.section, b.section);
                }
                return (a.startOff < b.startOff) || (a.startOff == b.startOff && a.endOff < b.endOff);
            });
    }

    const DWORD savedErr = GetLastError();
    const auto commitMergedRun = [&](SectionBlock* sec, UINT64 runStart, UINT64 runEnd, size_t distinctSpans) noexcept {
        if (!sec || distinctSpans < 2u || runEnd <= runStart) {
            return;
        }
        uint8_t* persistentBase = sec->EnsurePersistentView();
        if (!persistentBase) {
            return;
        }
        const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(persistentBase);
        UINT64 cursor = runStart;
        while (cursor < runEnd) {
            const SIZE_T chunkLen = static_cast<SIZE_T>(
                (std::min<UINT64>)(runEnd - cursor, static_cast<UINT64>(kMaxCoalescedViewBytes)));
            if (!sec->CommitViewRange(
                    baseAddr,
                    sec->totalBytes,
                    0ull,
                    baseAddr + static_cast<SIZE_T>(cursor),
                    chunkLen,
                    PAGE_READWRITE)) {
                break;
            }
            cursor += static_cast<UINT64>(chunkLen);
        }
    };

    SectionBlock* curSec = spans[0].section;
    UINT64 curStart = spans[0].startOff;
    UINT64 curEnd = spans[0].endOff;
    size_t distinctSpans = 1u;
    for (size_t i = 1u; i < spanCount; ++i) {
        const DemandCommitSpan& s = spans[i];
        if (s.section == curSec && s.startOff <= curEnd) {
            if (s.endOff > curEnd) {
                curEnd = s.endOff;
                ++distinctSpans;
            }
        } else {
            commitMergedRun(curSec, curStart, curEnd, distinctSpans);
            curSec = s.section;
            curStart = s.startOff;
            curEnd = s.endOff;
            distinctSpans = 1u;
        }
    }
    commitMergedRun(curSec, curStart, curEnd, distinctSpans);
    SetLastError(savedErr);
}

} // namespace

extern "C" {

BOOL WINAPI XMemAllocatePhysicalPages(
    ULONGLONG xmemFlags,
    PULONG_PTR NumberOfPages,
    PULONG_PTR PageArray) {
    EnsureTitleHooksLoadedOutsideDllMain();
    const auto caller = _ReturnAddress();
    if (!NumberOfPages || !PageArray) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const ULONG_PTR requested = *NumberOfPages;
    if (requested == 0) {
        return TRUE;
    }

    const DWORD flProtect = static_cast<DWORD>(xmemFlags); // Low bits only select page size and bandwidth.
    const SIZE_T pageSize = ResolvePhysicalPageSize(flProtect);
    if (requested > (std::numeric_limits<SIZE_T>::max)() / pageSize) {
        *NumberOfPages = 0;
        TracePhysicalAllocation(false, "validate-section-size", caller, flProtect, requested,
                                pageSize, 0, 0, 0, 0, ERROR_NOT_ENOUGH_MEMORY);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    const SIZE_T totalBytes = static_cast<SIZE_T>(requested) * pageSize;
    // Physical allocation flags are not page protections. All PFN aliases share writable backing.
    const DWORD viewProtect = PAGE_READWRITE;
    const bool isGpuOptimal =
        ((flProtect & kXboxXMemGpuOptBwReq) == kXboxXMemGpuOptBwReq) ||
        ((flProtect & kXboxMemGraphics) != 0u);
    // Never reuse a COW backing window for distinct physical pages.
    const SIZE_T sectionBytes = totalBytes;
    const DWORD baseSectionProtect = PAGE_READWRITE;
    // A multi-PFN allocation is a physical pool: each PFN may be mapped,
    // accessed or freed independently. Reserve its shared section once,
    // then commit only the ranges actually accessed. A single PFN has no
    // unused sibling range and retains the eager allocation path.
    bool useDemandCommit = requested > 1u;
    DWORD sectionProtect = baseSectionProtect | (useDemandCommit ? SEC_RESERVE : SEC_COMMIT);
    const char* allocHost = useDemandCommit ? "CreateFileMappingW.demand" : "CreateFileMappingW";

    // Proactively drain queued deferred unmaps at 75% working-set watermark (~6,144 MiB on XSS)
    // or when approaching configured limits so OS commit/views retire early.
    auto& preState = State();
    const UINT64 softGameLimit = preState.configuredGameLimitBytes.load(std::memory_order_relaxed);
    const UINT64 softGpuOptLimit = preState.configuredGpuOptLimitBytes.load(std::memory_order_relaxed);
    if (preState.deferredUnmap.HasPendingCount()) {
        const UINT64 curPhys = preState.physicalCurrentBytes.load(std::memory_order_relaxed);
        const UINT64 curGpuOpt = preState.gpuOptimalCurrentBytes.load(std::memory_order_relaxed);
        const UINT64 softWorkingWatermark = (softGameLimit / 4ull) * 3ull;
        const bool nearGameLimit =
            softGameLimit > 0ull &&
            (curPhys >= softWorkingWatermark || curPhys > softGameLimit || totalBytes > softGameLimit - curPhys);
        const bool nearGpuOptLimit =
            isGpuOptimal && softGpuOptLimit > 0ull &&
            (curGpuOpt > softGpuOptLimit || totalBytes > softGpuOptLimit - curGpuOpt);
        if (nearGameLimit || nearGpuOptLimit) {
            preState.deferredUnmap.DrainAll();
        }
    }

    HANDLE hSection = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        nullptr,
        sectionProtect,
        static_cast<DWORD>(static_cast<UINT64>(sectionBytes) >> 32u),
        static_cast<DWORD>(static_cast<UINT64>(sectionBytes) & 0xFFFFFFFFu),
        nullptr);
    if (!hSection && IsCommitPressureError(GetLastError()) && State().deferredUnmap.HasPendingCount()) {
        State().deferredUnmap.DrainAll();
        hSection = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            sectionProtect,
            static_cast<DWORD>(static_cast<UINT64>(sectionBytes) >> 32u),
            static_cast<DWORD>(static_cast<UINT64>(sectionBytes) & 0xFFFFFFFFu),
            nullptr);
    }
    if (!hSection && !useDemandCommit && IsCommitPressureError(GetLastError())) {
        useDemandCommit = true;
        sectionProtect = baseSectionProtect | SEC_RESERVE;
        allocHost = "CreateFileMappingW.demand-fallback";
        hSection = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            sectionProtect,
            static_cast<DWORD>(static_cast<UINT64>(sectionBytes) >> 32u),
            static_cast<DWORD>(static_cast<UINT64>(sectionBytes) & 0xFFFFFFFFu),
            nullptr);
    }
    if (!hSection) {
        const DWORD error = GetLastError();
        *NumberOfPages = 0;
        TracePhysicalAllocation(false, allocHost, caller, flProtect, requested,
                                pageSize, totalBytes, sectionBytes, viewProtect, sectionProtect, error);
        SetLastError(error);
        return FALSE;
    }

    auto sectionBlock = std::make_shared<SectionBlock>(hSection, sectionBytes, useDemandCommit);
    if (useDemandCommit && !sectionBlock->committedPages) {
        *NumberOfPages = 0;
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    auto& state = State();
    ULONG_PTR firstPfn = 0;
    const ULONG_PTR pfnStride = static_cast<ULONG_PTR>(pageSize / kPage4KiB);
    const uint8_t pfnStrideShift = static_cast<uint8_t>(std::countr_zero(pfnStride));
    const size_t bitmapWords = static_cast<size_t>((requested + 63u) >> 6u);
    std::vector<uint64_t> bitmap(bitmapWords, ~uint64_t{0});
    const unsigned tailBits = static_cast<unsigned>(requested & 63u);
    if (tailBits != 0u && !bitmap.empty()) {
        bitmap.back() = (uint64_t{1} << tailBits) - 1u;
    }
    {
        SrwUniqueLock guard(state.physicalLock);
        // Xbox Scarlett XMemAllocatePhysicalPages returns 4 KiB-indexed Physical Frame Numbers
        // (physAddr >> 12), so 64 KiB pages are spaced by 0x10, 2 MiB by 0x200, 4 MiB by 0x400.
        // Titles may pack/mask the low 4 bits of 64 KiB PFNs, so every 64 KiB PFN must be 0x10-aligned.
        firstPfn = state.nextPfn.load(std::memory_order_relaxed);
        constexpr ULONG_PTR maxPfn = (std::numeric_limits<ULONG_PTR>::max)();
        if (firstPfn > maxPfn - (pfnStride - 1u)) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        firstPfn = (firstPfn + pfnStride - 1u) & ~(pfnStride - 1u);
        if (requested > (maxPfn - firstPfn) / pfnStride) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        const ULONG_PTR endPfn = firstPfn + requested * pfnStride;
        state.nextPfn.store(endPfn, std::memory_order_relaxed);

        PhysicalAllocChunk chunk{};
        chunk.firstPfn = firstPfn;
        chunk.endPfn = endPfn;
        chunk.pfnStride = pfnStride;
        chunk.pfnStrideMask = pfnStride - 1u;
        chunk.pageCount = requested;
        chunk.liveCount = requested;
        chunk.pageSize = pageSize;
        chunk.win32Protect = viewProtect;
        chunk.originalFlags = xmemFlags;
        chunk.pfnStrideShift = pfnStrideShift;
        chunk.isGpuOptimal = isGpuOptimal;
        chunk.allocationCaller = caller;
        chunk.section = std::move(sectionBlock);
        chunk.liveBitmap = std::move(bitmap);
        state.physicalChunks.push_back(std::move(chunk));
        state.physicalLivePageCount.fetch_add(requested, std::memory_order_relaxed);
    }
    for (ULONG_PTR i = 0; i < requested; ++i) {
        PageArray[i] = firstPfn + i * pfnStride;
    }
    state.AddPhysicalBytes(totalBytes);
    if (isGpuOptimal) {
        state.AddGpuOptimalBytes(totalBytes);
    }
    if ((softGameLimit > 0ull &&
         state.physicalCurrentBytes.load(std::memory_order_relaxed) > softGameLimit) ||
        (isGpuOptimal && softGpuOptLimit > 0ull &&
         state.gpuOptimalCurrentBytes.load(std::memory_order_relaxed) > softGpuOptLimit)) {
        const UINT64 exceedN = state.budgetSoftExceedCount.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        if (IsXMemTraceEnabled() && (exceedN <= 4ull || (exceedN & (exceedN - 1ull)) == 0ull)) {
            pc_compat::Trace(
                "[pc_compat] XMEM_BUDGET soft-exceed#%llu phys_mb=%llu/%llu gpu_opt_mb=%llu/%llu alloc_mb=%llu flags=0x%lX",
                static_cast<unsigned long long>(exceedN),
                static_cast<unsigned long long>(state.physicalCurrentBytes.load(std::memory_order_relaxed) / kMiB),
                static_cast<unsigned long long>(softGameLimit / kMiB),
                static_cast<unsigned long long>(state.gpuOptimalCurrentBytes.load(std::memory_order_relaxed) / kMiB),
                static_cast<unsigned long long>(softGpuOptLimit / kMiB),
                static_cast<unsigned long long>(totalBytes / kMiB),
                flProtect);
        }
    }

    *NumberOfPages = requested;
    if (IsXMemTraceEnabled()) {
        TracePhysicalAllocation(true, allocHost, caller, flProtect, requested,
                                pageSize, totalBytes, sectionBytes, viewProtect, sectionProtect, ERROR_SUCCESS);
    }
    return TRUE;
}

BOOL WINAPI XMemFreePhysicalPages(
    ULONG_PTR NumberOfPages,
    PULONG_PTR PageArray) {
    if (NumberOfPages == 0) {
        return TRUE;
    }
    if (!PageArray) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const ScopedAuditCallerRvas auditCaller;
    FailureLastError lastError;
    if (HasDuplicatePfns(PageArray, NumberOfPages)) {
        return lastError.Return(ERROR_INVALID_PARAMETER);
    }
    std::vector<std::shared_ptr<SectionBlock>> sectionsToRelease;
    std::vector<std::shared_ptr<SectionBlock>> pinnedDrainSections;
    ULONG_PTR minFreedPfn = (std::numeric_limits<ULONG_PTR>::max)();
    ULONG_PTR maxFreedPfn = 0u;
    bool anyChunkEmptyForDrain = false;
    UINT64 freedBytes = 0;
    UINT64 freedGpuOptimalBytes = 0;
    {
        auto& state = State();
        // Mapping operations pin sections during validation, then release
        // physicalLock before installing views. Serialize free with that
        // entire mapping transaction, not merely its PFN lookup.
        SrwSharedLock mappingGuard(state.mappingLock);
        SrwUniqueLock guard(state.physicalLock);

        PhysicalAllocChunk* hint = nullptr;
        for (ULONG_PTR i = 0; i < NumberOfPages; ++i) {
            const ULONG_PTR pfn = PageArray[i];
            ULONG_PTR idx = 0;
            if (!FindPhysicalPageMutLocked(state, pfn, hint, idx)) {
                return lastError.Return(ERROR_INVALID_PARAMETER);
            }
        }

        const ScopedPhysicalFreePublication publication;
        bool anyChunkEmpty = false;
        const bool trackForDrain = state.deferredUnmap.HasPendingCount();
        hint = nullptr;
        for (ULONG_PTR i = 0; i < NumberOfPages; ++i) {
            ULONG_PTR idx = 0;
            const ULONG_PTR pfn = PageArray[i];
            PhysicalAllocChunk* chunk = FindPhysicalPageMutLocked(state, pfn, hint, idx);
            chunk->ClearLiveIndex(idx);
            if (chunk->section) {
                ++chunk->section->physicalFreeSerial;
                chunk->section->BumpPageMapEpoch(chunk->SectionOffsetForIndex(idx), chunk->pageSize);
            }
            --chunk->liveCount;
            freedBytes += chunk->pageSize;
            if (chunk->isGpuOptimal) {
                freedGpuOptimalBytes += chunk->pageSize;
            }
            if (chunk->liveCount == 0u) {
                anyChunkEmpty = true;
            }
            if (trackForDrain && chunk->section) {
                if (pfn < minFreedPfn) {
                    minFreedPfn = pfn;
                }
                if (pfn > maxFreedPfn) {
                    maxFreedPfn = pfn;
                }
                bool alreadyPinned = false;
                const SectionBlock* rawSec = chunk->section.get();
                for (const auto& existing : pinnedDrainSections) {
                    if (existing.get() == rawSec) {
                        alreadyPinned = true;
                        break;
                    }
                }
                if (!alreadyPinned) {
                    pinnedDrainSections.push_back(chunk->section);
                }
            }
        }
        anyChunkEmptyForDrain = anyChunkEmpty;

        if (anyChunkEmpty) {
            size_t writeIdx = 0u;
            for (size_t readIdx = 0u; readIdx < state.physicalChunks.size(); ++readIdx) {
                if (state.physicalChunks[readIdx].liveCount == 0u) {
                    sectionsToRelease.push_back(std::move(state.physicalChunks[readIdx].section));
                } else {
                    if (writeIdx != readIdx) {
                        state.physicalChunks[writeIdx] = std::move(state.physicalChunks[readIdx]);
                    }
                    ++writeIdx;
                }
            }
            state.physicalChunks.resize(writeIdx);
        }

        UINT64 curPages = state.physicalLivePageCount.load(std::memory_order_relaxed);
        while (curPages > 0u) {
            const UINT64 nextPages = (curPages >= NumberOfPages) ? (curPages - NumberOfPages) : 0u;
            if (state.physicalLivePageCount.compare_exchange_weak(
                    curPages, nextPages, std::memory_order_relaxed, std::memory_order_relaxed)) {
                break;
            }
        }
        if (IsXMemAuditEnabled()) {
            RecordXMemAudit(
                pc_compat::kXMemOpFreePhys,
                0ull,
                static_cast<uint64_t>(PageArray[0]),
                0ull,
                static_cast<uint32_t>(NumberOfPages),
                0u);
        }
    }
    State().SubPhysicalBytes(freedBytes);
    if (freedGpuOptimalBytes != 0u) {
        State().SubGpuOptimalBytes(freedGpuOptimalBytes);
    }

    // Drain any pending deferred unmaps backed by the freed physical pages before releasing
    // section handles so OS views and commit charge are retired synchronously before return.
    if (!pinnedDrainSections.empty()) {
        std::vector<const SectionBlock*> rawPtrs;
        rawPtrs.reserve(pinnedDrainSections.size());
        for (const auto& sec : pinnedDrainSections) {
            rawPtrs.push_back(sec.get());
        }
        State().deferredUnmap.DrainMatchingSections(
            rawPtrs.data(),
            rawPtrs.size(),
            minFreedPfn,
            maxFreedPfn,
            anyChunkEmptyForDrain);
        pinnedDrainSections.clear();
    }

    // Section handles close here, outside the lock, once the last PFN & view drops its ref.
    sectionsToRelease.clear();
    return TRUE;
}

PVOID WINAPI XMemMapPhysicalPages(
    PVOID VirtualAddress,
    ULONG_PTR NumberOfPages,
    PULONG_PTR PageArray) {
    const auto caller = _ReturnAddress();
    if (!VirtualAddress) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if (NumberOfPages == 0) {
        return VirtualAddress;
    }

    const ScopedAuditCallerRvas auditCaller;
    FailureLastError lastError;
    auto& state = State();
    // Pre-drain overlapping pending deferred unmaps OUTSIDE mappingLock so blocking
    // UnmapViewOfFile2 worker waits do not stall concurrent UMA/readback readers.
    if (PageArray && state.deferredUnmap.HasPendingCount()) {
        const uintptr_t estStart = reinterpret_cast<uintptr_t>(VirtualAddress);
        const uintptr_t maxSpan = (std::numeric_limits<uintptr_t>::max)() - estStart;
        const uintptr_t estBytes = (NumberOfPages <= maxSpan / kPage64KiB)
            ? static_cast<uintptr_t>(NumberOfPages * kPage64KiB)
            : maxSpan;
        if (estBytes > 0u &&
            !state.deferredUnmap.IsOutsidePendingBoundsLockFree(estStart, estStart + estBytes)) {
            state.deferredUnmap.DrainRange(estStart, estStart + estBytes);
        }
    }
    SrwUniqueLock guard(state.mappingLock);
    ScopedBatchGenBump batchGen;

    uintptr_t curAddr = reinterpret_cast<uintptr_t>(VirtualAddress);
    if (!PageArray) {
        // Unmap contiguous physical page mappings starting at VirtualAddress.
        MapFailure failure{};
        if (!UnmapContiguousPagesLocked(
                state, curAddr, NumberOfPages, 0, "contiguous-unmap", caller,
                nullptr, NumberOfPages, 0, 0, 0, failure)) {
            lastError.Return(failure.error ? failure.error : GetLastError());
                return nullptr;
        }
        FinalizeEmptyDeferredRegionsUnlocking(state, guard);
        return VirtualAddress;
    }

    // Validate all PFNs before modifying any mappings.
    // On Xbox Scarlett GDK, PageArray[i] == 0 (null PFN) unmaps that virtual page back to placeholder.
    constexpr size_t kSmallPageBuf = 64u;
    ResolvedPhysPage smallPages[kSmallPageBuf]{};
    std::vector<ResolvedPhysPage> heapPages;
    ResolvedPhysPage* pages = smallPages;
    if (NumberOfPages > kSmallPageBuf) {
        heapPages.resize(static_cast<size_t>(NumberOfPages));
        pages = heapPages.data();
    }
    std::vector<std::shared_ptr<SectionBlock>> pinnedSections;
    SIZE_T hintPageSize = 0;
    bool hasMultipleMapRuns = false;
    {
        SrwSharedLock physGuard(state.physicalLock);
        const PhysicalAllocChunk* chunkHint = nullptr;
        const SectionBlock* lastPinnedRaw = nullptr;
        uint32_t lastPinIdx = 0u;
        bool inActiveRun = false;
        bool sawRunBreakAfterMap = false;
        ULONG_PTR activeRunStartIdx = 0u;
        for (ULONG_PTR i = 0; i < NumberOfPages; ++i) {
            if (PageArray[i] == 0) {
                pages[static_cast<size_t>(i)] = ResolvedPhysPage{};
                if (inActiveRun) {
                    inActiveRun = false;
                    sawRunBreakAfterMap = true;
                }
                continue;
            }
            ULONG_PTR idx = 0;
            const PhysicalAllocChunk* chunk = FindPhysicalPageLocked(state, PageArray[i], chunkHint, idx);
            if (!chunk || !chunk->section) {
                physGuard.unlock();
                const MapRequest request{"contiguous", caller, PageArray, NumberOfPages, i, PageArray[i], 1, 0, 0};
                TracePhysicalMapFailure(state, request, curAddr, nullptr, {"validate-pfn", ERROR_INVALID_PARAMETER});
                lastError.Return(ERROR_INVALID_PARAMETER);
                return nullptr;
            }
            if (hintPageSize == 0) {
                hintPageSize = chunk->pageSize;
            }
            uint32_t pinIdx = lastPinIdx;
            if (chunk->section.get() != lastPinnedRaw) {
                pinIdx = PinSectionInList(pinnedSections, chunk->section);
                lastPinnedRaw = chunk->section.get();
                lastPinIdx = pinIdx;
            }
            pages[static_cast<size_t>(i)] = ResolvedPhysPage{
                PageArray[i],
                chunk->section.get(),
                chunk->SectionOffsetForIndex(idx),
                chunk->pageSize,
                chunk->win32Protect,
                chunk->originalFlags,
                chunk->allocationCaller,
                pinIdx,
            };
            if (!inActiveRun) {
                if (sawRunBreakAfterMap) {
                    hasMultipleMapRuns = true;
                }
                inActiveRun = true;
                activeRunStartIdx = i;
            } else if (!hasMultipleMapRuns &&
                       !CanCoalesceResolvedIntoRun(
                           pages[static_cast<size_t>(activeRunStartIdx)],
                           pages[static_cast<size_t>(i)],
                           i - activeRunStartIdx)) {
                hasMultipleMapRuns = true;
            }
        }
    }

    struct MappedRollbackEntry {
        uintptr_t addr = 0;
        SIZE_T size = 0;
    };
    MappedRollbackEntry smallRollback[kSmallPageBuf]{};
    size_t smallRollbackCount = 0u;
    std::vector<MappedRollbackEntry> heapRollback;
    const auto pushRollback = [&](uintptr_t addr, SIZE_T size) {
        if (heapRollback.empty() && smallRollbackCount < kSmallPageBuf) {
            smallRollback[smallRollbackCount++] = MappedRollbackEntry{addr, size};
        } else {
            if (heapRollback.empty()) {
                heapRollback.assign(smallRollback, smallRollback + smallRollbackCount);
            }
            heapRollback.push_back(MappedRollbackEntry{addr, size});
        }
    };
    const auto rollbackCount = [&]() noexcept -> ULONG_PTR {
        return static_cast<ULONG_PTR>(heapRollback.empty() ? smallRollbackCount : heapRollback.size());
    };
    const auto rollbackNewlyMapped = [&]() noexcept {
        if (heapRollback.empty()) {
            for (size_t ri = smallRollbackCount; ri > 0u; --ri) {
                MapFailure rollbackFailure{};
                UnmapRangeLocked(state, smallRollback[ri - 1u].addr,
                                 smallRollback[ri - 1u].addr + smallRollback[ri - 1u].size, rollbackFailure);
            }
        } else {
            for (auto rit = heapRollback.rbegin(); rit != heapRollback.rend(); ++rit) {
                MapFailure rollbackFailure{};
                UnmapRangeLocked(state, rit->addr, rit->addr + rit->size, rollbackFailure);
            }
        }
    };
    const bool commitOnMap =
        (hintPageSize != 0u) &&
        (NumberOfPages <= (kDemandCommitBulkMapThresholdBytes / hintPageSize)) &&
        (static_cast<SIZE_T>(NumberOfPages) * hintPageSize < kDemandCommitBulkMapThresholdBytes);
    PreDrainDeferredUnmapsForContiguousLocked(state, curAddr, pages, NumberOfPages);
    if (commitOnMap && hasMultipleMapRuns) {
        BatchCommitDemandSectionsLocked(pages, nullptr, NumberOfPages);
    }
    ULONG_PTR mappedPages = 0;
    PlaceholderRegion* cachedRegion = nullptr;
    for (ULONG_PTR i = 0; i < NumberOfPages;) {
        if (!pages[static_cast<size_t>(i)].section) {
            ULONG_PTR zeroRun = 1;
            while (i + zeroRun < NumberOfPages &&
                   !pages[static_cast<size_t>(i + zeroRun)].section) {
                ++zeroRun;
            }
            MapFailure failure{};
            if (!UnmapContiguousPagesLocked(
                    state, curAddr, zeroRun, hintPageSize, "contiguous-pfn0-unmap", caller,
                    PageArray, NumberOfPages, i, mappedPages,
                    rollbackCount(), failure)) {
                const DWORD err = failure.error ? failure.error : GetLastError();
                rollbackNewlyMapped();
                lastError.Return(err);
                return nullptr;
            }
            i += zeroRun;
            continue;
        }
        const ResolvedPhysPage& firstRes = pages[static_cast<size_t>(i)];
        if (!cachedRegion ||
            curAddr < cachedRegion->baseAddr ||
            firstRes.pageSize > cachedRegion->totalSize ||
            curAddr - cachedRegion->baseAddr > cachedRegion->totalSize - firstRes.pageSize) {
            cachedRegion = FindEnclosingPlaceholderRegionLocked(state, curAddr, firstRes.pageSize);
        }
        ULONG_PTR runPages = 1;
        ULONG_PTR maxRunPages = 1;
        if (NumberOfPages - i > 1u && firstRes.pageSize != 0u) {
            if (cachedRegion) {
                const SIZE_T maxChunkBytes = (std::max)(firstRes.pageSize, kMaxCoalescedViewBytes);
                const ULONG_PTR limitPages = (std::min)(
                    NumberOfPages - i, static_cast<ULONG_PTR>(maxChunkBytes / firstRes.pageSize));
                const uintptr_t regionEnd = cachedRegion->baseAddr + cachedRegion->totalSize;
                const ULONG_PTR fitPages = static_cast<ULONG_PTR>((regionEnd - curAddr) / firstRes.pageSize);
                maxRunPages = (std::max)(ULONG_PTR{1}, (std::min)(limitPages, fitPages));
            } else {
                maxRunPages =
                    ClampCoalescedRunLengthLocked(state, curAddr, firstRes.pageSize, NumberOfPages - i);
            }
        }
        while (runPages < maxRunPages &&
               pages[static_cast<size_t>(i + runPages)].section != nullptr &&
               CanCoalesceResolvedIntoRun(firstRes, pages[static_cast<size_t>(i + runPages)], runPages)) {
            ++runPages;
        }

        const PhysicalPageRecord firstPage{
            firstRes.pfn,
            pinnedSections[firstRes.sectionPinIdx],
            firstRes.sectionOffset,
            firstRes.pageSize,
            firstRes.win32Protect,
            firstRes.originalFlags,
            firstRes.allocationCaller,
        };
        const MapRequest request{"contiguous", caller, PageArray, NumberOfPages, i, firstPage.pfn,
                                 runPages, mappedPages, rollbackCount()};
        MapFailure failure{};
        if (!MapContiguousRunLocked(
                state, curAddr, firstPage, runPages, &request, failure, commitOnMap,
                cachedRegion, /*bumpMappingGen=*/false)) {
            const DWORD err = failure.error ? failure.error : GetLastError();
            rollbackNewlyMapped();
            lastError.Return(err);
                return nullptr;
        }
        const SIZE_T runBytes = static_cast<SIZE_T>(runPages) * firstPage.pageSize;
        pushRollback(curAddr, runBytes);
        batchGen.NoteMappedRun();
        mappedPages += runPages;
        curAddr += runBytes;
        i += runPages;
    }
    batchGen.Flush();
    FinalizeEmptyDeferredRegionsUnlocking(state, guard);
    {
        if (PageArray && NumberOfPages >= 0x4000u && g_xmemPageAuditRing.linearBase == 0ull) {
            g_xmemPageAuditRing.linearBase     = reinterpret_cast<uint64_t>(VirtualAddress);
            g_xmemPageAuditRing.linearSize     = static_cast<uint64_t>(NumberOfPages) * 0x10000ull;
            g_xmemPageAuditRing.linearFirstPfn = static_cast<uint64_t>(PageArray[0]);
        }
        if (IsXMemTraceEnabled()) {
            static std::atomic<UINT64> s_mapOk{0};
            const UINT64 idx = s_mapOk.fetch_add(1, std::memory_order_relaxed) + 1;
            if (idx <= 24 || (idx & (idx - 1)) == 0) {
                pc_compat::Trace("[pc_compat][xmem] MapPhysical #%llu va=%p count=0x%llX pfn0=0x%llX",
                                 static_cast<unsigned long long>(idx), VirtualAddress,
                                 static_cast<unsigned long long>(NumberOfPages),
                                 static_cast<unsigned long long>(PageArray ? PageArray[0] : 0));
            }
        }
    }
    return VirtualAddress;
}

BOOL WINAPI XMemMapPhysicalPagesScatter(
    PVOID* VirtualAddresses,
    ULONG_PTR NumberOfPages,
    PULONG_PTR PageArray) {
    const auto caller = _ReturnAddress();
    if (!VirtualAddresses) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (NumberOfPages == 0) {
        return TRUE;
    }

    for (ULONG_PTR i = 0; i < NumberOfPages; ++i) {
        if (!VirtualAddresses[i]) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
    }

    const ScopedAuditCallerRvas auditCaller;
    FailureLastError lastError;
    auto& state = State();
    // Pre-drain overlapping pending deferred unmaps OUTSIDE mappingLock so blocking
    // UnmapViewOfFile2 worker waits do not stall concurrent UMA/readback readers.
    if (PageArray && state.deferredUnmap.HasPendingCount()) {
        constexpr size_t kPreDrainSmallCap = 64u;
        VaInterval smallPre[kPreDrainSmallCap]{};
        size_t smallPreCount = 0u;
        std::vector<VaInterval> heapPre;
        for (ULONG_PTR i = 0; i < NumberOfPages; ++i) {
            if (PageArray[i] == 0) {
                continue;
            }
            const uintptr_t va = reinterpret_cast<uintptr_t>(VirtualAddresses[i]);
            if (va == 0u || va > (std::numeric_limits<uintptr_t>::max)() - kPage64KiB) {
                continue;
            }
            const uintptr_t end = va + kPage64KiB;
            if (state.deferredUnmap.IsOutsidePendingBoundsLockFree(va, end)) {
                continue;
            }
            if (heapPre.empty() && smallPreCount < kPreDrainSmallCap) {
                smallPre[smallPreCount++] = VaInterval{va, end};
            } else {
                try {
                    if (heapPre.empty()) {
                        heapPre.reserve(kPreDrainSmallCap * 2u);
                        heapPre.assign(smallPre, smallPre + smallPreCount);
                        smallPreCount = 0u;
                    }
                    heapPre.push_back(VaInterval{va, end});
                } catch (...) {
                    break;
                }
            }
        }
        VaInterval* prePtr = heapPre.empty() ? smallPre : heapPre.data();
        const size_t preTotal = heapPre.empty() ? smallPreCount : heapPre.size();
        if (preTotal > 0u) {
            DrainMergedVaIntervalsUnlocked(state, prePtr, preTotal);
        }
    }
    SrwUniqueLock guard(state.mappingLock);
    ScopedBatchGenBump batchGen;

    if (!PageArray) {
        for (ULONG_PTR i = 0; i < NumberOfPages;) {
            MapFailure failure{};
            const ULONG_PTR unmappedRun = UnmapScatterZeroRunLocked(
                state, VirtualAddresses, NumberOfPages, i, nullptr, nullptr, 0,
                "scatter-unmap", caller, i, i, failure);
            if (unmappedRun == 0) {
                return lastError.Return(failure.error ? failure.error : GetLastError());
            }
            i += unmappedRun;
        }
        FinalizeEmptyDeferredRegionsUnlocking(state, guard);
        return TRUE;
    }

    // Validate all PFNs first (duplicate PFNs are permitted to support aliasing).
    // On Xbox Scarlett GDK, PageArray[i] == 0 (null PFN) unmaps VirtualAddresses[i] back to placeholder.
    constexpr size_t kSmallScatterBuf = 64u;
    ResolvedPhysPage smallPages[kSmallScatterBuf]{};
    std::vector<ResolvedPhysPage> heapPages;
    ResolvedPhysPage* pages = smallPages;
    if (NumberOfPages > kSmallScatterBuf) {
        heapPages.resize(static_cast<size_t>(NumberOfPages));
        pages = heapPages.data();
    }
    std::vector<std::shared_ptr<SectionBlock>> pinnedSections;
    SIZE_T hintPageSize = 0;
    {
        SrwSharedLock physGuard(state.physicalLock);
        const PhysicalAllocChunk* chunkHint = nullptr;
        const SectionBlock* lastPinnedRaw = nullptr;
        uint32_t lastPinIdx = 0u;
        for (ULONG_PTR i = 0; i < NumberOfPages; ++i) {
            if (PageArray[i] == 0) {
                pages[static_cast<size_t>(i)] = ResolvedPhysPage{};
                continue;
            }
            ULONG_PTR idx = 0;
            const PhysicalAllocChunk* chunk = FindPhysicalPageLocked(state, PageArray[i], chunkHint, idx);
            if (!chunk || !chunk->section) {
                physGuard.unlock();
                const MapRequest request{"scatter", caller, PageArray, NumberOfPages, i, PageArray[i], 1, 0, 0};
                TracePhysicalMapFailure(state, request, reinterpret_cast<uintptr_t>(VirtualAddresses[i]), nullptr,
                                        {"validate-pfn", ERROR_INVALID_PARAMETER});
                return lastError.Return(ERROR_INVALID_PARAMETER);
            }
            if (hintPageSize == 0) {
                hintPageSize = chunk->pageSize;
            }
            uint32_t pinIdx = lastPinIdx;
            if (chunk->section.get() != lastPinnedRaw) {
                pinIdx = PinSectionInList(pinnedSections, chunk->section);
                lastPinnedRaw = chunk->section.get();
                lastPinIdx = pinIdx;
            }
            pages[static_cast<size_t>(i)] = ResolvedPhysPage{
                PageArray[i],
                chunk->section.get(),
                chunk->SectionOffsetForIndex(idx),
                chunk->pageSize,
                chunk->win32Protect,
                chunk->originalFlags,
                chunk->allocationCaller,
                pinIdx,
            };
        }
    }

    struct MappedRollbackEntry {
        uintptr_t addr = 0;
        SIZE_T size = 0;
    };
    MappedRollbackEntry smallRollback[kSmallScatterBuf]{};
    size_t smallRollbackCount = 0u;
    std::vector<MappedRollbackEntry> heapRollback;
    const auto pushRollback = [&](uintptr_t addr, SIZE_T size) {
        if (heapRollback.empty() && smallRollbackCount < kSmallScatterBuf) {
            smallRollback[smallRollbackCount++] = MappedRollbackEntry{addr, size};
        } else {
            if (heapRollback.empty()) {
                heapRollback.assign(smallRollback, smallRollback + smallRollbackCount);
            }
            heapRollback.push_back(MappedRollbackEntry{addr, size});
        }
    };
    const auto rollbackCount = [&]() noexcept -> ULONG_PTR {
        return static_cast<ULONG_PTR>(heapRollback.empty() ? smallRollbackCount : heapRollback.size());
    };
    const auto rollbackNewlyMapped = [&]() noexcept {
        if (heapRollback.empty()) {
            for (size_t ri = smallRollbackCount; ri > 0u; --ri) {
                MapFailure rollbackFailure{};
                UnmapRangeLocked(state, smallRollback[ri - 1u].addr,
                                 smallRollback[ri - 1u].addr + smallRollback[ri - 1u].size, rollbackFailure);
            }
        } else {
            for (auto rit = heapRollback.rbegin(); rit != heapRollback.rend(); ++rit) {
                MapFailure rollbackFailure{};
                UnmapRangeLocked(state, rit->addr, rit->addr + rit->size, rollbackFailure);
            }
        }
    };
    PreDrainDeferredUnmapsForScatterLocked(state, VirtualAddresses, pages, NumberOfPages);
    BatchCommitDemandSectionsLocked(pages, VirtualAddresses, NumberOfPages);
    ULONG_PTR mappedPages = 0;
    PlaceholderRegion* cachedRegion = nullptr;
    for (ULONG_PTR i = 0; i < NumberOfPages;) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(VirtualAddresses[i]);
        if (!pages[static_cast<size_t>(i)].section) {
            MapFailure failure{};
            const ULONG_PTR unmappedRun = UnmapScatterZeroRunLocked(
                state, VirtualAddresses, NumberOfPages, i, PageArray, pages, hintPageSize,
                "scatter-pfn0-unmap", caller, mappedPages, rollbackCount(), failure);
            if (unmappedRun == 0) {
                const DWORD err = failure.error ? failure.error : GetLastError();
                rollbackNewlyMapped();
                return lastError.Return(err);
            }
            i += unmappedRun;
            continue;
        }
        const ResolvedPhysPage& firstRes = pages[static_cast<size_t>(i)];
        const PhysicalPageRecord firstPage{
            firstRes.pfn,
            pinnedSections[firstRes.sectionPinIdx],
            firstRes.sectionOffset,
            firstRes.pageSize,
            firstRes.win32Protect,
            firstRes.originalFlags,
            firstRes.allocationCaller,
        };
        // Map scatter pages individually (1 page = 1 independent view) rather than coalescing
        // into multi-page views: streaming pools unmap/remap individual 64 KiB scatter pages
        // concurrently while XCRDAPI or worker threads read/write adjacent pages, so keeping each
        // scatter page independent avoids tearing down neighboring pages during partial unmaps.
        const ULONG_PTR runPages = 1;

        if (!cachedRegion ||
            addr < cachedRegion->baseAddr ||
            firstPage.pageSize > cachedRegion->totalSize ||
            addr - cachedRegion->baseAddr > cachedRegion->totalSize - firstPage.pageSize) {
            cachedRegion = FindEnclosingPlaceholderRegionLocked(state, addr, firstPage.pageSize);
        }

        const MapRequest request{"scatter", caller, PageArray, NumberOfPages, i, firstPage.pfn,
                                 runPages, mappedPages, rollbackCount()};
        MapFailure failure{};
        if (!MapContiguousRunLocked(
                state, addr, firstPage, runPages, &request, failure, /*commitOnMap=*/true,
                cachedRegion, /*bumpMappingGen=*/false)) {
            const DWORD err = failure.error ? failure.error : GetLastError();
            rollbackNewlyMapped();
            return lastError.Return(err);
        }
        const SIZE_T runBytes = static_cast<SIZE_T>(runPages) * firstPage.pageSize;
        pushRollback(addr, runBytes);
        batchGen.NoteMappedRun();
        mappedPages += runPages;
        i += runPages;
    }
    batchGen.Flush();
    FinalizeEmptyDeferredRegionsUnlocking(state, guard);
    if (IsXMemTraceEnabled()) {
        static std::atomic<UINT64> s_smapOk{0};
        const UINT64 idx = s_smapOk.fetch_add(1, std::memory_order_relaxed) + 1;
        if (idx <= 24 || (idx & (idx - 1)) == 0) {
            pc_compat::Trace("[pc_compat][xmem] MapScatter #%llu va0=%p count=0x%llX pfn0=0x%llX",
                             static_cast<unsigned long long>(idx), VirtualAddresses[0],
                             static_cast<unsigned long long>(NumberOfPages),
                             static_cast<unsigned long long>(PageArray ? PageArray[0] : 0));
        }
    }
    return TRUE;
}

} // extern "C"

namespace {

BOOL QueryPageGuardInfoInternal(
    UINT64 pageVa64k,
    UINT64* outPhysicalId,
    UINT64* outAliasPages64k,
    UINT32 maxAliasPages,
    UINT32* outWritableAliasCount,
    UINT64* outSectionMapEpoch,
    UINT64* outMappingGeneration,
    UINT32* outFailReason) noexcept {
    if (outPhysicalId) *outPhysicalId = 0ull;
    if (outWritableAliasCount) *outWritableAliasCount = 0u;
    if (outSectionMapEpoch) *outSectionMapEpoch = 0ull;
    if (outMappingGeneration) *outMappingGeneration = 0ull;
    if (outFailReason) *outFailReason = 0u;
    if (outAliasPages64k && maxAliasPages > 0u) {
        std::memset(outAliasPages64k, 0, static_cast<size_t>(maxAliasPages) * sizeof(UINT64));
    }
    const auto fail = [&](UINT32 reason) noexcept -> BOOL {
        if (outFailReason) *outFailReason = reason;
        return FALSE;
    };

    if (pageVa64k < 0x10000ull ||
        (pageVa64k & (kPage64KiB - 1u)) != 0ull ||
        pageVa64k > static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)() - kPage64KiB)) {
        return fail(1u);
    }

    const uintptr_t va = static_cast<uintptr_t>(pageVa64k);
    auto& state = State();
    SrwSharedLock mapping(state.mappingLock);
    const auto mapIt = FindMappingContainingLocked(state, va);
    if (mapIt == state.activeMappings.end()) {
        return fail(2u);
    }
    const ActiveMappingRecord& view = mapIt->second;
    if (!view.section || va < view.viewAddr) {
        return fail(3u);
    }
    const SIZE_T offInView = static_cast<SIZE_T>(va - view.viewAddr);
    if (view.viewSize < kPage64KiB || offInView > view.viewSize - kPage64KiB) {
        return fail(3u);
    }
    if (state.deferredUnmap.HasOverlappingPending(va, va + kPage64KiB)) {
        return fail(4u);
    }

    const SectionBlock* const section = view.section.get();
    const UINT64 secOff = view.sectionOffset + static_cast<UINT64>(offInView);
    if (!section->AreSectionPagesCommitted(secOff, kPage64KiB)) {
        return fail(5u);
    }

    const UINT64 firstPfn = static_cast<UINT64>(view.pfn) + static_cast<UINT64>(offInView / kPage4KiB);
    const UINT64 lastPfn = firstPfn + static_cast<UINT64>(kPage64KiB / kPage4KiB) - 1ull;
    {
        SrwSharedLock physical(state.physicalLock);
        for (UINT64 pfn = firstPfn; pfn <= lastPfn;) {
            const auto chunkIt = std::upper_bound(
                state.physicalChunks.begin(), state.physicalChunks.end(), pfn,
                [](UINT64 value, const PhysicalAllocChunk& c) noexcept {
                    return value < static_cast<UINT64>(c.firstPfn);
                });
            if (chunkIt == state.physicalChunks.begin()) {
                return fail(6u);
            }
            const PhysicalAllocChunk& c = *std::prev(chunkIt);
            if (pfn >= static_cast<UINT64>(c.endPfn) || c.pfnStride == 0u || c.section.get() != section) {
                return fail(6u);
            }
            const ULONG_PTR idx = static_cast<ULONG_PTR>((pfn - static_cast<UINT64>(c.firstPfn)) / c.pfnStride);
            if (!c.IsLiveIndex(idx)) {
                return fail(6u);
            }
            const UINT64 basePfn =
                static_cast<UINT64>(c.firstPfn) + static_cast<UINT64>(idx) * static_cast<UINT64>(c.pfnStride);
            const UINT64 expectedSecOff =
                c.SectionOffsetForIndex(idx) + (pfn - basePfn) * static_cast<UINT64>(kPage4KiB);
            const UINT64 actualSecOff =
                view.sectionOffset + (pfn - static_cast<UINT64>(view.pfn)) * static_cast<UINT64>(kPage4KiB);
            if (expectedSecOff != actualSecOff) {
                return fail(6u);
            }
            const UINT64 remainInChunk = static_cast<UINT64>(c.pfnStride) - (pfn - basePfn);
            if (lastPfn - pfn < remainInChunk) {
                break;
            }
            pfn = basePfn + static_cast<UINT64>(c.pfnStride);
        }
    }

    constexpr UINT32 kMaxCollectedAliases = 16u;
    UINT64 otherAliases[kMaxCollectedAliases]{};
    UINT32 otherCount = 0u;
    UINT32 aliasCount = 0u;
    bool sawPrimary = false;
    bool invalidAlias = false;
    ForEachSectionViewLocked(
        state, section, secOff, static_cast<UINT64>(kPage64KiB),
        [&](UINT64 viewSecStart, const SectionViewRef& vref) noexcept {
            const UINT64 viewSecEnd = viewSecStart + static_cast<UINT64>(vref.viewSize);
            const UINT64 ovStart = (std::max)(viewSecStart, secOff);
            const UINT64 ovEnd = (std::min)(viewSecEnd, secOff + static_cast<UINT64>(kPage64KiB));
            if (ovStart >= ovEnd) {
                return;
            }
            const uintptr_t aliasVa = vref.viewAddr + static_cast<uintptr_t>(ovStart - viewSecStart);
            const SIZE_T ovBytes = static_cast<SIZE_T>(ovEnd - ovStart);
            if (ovStart != secOff || ovBytes != kPage64KiB || (aliasVa & (kPage64KiB - 1u)) != 0u ||
                state.deferredUnmap.HasOverlappingPending(aliasVa, aliasVa + ovBytes)) {
                invalidAlias = true;
                return;
            }
            const UINT64 aliasVa64 = static_cast<UINT64>(aliasVa);
            if (aliasVa == va) {
                if (!sawPrimary) {
                    sawPrimary = true;
                    ++aliasCount;
                }
                return;
            }
            for (UINT32 i = 0u; i < otherCount; ++i) {
                if (otherAliases[i] == aliasVa64) {
                    return;
                }
            }
            if (otherCount < kMaxCollectedAliases) {
                otherAliases[otherCount++] = aliasVa64;
            }
            ++aliasCount;
        });
    if (invalidAlias) {
        return fail(7u);
    }
    if (aliasCount == 0u || !sawPrimary) {
        return fail(9u);
    }
    if (otherCount > 1u) {
        std::sort(otherAliases, otherAliases + otherCount);
    }
    if (outAliasPages64k && maxAliasPages > 0u) {
        outAliasPages64k[0] = pageVa64k;
        const UINT32 copyOthers = (std::min)(otherCount, maxAliasPages - 1u);
        for (UINT32 i = 0u; i < copyOthers; ++i) {
            outAliasPages64k[1u + i] = otherAliases[i];
        }
    }

    const UINT64 secEpoch = section->QueryPageMapEpoch(secOff);
    const UINT64 mapGen = XMemCompatGetMappingGeneration();
    if (outPhysicalId) *outPhysicalId = firstPfn;
    if (outWritableAliasCount) *outWritableAliasCount = aliasCount;
    if (outSectionMapEpoch) *outSectionMapEpoch = secEpoch;
    if (outMappingGeneration) *outMappingGeneration = mapGen;
    return TRUE;
}

} // namespace

extern "C" {

struct XMemCompatPageGuardBatchEntry {
    UINT64 physicalId;
    UINT64 sectionMapEpoch;
    UINT32 writableAliasCount;
    UINT32 failReason;
};

struct XMemCompatPageGuardBatchEntryV2 {
    UINT64 physicalId;
    UINT64 sectionMapEpoch;
    UINT64 peerPageVa64k;
    UINT32 writableAliasCount;
    UINT32 failReason;
};

} // extern "C"

namespace {

template <typename EntryT, bool kWritePeer>
BOOL QueryPageGuardInfoBatchImpl(
    UINT64 startPageVa64k,
    UINT32 maxPages,
    EntryT* outEntries,
    UINT32* outCount,
    UINT64* outMappingGeneration) noexcept {
    if (outCount) *outCount = 0u;
    if (outMappingGeneration) *outMappingGeneration = 0ull;
    if (!outEntries || !outCount || maxPages == 0u) {
        return FALSE;
    }
    constexpr UINT32 kMaxBatchPages = 128u;
    const UINT32 limit = (std::min)(maxPages, kMaxBatchPages);
    std::memset(outEntries, 0, static_cast<size_t>(limit) * sizeof(EntryT));
    if (startPageVa64k < 0x10000ull ||
        (startPageVa64k & (kPage64KiB - 1u)) != 0ull ||
        static_cast<UINT64>(limit) * kPage64KiB >
            static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)()) - startPageVa64k) {
        outEntries[0].failReason = 1u;
        return FALSE;
    }

    auto& state = State();
    SrwSharedLock mapping(state.mappingLock);
    SrwSharedLock physical(state.physicalLock);
    const UINT64 mapGen = XMemCompatGetMappingGeneration();

    const PhysicalAllocChunk* chunkHint = nullptr;
    UINT32 produced = 0u;
    bool stopped = false;

    while (produced < limit && !stopped) {
        const uintptr_t runVa = static_cast<uintptr_t>(
            startPageVa64k + static_cast<UINT64>(produced) * kPage64KiB);
        const auto mapIt = FindMappingContainingLocked(state, runVa);
        if (mapIt == state.activeMappings.end()) {
            if (produced == 0u) outEntries[0].failReason = 2u;
            break;
        }
        const ActiveMappingRecord& view = mapIt->second;
        if (!view.section || runVa < view.viewAddr) {
            if (produced == 0u) outEntries[0].failReason = 3u;
            break;
        }
        const SIZE_T offInView = static_cast<SIZE_T>(runVa - view.viewAddr);
        if (view.viewSize < kPage64KiB || offInView > view.viewSize - kPage64KiB) {
            if (produced == 0u) outEntries[0].failReason = 3u;
            break;
        }
        const SIZE_T viewAvailPages64 = (view.viewSize - offInView) / kPage64KiB;
        const UINT32 runPages = static_cast<UINT32>(
            (std::min<SIZE_T>)(static_cast<SIZE_T>(limit - produced), viewAvailPages64));
        if (runPages == 0u) {
            if (produced == 0u) outEntries[0].failReason = 3u;
            break;
        }

        const SectionBlock* const section = view.section.get();
        const UINT64 runSecOff = view.sectionOffset + static_cast<UINT64>(offInView);
        const SIZE_T runBytes = static_cast<SIZE_T>(runPages) * kPage64KiB;
        const bool runNoPendingUnmap =
            !state.deferredUnmap.HasOverlappingPending(runVa, runVa + runBytes);
        const bool runAllCommitted = section->AreSectionPagesCommitted(runSecOff, runBytes);

        // Single-pass alias check across the entire contiguous view span:
        // when no other section view overlaps [runSecOff, runSecOff + runBytes),
        // every page in the run is guaranteed writableAliasCount == 1 in O(1).
        bool runStrictlySingleAlias = false;
        if (runNoPendingUnmap && (view.viewAddr & (kPage64KiB - 1u)) == 0u &&
            (offInView & (kPage64KiB - 1u)) == 0u) {
            bool sawSelf = false;
            bool sawOther = false;
            ForEachSectionViewLocked(
                state, section, runSecOff, static_cast<UINT64>(runBytes),
                [&](UINT64 viewSecStart, const SectionViewRef& vref) noexcept {
                    if (vref.viewAddr == view.viewAddr &&
                        viewSecStart == view.sectionOffset &&
                        vref.viewSize == view.viewSize) {
                        sawSelf = true;
                    } else {
                        sawOther = true;
                    }
                });
            runStrictlySingleAlias = (sawSelf && !sawOther);
        }

        for (UINT32 k = 0u; k < runPages; ++k) {
            const uintptr_t va = runVa + static_cast<SIZE_T>(k) * kPage64KiB;
            const SIZE_T pageOffInView = offInView + static_cast<SIZE_T>(k) * kPage64KiB;
            const UINT64 secOff = runSecOff + static_cast<UINT64>(k) * kPage64KiB;
            if (!runNoPendingUnmap &&
                state.deferredUnmap.HasOverlappingPending(va, va + kPage64KiB)) {
                if (produced == 0u) outEntries[0].failReason = 4u;
                stopped = true;
                break;
            }
            if (!runAllCommitted && !section->AreSectionPagesCommitted(secOff, kPage64KiB)) {
                if (produced == 0u) outEntries[0].failReason = 5u;
                stopped = true;
                break;
            }

            const UINT64 firstPfn =
                static_cast<UINT64>(view.pfn) + static_cast<UINT64>(pageOffInView / kPage4KiB);
            const UINT64 lastPfn = firstPfn + static_cast<UINT64>(kPage64KiB / kPage4KiB) - 1ull;
            bool physOk = true;
            for (UINT64 pfn = firstPfn; pfn <= lastPfn;) {
                const PhysicalAllocChunk* cPtr = nullptr;
                if (chunkHint &&
                    pfn >= static_cast<UINT64>(chunkHint->firstPfn) &&
                    pfn < static_cast<UINT64>(chunkHint->endPfn)) {
                    cPtr = chunkHint;
                } else {
                    const auto chunkIt = std::upper_bound(
                        state.physicalChunks.begin(), state.physicalChunks.end(), pfn,
                        [](UINT64 value, const PhysicalAllocChunk& c) noexcept {
                            return value < static_cast<UINT64>(c.firstPfn);
                        });
                    if (chunkIt == state.physicalChunks.begin()) {
                        physOk = false;
                        break;
                    }
                    cPtr = &(*std::prev(chunkIt));
                    chunkHint = cPtr;
                }
                const PhysicalAllocChunk& c = *cPtr;
                if (pfn >= static_cast<UINT64>(c.endPfn) || c.pfnStride == 0u || c.section.get() != section) {
                    physOk = false;
                    break;
                }
                const ULONG_PTR cIdx =
                    static_cast<ULONG_PTR>((pfn - static_cast<UINT64>(c.firstPfn)) / c.pfnStride);
                if (!c.IsLiveIndex(cIdx)) {
                    physOk = false;
                    break;
                }
                const UINT64 basePfn =
                    static_cast<UINT64>(c.firstPfn) + static_cast<UINT64>(cIdx) * static_cast<UINT64>(c.pfnStride);
                const UINT64 expectedSecOff =
                    c.SectionOffsetForIndex(cIdx) + (pfn - basePfn) * static_cast<UINT64>(kPage4KiB);
                const UINT64 actualSecOff =
                    view.sectionOffset + (pfn - static_cast<UINT64>(view.pfn)) * static_cast<UINT64>(kPage4KiB);
                if (expectedSecOff != actualSecOff) {
                    physOk = false;
                    break;
                }
                const UINT64 remainInChunk = static_cast<UINT64>(c.pfnStride) - (pfn - basePfn);
                if (lastPfn - pfn < remainInChunk) {
                    break;
                }
                pfn = basePfn + static_cast<UINT64>(c.pfnStride);
            }
            if (!physOk) {
                if (produced == 0u) outEntries[0].failReason = 6u;
                stopped = true;
                break;
            }

            UINT32 aliasCount = 1u;
            UINT64 peerVa64 = 0ull;
            if (!runStrictlySingleAlias) {
                constexpr UINT32 kMaxTrackedOthers = 16u;
                UINT64 otherAliases[kMaxTrackedOthers]{};
                UINT32 otherCount = 0u;
                aliasCount = 0u;
                bool sawPrimary = false;
                bool invalidAlias = false;
                ForEachSectionViewLocked(
                    state, section, secOff, static_cast<UINT64>(kPage64KiB),
                    [&](UINT64 viewSecStart, const SectionViewRef& vref) noexcept {
                        const UINT64 viewSecEnd = viewSecStart + static_cast<UINT64>(vref.viewSize);
                        const UINT64 ovStart = (std::max)(viewSecStart, secOff);
                        const UINT64 ovEnd = (std::min)(viewSecEnd, secOff + static_cast<UINT64>(kPage64KiB));
                        if (ovStart >= ovEnd) {
                            return;
                        }
                        const uintptr_t aliasVa = vref.viewAddr + static_cast<uintptr_t>(ovStart - viewSecStart);
                        const SIZE_T ovBytes = static_cast<SIZE_T>(ovEnd - ovStart);
                        if (ovStart != secOff || ovBytes != kPage64KiB || (aliasVa & (kPage64KiB - 1u)) != 0u ||
                            state.deferredUnmap.HasOverlappingPending(aliasVa, aliasVa + ovBytes)) {
                            invalidAlias = true;
                            return;
                        }
                        const UINT64 aliasVa64 = static_cast<UINT64>(aliasVa);
                        if (aliasVa == va) {
                            if (!sawPrimary) {
                                sawPrimary = true;
                                ++aliasCount;
                            }
                            return;
                        }
                        for (UINT32 oi = 0u; oi < otherCount; ++oi) {
                            if (otherAliases[oi] == aliasVa64) {
                                return;
                            }
                        }
                        if (otherCount < kMaxTrackedOthers) {
                            otherAliases[otherCount++] = aliasVa64;
                        }
                        ++aliasCount;
                    });
                if (invalidAlias) {
                    if (produced == 0u) outEntries[0].failReason = 7u;
                    stopped = true;
                    break;
                }
                if (aliasCount == 0u || !sawPrimary) {
                    if (produced == 0u) outEntries[0].failReason = 9u;
                    stopped = true;
                    break;
                }
                if (aliasCount == 2u && otherCount == 1u) {
                    peerVa64 = otherAliases[0];
                }
            }

            outEntries[produced].physicalId = firstPfn;
            outEntries[produced].sectionMapEpoch = section->QueryPageMapEpoch(secOff);
            if constexpr (kWritePeer) {
                outEntries[produced].peerPageVa64k = peerVa64;
            }
            outEntries[produced].writableAliasCount = aliasCount;
            outEntries[produced].failReason = 0u;
            ++produced;
        }
    }

    *outCount = produced;
    if (outMappingGeneration) *outMappingGeneration = mapGen;
    return produced > 0u ? TRUE : FALSE;
}

} // namespace

extern "C" {

__declspec(dllexport) BOOL WINAPI XMemCompatQueryPageGuardInfoBatch(
    UINT64 startPageVa64k,
    UINT32 maxPages,
    XMemCompatPageGuardBatchEntry* outEntries,
    UINT32* outCount,
    UINT64* outMappingGeneration) {
    return QueryPageGuardInfoBatchImpl<XMemCompatPageGuardBatchEntry, false>(
        startPageVa64k, maxPages, outEntries, outCount, outMappingGeneration);
}

__declspec(dllexport) BOOL WINAPI XMemCompatQueryPageGuardInfoBatchV2(
    UINT64 startPageVa64k,
    UINT32 maxPages,
    XMemCompatPageGuardBatchEntryV2* outEntries,
    UINT32* outCount,
    UINT64* outMappingGeneration) {
    return QueryPageGuardInfoBatchImpl<XMemCompatPageGuardBatchEntryV2, true>(
        startPageVa64k, maxPages, outEntries, outCount, outMappingGeneration);
}

__declspec(dllexport) BOOL WINAPI XMemCompatQueryPageGuardInfoEx(
    UINT64 pageVa64k,
    UINT64* outPhysicalId,
    UINT64* outAliasPages64k,
    UINT32 maxAliasPages,
    UINT32* outWritableAliasCount,
    UINT64* outSectionMapEpoch,
    UINT64* outMappingGeneration,
    UINT32* outFailReason) {
    return QueryPageGuardInfoInternal(
        pageVa64k, outPhysicalId, outAliasPages64k, maxAliasPages,
        outWritableAliasCount, outSectionMapEpoch, outMappingGeneration, outFailReason);
}

__declspec(dllexport) BOOL WINAPI XMemCompatQueryPageGuardInfo(
    UINT64 pageVa64k,
    UINT64* outPhysicalId,
    UINT64* outPeerPageVa64k,
    UINT32* outWritableAliasCount,
    UINT64* outSectionMapEpoch,
    UINT64* outMappingGeneration) {
    if (outPeerPageVa64k) *outPeerPageVa64k = 0ull;
    UINT64 aliases[2]{};
    UINT32 aliasCount = 0u;
    const BOOL ok = QueryPageGuardInfoInternal(
        pageVa64k, outPhysicalId, aliases, 2u, &aliasCount,
        outSectionMapEpoch, outMappingGeneration, nullptr);
    if (outWritableAliasCount) *outWritableAliasCount = aliasCount;
    if (ok && outPeerPageVa64k && aliasCount == 2u) {
        *outPeerPageVa64k = aliases[1];
    }
    return ok;
}

} // extern "C"
