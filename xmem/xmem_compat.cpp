#include "xmem_internal.h"
#include "../common/scarlett_page_mapping_abi.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>

using namespace pc_compat::xmem;

struct XMemCompatPhysicalLayoutLease {
    struct Span {
        std::shared_ptr<SectionBlock> section;
        UINT64 titleVa;
        SIZE_T bytes;
        UINT64 firstPfn;
        UINT64 sectionOffset;
        uintptr_t viewBase;
        UINT64 viewSerial;
        UINT64 physicalFreeSerial;
    };
    struct Window {
        UINT64 titleVa;
        UINT64 bytes;
        size_t firstSpan;
        size_t spanCount;
    };
    std::vector<Span> spans;
    std::vector<Window> windows;
};

namespace {

struct CompatSectionRun {
    std::shared_ptr<SectionBlock> section;
    UINT64 sectionOffset = 0;
    SIZE_T byteLength = 0;
};

constexpr size_t kSmallCompatRuns = 8u;

bool TryReadPageNumber(const ULONG_PTR* pages, SIZE_T index, ULONG_PTR& out) noexcept {
    __try {
        out = pages[index];
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                             : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool CollectCompatSectionRuns(
    XMemState& state,
    const ULONG_PTR* pageArray,
    SIZE_T pageCount,
    UINT16 pageOffsetBytes,
    SIZE_T byteCount,
    CompatSectionRun (&smallRuns)[kSmallCompatRuns],
    size_t& outSmallCount,
    std::vector<CompatSectionRun>& outHeapRuns,
    ULONG_PTR& outFirstPfn,
    SIZE_T& outFirstPageSize,
    SIZE_T& outUsedPages) {
    outSmallCount = 0u;
    outHeapRuns.clear();
    outFirstPfn = 0u;
    outFirstPageSize = 0u;
    outUsedPages = 0u;
    if (byteCount == 0) {
        return true;
    }
    if (!pageArray || pageCount == 0) {
        return false;
    }

    const auto getLastRun = [&]() noexcept -> CompatSectionRun* {
        if (!outHeapRuns.empty()) {
            return &outHeapRuns.back();
        }
        if (outSmallCount > 0u) {
            return &smallRuns[outSmallCount - 1u];
        }
        return nullptr;
    };
    const auto pushRun = [&](const std::shared_ptr<SectionBlock>& sec, UINT64 secOff, SIZE_T len) {
        if (outHeapRuns.empty() && outSmallCount < kSmallCompatRuns) {
            smallRuns[outSmallCount++] = CompatSectionRun{sec, secOff, len};
        } else {
            if (outHeapRuns.empty()) {
                outHeapRuns.reserve(kSmallCompatRuns * 2u);
                for (size_t s = 0u; s < outSmallCount; ++s) {
                    outHeapRuns.push_back(std::move(smallRuns[s]));
                }
                outSmallCount = 0u;
            }
            outHeapRuns.push_back(CompatSectionRun{sec, secOff, len});
        }
    };

    SrwSharedLock guard(state.physicalLock);
    const PhysicalAllocChunk* chunkHint = nullptr;
    SIZE_T covered = 0;
    for (SIZE_T i = 0; i < pageCount && covered < byteCount; ++i) {
        ULONG_PTR pfn = 0u;
        // Resolve every required PFN before transferring bytes or invoking callbacks.
        if (!TryReadPageNumber(pageArray, i, pfn)) {
            return false;
        }
        ULONG_PTR idx = 0;
        const PhysicalAllocChunk* chunk = FindPhysicalPageLocked(state, pfn, chunkHint, idx);
        if (!chunk || !chunk->section || !chunk->section->handle) {
            if (IsXMemTraceEnabled()) {
                static std::atomic<UINT64> s_missCount{0};
                const UINT64 missIdx = s_missCount.fetch_add(1, std::memory_order_relaxed) + 1;
                if (missIdx <= 16 || (missIdx & (missIdx - 1)) == 0) {
                    pc_compat::Trace("[pc_compat][xmem] CompatPhysPage missing pfn=0x%llX idx=%zu/%zu off=0x%X bytes=0x%zX (#%llu)",
                                     static_cast<unsigned long long>(pfn), i, pageCount,
                                     static_cast<unsigned>(pageOffsetBytes), byteCount,
                                     static_cast<unsigned long long>(missIdx));
                }
            }
            return false;
        }
        const SIZE_T pSize = chunk->pageSize;
        const SIZE_T offInPage = (i == 0) ? static_cast<SIZE_T>(pageOffsetBytes) : 0u;
        if (offInPage >= pSize) {
            return false;
        }
        if (i == 0) {
            outFirstPfn = pfn;
            outFirstPageSize = pSize;
        }
        const UINT64 secOff = chunk->SectionOffsetForIndex(idx) + offInPage;
        const SIZE_T takeBytes = (std::min)(byteCount - covered, pSize - offInPage);
        CompatSectionRun* last = getLastRun();
        if (last &&
            last->section.get() == chunk->section.get() &&
            last->sectionOffset + last->byteLength == secOff) {
            last->byteLength += takeBytes;
        } else {
            pushRun(chunk->section, secOff, takeBytes);
        }
        covered += takeBytes;
        ++outUsedPages;
    }
    return covered >= byteCount;
}

BOOL TransferCompatPhysicalPages(
    const ULONG_PTR* pageArray,
    SIZE_T pageCount,
    UINT16 pageOffsetBytes,
    void* buffer,
    SIZE_T byteCount,
    bool isWrite) {
    if (byteCount == 0) {
        return TRUE;
    }
    if (!pageArray || !buffer || pageCount == 0) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    CompatSectionRun smallRuns[kSmallCompatRuns]{};
    size_t smallRunCount = 0u;
    std::vector<CompatSectionRun> heapRuns;
    ULONG_PTR firstPfn = 0u;
    SIZE_T firstPageSize = 0u;
    SIZE_T usedPages = 0u;
    if (!CollectCompatSectionRuns(
            State(), pageArray, pageCount, pageOffsetBytes, byteCount,
            smallRuns, smallRunCount, heapRuns, firstPfn, firstPageSize, usedPages)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const CompatSectionRun* runs = heapRuns.empty() ? smallRuns : heapRuns.data();
    const size_t runCount = heapRuns.empty() ? smallRunCount : heapRuns.size();

    auto* bufBytes = static_cast<uint8_t*>(buffer);
    SIZE_T bufPos = 0;
    for (size_t runIdx = 0u; runIdx < runCount && bufPos < byteCount; ++runIdx) {
        const auto& run = runs[runIdx];
        const UINT64 runSecOff = run.sectionOffset;
        const SIZE_T runBytes = run.byteLength;

        if (runSecOff > static_cast<UINT64>(run.section->totalBytes) ||
            runBytes > run.section->totalBytes - static_cast<SIZE_T>(runSecOff)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }

        uint8_t* persistentBase = run.section->EnsurePersistentView();
        if (persistentBase) {
            if (run.section->demandCommit) {
                const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(persistentBase);
                if (!run.section->CommitViewRange(
                        baseAddr,
                        run.section->totalBytes,
                        0ull,
                        baseAddr + static_cast<SIZE_T>(runSecOff),
                        runBytes,
                        PAGE_READWRITE)) {
                    return FALSE;
                }
            }
            auto* viewBytes = persistentBase + static_cast<SIZE_T>(runSecOff);
            if (isWrite) {
                std::memcpy(viewBytes, bufBytes + bufPos, runBytes);
            } else {
                std::memcpy(bufBytes + bufPos, viewBytes, runBytes);
            }
        } else {
            const SIZE_T gran = (std::max)(static_cast<SIZE_T>(kPage64KiB), Api().allocationGranularity);
            const UINT64 alignedOff = (runSecOff / gran) * gran;
            const SIZE_T delta = static_cast<SIZE_T>(runSecOff - alignedOff);
            const SIZE_T mapLen = delta + runBytes;
            void* view = MapViewOfFile(
                run.section->handle,
                isWrite ? FILE_MAP_WRITE : FILE_MAP_READ,
                static_cast<DWORD>(alignedOff >> 32u),
                static_cast<DWORD>(alignedOff & 0xFFFFFFFFu),
                mapLen);
            if (!view) {
                return FALSE;
            }
            if (run.section->demandCommit) {
                const uintptr_t viewAddr = reinterpret_cast<uintptr_t>(view);
                if (!run.section->CommitViewRange(
                        viewAddr,
                        mapLen,
                        alignedOff,
                        viewAddr + delta,
                        runBytes,
                        isWrite ? PAGE_READWRITE : PAGE_READONLY)) {
                    const DWORD err = GetLastError();
                    UnmapViewOfFile(view);
                    SetLastError(err);
                    return FALSE;
                }
            }
            auto* viewBytes = static_cast<uint8_t*>(view) + delta;
            if (isWrite) {
                std::memcpy(viewBytes, bufBytes + bufPos, runBytes);
            } else {
                std::memcpy(bufBytes + bufPos, viewBytes, runBytes);
            }
            UnmapViewOfFile(view);
        }
        bufPos += runBytes;
    }

    if (isWrite) {
        if (IsXMemAuditEnabled()) {
            uint64_t first8 = 0ull;
            const SIZE_T copyLen = (std::min<SIZE_T>)(byteCount, sizeof(first8));
            if (copyLen > 0u) {
                std::memcpy(&first8, buffer, copyLen);
            }
            RecordXMemAudit(
                pc_compat::kXMemOpCompatWritePhys,
                0ull,
                static_cast<uint64_t>(firstPfn),
                first8,
                static_cast<uint32_t>(pageOffsetBytes),
                static_cast<uint32_t>(byteCount));
        }
        if (IsXMemTraceEnabled()) {
            static std::atomic<UINT64> s_writeOkCount{0};
            const UINT64 idx = s_writeOkCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (idx <= 16 || (idx & (idx - 1)) == 0) {
                uintptr_t mappedVa = 0;
                DWORD mappedProt = 0;
                {
                    auto& st = State();
                    SrwSharedLock g(st.mappingLock);
                    for (const auto& [addr, m] : st.activeMappings) {
                        const ULONG_PTR stride = static_cast<ULONG_PTR>(m.pageSize / kPage4KiB);
                        if (stride > 0 && firstPfn >= m.pfn && firstPfn < m.pfn + m.pageCount * stride &&
                            ((firstPfn - m.pfn) % stride) == 0) {
                            mappedVa = addr + static_cast<uintptr_t>((firstPfn - m.pfn) / stride) * m.pageSize;
                            mappedProt = m.viewProtect;
                            break;
                        }
                    }
                }
                pc_compat::Trace("[pc_compat][xmem] CompatWritePhysPages #%llu pages=%zu off=0x%X bytes=0x%zX pfn0=0x%llX pSize=0x%zX mappedVa=0x%llX prot=0x%lX",
                                 static_cast<unsigned long long>(idx), usedPages,
                                 static_cast<unsigned>(pageOffsetBytes), byteCount,
                                 static_cast<unsigned long long>(firstPfn),
                                 firstPageSize,
                                 static_cast<unsigned long long>(mappedVa), mappedProt);
            }
        }
    }
    return TRUE;
}

using namespace pc_compat::page_mapping;
constexpr UINT32 kMaxGpuPageMapRanges = 1u << 20;
constexpr SIZE_T kMaxGpuPageMapTotalOps = 1u << 22;

bool TryCopyMemorySeh(void* dst, const void* src, SIZE_T byteCount) noexcept {
    if (byteCount == 0u) {
        return true;
    }
    if (!dst || !src) {
        return false;
    }
    __try {
        std::memcpy(dst, src, byteCount);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                             : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

struct CopiedVmRange {
    uintptr_t dstGpuVa = 0;
    SIZE_T opsOffset = 0;
    UINT32 numOps = 0;
    UINT64 totalPages = 0;
    uintptr_t ownerRegionBase = 0;
    uintptr_t regionEnd = 0;
    PlaceholderRegion* ownerRegion = nullptr;
};

struct VmBatchInterval {
    uintptr_t endVa = 0;
    uintptr_t ownerRegionBase = 0;
    uintptr_t regionEnd = 0;
    PlaceholderRegion* ownerRegion = nullptr;
    size_t resolvedStart = 0;
    bool isMap = false;
};

struct GpuPageMapBatchScratch {
    static constexpr size_t kMaxRetainedRanges = 1024u;
    static constexpr size_t kMaxRetainedOps = 8192u;

    std::vector<ScarlettVmRange> rawRanges;
    std::vector<CopiedVmRange> ranges;
    std::vector<ScarlettVmMappingOp> allOps;
    std::vector<ResolvedPhysPage> resolvedMapPages;
    std::vector<std::shared_ptr<SectionBlock>> pinnedSections;
    std::vector<std::pair<uintptr_t, VmBatchInterval>> batchIntervals;

    void ResetForCall() noexcept {
        rawRanges.clear();
        ranges.clear();
        allOps.clear();
        resolvedMapPages.clear();
        pinnedSections.clear();
        batchIntervals.clear();
    }

    void TrimAndReleaseRefs() noexcept {
        // Never retain SectionBlock shared_ptrs across calls in thread-local storage.
        pinnedSections.clear();
        if (rawRanges.capacity() > kMaxRetainedRanges) {
            std::vector<ScarlettVmRange>().swap(rawRanges);
        }
        if (ranges.capacity() > kMaxRetainedRanges) {
            std::vector<CopiedVmRange>().swap(ranges);
        }
        if (allOps.capacity() > kMaxRetainedOps) {
            std::vector<ScarlettVmMappingOp>().swap(allOps);
        }
        if (resolvedMapPages.capacity() > kMaxRetainedOps) {
            std::vector<ResolvedPhysPage>().swap(resolvedMapPages);
        }
        if (batchIntervals.capacity() > kMaxRetainedOps) {
            std::vector<std::pair<uintptr_t, VmBatchInterval>>().swap(batchIntervals);
        }
    }
};

GpuPageMapBatchScratch& GetThreadLocalGpuBatchScratch() noexcept {
    thread_local GpuPageMapBatchScratch s_scratch;
    return s_scratch;
}

bool TryObserveMappingGeneration(UINT64& generation) noexcept {
    const uint64_t freeSequence = g_xmemPhysicalFreeSeq.load(std::memory_order_acquire);
    if ((freeSequence & 1ull) != 0ull) {
        return false;
    }
    const uint64_t sequence = g_xmemMappingBatchSeq.load(std::memory_order_acquire);
    if ((sequence & 1ull) != 0ull) {
        return false;
    }

    const uint64_t observed = g_xmemMappingGen.load(std::memory_order_acquire);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (g_xmemMappingBatchSeq.load(std::memory_order_acquire) != sequence ||
        g_xmemPhysicalFreeSeq.load(std::memory_order_acquire) != freeSequence) {
        return false;
    }
    generation = observed;
    return true;
}

bool HasOverlappingActiveMappingLocked(
    const XMemState& state,
    uintptr_t start,
    uintptr_t end) noexcept {
    if (start >= end || state.activeMappings.empty()) {
        return false;
    }
    auto it = state.activeMappings.upper_bound(start);
    if (it != state.activeMappings.begin()) {
        --it;
    }
    while (it != state.activeMappings.end() && it->first < end) {
        if (it->first + it->second.viewSize > start) {
            return true;
        }
        ++it;
    }
    return false;
}

bool IsPageAlreadyIdenticallyMappedLocked(
    const XMemState& state,
    uintptr_t dstVa,
    const ResolvedPhysPage& page,
    uintptr_t expectedOwnerBase,
    const ActiveMappingRecord*& cachedExistingMap) noexcept {
    const ActiveMappingRecord* m = cachedExistingMap;
    if (!m || dstVa < m->viewAddr || dstVa >= m->viewAddr + m->viewSize) {
        const auto existingIt = FindMappingContainingLocked(state, dstVa);
        if (existingIt == state.activeMappings.end()) {
            cachedExistingMap = nullptr;
            return false;
        }
        m = &existingIt->second;
        cachedExistingMap = m;
    }

    if (!m->placeholderBacked ||
        m->ownerRegionBase != expectedOwnerBase ||
        m->pageSize != kPage64KiB ||
        page.pageSize != kPage64KiB ||
        m->section.get() != page.section ||
        m->viewProtect != page.win32Protect) {
        return false;
    }

    const SIZE_T offsetInView = dstVa - m->viewAddr;
    if ((offsetInView % kPage64KiB) != 0u || offsetInView + kPage64KiB > m->viewSize) {
        return false;
    }
    const ULONG_PTR pageOffset = static_cast<ULONG_PTR>(offsetInView / kPage64KiB);
    if (pageOffset >= m->pageCount) {
        return false;
    }
    constexpr ULONG_PTR kStride64KiB = static_cast<ULONG_PTR>(kPage64KiB / kPage4KiB);
    return m->pfn + pageOffset * kStride64KiB == page.pfn &&
           m->sectionOffset + static_cast<UINT64>(offsetInView) == page.sectionOffset;
}

uint32_t PinCompatSection(
    std::vector<std::shared_ptr<SectionBlock>>& pinnedSections,
    const std::shared_ptr<SectionBlock>& section,
    const SectionBlock*& lastRaw,
    uint32_t& lastIdx) {
    const SectionBlock* raw = section.get();
    if (raw == lastRaw && !pinnedSections.empty()) {
        return lastIdx;
    }
    for (size_t i = 0u; i < pinnedSections.size(); ++i) {
        if (pinnedSections[i].get() == raw) {
            lastRaw = raw;
            lastIdx = static_cast<uint32_t>(i);
            return lastIdx;
        }
    }
    pinnedSections.push_back(section);
    lastRaw = raw;
    lastIdx = static_cast<uint32_t>(pinnedSections.size() - 1u);
    return lastIdx;
}

bool ResolvePoolCPageLocked(
    const XMemState& state,
    uintptr_t srcPoolBaseVa,
    UINT64 srcPoolPageCount,
    UINT64 pageIndex,
    const ActiveMappingRecord*& cachedSrcMap,
    const PhysicalAllocChunk*& physChunkHint,
    std::vector<std::shared_ptr<SectionBlock>>& pinnedSections,
    const SectionBlock*& lastPinnedRaw,
    uint32_t& lastPinIdx,
    ResolvedPhysPage& outPage) {
    if (srcPoolBaseVa == 0 || pageIndex >= static_cast<UINT64>(srcPoolPageCount)) {
        return false;
    }
    if (pageIndex > ((std::numeric_limits<uintptr_t>::max)() - srcPoolBaseVa) / kPage64KiB) {
        return false;
    }
    const uintptr_t srcPageVa = srcPoolBaseVa + static_cast<uintptr_t>(pageIndex) * kPage64KiB;

    const ActiveMappingRecord* srcMap = cachedSrcMap;
    if (!srcMap || srcPageVa < srcMap->viewAddr || srcPageVa >= srcMap->viewAddr + srcMap->viewSize) {
        const auto mapIt = FindMappingContainingLocked(state, srcPageVa);
        if (mapIt == state.activeMappings.end()) {
            return false;
        }
        srcMap = &mapIt->second;
        cachedSrcMap = srcMap;
    }

    if (srcMap->pageSize == 0 || ((srcPageVa - srcMap->viewAddr) % kPage64KiB) != 0u) {
        return false;
    }

    const SIZE_T offsetInView = srcPageVa - srcMap->viewAddr;
    if (srcMap->pageSize == kPage64KiB) {
        constexpr ULONG_PTR kStride64KiB = static_cast<ULONG_PTR>(kPage64KiB / kPage4KiB);
        const ULONG_PTR pageOffsetInView = static_cast<ULONG_PTR>(offsetInView / kPage64KiB);
        if (pageOffsetInView >= srcMap->pageCount) {
            return false;
        }
        const ULONG_PTR pfn = srcMap->pfn + pageOffsetInView * kStride64KiB;
        ULONG_PTR chunkIdx = 0;
        const PhysicalAllocChunk* chunk = FindPhysicalPageLocked(state, pfn, physChunkHint, chunkIdx);
        if (!chunk ||
            !chunk->section ||
            !chunk->section->handle ||
            chunk->pageSize != kPage64KiB) {
            return false;
        }
        outPage.pfn = pfn;
        outPage.section = chunk->section.get();
        outPage.sectionOffset = chunk->SectionOffsetForIndex(chunkIdx);
        outPage.pageSize = kPage64KiB;
        outPage.win32Protect = chunk->win32Protect;
        outPage.originalFlags = chunk->originalFlags;
        outPage.allocationCaller = chunk->allocationCaller;
        outPage.sectionPinIdx = PinCompatSection(pinnedSections, chunk->section, lastPinnedRaw, lastPinIdx);
    } else if (srcMap->pageSize > kPage64KiB && (srcMap->pageSize % kPage64KiB) == 0u) {
        const ULONG_PTR largePageIdx = static_cast<ULONG_PTR>(offsetInView / srcMap->pageSize);
        if (largePageIdx >= srcMap->pageCount) {
            return false;
        }
        const SIZE_T subOffset = offsetInView % srcMap->pageSize;
        const ULONG_PTR largeStride = static_cast<ULONG_PTR>(srcMap->pageSize / kPage4KiB);
        const ULONG_PTR largePfn = srcMap->pfn + largePageIdx * largeStride;
        ULONG_PTR chunkIdx = 0;
        const PhysicalAllocChunk* chunk = FindPhysicalPageLocked(state, largePfn, physChunkHint, chunkIdx);
        if (!chunk ||
            !chunk->section ||
            !chunk->section->handle ||
            subOffset + kPage64KiB > chunk->pageSize) {
            return false;
        }
        const UINT64 baseSecOff = chunk->SectionOffsetForIndex(chunkIdx);
        if (baseSecOff + static_cast<UINT64>(subOffset) + kPage64KiB > chunk->section->totalBytes) {
            return false;
        }
        outPage.pfn = largePfn + static_cast<ULONG_PTR>(subOffset / kPage4KiB);
        outPage.section = chunk->section.get();
        outPage.sectionOffset = baseSecOff + static_cast<UINT64>(subOffset);
        outPage.pageSize = kPage64KiB;
        outPage.win32Protect = chunk->win32Protect;
        outPage.originalFlags = chunk->originalFlags;
        outPage.allocationCaller = chunk->allocationCaller;
        outPage.sectionPinIdx = PinCompatSection(pinnedSections, chunk->section, lastPinnedRaw, lastPinIdx);
    } else {
        return false;
    }

    // Map Pool B views as PAGE_READWRITE (or preserve PAGE_EXECUTE_READWRITE) so CPU UMA readers
    // like d3d12_xs.dll can read mapped pages directly without AV and with zero COW commit charge.
    if (outPage.win32Protect != PAGE_READWRITE && outPage.win32Protect != PAGE_EXECUTE_READWRITE) {
        outPage.win32Protect = PAGE_READWRITE;
    }
    return true;
}

// Resolve an exact physical identity while mappingLock is held (and physicalLock
// when physicalLockHeld is true; otherwise physicalLock is acquired lazily only
// after activeMappings confirms a physical view, preserving mappingLock -> physicalLock).
// PFNs are never reused; a freed PFN is invalid even if an OS view remains.
bool IsSectionPfnRangeLiveLocked(const XMemState& state, const SectionBlock& section,
                                 UINT64 firstPfn, UINT64 sectionOffset, SIZE_T bytes) noexcept {
    const UINT64 inPage = sectionOffset % kPage4KiB;
    const UINT64 pageOffset = sectionOffset - inPage;
    const UINT64 lastPfn = firstPfn + (inPage + bytes - 1u) / kPage4KiB;
    for (UINT64 pfn = firstPfn; pfn <= lastPfn;) {
        const auto chunk = std::upper_bound(state.physicalChunks.begin(), state.physicalChunks.end(), pfn,
            [](UINT64 value, const PhysicalAllocChunk& c) { return value < c.firstPfn; });
        if (chunk == state.physicalChunks.begin()) return false;
        const auto& c = *std::prev(chunk);
        if (pfn >= c.endPfn || !c.pfnStride || c.section.get() != &section) return false;
        const auto idx = (pfn - c.firstPfn) / c.pfnStride;
        if (!c.IsLiveIndex(idx)) return false;
        const UINT64 basePfn = c.firstPfn + idx * c.pfnStride;
        const UINT64 expected = c.SectionOffsetForIndex(idx) + (pfn - basePfn) * kPage4KiB;
        if (expected != pageOffset + (pfn - firstPfn) * kPage4KiB) return false;
        if (lastPfn - pfn < c.pfnStride - (pfn - basePfn)) break;
        pfn = basePfn + c.pfnStride;
    }
    return true;
}

using ActiveMappingIterator = decltype(XMemState::activeMappings)::const_iterator;

// 1 = tracked physical range, 0 = ordinary CPU allocation, -1 = invalid.
int QueryMappedIdentityLocked(XMemState& state, UINT64 titleVa, UINT64 cpuVa,
                              SIZE_T bytes, UINT64& identity,
                              bool physicalLockHeld = true,
                              bool requireCommitted = true,
                              const ActiveMappingIterator* knownMapping = nullptr) noexcept {
    identity = 0;
    if (!titleVa || !cpuVa || !bytes || bytes > UINTPTR_MAX - cpuVa ||
        bytes > UINTPTR_MAX - titleVa) return -1;
    const auto mapping = knownMapping ? *knownMapping :
        FindPoolMappingContainingLocked(state, static_cast<uintptr_t>(cpuVa));
    if (mapping == state.activeMappings.end()) {
        if (titleVa != cpuVa || FindPlaceholderRegionContainingLocked(state, cpuVa) ||
            state.deferredUnmap.HasOverlappingPending(cpuVa, cpuVa + bytes))
            return -1;
        const auto next = state.activeMappings.lower_bound(static_cast<uintptr_t>(cpuVa));
        if (next != state.activeMappings.end() && next->first < cpuVa + bytes) return -1;
        return 0;
    }
    if (titleVa != cpuVa) {
        // The title alias must be entirely unmapped, not just its first byte.
        // Preserve the current pool translation contract; a direct mapping
        // anywhere in the requested range takes precedence.
        const auto* titlePool = FindPlaceholderRegionContainingLocked(state, titleVa);
        const auto* cpuPool = FindPlaceholderRegionContainingLocked(state, cpuVa);
        if (!titlePool || !cpuPool || titlePool->totalSize != cpuPool->totalSize ||
            titleVa - titlePool->baseAddr != cpuVa - cpuPool->baseAddr ||
            bytes > titlePool->totalSize - (titleVa - titlePool->baseAddr)) return -1;
        uintptr_t knownUnmappedEnd = 0u;
        if (FindPoolMappingContainingLocked(state, titleVa, titlePool, knownUnmappedEnd) !=
            state.activeMappings.end()) return -1;
        if (titleVa + bytes > knownUnmappedEnd) {
            const auto next = state.activeMappings.lower_bound(static_cast<uintptr_t>(titleVa));
            if (next != state.activeMappings.end() && next->first < titleVa + bytes) return -1;
        }
    }
    if (state.deferredUnmap.HasOverlappingPending(cpuVa, cpuVa + bytes) ||
        state.deferredUnmap.HasOverlappingPending(titleVa, titleVa + bytes)) return -1;

    struct LazyPhysicalSharedGuard {
        pc_compat::SrwLock* lock = nullptr;
        explicit LazyPhysicalSharedGuard(pc_compat::SrwLock* target) noexcept : lock(target) {
            if (lock) lock->lock_shared();
        }
        ~LazyPhysicalSharedGuard() {
            if (lock) lock->unlock_shared();
        }
    } physicalGuard{physicalLockHeld ? nullptr : &state.physicalLock};

    // Physical identity is independent of OS view splitting/coalescing.
    // Require one continuous PFN/section byte range, with every allocation
    // live and committed. The first PFN alone cannot certify later bytes.
    const auto& firstView = mapping->second;
    const UINT64 firstOffset = cpuVa - firstView.viewAddr;
    if (!firstView.section) return -1;
    const UINT64 firstPfn = firstView.pfn + firstOffset / kPage4KiB;
    const UINT64 firstSectionOffset = firstView.sectionOffset + firstOffset;
    const UINT64 firstPageOffset = firstOffset % kPage4KiB;
    const auto* section = firstView.section.get();
    const UINT64 end = cpuVa + bytes;

    // Mapping entries stay ordered and stable while mappingLock is held.
    // After consuming the first view, a following view must start at the
    // cursor to cover the range without a gap.
    auto it = mapping;
    for (UINT64 cursor = cpuVa; cursor < end;) {
        const auto& view = it->second;
        const UINT64 offset = cursor - view.viewAddr;
        if (view.section.get() != section || offset >= view.viewSize) return -1;
        const UINT64 span = (std::min)(end - cursor, UINT64{view.viewSize} - offset);
        const UINT64 delta = cursor - cpuVa;
        const UINT64 viewOffset = view.sectionOffset + offset;
        const UINT64 pfnBegin = view.pfn + offset / kPage4KiB;
        if (viewOffset != firstSectionOffset + delta ||
            pfnBegin != firstPfn + (firstPageOffset + delta) / kPage4KiB ||
            (requireCommitted && !section->AreSectionPagesCommitted(viewOffset, span)) ||
            !IsSectionPfnRangeLiveLocked(state, *section, pfnBegin, viewOffset, span)) return -1;
        cursor += span;
        if (cursor < end && (++it == state.activeMappings.end() || it->first != cursor)) return -1;
    }
    identity = firstPfn;
    return 1;
}

// The fast bitmap has a fixed number of slots. A pool outside that table
// still has exactly the same direct/alias semantics, including mixed ranges.
// mappingLock protects the segment map while it is inspected.
DWORD QueryUmaRangeSlowLocked(const XMemState& state, UINT64 titleVa,
                              SIZE_T bytes, UINT64* outCpuVa) noexcept {
    auto it = state.placeholderRegions.upper_bound(static_cast<uintptr_t>(titleVa));
    if (it == state.placeholderRegions.begin()) return 0;
    --it;
    const auto& region = it->second;
    const UINT64 offset = titleVa - region.baseAddr;
    if (offset >= region.totalSize) return 0;
    if (bytes > region.totalSize - offset) return MEM_RESERVE;

    enum class Coverage { None, Partial, All };
    const auto coverage = [bytes](const PlaceholderRegion& pool, UINT64 start) noexcept {
        const UINT64 end = start + bytes;
        auto segment = pool.segments.upper_bound(static_cast<uintptr_t>(start));
        if (segment != pool.segments.begin()) --segment;
        UINT64 covered = 0;
        for (; segment != pool.segments.end() && segment->first < end; ++segment) {
            const auto& value = segment->second;
            if (!value.isMapped || value.isPendingUnmap) continue;
            const UINT64 lo = (std::max)(start, static_cast<UINT64>(segment->first));
            const UINT64 hi = (std::min)(end, static_cast<UINT64>(segment->first) + value.size);
            if (hi > lo) covered += hi - lo;
        }
        return covered == bytes ? Coverage::All :
            (covered ? Coverage::Partial : Coverage::None);
    };
    const auto direct = coverage(region, titleVa);
    if (direct == Coverage::All) {
        if (outCpuVa) *outCpuVa = titleVa;
        return MEM_COMMIT;
    }
    if (direct == Coverage::Partial) return MEM_RESERVE;
    for (const auto& [base, peer] : state.placeholderRegions) {
        if (base == region.baseAddr || peer.totalSize != region.totalSize) continue;
        if (coverage(peer, base + offset) == Coverage::All) {
            if (outCpuVa) *outCpuVa = base + offset;
            return MEM_COMMIT;
        }
    }
    return MEM_RESERVE;
}

DWORD QueryUmaRange(UINT64 titleVa, SIZE_T bytes, UINT64* outCpuVa) noexcept {
    if (outCpuVa) *outCpuVa = titleVa;
    if (!titleVa || !bytes || bytes > UINTPTR_MAX - titleVa) return 0;
    SIZE_T fastPoolSize = 0u;
    const DWORD fast = QueryFastUmaRangeLockFree(titleVa, bytes, outCpuVa, nullptr, &fastPoolSize);
    if (fast == MEM_COMMIT || !HasNonFastPlaceholderPools()) return fast;
    auto& state = State();
    // Heap/stack/fast-pool addresses cannot be resolved by the slow table; skip mappingLock
    // so translation never waits behind an exclusive remap batch.
    if (!NeedsSlowUmaQueryLockFree(state, static_cast<uintptr_t>(titleVa), bytes, fast, fastPoolSize)) return fast;
    SrwSharedLock guard(state.mappingLock);
    return QueryUmaRangeSlowLocked(state, titleVa, bytes, outCpuVa);
}

DWORD QueryUmaRangeForSnapshotLocked(
    const XMemState& state, UINT64 titleVa, SIZE_T bytes,
    bool hasSlowPools, UINT64& cpuVa, SIZE_T* aliasProbeBytes = nullptr) noexcept {
    cpuVa = titleVa;
    SIZE_T fastPoolSize = 0u;
    const DWORD fast = QueryFastUmaRangeLockFree(titleVa, bytes, &cpuVa, nullptr, &fastPoolSize);
    if (fast != MEM_COMMIT && hasSlowPools &&
        NeedsSlowUmaQueryLockFree(state, static_cast<uintptr_t>(titleVa), bytes, fast, fastPoolSize)) {
        // The slow pool segment map can distinguish mappings within a
        // 64 KiB bitmap slot. Alias discovery observes each physical page.
        if (aliasProbeBytes) {
            bytes = (std::min<SIZE_T>)(bytes, kPage4KiB - (titleVa & (kPage4KiB - 1ull)));
            *aliasProbeBytes = bytes;
        }
        return QueryUmaRangeSlowLocked(state, titleVa, bytes, &cpuVa);
    }
    return fast;
}

template <typename Visit>
void VisitLivePhysicalPiecesLocked(
    XMemState& state, UINT64 titleVa, UINT64 cpuVa, SIZE_T bytes,
    Visit& visit, const ActiveMappingIterator* knownMapping = nullptr) {
    const auto mapping = knownMapping ? *knownMapping :
        FindPoolMappingContainingLocked(state, static_cast<uintptr_t>(cpuVa));
    UINT64 pfn = 0u;
    // Section commitment changes CPU accessibility, but does not change
    // which live physical bytes a native GPU buffer represents.
    if (QueryMappedIdentityLocked(
            state, titleVa, cpuVa, bytes, pfn, /*physicalLockHeld=*/true,
            /*requireCommitted=*/false, &mapping) == 1 && pfn != 0u) {
        visit(titleVa, cpuVa, bytes, pfn, mapping->second);
        return;
    }

    // Preserve live subranges of a view that straddles a stale PFN or a
    // pending unmap. Ordinary contiguous views only take the check above.
    const UINT64 nextPage = kPage4KiB - (cpuVa & (kPage4KiB - 1ull));
    if (bytes <= nextPage) return;
    const UINT64 midpoint = (cpuVa + bytes / 2u) & ~(UINT64{kPage4KiB} - 1u);
    const SIZE_T firstBytes = static_cast<SIZE_T>(
        midpoint > cpuVa ? midpoint - cpuVa : nextPage);
    // Source windows are clipped to a single view. Keep its iterator across
    // splits only when it covers both halves.
    const bool singleView = mapping != state.activeMappings.end() &&
        bytes <= mapping->second.viewSize - (cpuVa - mapping->second.viewAddr);
    const auto* splitMapping = singleView ? &mapping : nullptr;
    VisitLivePhysicalPiecesLocked(state, titleVa, cpuVa, firstBytes, visit, splitMapping);
    VisitLivePhysicalPiecesLocked(
        state, titleVa + firstBytes, cpuVa + firstBytes, bytes - firstBytes, visit, splitMapping);
}

// A physical snapshot holds mappingLock while it visits every piece and alias.
// Equal-size logical pool candidates are identical throughout that observation.
struct LogicalPoolPeers {
    SIZE_T size = 0u;
    std::vector<const PlaceholderRegion*> pools;

    const std::vector<const PlaceholderRegion*>& ForSize(const XMemState& state, SIZE_T bytes) {
        if (size != bytes) {
            pools.clear();
            for (const auto& entry : state.placeholderRegions) {
                if (entry.second.totalSize == bytes) pools.push_back(&entry.second);
            }
            size = bytes;
        }
        return pools;
    }
};

template <typename Emit>
void VisitLogicalPoolAliasesLocked(
    XMemState& state, UINT64 titleVa, UINT64 directVa, SIZE_T bytes,
    bool hasSlowPools, LogicalPoolPeers& peers, Emit& emit) {
    const auto* pool = FindPlaceholderRegionContainingLocked(state, directVa);
    if (!pool) return;
    const UINT64 offset = directVa - pool->baseAddr;
    const UINT64 poolBytes = (std::min<UINT64>)(bytes, pool->totalSize - offset);

    // A matching offset is only a candidate. A directly mapped peer can
    // contain a different PFN, and an unmapped peer can resolve to a third pool.
    for (const auto* peer : peers.ForSize(state, pool->totalSize)) {
        if (peer == pool) continue;
        for (UINT64 delta = 0u; delta < poolBytes;) {
            const UINT64 aliasVa = peer->baseAddr + offset + delta;
            uintptr_t knownUnmappedEnd = 0u;
            const auto mapped = FindPoolMappingContainingLocked(state, aliasVa, peer, knownUnmappedEnd);
            if (mapped != state.activeMappings.end()) {
                delta += (std::min<UINT64>)(poolBytes - delta,
                    mapped->second.viewSize - (aliasVa - mapped->first));
                continue;
            }
            SIZE_T step = (std::min<SIZE_T>)({poolBytes - delta, knownUnmappedEnd - aliasVa,
                kPage64KiB - (aliasVa & (kPage64KiB - 1ull))});
            UINT64 resolved = aliasVa;
            if (aliasVa != titleVa + delta &&
                QueryUmaRangeForSnapshotLocked(state, aliasVa, step,
                    hasSlowPools, resolved, &step) == MEM_COMMIT &&
                resolved == directVa + delta &&
                !state.deferredUnmap.HasOverlappingPending(aliasVa, aliasVa + step)) {
                emit(titleVa + delta, aliasVa, step);
            }
            delta += step;
        }
    }
}

template <typename Visit>
void VisitPhysicalRangeLocked(
    XMemState& state, const XMemCompatPhysicalAliasQuery& query,
    bool hasSlowPools, const Visit& visitSource) {
    const UINT64 startTitleVa = query.startTitleVa;
    const UINT64 endTitleVa = startTitleVa + query.totalBytes;
    for (UINT64 cursor = startTitleVa; cursor < endTitleVa;) {
        const auto* pool = FindPlaceholderRegionContainingLocked(state, cursor);
        uintptr_t knownUnmappedEnd = 0u;
        const auto direct = FindPoolMappingContainingLocked(state, cursor, pool, knownUnmappedEnd);
        if (direct != state.activeMappings.end()) {
            const SIZE_T bytes = static_cast<SIZE_T>((std::min<UINT64>)(endTitleVa - cursor,
                direct->second.viewSize - (cursor - direct->first)));
            VisitLivePhysicalPiecesLocked(state, cursor, cursor, bytes, visitSource, &direct);
            cursor += bytes;
            continue;
        }

        const UINT64 unmappedEnd = (std::min<UINT64>)(endTitleVa, knownUnmappedEnd);
        if (pool) {
            SIZE_T bytes = static_cast<SIZE_T>((std::min<UINT64>)({
                unmappedEnd - cursor, pool->baseAddr + pool->totalSize - cursor,
                kPage64KiB - (cursor & (kPage64KiB - 1ull))}));
            UINT64 cpuVa = cursor;
            if (QueryUmaRangeForSnapshotLocked(state, cursor, bytes, hasSlowPools, cpuVa, &bytes) ==
                    MEM_COMMIT && cpuVa != cursor) {
                // Stop at an actual view boundary even when the pool
                // reports contiguous coverage across multiple views.
                const auto resolved = FindPoolMappingContainingLocked(state, static_cast<uintptr_t>(cpuVa));
                if (resolved != state.activeMappings.end()) {
                    const SIZE_T viewBytes = (std::min<SIZE_T>)(
                        bytes, resolved->second.viewSize - (cpuVa - resolved->first));
                    VisitLivePhysicalPiecesLocked(state, cursor, cpuVa, viewBytes, visitSource, &resolved);
                    cursor += viewBytes;
                    continue;
                }
            }
            cursor += bytes;
        } else {
            const auto nextPool = state.placeholderRegions.upper_bound(static_cast<uintptr_t>(cursor));
            cursor = (nextPool == state.placeholderRegions.end())
                ? unmappedEnd : (std::min<UINT64>)(unmappedEnd, nextPool->first);
        }
    }
}

using PhysicalAliasSpans = std::vector<XMemCompatPhysicalAliasSpan>;

void CollectPhysicalAliasesLocked(
    XMemState& state, const XMemCompatPhysicalAliasQuery& query,
    bool hasSlowPools, LogicalPoolPeers& peers, PhysicalAliasSpans& spans) {
    const auto emit = [&](UINT64 titleVa, UINT64 aliasVa, UINT64 bytes) {
        if (aliasVa != titleVa) spans.push_back({titleVa - query.startTitleVa, aliasVa, bytes});
    };
    const auto visitSource = [&](UINT64 titleVa, UINT64 cpuVa, SIZE_T bytes, UINT64 firstPfn,
                                 const ActiveMappingRecord& source) {
        const UINT64 sectionStart = source.sectionOffset + (cpuVa - source.viewAddr);
        const UINT64 sectionEnd = sectionStart + bytes;
        emit(titleVa, cpuVa, bytes);
        VisitLogicalPoolAliasesLocked(state, titleVa, cpuVa, bytes, hasSlowPools, peers, emit);
        ForEachSectionViewLocked(
            state, source.section.get(), sectionStart, bytes,
            [&](UINT64 viewOffset, const SectionViewRef& view) {
                const UINT64 begin = (std::max)(sectionStart, viewOffset);
                const UINT64 end = (std::min)(sectionEnd, viewOffset + view.viewSize);
                if (end <= begin) return;
                const UINT64 delta = begin - sectionStart;
                const UINT64 aliasVa = view.viewAddr + (begin - viewOffset);
                const SIZE_T aliasBytes = static_cast<SIZE_T>(end - begin);
                if (aliasVa == cpuVa + delta) return;
                const auto visitAlias = [&](UINT64 checkedAliasVa, UINT64,
                                            SIZE_T checkedBytes, UINT64 aliasPfn,
                                            const ActiveMappingRecord&) {
                    const UINT64 sourceDelta = delta + (checkedAliasVa - aliasVa);
                    const UINT64 sourcePageOffset = (cpuVa & (kPage4KiB - 1ull)) + sourceDelta;
                    if (aliasPfn != firstPfn + sourcePageOffset / kPage4KiB ||
                        (checkedAliasVa & (kPage4KiB - 1ull)) !=
                        (sourcePageOffset & (kPage4KiB - 1ull))) return;
                    emit(titleVa + sourceDelta, checkedAliasVa, checkedBytes);
                    VisitLogicalPoolAliasesLocked(
                        state, titleVa + sourceDelta, checkedAliasVa, checkedBytes, hasSlowPools, peers, emit);
                };
                VisitLivePhysicalPiecesLocked(state, aliasVa, aliasVa, aliasBytes, visitAlias);
            });
    };
    VisitPhysicalRangeLocked(state, query, hasSlowPools, visitSource);
}

void CollectPhysicalLayoutLocked(
    XMemState& state, const XMemCompatPhysicalAliasQuery& query,
    bool hasSlowPools, std::vector<XMemCompatPhysicalLayoutSpan>& spans) {
    const size_t queryStart = spans.size();
    UINT64 covered = 0ull;
    const auto append = [&](const XMemCompatPhysicalLayoutSpan& span) {
        if (span.sourceOffset > covered) {
            spans.push_back({covered, span.sourceOffset - covered, 0ull, 0ull, 0ull, 0u, 0u});
        }
        covered = span.sourceOffset + span.bytes;
        if (spans.size() > queryStart) {
            auto& previous = spans.back();
            if (previous.firstPfn && span.firstPfn &&
                previous.sourceOffset + previous.bytes == span.sourceOffset &&
                previous.cpuVa + previous.bytes == span.cpuVa &&
                previous.sectionSlotId != 0u && previous.sectionSlotId == span.sectionSlotId &&
                previous.sectionOffset + previous.bytes == span.sectionOffset &&
                previous.firstPfn + ((previous.cpuVa & (kPage4KiB - 1ull)) + previous.bytes) / kPage4KiB ==
                    span.firstPfn && previous.flags == span.flags) {
                previous.bytes += span.bytes;
                return;
            }
        }
        spans.push_back(span);
    };
    const auto visitSource = [&](UINT64 titleVa, UINT64 cpuVa, SIZE_T bytes, UINT64 firstPfn,
                                 const ActiveMappingRecord& view) {
        const UINT64 sectionOffset = view.sectionOffset + (cpuVa - view.viewAddr);
        const UINT64 sourceOffset = titleVa - query.startTitleVa;
        const auto& section = *view.section;
        if (section.AreSectionPagesCommitted(sectionOffset, bytes)) {
            append({sourceOffset, bytes, cpuVa, firstPfn, sectionOffset, section.sectionSlotId,
                    XMEM_COMPAT_PHYSICAL_LAYOUT_CPU_COMMITTED});
            return;
        }
        // A demand-committed section can have CPU holes within a live GPU span.
        // Sample each affected page and preserve consecutive states as runs.
        for (UINT64 delta = 0ull; delta < bytes;) {
            const UINT64 pageOffset = (cpuVa & (kPage4KiB - 1ull)) + delta;
            const UINT64 count = (std::min<UINT64>)(bytes - delta,
                kPage4KiB - (pageOffset & (kPage4KiB - 1ull)));
            const UINT32 flags = section.AreSectionPagesCommitted(sectionOffset + delta, count)
                ? XMEM_COMPAT_PHYSICAL_LAYOUT_CPU_COMMITTED : 0u;
            append({sourceOffset + delta, count, cpuVa + delta, firstPfn + pageOffset / kPage4KiB,
                    sectionOffset + delta, section.sectionSlotId, flags});
            delta += count;
        }
    };
    VisitPhysicalRangeLocked(state, query, hasSlowPools, visitSource);
    if (covered < query.totalBytes) {
        spans.push_back({covered, query.totalBytes - covered, 0ull, 0ull, 0ull, 0u, 0u});
    }
}

void CoalescePhysicalAliasSpans(PhysicalAliasSpans& spans) {
    // Coalesce only runs with the same source-to-alias offset. A PFN can
    // appear at multiple offsets in the same virtual resource.
    const auto displacement = [](const XMemCompatPhysicalAliasSpan& span) {
        return span.aliasVa - span.sourceOffset;
    };
    std::sort(spans.begin(), spans.end(), [&](const auto& a, const auto& b) {
        const UINT64 aDelta = displacement(a);
        const UINT64 bDelta = displacement(b);
        return aDelta != bDelta ? aDelta < bDelta : a.sourceOffset < b.sourceOffset;
    });
    size_t count = 0u;
    for (const auto& span : spans) {
        if (count != 0u) {
            auto& previous = spans[count - 1u];
            const UINT64 previousEnd = previous.sourceOffset + previous.bytes;
            if (displacement(previous) == displacement(span) && span.sourceOffset <= previousEnd) {
                previous.bytes = (std::max)(previousEnd, span.sourceOffset + span.bytes) -
                    previous.sourceOffset;
                continue;
            }
        }
        spans[count++] = span;
    }
    spans.resize(count);
}

BOOL QueryPhysicalAliasSnapshot(
    const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount,
    XMemCompatPhysicalAliasSpan* outSpans, UINT32 maxSpans,
    XMemCompatPhysicalAliasSlice* outSlices, UINT32* requiredCount,
    UINT64* outMappingGen, bool singleQueryFastPath) try {
    if (requiredCount) *requiredCount = 0u;
    if (outMappingGen) *outMappingGen = 0u;
    if (!queries || queryCount == 0u || !outSlices || !requiredCount || !outMappingGen ||
        (!outSpans && maxSpans != 0u)) {
        return FALSE;
    }
    for (UINT32 i = 0u; i < queryCount; ++i) {
        const auto& query = queries[i];
        if (query.startTitleVa < 0x10000ull || query.totalBytes == 0u ||
            query.totalBytes > UINTPTR_MAX - query.startTitleVa) {
            return FALSE;
        }
    }

    auto& state = State();
    if (singleQueryFastPath) {
        // Preserve the lock-free no-physical-identity path used by ordinary buffers.
        const auto& query = queries[0];
        const UINT64 initialGen = XMemCompatGetMappingGeneration();
        if (IsRangeDisjointFromAllMappedAndPlaceholdersLockFree(
                state, static_cast<uintptr_t>(query.startTitleVa),
                static_cast<uintptr_t>(query.startTitleVa + query.totalBytes)) &&
            XMemCompatGetMappingGeneration() == initialGen) {
            outSlices[0] = {};
            *outMappingGen = initialGen;
            return TRUE;
        }
    }

    std::array<PhysicalAliasSpans, 8u> smallResults;
    std::vector<PhysicalAliasSpans> overflowResults;
    PhysicalAliasSpans* results = smallResults.data();
    if (queryCount > smallResults.size()) {
        overflowResults.resize(queryCount);
        results = overflowResults.data();
    }

    UINT64 observedGen = 0u;
    {
        // One snapshot for all sources. No callbacks into D3D12 or other clients.
        SrwSharedLock mapping(state.mappingLock);
        SrwSharedLock physical(state.physicalLock);
        observedGen = XMemCompatGetMappingGeneration();
        const bool hasSlowPools = HasNonFastPlaceholderPools();
        LogicalPoolPeers peers;
        for (UINT32 i = 0u; i < queryCount; ++i) {
            CollectPhysicalAliasesLocked(state, queries[i], hasSlowPools, peers, results[i]);
        }
    }

    UINT32 count = 0u;
    for (UINT32 i = 0u; i < queryCount; ++i) {
        CoalescePhysicalAliasSpans(results[i]);
        if (results[i].size() > UINT32_MAX - count) return FALSE;
        count += static_cast<UINT32>(results[i].size());
    }
    *requiredCount = count;
    *outMappingGen = observedGen;
    if (count > maxSpans) return FALSE;

    UINT32 cursor = 0u;
    for (UINT32 i = 0u; i < queryCount; ++i) {
        const UINT32 sliceCount = static_cast<UINT32>(results[i].size());
        if (sliceCount != 0u) {
            std::copy_n(results[i].data(), sliceCount, outSpans + cursor);
        }
        outSlices[i] = {cursor, sliceCount};
        cursor += sliceCount;
    }
    return TRUE;
} catch (...) {
    return FALSE;
}

bool CopyMappedBytesGuarded(UINT64 cpuVa, const void* src, SIZE_T bytes) noexcept {
    __try {
        std::memcpy(reinterpret_cast<void*>(static_cast<UINT_PTR>(cpuVa)), src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace

namespace {

bool CopyMappedRunsGuarded(UINT64 baseCpuVa, const XMemCompatWriteRun* runs, SIZE_T runCount) noexcept {
    __try {
        auto* const dstBase = reinterpret_cast<uint8_t*>(static_cast<UINT_PTR>(baseCpuVa));
        for (SIZE_T i = 0u; i < runCount; ++i) {
            std::memcpy(dstBase + runs[i].offsetInPage, runs[i].src, runs[i].bytes);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace

extern "C" {

// Return an independently owned view of one live, contiguous section stretch.
// Only the explicitly typed 32-bit graphics pool is eligible; streaming pools
// and ordinary private allocations must use their existing synchronization path.
PVOID WINAPI XMemCompatOpenStaticGraphicsView(UINT64 address, SIZE_T bytes) {
    constexpr UINT64 lowLimit = 1ull << 32;
    constexpr SIZE_T maxBytes = 512ull << 20;
    if (!address || !bytes || bytes > maxBytes || address >= lowLimit ||
        bytes > lowLimit - address || (address % kPage64KiB) || (bytes % kPage64KiB)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    auto& state = State();
    std::shared_ptr<SectionBlock> section;
    UINT64 sectionOffset = 0;
    {
        SrwSharedLock mapping(state.mappingLock);
        SrwSharedLock virtualGuard(state.virtualRegionLock);
        SrwSharedLock physical(state.physicalLock);
        const UINT64 end = address + bytes;
        // Certify the complete byte span once under the same mapping and
        // physical locks used for the lease. Per-view validation alone
        // cannot establish continuity across adjacent OS views.
        UINT64 identity = 0;
        if (QueryMappedIdentityLocked(state, address, address, bytes, identity) != 1 ||
            identity == 0) return nullptr;
        // Require explicit GRAPHICS_32BIT_ADDRESS | MAPPABLE metadata for
        // every covered virtual region, not simply an address below 4 GiB.
        for (UINT64 cursor = address; cursor < end;) {
            auto region = state.virtualRegions.upper_bound(static_cast<uintptr_t>(cursor));
            if (region == state.virtualRegions.begin()) return nullptr;
            --region;
            const auto& r = region->second;
            constexpr ULONGLONG required = kXboxXMemGraphics32Bit | kXboxXMemMappable;
            if ((r.xmemFlags & required) != required || !r.isPlaceholder ||
                (r.originalAllocType & (MEM_RESERVE | MEM_REPLACE_PLACEHOLDER | kXboxMem64kPages)) !=
                    (MEM_RESERVE | MEM_REPLACE_PLACEHOLDER | kXboxMem64kPages) ||
                cursor - region->first >= r.regionSize) return nullptr;
            cursor = (std::min)(end, static_cast<UINT64>(region->first) + r.regionSize);
        }
        for (UINT64 cursor = address; cursor < end;) {
            const auto it = FindMappingContainingLocked(state, static_cast<uintptr_t>(cursor));
            if (it == state.activeMappings.end()) return nullptr;
            const auto& m = it->second;
            if (!m.section || m.viewProtect != PAGE_READWRITE) return nullptr;
            const UINT64 offset = m.sectionOffset + cursor - m.viewAddr;
            const SIZE_T span = static_cast<SIZE_T>((std::min)(end - cursor,
                static_cast<UINT64>(m.viewSize) - (cursor - m.viewAddr)));
            if (!span) return nullptr;
            if (!section) {
                section = m.section;
                sectionOffset = offset;
            } else if (section.get() != m.section.get() ||
                       offset != sectionOffset + cursor - address) {
                return nullptr;
            }
            cursor += span;
        }
        if (!section || sectionOffset % kPage64KiB ||
            sectionOffset > section->totalBytes || bytes > section->totalBytes - sectionOffset) return nullptr;
        // Acquire the independent OS view before releasing the mapping lock.
        // Unlike a title VA, its lifetime is owned by the caller.
        const auto& api = Api();
        if (api.mapViewOfFile3) {
            MEM_ADDRESS_REQUIREMENTS requirements{};
            requirements.LowestStartingAddress = reinterpret_cast<PVOID>(kXbox40BitMaxEnd + 1ull);
            MEM_EXTENDED_PARAMETER param{};
            param.Type = MemExtendedParameterAddressRequirements;
            param.Pointer = &requirements;
            if (void* view = api.mapViewOfFile3(section->handle, GetCurrentProcess(), nullptr,
                    sectionOffset, bytes, 0, PAGE_READWRITE, &param, 1)) {
                return view;
            }
        }
        void* view = MapViewOfFile(section->handle, FILE_MAP_READ | FILE_MAP_WRITE,
            static_cast<DWORD>(sectionOffset >> 32), static_cast<DWORD>(sectionOffset), bytes);
        if (view && reinterpret_cast<UINT64>(view) < lowLimit) {
            UnmapViewOfFile(view);
            return nullptr;
        }
        return view;
    }
}

// Internal bridge; caller splits ranges at 64 KiB boundaries.
int WINAPI XMemCompatQueryMappedIdentity(UINT64 titleVa, UINT64 cpuVa, SIZE_T bytes, UINT64* identity) {
    if (!identity) return -1;
    *identity = 0ull;
    auto& state = State();
    if (titleVa != 0ull && titleVa == cpuVa && bytes != 0u &&
        bytes <= static_cast<SIZE_T>(UINTPTR_MAX - cpuVa) &&
        IsRangeDisjointFromAllMappedAndPlaceholdersLockFree(
            state, static_cast<uintptr_t>(cpuVa), static_cast<uintptr_t>(cpuVa + bytes))) {
        return 0;
    }
    SrwSharedLock mapping(state.mappingLock);
    return QueryMappedIdentityLocked(state, titleVa, cpuVa, bytes, *identity, /*physicalLockHeld=*/false);
}

// Single-lock batched 64 KiB page identity capture covering [startTitleVa, startTitleVa + totalBytes).
// - Ordinary non-pool MEM_PRIVATE buffers resolve completely lock-free (0 mappingLock, 0 physicalLock).
// - Physical pool buffers resolve all pages under ONE mappingLock + at most ONE lazy physicalLock
//   and return the exact mapping generation sampled atomically under mappingLock.
BOOL WINAPI XMemCompatQueryMappedIdentityRange(
    UINT64 startTitleVa,
    SIZE_T totalBytes,
    XMemCompatPageIdentityEntry* outPages,
    UINT32 maxPages,
    UINT32* outPageCount,
    UINT64* outMappingGen) {
    if (outPageCount) *outPageCount = 0u;
    if (outMappingGen) *outMappingGen = 0ull;
    if (!outPages || !outPageCount || maxPages == 0u ||
        startTitleVa < 0x10000ull || totalBytes == 0u ||
        totalBytes > static_cast<SIZE_T>(UINTPTR_MAX - startTitleVa)) {
        return FALSE;
    }
    const UINT64 endTitleVa = startTitleVa + static_cast<UINT64>(totalBytes);
    const UINT64 pageCount64 = (((endTitleVa - 1ull) >> 16u) - (startTitleVa >> 16u)) + 1ull;
    if (pageCount64 == 0ull || pageCount64 > static_cast<UINT64>(maxPages)) {
        return FALSE;
    }
    const UINT32 pageCount = static_cast<UINT32>(pageCount64);

    auto& state = State();
    if (IsRangeDisjointFromAllMappedAndPlaceholdersLockFree(
            state, static_cast<uintptr_t>(startTitleVa), static_cast<uintptr_t>(endTitleVa))) {
        const UINT64 snapGen = XMemCompatGetMappingGeneration();
        UINT64 cur = startTitleVa;
        SIZE_T rem = totalBytes;
        for (UINT32 i = 0u; i < pageCount; ++i) {
            const SIZE_T chunk = static_cast<SIZE_T>((std::min<UINT64>)(rem, 0x10000ull - (cur & 0xFFFFull)));
            outPages[i].cpuVa = cur;
            outPages[i].physicalPfn = 0ull;
            cur += chunk;
            rem -= chunk;
        }
        *outPageCount = pageCount;
        if (outMappingGen) *outMappingGen = snapGen;
        return TRUE;
    }

    SrwSharedLock mapping(state.mappingLock);
    const UINT64 snapGen = XMemCompatGetMappingGeneration();
    struct LazyPhysLock {
        pc_compat::SrwLock* lock = nullptr;
        bool held = false;
        void EnsureHeld() noexcept {
            if (!held && lock) {
                lock->lock_shared();
                held = true;
            }
        }
        ~LazyPhysLock() {
            if (held && lock) {
                lock->unlock_shared();
            }
        }
    } physLock{&state.physicalLock, false};

    const bool hasSlowPools = HasNonFastPlaceholderPools();
    const bool anyDeferredOverlap = state.deferredUnmap.HasOverlappingPending(
        static_cast<uintptr_t>(startTitleVa), static_cast<uintptr_t>(endTitleVa));
    UINT64 cur = startTitleVa;
    SIZE_T rem = totalBytes;
    for (UINT32 i = 0u; i < pageCount; ) {
        const SIZE_T chunk = static_cast<SIZE_T>((std::min<UINT64>)(rem, 0x10000ull - (cur & 0xFFFFull)));
        if (!anyDeferredOverlap) {
            const auto directIt = FindPoolMappingContainingLocked(state, static_cast<uintptr_t>(cur));
            if (directIt != state.activeMappings.end() &&
                IsCpuReadableProtect(directIt->second.viewProtect)) {
                const ActiveMappingRecord& view = directIt->second;
                const UINT64 viewEnd =
                    static_cast<UINT64>(view.viewAddr) + static_cast<UINT64>(view.viewSize);
                const UINT64 reqEnd = cur + static_cast<UINT64>(rem);
                const UINT64 runEnd = (reqEnd <= viewEnd) ? reqEnd : (viewEnd & ~0xFFFFull);
                if (runEnd >= cur + static_cast<UINT64>(chunk)) {
                    const SIZE_T runBytes = static_cast<SIZE_T>(runEnd - cur);
                    physLock.EnsureHeld();
                    UINT64 runFirstPfn = 0ull;
                    if (QueryMappedIdentityLocked(
                            state, cur, cur, runBytes, runFirstPfn, /*physicalLockHeld=*/true,
                            /*requireCommitted=*/true, &directIt) < 0) {
                        return FALSE;
                    }
                    while (cur < runEnd && i < pageCount) {
                        const SIZE_T pageChunk = static_cast<SIZE_T>(
                            (std::min<UINT64>)(rem, 0x10000ull - (cur & 0xFFFFull)));
                        outPages[i].cpuVa = cur;
                        outPages[i].physicalPfn =
                            view.pfn + ((cur - static_cast<UINT64>(view.viewAddr)) / kPage4KiB);
                        cur += pageChunk;
                        rem -= pageChunk;
                        ++i;
                    }
                    continue;
                }
            }
        }
        UINT64 resolved = cur;
        const DWORD umaState = QueryUmaRangeForSnapshotLocked(state, cur, chunk, hasSlowPools, resolved);
        if (umaState == MEM_RESERVE) {
            return FALSE;
        }
        if (umaState != MEM_COMMIT) {
            resolved = cur;
        } else if (!resolved) {
            return FALSE;
        }
        const auto resolvedIt = FindPoolMappingContainingLocked(state, static_cast<uintptr_t>(resolved));
        if (!physLock.held && resolvedIt != state.activeMappings.end()) {
            physLock.EnsureHeld();
        }
        UINT64 pfn = 0ull;
        if (QueryMappedIdentityLocked(
                state, cur, resolved, chunk, pfn, physLock.held, /*requireCommitted=*/true,
                &resolvedIt) < 0) {
            return FALSE;
        }
        outPages[i].cpuVa = resolved;
        outPages[i].physicalPfn = pfn;
        cur += chunk;
        rem -= chunk;
        ++i;
    }

    *outPageCount = pageCount;
    if (outMappingGen) *outMappingGen = snapGen;
    return TRUE;
}

BOOL WINAPI XMemCompatQueryPhysicalAliases(
    UINT64 startTitleVa, SIZE_T totalBytes,
    XMemCompatPhysicalAliasSpan* outSpans, UINT32 maxSpans,
    UINT32* requiredCount, UINT64* outMappingGen) {
    const XMemCompatPhysicalAliasQuery query{startTitleVa, totalBytes};
    XMemCompatPhysicalAliasSlice slice{};
    return QueryPhysicalAliasSnapshot(&query, 1u, outSpans, maxSpans, &slice,
        requiredCount, outMappingGen, /*singleQueryFastPath=*/true);
}

BOOL WINAPI XMemCompatQueryPhysicalAliasesBatch(
    const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount,
    XMemCompatPhysicalAliasSpan* outSpans, UINT32 maxSpans,
    XMemCompatPhysicalAliasSlice* outSlices, UINT32* requiredCount, UINT64* outMappingGen) {
    return QueryPhysicalAliasSnapshot(queries, queryCount, outSpans, maxSpans, outSlices,
        requiredCount, outMappingGen, /*singleQueryFastPath=*/false);
}

BOOL WINAPI XMemCompatQueryPhysicalLayoutBatch(
    const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount,
    XMemCompatPhysicalLayoutSpan* outSpans, UINT32 maxSpans,
    XMemCompatPhysicalAliasSlice* outSlices, UINT32* requiredCount,
    UINT64* outMappingGen) try {
    if (requiredCount) *requiredCount = 0u;
    if (outMappingGen) *outMappingGen = 0ull;
    if (!queries || !queryCount || !outSlices || !requiredCount || !outMappingGen ||
        (!outSpans && maxSpans)) return FALSE;
    for (UINT32 i = 0u; i < queryCount; ++i) {
        const auto& query = queries[i];
        if (query.startTitleVa < 0x10000ull || !query.totalBytes ||
            query.totalBytes > UINTPTR_MAX - query.startTitleVa) return FALSE;
    }

    UINT64 generation = 0ull;
    // A caller in a mapping-batch callback must decline before taking locks.
    if (!XMemCompatTryGetStableMappingGeneration(&generation)) return FALSE;
    std::vector<XMemCompatPhysicalLayoutSpan> spans;
    std::vector<XMemCompatPhysicalAliasSlice> slices(queryCount);
    auto& state = State();
    {
        SrwSharedLock mapping(state.mappingLock);
        SrwSharedLock physical(state.physicalLock);
        UINT64 lockedGeneration = 0ull;
        if (!XMemCompatTryGetStableMappingGeneration(&lockedGeneration) ||
            lockedGeneration != generation) return FALSE;
        const bool hasSlowPools = HasNonFastPlaceholderPools();
        for (UINT32 i = 0u; i < queryCount; ++i) {
            const size_t first = spans.size();
            CollectPhysicalLayoutLocked(state, queries[i], hasSlowPools, spans);
            if (spans.size() > UINT32_MAX) return FALSE;
            slices[i] = {static_cast<UINT32>(first), static_cast<UINT32>(spans.size() - first)};
        }
        if (!XMemCompatTryGetStableMappingGeneration(&lockedGeneration) ||
            lockedGeneration != generation) return FALSE;
    }

    *requiredCount = static_cast<UINT32>(spans.size());
    *outMappingGen = generation;
    if (*requiredCount > maxSpans) return FALSE;
    std::copy(spans.begin(), spans.end(), outSpans);
    std::copy(slices.begin(), slices.end(), outSlices);
    return TRUE;
} catch (...) {
    return FALSE;
}

HRESULT WINAPI XMemCompatAcquireDirectPhysicalLayoutLease(
    const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount, UINT64 expectedMappingGen,
    XMemCompatPhysicalLayoutLease** outLease) try {
    if (!outLease) return E_POINTER;
    *outLease = nullptr;
    if (!queries || !queryCount || !expectedMappingGen) return E_INVALIDARG;
    for (UINT32 i = 0u; i < queryCount; ++i) {
        const auto& query = queries[i];
        if (query.startTitleVa < 0x10000ull || !query.totalBytes ||
            query.totalBytes > UINTPTR_MAX - query.startTitleVa) return E_INVALIDARG;
    }

    UINT64 generation = 0ull;
    if (!XMemCompatTryGetStableMappingGeneration(&generation)) return HRESULT_FROM_WIN32(ERROR_BUSY);
    if (generation != expectedMappingGen) return HRESULT_FROM_WIN32(ERROR_RETRY);

    auto lease = std::make_unique<XMemCompatPhysicalLayoutLease>();
    lease->windows.reserve(queryCount);
    auto& state = State();
    SrwSharedLock mapping(state.mappingLock, std::try_to_lock);
    if (!mapping.owns_lock()) return HRESULT_FROM_WIN32(ERROR_BUSY);
    SrwSharedLock physical(state.physicalLock, std::try_to_lock);
    if (!physical.owns_lock()) return HRESULT_FROM_WIN32(ERROR_BUSY);
    if (XMemCompatGetMappingGeneration() != expectedMappingGen) return HRESULT_FROM_WIN32(ERROR_RETRY);

    for (UINT32 i = 0; i < queryCount; ++i) {
        const auto& query = queries[i];
        const size_t firstSpan = lease->spans.size();
        const UINT64 end = query.startTitleVa + query.totalBytes;
        for (UINT64 cursor = query.startTitleVa; cursor < end;) {
            const auto mapped = FindPoolMappingContainingLocked(state, static_cast<uintptr_t>(cursor));
            // A logical peer could acquire its own direct mapping without
            // touching this section. Admit only explicit views until the
            // logical route itself can be versioned.
            if (mapped == state.activeMappings.end()) return HRESULT_FROM_WIN32(ERROR_RETRY);
            const auto& view = mapped->second;
            const auto bytes = static_cast<SIZE_T>((std::min)(end - cursor,
                UINT64{view.viewSize} - (cursor - view.viewAddr)));
            UINT64 pfn = 0ull;
            if (!view.viewSerial ||
                QueryMappedIdentityLocked(state, cursor, cursor, bytes, pfn, true, true, &mapped) != 1)
                return HRESULT_FROM_WIN32(ERROR_RETRY);
            const UINT64 sectionOffset = view.sectionOffset + (cursor - view.viewAddr);
            lease->spans.push_back({view.section, cursor, bytes, pfn, sectionOffset, view.viewAddr,
                view.viewSerial, view.section->physicalFreeSerial});
            cursor += bytes;
        }
        lease->windows.push_back({query.startTitleVa, query.totalBytes, firstSpan, lease->spans.size() - firstSpan});
    }
    *outLease = lease.release();
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

HRESULT WINAPI XMemCompatWithPhysicalLayoutLeases(
    const XMemCompatPhysicalLayoutLease* const* leases, UINT32 leaseCount,
    XMemCompatPhysicalLayoutOperation operation, void* context) {
    if (!leases || !leaseCount || !operation) return E_INVALIDARG;
    UINT64 generation = 0ull;
    if (!XMemCompatTryGetStableMappingGeneration(&generation)) return HRESULT_FROM_WIN32(ERROR_BUSY);

    auto& state = State();
    // This entry can run under a native queue's submit lock. Never wait for
    // a mapping writer, whose caller may itself need to drain a queue.
    SrwSharedLock mapping(state.mappingLock, std::try_to_lock);
    if (!mapping.owns_lock()) return HRESULT_FROM_WIN32(ERROR_BUSY);
    SrwSharedLock physical(state.physicalLock, std::try_to_lock);
    if (!physical.owns_lock()) return HRESULT_FROM_WIN32(ERROR_BUSY);
    for (UINT32 i = 0u; i < leaseCount; ++i) {
        const auto* lease = leases[i];
        if (!lease) return E_INVALIDARG;
        for (const auto& span : lease->spans) {
            const auto view = FindPoolMappingContainingLocked(state, span.viewBase);
            if (view == state.activeMappings.end() || view->first != span.viewBase ||
                view->second.viewSerial != span.viewSerial)
                return HRESULT_FROM_WIN32(ERROR_RETRY);
            // Remapping an unrelated alias is irrelevant to this view.
            // Freeing a PFN can leave the view installed, so verify exact
            // liveness if this section has seen any physical retirement.
            if (span.section->physicalFreeSerial != span.physicalFreeSerial) {
                UINT64 pfn = 0ull;
                if (QueryMappedIdentityLocked(state, span.titleVa, span.titleVa, span.bytes, pfn,
                                               true, true, &view) != 1 ||
                    pfn != span.firstPfn) return HRESULT_FROM_WIN32(ERROR_RETRY);
            }
        }
    }
    return operation(context);
}

HRESULT WINAPI XMemCompatOpenLeasedPhysicalView(
    const XMemCompatPhysicalLayoutLease* lease, UINT32 windowIndex, SIZE_T windowOffset,
    void** outView, SIZE_T* outOffset, SIZE_T* outBytes) {
    if (!outView || !outOffset || !outBytes) return E_POINTER;
    *outView = nullptr;
    *outOffset = *outBytes = 0u;
    if (!lease || windowIndex >= lease->windows.size()) return E_INVALIDARG;
    const auto& window = lease->windows[windowIndex];
    if (windowOffset >= window.bytes) return E_INVALIDARG;

    const UINT64 begin = window.titleVa + windowOffset;
    const auto first = lease->spans.begin() + window.firstSpan;
    const auto last = first + window.spanCount;
    const auto span = std::upper_bound(first, last, begin,
        [](UINT64 va, const auto& item) { return va < item.titleVa + item.bytes; });
    if (span == last) return E_UNEXPECTED;

    // Captured view boundaries need not coincide with section runs. Group
    // adjacent spans that name consecutive bytes of the same section.
    const auto& section = *span->section;
    const UINT64 offset = span->sectionOffset + begin - span->titleVa;
    UINT64 end = span->titleVa + span->bytes;
    for (auto next = span + 1; next != last && next->section.get() == &section &&
         next->sectionOffset == offset + end - begin; ++next) {
        end += next->bytes;
    }
    const SIZE_T granularity = (std::max)(static_cast<SIZE_T>(kPage64KiB), Api().allocationGranularity);
    const UINT64 aligned = offset - offset % granularity;
    const SIZE_T delta = static_cast<SIZE_T>(offset - aligned);
    const SIZE_T bytes = static_cast<SIZE_T>(end - begin);
    const SIZE_T mapBytes = delta + bytes;
    if (mapBytes > SIZE_MAX - (granularity - 1u)) return E_BOUNDS;
    const SIZE_T rounded = ((mapBytes + granularity - 1u) / granularity) * granularity;
    if (aligned > section.totalBytes || rounded > section.totalBytes - aligned) return E_BOUNDS;

    // The lease retains the section. The independent OS view leaves the
    // caller's guest VA free to remap. Admission still checks the lease before
    // starting the GPU read, including a physical page free or reuse.
    void* view = MapViewOfFile(section.handle, FILE_MAP_READ | FILE_MAP_WRITE,
        static_cast<DWORD>(aligned >> 32u), static_cast<DWORD>(aligned), rounded);
    if (!view) return HRESULT_FROM_WIN32(GetLastError());
    *outView = view;
    *outOffset = delta;
    *outBytes = bytes;
    return S_OK;
}

HRESULT WINAPI XMemCompatWriteLeasedPhysicalRangeRuns(
    const XMemCompatPhysicalLayoutLease* lease, UINT64 windowTitleVa,
    SIZE_T windowOffset, SIZE_T spanBytes, const XMemCompatLeasedPhysicalWriteRun* runs, SIZE_T runCount) try {
    if (!lease || !spanBytes || !runs || !runCount) return E_INVALIDARG;
    const auto window = std::find_if(lease->windows.begin(), lease->windows.end(), [&](const auto& w) {
        return w.titleVa == windowTitleVa && windowOffset <= w.bytes && spanBytes <= w.bytes - windowOffset;
    });
    if (window == lease->windows.end()) return E_INVALIDARG;
    SIZE_T previousEnd = 0u;
    for (SIZE_T i = 0u; i < runCount; ++i) {
        const auto& run = runs[i];
        if (!run.src || !run.bytes || run.offsetInRange < previousEnd || run.offsetInRange >= spanBytes ||
            run.bytes > spanBytes - run.offsetInRange || run.bytes > UINTPTR_MAX - reinterpret_cast<UINT_PTR>(run.src)) {
            return E_INVALIDARG;
        }
        previousEnd = run.offsetInRange + run.bytes;
    }

    struct Write {
        const XMemCompatPhysicalLayoutLease::Span* captured;
        uint8_t* destination;
        const uint8_t* source;
        UINT64 sectionOffset;
        SIZE_T bytes;
    };
    std::vector<Write> writes;
    writes.reserve(runCount);
    const UINT64 rangeVa = windowTitleVa + windowOffset;
    const auto firstSpan = lease->spans.begin() + window->firstSpan;
    const auto lastSpan = firstSpan + window->spanCount;
    for (SIZE_T i = 0u; i < runCount; ++i) {
        const auto& run = runs[i];
        const UINT64 start = rangeVa + run.offsetInRange;
        const UINT64 end = start + run.bytes;
        auto it = std::upper_bound(firstSpan, lastSpan, start,
            [](UINT64 va, const auto& span) { return va < span.titleVa + span.bytes; });
        for (; it != lastSpan && it->titleVa < end; ++it) {
            const UINT64 lo = (std::max)(start, it->titleVa);
            const UINT64 hi = (std::min)(end, it->titleVa + it->bytes);
            const UINT64 destination = it->sectionOffset + (lo - it->titleVa);
            // Independently owned section views stay valid across title remaps.
            // Prepare the views before taking the physical lock or writing data.
            auto* base = it->section->EnsurePersistentView();
            if (!base) return E_OUTOFMEMORY;
            const auto* source = static_cast<const uint8_t*>(run.src) + (lo - start);
            writes.push_back({&*it, base + destination, source, destination, hi - lo});
        }
    }

    auto& state = State();
    SrwSharedLock physical(state.physicalLock);
    for (const auto& write : writes) {
        const auto& span = *write.captured;
        const UINT64 delta = write.sectionOffset - span.sectionOffset;
        const UINT64 firstPfn = span.firstPfn + (span.sectionOffset % kPage4KiB + delta) / kPage4KiB;
        if (span.physicalFreeSerial != span.section->physicalFreeSerial &&
            !IsSectionPfnRangeLiveLocked(state, *span.section, firstPfn, write.sectionOffset, write.bytes)) {
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
    }
    for (const auto& write : writes) {
        if (!CopyMappedBytesGuarded(reinterpret_cast<UINT64>(write.destination), write.source, write.bytes))
            return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    }
    return S_OK;
} catch (...) {
    return E_OUTOFMEMORY;
}

void WINAPI XMemCompatReleasePhysicalLayoutLease(XMemCompatPhysicalLayoutLease* lease) {
    delete lease;
}

// Captures a section-chunk map epoch token for a directly mapped XMem
// physical range [startVa, startVa + totalBytes). Succeeds ONLY when every byte
// is directly mapped in state.activeMappings (no unmapped peer-alias indirection,
// no pending deferred unmaps) to live PFNs inside one SectionBlock of <= 64 chunks.
BOOL WINAPI XMemCompatQuerySectionRangeEpoch(
    UINT64 startVa,
    SIZE_T totalBytes,
    XMemCompatSectionRangeEpoch* outEpoch) {
    if (!outEpoch) {
        return FALSE;
    }
    *outEpoch = {};
    if (startVa < 0x10000ull || totalBytes == 0u ||
        totalBytes > static_cast<SIZE_T>(UINTPTR_MAX - startVa)) {
        return FALSE;
    }
    const UINT64 endVa = startVa + static_cast<UINT64>(totalBytes);
    auto& state = State();
    SrwSharedLock mapping(state.mappingLock);
    if (state.deferredUnmap.HasOverlappingPending(
            static_cast<uintptr_t>(startVa), static_cast<uintptr_t>(endVa))) {
        return FALSE;
    }
    // Free can withdraw PFNs while holding a shared mapping lock. Keep both
    // the section epochs and the public generation in the same snapshot.
    SrwSharedLock physical(state.physicalLock);
    const SectionBlock* section = nullptr;
    UINT64 minSecOff = UINT64_MAX;
    UINT64 maxSecEnd = 0ull;
    for (UINT64 cur = startVa; cur < endVa; ) {
        const auto it = FindMappingContainingLocked(state, static_cast<uintptr_t>(cur));
        if (it == state.activeMappings.end()) {
            return FALSE;
        }
        const ActiveMappingRecord& view = it->second;
        if (!view.section || view.section->sectionSlotId == 0u || cur < view.viewAddr) {
            return FALSE;
        }
        const UINT64 offInView = cur - static_cast<UINT64>(view.viewAddr);
        if (offInView >= static_cast<UINT64>(view.viewSize)) {
            return FALSE;
        }
        if (!section) {
            section = view.section.get();
        } else if (view.section.get() != section) {
            return FALSE;
        }
        const UINT64 span = (std::min)(endVa - cur, static_cast<UINT64>(view.viewSize) - offInView);
        if (span == 0ull || offInView > UINT64_MAX - view.sectionOffset ||
            span > UINT64_MAX - (view.sectionOffset + offInView)) {
            return FALSE;
        }
        const UINT64 secStart = view.sectionOffset + offInView;
        const UINT64 secEnd = secStart + span;
        if (section->physicalFreeSerial != 0ull &&
            !IsSectionPfnRangeLiveLocked(state, *section, view.pfn + offInView / kPage4KiB,
                                       secStart, static_cast<SIZE_T>(span))) {
            return FALSE;
        }
        if (secStart < minSecOff) {
            minSecOff = secStart;
        }
        if (secEnd > maxSecEnd) {
            maxSecEnd = secEnd;
        }
        cur += span;
    }
    if (!section || maxSecEnd <= minSecOff) {
        return FALSE;
    }
    const UINT64 firstChunk64 = minSecOff >> kSectionEpochChunkShift;
    const UINT64 lastChunk64 = (maxSecEnd - 1ull) >> kSectionEpochChunkShift;
    if (firstChunk64 > UINT32_MAX || lastChunk64 < firstChunk64) {
        return FALSE;
    }
    const UINT64 chunkCount64 = (lastChunk64 - firstChunk64) + 1ull;
    if (chunkCount64 == 0ull || chunkCount64 > static_cast<UINT64>(kSectionEpochMaxQueryChunks)) {
        return FALSE;
    }
    const UINT32 firstChunk = static_cast<UINT32>(firstChunk64);
    const UINT32 chunkCount = static_cast<UINT32>(chunkCount64);
    const UINT64 expectedSum = ReadSectionEpochRangeSum(section->sectionSlotId, firstChunk, chunkCount);
    if (expectedSum == 0ull) {
        return FALSE;
    }
    outEpoch->sectionSlotId = section->sectionSlotId;
    outEpoch->firstChunk = firstChunk;
    outEpoch->chunkCount = chunkCount;
    outEpoch->reserved = 0u;
    outEpoch->expectedEpochSum = expectedSum;
    outEpoch->mappingGen = XMemCompatGetMappingGeneration();
    return TRUE;
}

// Lock-free, zero-syscall check whether any mapping/unmap/remap/free touched
// the section-chunk range captured in *token (pure atomic acquire loads).
BOOL WINAPI XMemCompatIsSectionRangeUnchanged(const XMemCompatSectionRangeEpoch* token) {
    if (!token || token->sectionSlotId == 0u ||
        token->chunkCount == 0u || token->chunkCount > kSectionEpochMaxQueryChunks) {
        return FALSE;
    }
    UINT64 observedGen = 0ull;
    // A mapping batch can freeze the public generation, and a physical
    // withdrawal advances it only after updating the affected sections.
    if (!TryObserveMappingGeneration(observedGen)) {
        return FALSE;
    }
    // Some ordinary map operations publish the global generation after
    // updating a section. Only the section's epochs validate this token.
    const UINT64 curSum = ReadSectionEpochRangeSum(
        token->sectionSlotId, token->firstChunk, token->chunkCount);
    UINT64 afterGen = 0ull;
    return (curSum != 0ull && curSum == token->expectedEpochSum &&
            TryObserveMappingGeneration(afterGen) && afterGen == observedGen) ? TRUE : FALSE;
}

BOOL WINAPI XMemCompatWriteMappedChecked(UINT64 titleVa, UINT64 cpuVa, UINT64 identity,
                                        const void* src, SIZE_T bytes) {
    if (!src || !identity) return FALSE;
    auto& state = State();
    SrwSharedLock mapping(state.mappingLock);
    SrwSharedLock physical(state.physicalLock);
    UINT64 current = 0;
    if (QueryMappedIdentityLocked(state, titleVa, cpuVa, bytes, current) != 1 || current != identity)
        return FALSE;
    // Prevent xmem remap/free between validation and the actual CPU store.
    return CopyMappedBytesGuarded(cpuVa, src, bytes) ? TRUE : FALSE;
}

BOOL WINAPI XMemCompatWriteMappedCheckedRuns(UINT64 pageTitleVa, UINT64 pageCpuVa,
                                            UINT64 pageIdentity, SIZE_T pageSpanBytes,
                                            const XMemCompatWriteRun* runs, SIZE_T runCount) {
    if (!pageIdentity || pageSpanBytes == 0u || pageSpanBytes > kPage64KiB ||
        !runs || runCount == 0u || pageCpuVa < 0x10000ull || pageSpanBytes > UINTPTR_MAX - pageCpuVa) {
        return FALSE;
    }
    for (SIZE_T i = 0u; i < runCount; ++i) {
        if (!runs[i].src || runs[i].bytes == 0u ||
            runs[i].offsetInPage > pageSpanBytes ||
            runs[i].bytes > pageSpanBytes - runs[i].offsetInPage) {
            return FALSE;
        }
    }
    auto& state = State();
    SrwSharedLock mapping(state.mappingLock);
    SrwSharedLock physical(state.physicalLock);
    UINT64 current = 0;
    if (QueryMappedIdentityLocked(state, pageTitleVa, pageCpuVa, pageSpanBytes, current) != 1 ||
        current != pageIdentity) {
        return FALSE;
    }
    return CopyMappedRunsGuarded(pageCpuVa, runs, runCount) ? TRUE : FALSE;
}

BOOL WINAPI XMemCompatCommitMappedRange(UINT64 cpuVa, SIZE_T bytes) {
    if (cpuVa < 0x10000ull || bytes == 0u || bytes > UINTPTR_MAX - cpuVa) {
        return FALSE;
    }
    auto& state = State();
    SrwSharedLock mapping(state.mappingLock);
    const UINT64 end = cpuVa + bytes;
    for (UINT64 cursor = cpuVa; cursor < end; ) {
        const auto it = FindMappingContainingLocked(state, static_cast<uintptr_t>(cursor));
        if (it == state.activeMappings.end()) {
            return FALSE;
        }
        const auto& view = it->second;
        if (!view.section || cursor < view.viewAddr) {
            return FALSE;
        }
        const UINT64 offset = cursor - view.viewAddr;
        if (offset >= view.viewSize) {
            return FALSE;
        }
        const SIZE_T span = static_cast<SIZE_T>((std::min)(end - cursor, UINT64{view.viewSize} - offset));
        if (span == 0u ||
            state.deferredUnmap.HasOverlappingPending(
                static_cast<uintptr_t>(cursor), static_cast<uintptr_t>(cursor + span))) {
            return FALSE;
        }
        if (view.section->demandCommit) {
            if ((view.viewProtect & 0xFFu) == PAGE_NOACCESS ||
                !view.section->CommitViewRange(
                    view.viewAddr, view.viewSize, view.sectionOffset,
                    static_cast<uintptr_t>(cursor), span, view.viewProtect)) {
                return FALSE;
            }
        }
        cursor += span;
    }
    return TRUE;
}


BOOL WINAPI XMemCompatQueryPhysicalPageSpan(
    const ULONG_PTR* PageArray,
    UINT16 PageOffsetBytes,
    SIZE_T ByteCount,
    SIZE_T* OutPageCount) {
    if (!OutPageCount) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    *OutPageCount = 0;
    if (ByteCount == 0) {
        return TRUE;
    }
    if (!PageArray) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    auto& state = State();
    SrwSharedLock guard(state.physicalLock);
    const PhysicalAllocChunk* chunkHint = nullptr;
    SIZE_T covered = 0;
    SIZE_T count = 0;
    while (covered < ByteCount) {
        if (count == 65536u) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        ULONG_PTR pfn{};
        if (!TryReadPageNumber(PageArray, count, pfn)) {
            SetLastError(ERROR_NOACCESS);
            return FALSE;
        }
        if (pfn == 0u) {
            SetLastError(ERROR_NOT_READY);
            return FALSE;
        }
        ULONG_PTR chunkIdx = 0;
        const PhysicalAllocChunk* chunk = FindPhysicalPageLocked(state, pfn, chunkHint, chunkIdx);
        if (!chunk || !chunk->section || !chunk->section->handle) {
            if (IsXMemTraceEnabled()) {
                static std::atomic<UINT64> s_qMiss{0};
                const UINT64 idx = s_qMiss.fetch_add(1, std::memory_order_relaxed) + 1;
                if (idx <= 16 || (idx & (idx - 1)) == 0) {
                    pc_compat::Trace("[pc_compat][xmem] CompatQueryPhysSpan miss #%llu idx=%zu pfn=0x%llX off=0x%X bytes=0x%zX",
                                     static_cast<unsigned long long>(idx), count,
                                     static_cast<unsigned long long>(pfn),
                                     static_cast<unsigned>(PageOffsetBytes), ByteCount);
                }
            }
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        const SIZE_T pSize = chunk->pageSize;
        const SIZE_T offInPage = (count == 0) ? static_cast<SIZE_T>(PageOffsetBytes) : 0u;
        if (offInPage >= pSize) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        covered += (pSize - offInPage);
        ++count;
    }
    *OutPageCount = count;
    return TRUE;
}

BOOL WINAPI XMemCompatWritePhysicalPages(
    const ULONG_PTR* PageArray,
    SIZE_T PageCount,
    UINT16 PageOffsetBytes,
    const void* SrcBuffer,
    SIZE_T ByteCount) {
    return TransferCompatPhysicalPages(PageArray, PageCount, PageOffsetBytes, const_cast<void*>(SrcBuffer), ByteCount, true);
}

BOOL WINAPI XMemCompatReadPhysicalPages(
    const ULONG_PTR* PageArray,
    SIZE_T PageCount,
    UINT16 PageOffsetBytes,
    void* DstBuffer,
    SIZE_T ByteCount) {
    return TransferCompatPhysicalPages(PageArray, PageCount, PageOffsetBytes, DstBuffer, ByteCount, false);
}

BOOL WINAPI XMemCompatEnumMappedRangesForPhysicalPages(
    const ULONG_PTR* PageArray,
    SIZE_T PageCount,
    UINT16 PageOffsetBytes,
    SIZE_T ByteCount,
    XMemCompatMappedRangeCallbackFn Callback,
    void* UserContext) {
    if (ByteCount == 0u) {
        return TRUE;
    }
    if (!PageArray || PageCount == 0u || !Callback) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    CompatSectionRun smallRuns[kSmallCompatRuns]{};
    size_t smallRunCount = 0u;
    std::vector<CompatSectionRun> heapRuns;
    ULONG_PTR firstPfn = 0u;
    SIZE_T firstPageSize = 0u;
    SIZE_T usedPages = 0u;
    auto& state = State();
    if (!CollectCompatSectionRuns(
            state, PageArray, PageCount, PageOffsetBytes, ByteCount,
            smallRuns, smallRunCount, heapRuns, firstPfn, firstPageSize, usedPages)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const CompatSectionRun* runs = heapRuns.empty() ? smallRuns : heapRuns.data();
    const size_t runCount = heapRuns.empty() ? smallRunCount : heapRuns.size();
    if (runCount == 0u) {
        return TRUE;
    }

    struct MappedVaRange {
        UINT64 va = 0ull;
        UINT64 bytes = 0ull;
    };
    constexpr size_t kSmallMappedRanges = 64u;
    MappedVaRange smallRanges[kSmallMappedRanges]{};
    size_t smallRangeCount = 0u;
    std::vector<MappedVaRange> heapRanges;
    auto pushRange = [&](UINT64 va, UINT64 len) {
        if (heapRanges.empty() && smallRangeCount < kSmallMappedRanges) {
            smallRanges[smallRangeCount++] = MappedVaRange{va, len};
            return;
        }
        if (heapRanges.empty()) {
            heapRanges.reserve(kSmallMappedRanges * 2u);
            heapRanges.insert(heapRanges.end(), smallRanges, smallRanges + smallRangeCount);
        }
        heapRanges.push_back(MappedVaRange{va, len});
    };
    {
        // Reverse section index: O(log views + hits) per run instead of a full
        // activeMappings sweep on every DirectStorage write notification.
        SrwSharedLock guard(state.mappingLock);
        for (size_t i = 0u; i < runCount; ++i) {
            const auto& run = runs[i];
            const UINT64 runStart = run.sectionOffset;
            const UINT64 runEnd = runStart + static_cast<UINT64>(run.byteLength);
            ForEachSectionViewLocked(state, run.section.get(), runStart, run.byteLength,
                [&](UINT64 viewSecStart, const SectionViewRef& view) {
                    const UINT64 viewSecEnd = viewSecStart + static_cast<UINT64>(view.viewSize);
                    const UINT64 ovStart = (std::max)(viewSecStart, runStart);
                    const UINT64 ovEnd = (std::min)(viewSecEnd, runEnd);
                    if (ovStart >= ovEnd) {
                        return;
                    }
                    const UINT64 va = static_cast<UINT64>(view.viewAddr) + (ovStart - viewSecStart);
                    const UINT64 len = ovEnd - ovStart;
                    pushRange(va, len);
                });
        }
    }
    MappedVaRange* rangeData = heapRanges.empty() ? smallRanges : heapRanges.data();
    const size_t rangeCount = heapRanges.empty() ? smallRangeCount : heapRanges.size();
    if (rangeCount == 0u) {
        return TRUE;
    }
    std::sort(rangeData, rangeData + rangeCount, [](const MappedVaRange& a, const MappedVaRange& b) noexcept {
        return a.va < b.va;
    });
    size_t mergedCount = 0u;
    for (size_t i = 0u; i < rangeCount; ++i) {
        const MappedVaRange& range = rangeData[i];
        if (mergedCount != 0u) {
            auto& previous = rangeData[mergedCount - 1u];
            const UINT64 previousEnd = previous.va + previous.bytes;
            const UINT64 rangeEnd = range.va + range.bytes;
            if (range.va <= previousEnd) {
                previous.bytes = (std::max)(previousEnd, rangeEnd) - previous.va;
                continue;
            }
        }
        rangeData[mergedCount++] = range;
    }
    for (size_t i = 0u; i < mergedCount; ++i) {
        Callback(rangeData[i].va, rangeData[i].bytes, UserContext);
    }
    return TRUE;
}

UINT64 WINAPI XMemCompatTranslateAliasAddress(UINT64 VirtualAddress) {
    if (VirtualAddress == 0ull) {
        return 0ull;
    }

    UINT64 cpuVa = VirtualAddress;
    return QueryUmaRange(VirtualAddress, 1u, &cpuVa) == MEM_COMMIT ? cpuVa : VirtualAddress;
}

DWORD WINAPI XMemCompatQueryUmaRange(UINT64 titleVa, SIZE_T bytes, UINT64* outCpuVa) {
    return QueryUmaRange(titleVa, bytes, outCpuVa);
}

UINT64 WINAPI XMemCompatGetMappingGeneration() {
    return g_xmemMappingGen.load(std::memory_order_acquire);
}

BOOL WINAPI XMemCompatTryGetStableMappingGeneration(UINT64* outGeneration) {
    if (!outGeneration) {
        return FALSE;
    }
    *outGeneration = 0ull;
    return TryObserveMappingGeneration(*outGeneration) ? TRUE : FALSE;
}

UINT64 WINAPI XMemCompatGetLogicalPoolPeerGeneration(UINT64 address) {
    const uint64_t seq0 = g_xmemMappingBatchSeq.load(std::memory_order_acquire);
    if ((seq0 & 1ull) != 0ull) {
        return 0ull;
    }
    const UINT64 peerGen = QueryLogicalPoolPeerGenerationLockFree(address);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (g_xmemMappingBatchSeq.load(std::memory_order_acquire) != seq0) {
        return 0ull;
    }
    if (peerGen != 0ull) {
        return peerGen;
    }
    UINT64 stableMapGen = 0ull;
    if (!TryObserveMappingGeneration(stableMapGen)) {
        return 0ull;
    }
    return 0x8000000000000000ull | (stableMapGen & 0x7FFFFFFFFFFFFFFFull);
}

// Private inter-DLL ABI: output counts always describe 64 KiB backing pages.
BOOL WINAPI XMemCompatUpdateGpuPageMappingsV2(
    UINT32 NumRanges,
    const void* Ranges,
    UINT64 SrcPoolBaseVa,
    UINT32 SrcPoolPageCount,
    UINT32 Flags,
    UINT64* OutMappedPages,
    UINT64* OutUnmappedPages,
    ChangedRangeFn ReportRange,
    void* ReportContext) try {
    if (OutMappedPages) {
        *OutMappedPages = 0ull;
    }
    if (OutUnmappedPages) {
        *OutUnmappedPages = 0ull;
    }
    if ((Flags & ~kValidFlags) != 0u) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (NumRanges == 0u) {
        return TRUE;
    }
    const UINT64 pageBytes = PageBytes(Flags);
    const UINT64 backingPagesPerPage = pageBytes / kPage64KiB;
    if (!Ranges || NumRanges > kMaxGpuPageMapRanges) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    // Snapshot title-provided range and op arrays via SEH before taking state.lock.
    GpuPageMapBatchScratch& scratch = GetThreadLocalGpuBatchScratch();
    scratch.ResetForCall();
    struct ScratchCleanupGuard {
        GpuPageMapBatchScratch& s;
        ~ScratchCleanupGuard() noexcept { s.TrimAndReleaseRefs(); }
    } scratchGuard{scratch};

    auto& rawRanges = scratch.rawRanges;
    rawRanges.resize(static_cast<size_t>(NumRanges));
    if (!TryCopyMemorySeh(rawRanges.data(), Ranges,
                          static_cast<SIZE_T>(NumRanges) * sizeof(ScarlettVmRange))) {
        SetLastError(ERROR_NOACCESS);
        return FALSE;
    }

    auto& ranges = scratch.ranges;
    ranges.reserve(rawRanges.size());
    auto& allOps = scratch.allOps;
    bool hasAnyMapOp = false;
    UINT64 totalMapPages = 0ull;
    for (UINT32 ri = 0u; ri < NumRanges; ++ri) {
        const ScarlettVmRange& r = rawRanges[ri];
        if (r.numOps == 0u) {
            continue;
        }
        if (!r.pOps || static_cast<SIZE_T>(r.numOps) > kMaxGpuPageMapTotalOps - allOps.size()) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        const SIZE_T opsOffset = allOps.size();
        allOps.resize(opsOffset + static_cast<size_t>(r.numOps));
        if (!TryCopyMemorySeh(allOps.data() + opsOffset, r.pOps,
                              static_cast<SIZE_T>(r.numOps) * sizeof(ScarlettVmMappingOp))) {
            SetLastError(ERROR_NOACCESS);
            return FALSE;
        }

        UINT64 rangePages = 0ull;
        for (UINT32 oi = 0u; oi < r.numOps; ++oi) {
            const ScarlettVmMappingOp& op = allOps[opsOffset + oi];
            if (op.op > kSkip) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            if (IsMap(op.op) && op.numPages > 0u) {
                hasAnyMapOp = true;
                const UINT64 backingPages = static_cast<UINT64>(op.numPages) * backingPagesPerPage;
                if (backingPages > static_cast<UINT64>(kMaxGpuPageMapTotalOps) - totalMapPages) {
                    SetLastError(ERROR_INVALID_PARAMETER);
                    return FALSE;
                }
                totalMapPages += backingPages;
            }
            if (rangePages > (std::numeric_limits<UINT64>::max)() - static_cast<UINT64>(op.numPages)) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            rangePages += static_cast<UINT64>(op.numPages);
        }

        ranges.push_back(CopiedVmRange{
            static_cast<uintptr_t>(r.dstGpuVa),
            opsOffset,
            r.numOps,
            rangePages,
        });
    }

    if (ranges.empty()) {
        return TRUE;
    }

    const ScopedAuditCallerRvas auditCaller;
    FailureLastError lastError;
    auto& state = State();
    // Pre-drain overlapping pending deferred unmaps OUTSIDE mappingLock so concurrent
    // UMA/readback/descriptor queries never stall behind background UnmapViewOfFile2.
    if (state.deferredUnmap.HasPendingCount()) {
        for (const CopiedVmRange& r : ranges) {
            if (r.dstGpuVa == 0u || r.totalPages == 0ull) {
                continue;
            }
            if (r.totalPages > static_cast<UINT64>((std::numeric_limits<SIZE_T>::max)() / pageBytes)) {
                continue;
            }
            const SIZE_T spanBytes = static_cast<SIZE_T>(r.totalPages * pageBytes);
            if (r.dstGpuVa > UINTPTR_MAX - spanBytes) {
                continue;
            }
            const uintptr_t spanEnd = r.dstGpuVa + spanBytes;
            if (!state.deferredUnmap.IsOutsidePendingBoundsLockFree(r.dstGpuVa, spanEnd)) {
                state.deferredUnmap.DrainRange(r.dstGpuVa, spanEnd);
            }
        }
    }
    SrwUniqueLock guard(state.mappingLock);

    const uintptr_t srcBase = static_cast<uintptr_t>(SrcPoolBaseVa);
    const ActiveMappingRecord* cachedSrcMap = nullptr;
    if (hasAnyMapOp) {
        if (srcBase == 0 || (srcBase % pageBytes) != 0u || SrcPoolPageCount == 0u) {
            return lastError.Return(ERROR_INVALID_PARAMETER);
        }
        const auto baseSrcIt = FindMappingContainingLocked(state, srcBase);
        if (baseSrcIt == state.activeMappings.end()) {
            return lastError.Return(ERROR_INVALID_ADDRESS);
        }
        cachedSrcMap = &baseSrcIt->second;
    }

    // Pass 1: Validate every destination range (managed Pool B PlaceholderRegion) and resolve
    // every Pool C source physical page before mutating any mappings.
    auto& resolvedMapPages = scratch.resolvedMapPages;
    resolvedMapPages.reserve(static_cast<size_t>(totalMapPages));
    auto& pinnedSections = scratch.pinnedSections;
    {
        PlaceholderRegion* cachedDstRegion = nullptr;
        const PhysicalAllocChunk* physChunkHint = nullptr;
        const SectionBlock* lastPinnedRaw = nullptr;
        uint32_t lastPinIdx = 0u;
        SrwSharedLock physUnlock(state.physicalLock, std::defer_lock);
        if (hasAnyMapOp) {
            physUnlock.lock();
        }

        for (size_t ri = 0u; ri < ranges.size(); ++ri) {
            CopiedVmRange& r = ranges[ri];
            if (r.dstGpuVa == 0 || (r.dstGpuVa % pageBytes) != 0u) {
                return lastError.Return(ERROR_INVALID_ADDRESS);
            }
            const UINT64 checkPages = (r.totalPages > 0ull) ? r.totalPages : 1ull;
            if (checkPages > static_cast<UINT64>((std::numeric_limits<SIZE_T>::max)() / pageBytes)) {
                return lastError.Return(ERROR_INVALID_ADDRESS);
            }
            const SIZE_T rangeBytes = static_cast<SIZE_T>(checkPages * pageBytes);
            if (r.dstGpuVa > UINTPTR_MAX - rangeBytes) {
                return lastError.Return(ERROR_INVALID_ADDRESS);
            }
            PlaceholderRegion* dstRegion = nullptr;
            if (cachedDstRegion &&
                r.dstGpuVa >= cachedDstRegion->baseAddr &&
                rangeBytes <= cachedDstRegion->totalSize &&
                r.dstGpuVa - cachedDstRegion->baseAddr <= cachedDstRegion->totalSize - rangeBytes) {
                dstRegion = cachedDstRegion;
            } else {
                dstRegion = FindEnclosingPlaceholderRegionLocked(state, r.dstGpuVa, rangeBytes);
                if (dstRegion && dstRegion->usesPlaceholders) {
                    cachedDstRegion = dstRegion;
                }
            }
            if (!dstRegion || !dstRegion->usesPlaceholders) {
                if (IsXMemTraceEnabled()) {
                    static std::atomic<UINT64> s_badDstCount{0};
                    const UINT64 idx = s_badDstCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                    if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
                        pc_compat::Trace(
                            "[pc_compat][xmem] CompatUpdateGpuPageMappings invalid dst #%llu va=0x%llX bytes=0x%zX hasRegion=%d usesPh=%d",
                            static_cast<unsigned long long>(idx),
                            static_cast<unsigned long long>(r.dstGpuVa),
                            rangeBytes,
                            dstRegion ? 1 : 0,
                            (dstRegion && dstRegion->usesPlaceholders) ? 1 : 0);
                    }
                }
                return lastError.Return(ERROR_INVALID_ADDRESS);
            }
            r.ownerRegionBase = dstRegion->baseAddr;
            r.regionEnd = dstRegion->baseAddr + dstRegion->totalSize;
            r.ownerRegion = dstRegion;

            for (UINT32 oi = 0u; oi < r.numOps; ++oi) {
                const ScarlettVmMappingOp& op = allOps[r.opsOffset + oi];
                if (!IsMap(op.op) || op.numPages == 0u) {
                    continue;
                }
                const UINT64 endSrcPage =
                    static_cast<UINT64>(op.srcPageIndex) + (op.op == kConstant ? 1ull : op.numPages);
                if (endSrcPage > static_cast<UINT64>(SrcPoolPageCount)) {
                    if (IsXMemTraceEnabled()) {
                        static std::atomic<UINT64> s_oobSrcCount{0};
                        const UINT64 idx = s_oobSrcCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
                            pc_compat::Trace(
                                "[pc_compat][xmem] CompatUpdateGpuPageMappings src OOB #%llu srcIdx=%u numPages=%u poolPages=%u",
                                static_cast<unsigned long long>(idx),
                                op.srcPageIndex, op.numPages, SrcPoolPageCount);
                        }
                    }
                    return lastError.Return(ERROR_INVALID_PARAMETER);
                }
                const UINT64 numBackingPages = static_cast<UINT64>(op.numPages) * backingPagesPerPage;
                for (UINT64 k = 0u; k < numBackingPages; ++k) {
                    // A constant 2 MiB range repeats the entire 2 MiB source page,
                    // not its first 64 KiB backing page.
                    const UINT64 srcIndex = static_cast<UINT64>(op.srcPageIndex) * backingPagesPerPage +
                        (op.op == kConstant ? k % backingPagesPerPage : k);
                    ResolvedPhysPage page{};
                    if (!ResolvePoolCPageLocked(
                            state, srcBase, static_cast<UINT64>(SrcPoolPageCount) * backingPagesPerPage,
                            srcIndex,
                            cachedSrcMap, physChunkHint, pinnedSections, lastPinnedRaw, lastPinIdx, page)) {
                        if (IsXMemTraceEnabled()) {
                            static std::atomic<UINT64> s_missSrcCount{0};
                            const UINT64 idx = s_missSrcCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                            if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
                                pc_compat::Trace(
                                    "[pc_compat][xmem] CompatUpdateGpuPageMappings src miss #%llu srcBase=0x%llX srcIdx=%u+%llu/%u",
                                    static_cast<unsigned long long>(idx),
                                    static_cast<unsigned long long>(srcBase),
                                    op.srcPageIndex, static_cast<unsigned long long>(k), SrcPoolPageCount);
                            }
                        }
                        return lastError.Return(ERROR_INVALID_PARAMETER);
                    }
                    resolvedMapPages.push_back(page);
                }
            }
        }
    }

    // Pass 1.5: Build normalized disjoint intervals sorted by VA (preserving exact
    // last-writer-wins order for any overlapping ops within the batch). This allows
    // out-of-order and interleaved adjacent MAP/UNMAP ranges to coalesce into minimal
    // MapViewOfFile3 / UnmapViewOfFile2 syscalls without redundant splits.
    auto& batchIntervals = scratch.batchIntervals;
    batchIntervals.reserve(allOps.size());
    bool isStrictlyAscending = true;
    UINT64 inputMapPages = 0ull;
    UINT64 inputUnmapPages = 0ull;
    {
        size_t buildResolvedIdx = 0u;
        for (size_t ri = 0u; ri < ranges.size(); ++ri) {
            const CopiedVmRange& r = ranges[ri];
            uintptr_t dstVa = r.dstGpuVa;
            for (UINT32 oi = 0u; oi < r.numOps; ++oi) {
                const ScarlettVmMappingOp& op = allOps[r.opsOffset + oi];
                if (op.numPages == 0u) {
                    continue;
                }
                const UINT64 backingPages = static_cast<UINT64>(op.numPages) * backingPagesPerPage;
                const SIZE_T opBytes = static_cast<SIZE_T>(backingPages * kPage64KiB);
                const uintptr_t endVa = dstVa + opBytes;
                if (op.op == kSkip) {
                    dstVa = endVa;
                    continue;
                }
                const bool isMap = IsMap(op.op);
                VmBatchInterval iv{};
                iv.endVa = endVa;
                iv.ownerRegionBase = r.ownerRegionBase;
                iv.regionEnd = r.regionEnd;
                iv.ownerRegion = r.ownerRegion;
                iv.isMap = isMap;
                if (isMap) {
                    iv.resolvedStart = buildResolvedIdx;
                    buildResolvedIdx += static_cast<size_t>(backingPages);
                    inputMapPages += backingPages;
                } else {
                    inputUnmapPages += backingPages;
                }
                if (!batchIntervals.empty() && batchIntervals.back().second.endVa > dstVa) {
                    isStrictlyAscending = false;
                }
                batchIntervals.emplace_back(dstVa, iv);
                dstVa = endVa;
            }
        }
    }

    if (!isStrictlyAscending && batchIntervals.size() > 1u) {
        std::map<uintptr_t, VmBatchInterval> merged;
        for (const auto& [startVa, iv] : batchIntervals) {
            const uintptr_t endVa = iv.endVa;
            auto it = merged.lower_bound(startVa);
            if (it != merged.begin()) {
                auto prev = std::prev(it);
                if (prev->second.endVa > startVa) {
                    it = prev;
                }
            }
            while (it != merged.end() && it->first < endVa) {
                const uintptr_t eStart = it->first;
                const VmBatchInterval eVal = it->second;
                if (eStart < startVa && eVal.endVa > endVa) {
                    it->second.endVa = startVa;
                    VmBatchInterval rightVal = eVal;
                    if (rightVal.isMap) {
                        rightVal.resolvedStart += static_cast<size_t>((endVa - eStart) / kPage64KiB);
                    }
                    merged.emplace(endVa, rightVal);
                    break;
                }
                if (eStart < startVa) {
                    it->second.endVa = startVa;
                    ++it;
                } else if (eVal.endVa > endVa) {
                    VmBatchInterval rightVal = eVal;
                    if (rightVal.isMap) {
                        rightVal.resolvedStart += static_cast<size_t>((endVa - eStart) / kPage64KiB);
                    }
                    it = merged.erase(it);
                    merged.emplace(endVa, rightVal);
                    break;
                } else {
                    it = merged.erase(it);
                }
            }
            merged.emplace(startVa, iv);
        }
        batchIntervals.clear();
        batchIntervals.reserve(merged.size());
        for (const auto& [startVa, iv] : merged) {
            batchIntervals.emplace_back(startVa, iv);
        }
    }

    // Pass 2: Skip no-op remaps/unmaps, coalesce contiguous MAP / UNMAP runs within each
    // placeholder reservation, and coalesce all internal generation bumps into at most 1
    // published XMemCompatGetMappingGeneration() increment for the entire batch.
    ScopedMappingBatch batchGenGuard;

    struct PendingMapRun {
        uintptr_t startVa = 0;
        uintptr_t ownerRegionBase = 0;
        PlaceholderRegion* ownerRegion = nullptr;
        size_t firstResolvedIdx = 0;
        ULONG_PTR runPages = 0;
        ULONG_PTR maxRunPages = 0;
    };
    struct PendingUnmapRun {
        uintptr_t startVa = 0;
        uintptr_t ownerRegionBase = 0;
        SIZE_T bytes = 0;
        UINT64 pages = 0;
    };

    PendingMapRun pendingMap{};
    PendingUnmapRun pendingUnmap{};
    const ActiveMappingRecord* cachedExistingMap = nullptr;
    UINT64 mappedPages = 0ull;
    UINT64 mappedViews = 0ull;
    UINT64 skippedPages = 0ull;
    UINT64 unmappedPages = 0ull;
    UINT64 noopUnmapPages = 0ull;
    UINT64 unmapRuns = 0ull;
    constexpr ULONG_PTR kMaxCoalescedRunPages =
        static_cast<ULONG_PTR>(kMaxCoalescedViewBytes / kPage64KiB);

    // Stage every report until the batch outcome is known. A split failure
    // revokes a whole coalesced view before rebuilding its neighbors, so a
    // range first reported mapped in this batch can still be lost by a later
    // interval; emitting reports immediately would leave contradictory
    // map+unmap notifications for that range. On success the staged ranges
    // are emitted in their original order; on failure they are reconciled
    // with the actually lost ranges computed from the final mapping state.
    // Segmentation contract: one staged entry per mapping/unmap run (and per
    // already-identically-mapped page), exactly as reports were emitted
    // before staging existed. Adjacent same-flag runs are never coalesced
    // across run boundaries, so consumers observing runs (e.g. a repeated
    // CONSTANT page mapped in two runs) see the same segmentation.
    struct StagedRange {
        uintptr_t begin = 0;
        uintptr_t end = 0;
        bool isMap = false;
    };
    size_t overlappingViewCount = 0u;
    for (const auto& [intervalStart, interval] : batchIntervals) {
        const uintptr_t intervalEnd = interval.endVa;
        auto viewIt = state.activeMappings.upper_bound(intervalStart);
        if (viewIt != state.activeMappings.begin()) {
            --viewIt;
        }
        while (viewIt != state.activeMappings.end() && viewIt->first < intervalEnd) {
            if (viewIt->first + viewIt->second.viewSize > intervalStart) {
                ++overlappingViewCount;
            }
            ++viewIt;
        }
    }
    std::vector<StagedRange> stagedRanges;
    std::vector<LostRange> lostRanges;
    std::vector<LostRange> snapshotRanges;
    std::vector<LostRange> candidateRanges;
    std::vector<LostRange> finalRanges;
    stagedRanges.reserve(batchIntervals.size() * 2u + 16u);
    lostRanges.reserve(overlappingViewCount + batchIntervals.size() * 2u + 4u);
    snapshotRanges.reserve(overlappingViewCount + batchIntervals.size() * 2u + 4u);
    candidateRanges.reserve(overlappingViewCount * 2u + batchIntervals.size() * 2u + 4u);
    finalRanges.reserve(overlappingViewCount * 2u + batchIntervals.size() * 2u + 4u);
    bool reportsEmitted = false;

    const auto stageRange = [&](uintptr_t begin, uintptr_t end, bool isMap) {
        if (!ReportRange || begin >= end) {
            return;
        }
        // Deliberately no coalescing with the previous staged range: each
        // flush (map run, unmap run, identical page) is its own report.
        stagedRanges.push_back(StagedRange{begin, end, isMap});
    };

    // dst := src minus every active mapping overlapping [extentBegin, extentEnd).
    // src and dst must be distinct vectors; both hold ascending disjoint pieces.
    const auto subtractActiveMappings = [&](const std::vector<LostRange>& src,
                                            uintptr_t extentBegin,
                                            uintptr_t extentEnd,
                                            std::vector<LostRange>& dst) {
        dst.clear();
        if (src.empty()) {
            return;
        }
        auto viewIt = state.activeMappings.upper_bound(extentBegin);
        if (viewIt != state.activeMappings.begin()) {
            --viewIt;
        }
        while (viewIt != state.activeMappings.end() && viewIt->first < extentEnd &&
               viewIt->first + viewIt->second.viewSize <= extentBegin) {
            ++viewIt;
        }
        for (const LostRange& piece : src) {
            uintptr_t cur = piece.begin;
            while (viewIt != state.activeMappings.end() && viewIt->first < piece.end) {
                const uintptr_t viewBegin = viewIt->first;
                const uintptr_t viewEnd = viewBegin + viewIt->second.viewSize;
                if (viewEnd <= cur) {
                    ++viewIt;
                    continue;
                }
                if (viewBegin > cur) {
                    dst.push_back(LostRange{cur, (std::min)(viewBegin, piece.end)});
                }
                cur = (std::max)(cur, viewEnd);
                if (viewEnd <= piece.end) {
                    ++viewIt;
                }
                if (cur >= piece.end) {
                    break;
                }
            }
            if (cur < piece.end) {
                dst.push_back(LostRange{cur, piece.end});
            }
        }
    };

    // dst := src with [begin, end) inserted, overlapping/adjacent pieces coalesced.
    const auto mergeIntervalInto = [&](const std::vector<LostRange>& src,
                                       uintptr_t begin,
                                       uintptr_t end,
                                       std::vector<LostRange>& dst) {
        dst.clear();
        uintptr_t curBegin = 0;
        uintptr_t curEnd = 0;
        bool active = false;
        bool inserted = false;
        const auto feed = [&](uintptr_t pieceBegin, uintptr_t pieceEnd) {
            if (!active) {
                curBegin = pieceBegin;
                curEnd = pieceEnd;
                active = true;
            } else if (pieceBegin <= curEnd) {
                if (pieceEnd > curEnd) {
                    curEnd = pieceEnd;
                }
            } else {
                dst.push_back(LostRange{curBegin, curEnd});
                curBegin = pieceBegin;
                curEnd = pieceEnd;
            }
        };
        for (const LostRange& piece : src) {
            if (!inserted && begin < piece.begin) {
                feed(begin, end);
                inserted = true;
            }
            feed(piece.begin, piece.end);
        }
        if (!inserted) {
            feed(begin, end);
        }
        if (active) {
            dst.push_back(LostRange{curBegin, curEnd});
        }
    };

    const auto emitStaged = [&]() {
        if (!ReportRange || reportsEmitted) {
            reportsEmitted = true;
            return;
        }
        reportsEmitted = true;
        for (const StagedRange& range : stagedRanges) {
            ReportRange(ReportContext, range.begin, range.end, range.isMap);
        }
    };

    // Emit staged ranges with overrides applied last: staged portions
    // covered by an override are suppressed in the first pass and emitted
    // once as unmapped in the second pass, which reports every override
    // range in full. Both lists are ascending and disjoint.
    // Failure-path segmentation: the first pass walks the unmerged staged
    // runs and only splits a run where an override boundary cuts it; it
    // never merges adjacent same-flag staged runs. The second pass reports
    // the final lost set (already-active mappings subtracted, so rebuilt
    // or never-revoked pages are excluded) as merged half-open intervals,
    // because that set is a coverage result, not a sequence of original
    // runs; reporting it after the surviving staged pieces supersedes any
    // earlier map report for a range that was ultimately lost.
    const auto emitFinalFailure = [&](const std::vector<LostRange>& overrides) {
        if (!ReportRange || reportsEmitted) {
            reportsEmitted = true;
            return;
        }
        reportsEmitted = true;
        size_t overrideIdx = 0u;
        for (const StagedRange& range : stagedRanges) {
            uintptr_t cur = range.begin;
            while (overrideIdx < overrides.size() && overrides[overrideIdx].end <= cur) {
                ++overrideIdx;
            }
            for (size_t j = overrideIdx; j < overrides.size() &&
                 overrides[j].begin < range.end && cur < range.end; ++j) {
                if (overrides[j].begin > cur) {
                    ReportRange(ReportContext, cur,
                                (std::min)(overrides[j].begin, range.end), range.isMap);
                }
                cur = (std::max)(cur, overrides[j].end);
            }
            if (cur < range.end) {
                ReportRange(ReportContext, cur, range.end, range.isMap);
            }
        }
        for (const LostRange& overrideRange : overrides) {
            ReportRange(ReportContext, overrideRange.begin, overrideRange.end, false);
        }
    };

    const auto flushPendingMap = [&]() -> bool {
        if (pendingMap.runPages == 0u) {
            return true;
        }
        const ResolvedPhysPage& firstRes = resolvedMapPages[pendingMap.firstResolvedIdx];
        const PhysicalPageRecord firstPage{
            firstRes.pfn,
            pinnedSections[firstRes.sectionPinIdx],
            firstRes.sectionOffset,
            firstRes.pageSize,
            firstRes.win32Protect,
            firstRes.originalFlags,
            firstRes.allocationCaller,
        };
        const uintptr_t runBegin = pendingMap.startVa;
        const uintptr_t runEnd = runBegin + pendingMap.runPages * kPage64KiB;
        // Snapshot the views overlapping the run so a failed internal split
        // can be reconciled against the final mapping state below.
        snapshotRanges.clear();
        {
            auto viewIt = state.activeMappings.upper_bound(runBegin);
            if (viewIt != state.activeMappings.begin()) {
                --viewIt;
            }
            while (viewIt != state.activeMappings.end() && viewIt->first < runEnd) {
                if (viewIt->first + viewIt->second.viewSize > runBegin) {
                    snapshotRanges.push_back(LostRange{viewIt->first,
                                                       viewIt->first + viewIt->second.viewSize});
                }
                ++viewIt;
            }
        }
        MapFailure failure{};
        const bool mapped = MapContiguousRunLocked(
            state, pendingMap.startVa, firstPage, pendingMap.runPages, nullptr, failure,
            /*commitOnMap=*/true, pendingMap.ownerRegion);
        const DWORD mapError = mapped ? ERROR_SUCCESS : (failure.error ? failure.error : GetLastError());
        // A failed replacement may have unmapped the old view. Stage even
        // that attempted range, conservatively as an unmap on failure.
        stageRange(runBegin, runEnd, mapped);
        if (!mapped) {
            // Internal split rebuilds that failed lose neighbor pages outside
            // the attempted run; they are exactly the snapshot views that no
            // longer have an active mapping. The attempted run itself stays
            // in the override set, matching the conservative report above.
            const uintptr_t hullBegin = snapshotRanges.empty()
                ? runBegin
                : (std::min)(snapshotRanges.front().begin, runBegin);
            const uintptr_t hullEnd = snapshotRanges.empty()
                ? runEnd
                : (std::max)(snapshotRanges.back().end, runEnd);
            subtractActiveMappings(snapshotRanges, hullBegin, hullEnd, candidateRanges);
            mergeIntervalInto(candidateRanges, runBegin, runEnd, finalRanges);
            emitFinalFailure(finalRanges);
            const DWORD err = mapError ? mapError : ERROR_GEN_FAILURE;
            if (OutMappedPages) {
                *OutMappedPages = mappedPages;
            }
            if (OutUnmappedPages) {
                *OutUnmappedPages = unmappedPages;
            }
            static std::atomic<UINT64> s_mapFailCount{0};
            const UINT64 idx = s_mapFailCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
                pc_compat::Trace(
                    "[pc_compat][xmem] CompatUpdateGpuPageMappings map fail #%llu va=0x%llX pfn=0x%llX runPages=%llu host=%s Win32=%lu",
                    static_cast<unsigned long long>(idx),
                    static_cast<unsigned long long>(pendingMap.startVa),
                    static_cast<unsigned long long>(firstPage.pfn),
                    static_cast<unsigned long long>(pendingMap.runPages),
                    failure.operation, err);
            }
            lastError.Return(err);
            return false;
        }
        mappedPages += static_cast<UINT64>(pendingMap.runPages);
        ++mappedViews;
        pendingMap = {};
        cachedExistingMap = nullptr;
        return true;
    };

    const auto flushPendingUnmap = [&]() -> bool {
        if (pendingUnmap.bytes == 0u) {
            return true;
        }
        stageRange(pendingUnmap.startVa, pendingUnmap.startVa + pendingUnmap.bytes, false);
        if (!HasOverlappingActiveMappingLocked(
                state, pendingUnmap.startVa, pendingUnmap.startVa + pendingUnmap.bytes)) {
            unmappedPages += pendingUnmap.pages;
            noopUnmapPages += pendingUnmap.pages;
            pendingUnmap = {};
            return true;
        }
        lostRanges.clear();
        MapFailure failure{};
        if (!UnmapRangeLocked(
                state,
                pendingUnmap.startVa,
                pendingUnmap.startVa + pendingUnmap.bytes,
                failure,
                /*coalesceFreed=*/true,
                /*allowDefer=*/true,
                &lostRanges)) {
            const DWORD err = failure.error ? failure.error : GetLastError();
            // A failed split may have revoked a whole coalesced view and
            // rebuilt only part of it. The truly lost set is the requested
            // range plus every range UnmapRangeLocked reports lost, minus
            // whatever is still actively mapped in the final state; rebuilt
            // neighbors and views that were never revoked are excluded.
            const uintptr_t reqBegin = pendingUnmap.startVa;
            const uintptr_t reqEnd = reqBegin + pendingUnmap.bytes;
            mergeIntervalInto(lostRanges, reqBegin, reqEnd, candidateRanges);
            subtractActiveMappings(candidateRanges, candidateRanges.front().begin,
                                   candidateRanges.back().end, finalRanges);
            // Replace this flush's staged request with the final lost set:
            // portions of the request that are still mapped (the view was
            // never revoked) must not be reported unmapped, and lost
            // portions are emitted from finalRanges instead of twice. Staged
            // entries are per-run and unmerged, so this request is exactly
            // the last entry; earlier adjacent runs keep their own entries.
            if (!stagedRanges.empty() && !stagedRanges.back().isMap &&
                stagedRanges.back().begin == reqBegin && stagedRanges.back().end == reqEnd) {
                stagedRanges.pop_back();
            }
            emitFinalFailure(finalRanges);
            if (OutMappedPages) {
                *OutMappedPages = mappedPages;
            }
            if (OutUnmappedPages) {
                *OutUnmappedPages = unmappedPages;
            }
            static std::atomic<UINT64> s_unmapFailCount{0};
            const UINT64 idx = s_unmapFailCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
                pc_compat::Trace(
                    "[pc_compat][xmem] CompatUpdateGpuPageMappings unmap fail #%llu va=0x%llX bytes=0x%zX host=%s Win32=%lu",
                    static_cast<unsigned long long>(idx),
                    static_cast<unsigned long long>(pendingUnmap.startVa),
                    pendingUnmap.bytes, failure.operation, err);
            }
            lastError.Return(err);
            return false;
        }
        unmappedPages += pendingUnmap.pages;
        ++unmapRuns;
        pendingUnmap = {};
        cachedExistingMap = nullptr;
        return true;
    };

    for (const auto& [startVa, iv] : batchIntervals) {
        const SIZE_T ivBytes = iv.endVa - startVa;
        const UINT64 ivPages = static_cast<UINT64>(ivBytes / kPage64KiB);
        const uintptr_t expectedOwnerBase = iv.ownerRegionBase;
        const uintptr_t regionEnd = iv.regionEnd;

        if (iv.isMap) {
            if (!flushPendingUnmap()) {
                return FALSE;
            }
            uintptr_t dstVa = startVa;
            for (UINT64 k = 0ull; k < ivPages; ++k) {
                const size_t pageIdx = iv.resolvedStart + static_cast<size_t>(k);
                const ResolvedPhysPage& page = resolvedMapPages[pageIdx];

                if (pendingMap.runPages > 0u) {
                    const uintptr_t pendingEndVa =
                        pendingMap.startVa + static_cast<SIZE_T>(pendingMap.runPages) * kPage64KiB;
                    const bool canExtend =
                        expectedOwnerBase == pendingMap.ownerRegionBase &&
                        dstVa == pendingEndVa &&
                        pendingMap.runPages < pendingMap.maxRunPages &&
                        CanCoalesceResolvedIntoRun(
                            resolvedMapPages[pendingMap.firstResolvedIdx], page, pendingMap.runPages) &&
                        !IsPageAlreadyIdenticallyMappedLocked(
                            state, dstVa, page, expectedOwnerBase, cachedExistingMap);
                    if (canExtend) {
                        ++pendingMap.runPages;
                        dstVa += kPage64KiB;
                        continue;
                    }
                    if (!flushPendingMap()) {
                        return FALSE;
                    }
                }

                if (IsPageAlreadyIdenticallyMappedLocked(
                        state, dstVa, page, expectedOwnerBase, cachedExistingMap)) {
                    stageRange(dstVa, dstVa + kPage64KiB, true);
                    ++mappedPages;
                    ++skippedPages;
                    dstVa += kPage64KiB;
                    continue;
                }

                const ULONG_PTR fitPages =
                    (regionEnd > dstVa)
                        ? static_cast<ULONG_PTR>((regionEnd - dstVa) / kPage64KiB)
                        : ULONG_PTR{1};
                pendingMap.startVa = dstVa;
                pendingMap.ownerRegionBase = expectedOwnerBase;
                pendingMap.ownerRegion = iv.ownerRegion;
                pendingMap.firstResolvedIdx = pageIdx;
                pendingMap.runPages = 1u;
                pendingMap.maxRunPages =
                    (std::max)(ULONG_PTR{1}, (std::min)(kMaxCoalescedRunPages, fitPages));
                dstVa += kPage64KiB;
            }
        } else {
            if (!flushPendingMap()) {
                return FALSE;
            }
            const bool canExtendUnmap =
                pendingUnmap.bytes > 0u &&
                expectedOwnerBase == pendingUnmap.ownerRegionBase &&
                startVa == pendingUnmap.startVa + pendingUnmap.bytes &&
                pendingUnmap.bytes <= (std::numeric_limits<SIZE_T>::max)() - ivBytes;
            if (canExtendUnmap) {
                pendingUnmap.bytes += ivBytes;
                pendingUnmap.pages += ivPages;
            } else {
                if (!flushPendingUnmap()) {
                    return FALSE;
                }
                pendingUnmap.startVa = startVa;
                pendingUnmap.ownerRegionBase = expectedOwnerBase;
                pendingUnmap.bytes = ivBytes;
                pendingUnmap.pages = ivPages;
            }
        }
    }

    if (!flushPendingMap() || !flushPendingUnmap()) {
        return FALSE;
    }

    // Success: emit the staged ranges in their original order, still under
    // the mapping lock and before the public generation is published.
    emitStaged();
    batchGenGuard.Finish();
    FinalizeEmptyDeferredRegionsUnlocking(state, guard);

    if (OutMappedPages) {
        *OutMappedPages = inputMapPages;
    }
    if (OutUnmappedPages) {
        *OutUnmappedPages = inputUnmapPages;
    }

    if (IsXMemTraceEnabled()) {
        static std::atomic<UINT64> s_okCount{0};
        const UINT64 idx = s_okCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (idx <= 16u || (idx & (idx - 1u)) == 0u) {
            pc_compat::Trace(
                "[pc_compat][xmem] CompatUpdateGpuPageMappings #%llu ranges=%u srcBase=0x%llX srcPages=%u mapped=%llu views=%llu skipped=%llu unmapped=%llu unmapRuns=%llu unmapNoop=%llu genDelta=%llu genSup=%llu",
                static_cast<unsigned long long>(idx),
                NumRanges,
                static_cast<unsigned long long>(SrcPoolBaseVa),
                SrcPoolPageCount,
                static_cast<unsigned long long>(inputMapPages),
                static_cast<unsigned long long>(mappedViews),
                static_cast<unsigned long long>(skippedPages),
                static_cast<unsigned long long>(inputUnmapPages),
                static_cast<unsigned long long>(unmapRuns),
                static_cast<unsigned long long>(noopUnmapPages),
                static_cast<unsigned long long>(batchGenGuard.PublishedDelta()),
                static_cast<unsigned long long>(batchGenGuard.CoalescedBumps()));
        }
    }
    return TRUE;
}
catch (const std::bad_alloc&) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

static_assert(std::is_same_v<decltype(&XMemCompatUpdateGpuPageMappingsV2), UpdateGpuPageMappingsFn>);

BOOL WINAPI XMemCompatHasWriteWatch(
    const void* address,
    SIZE_T sizeBytes) {
    if (!address || sizeBytes == 0u) {
        return FALSE;
    }
    const uintptr_t startAddr = reinterpret_cast<uintptr_t>(address);
    if (startAddr > (std::numeric_limits<uintptr_t>::max)() - sizeBytes) {
        return FALSE;
    }
    const uintptr_t pageStart = startAddr & ~(kPage4KiB - 1u);
    const uintptr_t pageEnd = AlignUp(startAddr + sizeBytes, kPage4KiB);
    if (pageEnd == 0u || pageEnd <= pageStart) {
        return FALSE;
    }

    const auto& state = State();
    if (IsOutsideWriteWatchContainmentBoundsLockFree(state, pageStart, pageEnd)) {
        return FALSE;
    }

    SrwSharedLock guard(state.writeWatchLock);
    return FindWriteWatchRegionLocked(state, pageStart, pageEnd) != nullptr ? TRUE : FALSE;
}

BOOL WINAPI XMemCompatQueryWriteWatch(
    const void* address,
    SIZE_T sizeBytes,
    void** outDirtyPages,
    ULONG_PTR* inOutPageCount,
    BOOL resetDirty) {
    if (!address || sizeBytes == 0u || !inOutPageCount || !outDirtyPages || *inOutPageCount == 0u) {
        if (inOutPageCount) {
            *inOutPageCount = 0u;
        }
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const uintptr_t startAddr = reinterpret_cast<uintptr_t>(address);
    if (startAddr > (std::numeric_limits<uintptr_t>::max)() - sizeBytes) {
        *inOutPageCount = 0u;
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    const uintptr_t pageStart = startAddr & ~(kPage4KiB - 1u);
    const uintptr_t pageEnd = AlignUp(startAddr + sizeBytes, kPage4KiB);
    if (pageEnd == 0u || pageEnd <= pageStart) {
        *inOutPageCount = 0u;
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    auto& state = State();
    if (IsOutsideWriteWatchContainmentBoundsLockFree(state, pageStart, pageEnd)) {
        *inOutPageCount = 0u;
        return FALSE;
    }

    uintptr_t regionBase = 0u;
    {
        // Release writeWatchLock before invoking the kernel GetWriteWatch syscall
        // so concurrent VirtualAlloc/VirtualFree writers do not stall readers.
        SrwSharedLock guard(state.writeWatchLock);
        const WriteWatchRegion* region = FindWriteWatchRegionLocked(state, pageStart, pageEnd);
        if (!region) {
            *inOutPageCount = 0u;
            return FALSE;
        }
        regionBase = region->baseAddr;
    }
    ULONG_PTR count = *inOutPageCount;
    DWORD granularity = 0u;
    const DWORD flags = resetDirty ? WRITE_WATCH_FLAG_RESET : 0u;
    const UINT rc = GetWriteWatch(
        flags,
        reinterpret_cast<PVOID>(pageStart),
        static_cast<SIZE_T>(pageEnd - pageStart),
        outDirtyPages,
        &count,
        &granularity);
    if (rc == 0u) {
        *inOutPageCount = count;
        return TRUE;
    }

    const DWORD err = GetLastError();
    PruneStaleWriteWatchRegionIfFreed(state, regionBase);
    *inOutPageCount = 0u;
    SetLastError(err);
    return FALSE;
}

BOOL WINAPI XMemCompatQueryMemoryAccounting(XMEM_COMPAT_MEMORY_ACCOUNTING* outAccounting) {
    if (!outAccounting ||
        (outAccounting->structSize != 0u && outAccounting->structSize < sizeof(*outAccounting))) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    XMEM_COMPAT_MEMORY_ACCOUNTING snapshot{};
    snapshot.structSize = static_cast<UINT32>(sizeof(snapshot));
    auto& state = State();
    snapshot.conventionalBytes = state.conventionalCurrentBytes.load(std::memory_order_relaxed);
    snapshot.physicalBytes = state.physicalCurrentBytes.load(std::memory_order_relaxed);
    snapshot.virtualBytes = state.virtualCurrentBytes.load(std::memory_order_relaxed);
    snapshot.gpuOptimalBytes = state.gpuOptimalCurrentBytes.load(std::memory_order_relaxed);
    SnapshotSectionAccounting(snapshot);
    *outAccounting = snapshot;
    return TRUE;
}

BOOL WINAPI XMemCompatQueryRegionMetadata(
    UINT64 address,
    XMEM_COMPAT_REGION_METADATA* outMetadata) {
    if (!outMetadata ||
        (outMetadata->structSize != 0u &&
         outMetadata->structSize < sizeof(XMEM_COMPAT_REGION_METADATA))) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    const auto resetOut = [&]() noexcept {
        std::memset(outMetadata, 0, sizeof(*outMetadata));
        outMetadata->structSize = static_cast<UINT32>(sizeof(*outMetadata));
        outMetadata->mappingCategory = XMEM_COMPAT_MAPPING_UNKNOWN;
        outMetadata->memoryType = XMEM_COMPAT_MEMORY_TYPE_NONE;
    };
    resetOut();
    if (address == 0ull) {
        return FALSE;
    }

    const uintptr_t va = static_cast<uintptr_t>(address);
    auto& state = State();

    enum class LiveCheckKind : uint8_t {
        None = 0,
        PrivateVirtual = 1,
        PlaceholderRange = 2,
    };

    bool matched = false;
    LiveCheckKind liveCheck = LiveCheckKind::None;
    uintptr_t expectedBase = 0u;
    SIZE_T expectedSize = 0u;
    DWORD expectedOrigProtect = 0u;
    bool isFromXMemAlloc = false;
    bool vaHasOwnPendingUnmap = false;
    {
        SrwSharedLock guard(state.mappingLock);
        SrwSharedLock virtualGuard(state.virtualRegionLock);

        const VirtualRegionRecord* vrec = nullptr;
        if (!state.virtualRegions.empty()) {
            auto it = state.virtualRegions.upper_bound(va);
            if (it != state.virtualRegions.begin()) {
                --it;
                if (va >= it->first && va - it->first < it->second.regionSize) {
                    vrec = &it->second;
                }
            }
        }

        const PlaceholderRegion* ph = nullptr;
        if (!state.placeholderRegions.empty()) {
            auto it = state.placeholderRegions.upper_bound(va);
            if (it != state.placeholderRegions.begin()) {
                --it;
                if (va >= it->first && va - it->first < it->second.totalSize) {
                    ph = &it->second;
                }
            }
        }

        const auto mapIt = FindMappingContainingLocked(state, va);
        const ActiveMappingRecord* directMap =
            (mapIt != state.activeMappings.end()) ? &mapIt->second : nullptr;

        if (vrec && vrec->fromXMemAlloc) {
            matched = true;
            liveCheck = LiveCheckKind::PrivateVirtual;
            expectedBase = vrec->baseAddr;
            expectedSize = vrec->regionSize;
            expectedOrigProtect = vrec->originalProtect;
            isFromXMemAlloc = true;
            outMetadata->mappingCategory = XMEM_COMPAT_MAPPING_XMEM_ALLOC_VIRTUAL;
            outMetadata->memoryType = vrec->allocMemoryType;
            outMetadata->originalProtect = vrec->originalProtect;
            outMetadata->originalAllocType = vrec->originalAllocType;
            outMetadata->xmemFlags = vrec->xmemFlags;
            outMetadata->regionBase = static_cast<UINT64>(vrec->baseAddr);
            outMetadata->regionSize = static_cast<UINT64>(vrec->regionSize);
            if (vrec->hasWriteWatch) {
                outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_HAS_WRITE_WATCH;
            }
        } else if (vrec && !vrec->isPlaceholder && !ph && !directMap) {
            matched = true;
            liveCheck = LiveCheckKind::PrivateVirtual;
            expectedBase = vrec->baseAddr;
            expectedSize = vrec->regionSize;
            expectedOrigProtect = vrec->originalProtect;
            outMetadata->mappingCategory = XMEM_COMPAT_MAPPING_PRIVATE_VIRTUAL;
            outMetadata->originalProtect = vrec->originalProtect;
            outMetadata->originalAllocType = vrec->originalAllocType;
            outMetadata->xmemFlags = vrec->xmemFlags;
            outMetadata->regionBase = static_cast<UINT64>(vrec->baseAddr);
            outMetadata->regionSize = static_cast<UINT64>(vrec->regionSize);
            if (vrec->hasWriteWatch) {
                outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_HAS_WRITE_WATCH;
            }
        } else if (vrec || ph || directMap) {
            matched = true;
            if (vrec) {
                outMetadata->originalProtect = vrec->originalProtect;
                outMetadata->originalAllocType = vrec->originalAllocType;
                outMetadata->xmemFlags = vrec->xmemFlags;
                outMetadata->regionBase = static_cast<UINT64>(vrec->baseAddr);
                outMetadata->regionSize = static_cast<UINT64>(vrec->regionSize);
                if (vrec->hasWriteWatch) {
                    outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_HAS_WRITE_WATCH;
                }
            } else if (ph) {
                outMetadata->regionBase = static_cast<UINT64>(ph->baseAddr);
                outMetadata->regionSize = static_cast<UINT64>(ph->totalSize);
            } else if (directMap) {
                outMetadata->originalProtect = directMap->viewProtect;
                outMetadata->regionBase = static_cast<UINT64>(directMap->viewAddr);
                outMetadata->regionSize = static_cast<UINT64>(directMap->viewSize);
            }

            const uintptr_t endVa = (va < (std::numeric_limits<uintptr_t>::max)()) ? (va + 1u) : va;
            if (endVa > va && state.deferredUnmap.HasOverlappingPending(va, endVa)) {
                vaHasOwnPendingUnmap = true;
                outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP;
            }

            if (ph) {
                for (const auto& [peerBase, peer] : state.placeholderRegions) {
                    if (peerBase != ph->baseAddr && peer.totalSize == ph->totalSize) {
                        outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_HAS_LOGICAL_POOL_PEER;
                        break;
                    }
                }
            }
            if (directMap) {
                outMetadata->physicalFlags = directMap->originalFlags;
                if (directMap->section && directMap->section->demandCommit) {
                    outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT;
                    const UINT64 secOff = directMap->sectionOffset +
                        static_cast<UINT64>(va - directMap->viewAddr);
                    if (directMap->section->AreSectionPagesCommitted(secOff, 1u)) {
                        outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_COMMITTED;
                    }
                } else {
                    outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_COMMITTED;
                }
                outMetadata->mappingCategory = static_cast<UINT8>(ph
                    ? XMEM_COMPAT_MAPPING_MANAGED_POOL_DIRECT
                    : XMEM_COMPAT_MAPPING_EXTERNAL_PLACEHOLDER_DIRECT);
            } else if (ph) {
                liveCheck = LiveCheckKind::PlaceholderRange;
                expectedBase = ph->baseAddr;
                expectedSize = ph->totalSize;
                const UINT64 offset = static_cast<UINT64>(va - ph->baseAddr);
                const ActiveMappingRecord* aliasMap = nullptr;
                uintptr_t aliasPeerVa = 0u;
                for (const auto& [peerBase, peer] : state.placeholderRegions) {
                    if (peerBase == ph->baseAddr || peer.totalSize != ph->totalSize) {
                        continue;
                    }
                    const uintptr_t peerVa = static_cast<uintptr_t>(peerBase + offset);
                    const uintptr_t peerEndVa =
                        (peerVa < (std::numeric_limits<uintptr_t>::max)()) ? (peerVa + 1u) : peerVa;
                    if (peerEndVa > peerVa &&
                        state.deferredUnmap.HasOverlappingPending(peerVa, peerEndVa)) {
                        outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP;
                    }
                    if (!aliasMap) {
                        const auto peerIt = FindMappingContainingLocked(state, peerVa);
                        if (peerIt != state.activeMappings.end()) {
                            aliasMap = &peerIt->second;
                            aliasPeerVa = peerVa;
                        }
                    }
                }
                if (aliasMap) {
                    outMetadata->mappingCategory = XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS;
                    outMetadata->physicalFlags = aliasMap->originalFlags;
                    if (aliasMap->section && aliasMap->section->demandCommit) {
                        outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT;
                        const UINT64 secOff = aliasMap->sectionOffset +
                            static_cast<UINT64>(aliasPeerVa - aliasMap->viewAddr);
                        if (aliasMap->section->AreSectionPagesCommitted(secOff, 1u)) {
                            outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_COMMITTED;
                        }
                    } else {
                        outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_COMMITTED;
                    }
                } else {
                    outMetadata->mappingCategory = XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED;
                }
            } else {
                liveCheck = LiveCheckKind::PlaceholderRange;
                expectedBase = vrec->baseAddr;
                expectedSize = vrec->regionSize;
                outMetadata->mappingCategory = XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED;
            }
        }
    }

    if (matched && liveCheck == LiveCheckKind::PrivateVirtual) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(va), &mbi, sizeof(mbi)) == 0 ||
            !IsPrivateVirtualRecordLive(expectedBase, expectedOrigProtect, isFromXMemAlloc, mbi)) {
            resetOut();
            return FALSE;
        }
        if (mbi.State == MEM_COMMIT) {
            outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_COMMITTED;
        } else {
            outMetadata->mappingCategory = XMEM_COMPAT_MAPPING_PRIVATE_RESERVED;
        }
    } else if (matched && liveCheck == LiveCheckKind::PlaceholderRange) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(va), &mbi, sizeof(mbi)) == 0 ||
            mbi.State == MEM_FREE) {
            resetOut();
            return FALSE;
        }
        // When va itself has an in-flight deferred UnmapViewOfFile2, its OS state may still
        // briefly observe MEM_MAPPED until the worker completes. Otherwise the placeholder VA
        // must remain a MEM_RESERVE MEM_PRIVATE reservation inside expectedBase..expectedEnd.
        if (!vaHasOwnPendingUnmap) {
            const uintptr_t allocBase = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
            // Split placeholder parts keep the original allocation base, which
            // may precede a subrange record's expected base.
            if (mbi.State != MEM_RESERVE ||
                mbi.Type != MEM_PRIVATE ||
                va < expectedBase ||
                va - expectedBase >= expectedSize ||
                allocBase > va) {
                resetOut();
                return FALSE;
            }
        }
    }

    if (!matched) {
        void* const ptr = reinterpret_cast<void*>(va);
        auto& shard = state.heapShards[XMemState::HeapShardIndex(ptr)];
        SrwSharedLock shardGuard(shard.lock);
        const auto it = shard.allocs.find(ptr);
        if (it != shard.allocs.end()) {
            const HeapAllocRecord& rec = it->second;
            const DecodedAllocAttributes attrs = DecodeAllocAttributes(rec.attributes);
            matched = true;
            outMetadata->mappingCategory = static_cast<UINT8>((rec.backend == AllocBackend::VirtualAllocPage)
                ? XMEM_COMPAT_MAPPING_XMEM_ALLOC_VIRTUAL
                : XMEM_COMPAT_MAPPING_XMEM_ALLOC_HEAP);
            outMetadata->memoryType = static_cast<UINT8>(attrs.memType);
            outMetadata->originalProtect = DeriveOriginalProtectForAlloc(attrs.memType);
            outMetadata->xmemFlags = DeriveXMemFlagsForAlloc(attrs);
            outMetadata->regionBase = reinterpret_cast<UINT64>(rec.rawBase);
            outMetadata->regionSize = static_cast<UINT64>(rec.trackedBytes);
            outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_COMMITTED;
            if (rec.hasWriteWatch) {
                outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_HAS_WRITE_WATCH;
            }
        }
    }

    if (!matched) {
        return FALSE;
    }

    if ((outMetadata->xmemFlags & kXboxXMemGraphics32Bit) == kXboxXMemGraphics32Bit) {
        outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_ADDRESS_32BIT;
    }
    if (IsGpuOptimalBandwidthFlags(outMetadata->xmemFlags) ||
        IsGpuOptimalBandwidthFlags(outMetadata->physicalFlags)) {
        outMetadata->flags |= XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL;
    }
    return TRUE;
}

} // extern "C"
