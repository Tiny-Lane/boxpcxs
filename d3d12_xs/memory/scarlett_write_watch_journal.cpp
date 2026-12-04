#include "scarlett_write_watch_journal.h"

#include "scarlett_memory_domains.h"
#include "scarlett_page_epochs.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

namespace pc_compat {
namespace {

constexpr auto kAddressMax = (std::numeric_limits<uintptr_t>::max)();

uintptr_t AlignDown(uintptr_t address, size_t alignment) noexcept {
    return address & ~(alignment - 1);
}

bool GetPageBounds(const void* address, size_t bytes, uintptr_t& start, uintptr_t& end) noexcept {
    constexpr auto pageBytes = ScarlettWriteWatchJournal::kSubPageBytes;
    const uintptr_t first = reinterpret_cast<uintptr_t>(address);
    if (!first || !bytes || bytes > kAddressMax - first ||
        first + bytes > AlignDown(kAddressMax, pageBytes)) {
        return false;
    }
    start = AlignDown(first, pageBytes);
    end = AlignDown(first + bytes + pageBytes - 1, pageBytes);
    return true;
}

uintptr_t SliceEnd(uintptr_t start, uintptr_t end, size_t sliceBytes) noexcept {
    return start + (std::min)(end - start, sliceBytes - start % sliceBytes);
}

bool QuerySingleNativePrivateReservation(
    uintptr_t start, uintptr_t end, uint64_t& outAllocBase) noexcept {
    outAllocBase = 0ull;
    MEMORY_BASIC_INFORMATION first{};
    if (VirtualQuery(reinterpret_cast<const void*>(start), &first, sizeof(first)) == 0 ||
        first.Type != MEM_PRIVATE || first.State == MEM_FREE) {
        return false;
    }

    const auto regionStart = reinterpret_cast<uintptr_t>(first.BaseAddress);
    if (end - regionStart <= first.RegionSize) {
        outAllocBase = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(first.AllocationBase));
        return true;
    }

    MEMORY_BASIC_INFORMATION last{};
    if (VirtualQuery(reinterpret_cast<const void*>(end - 1), &last, sizeof(last)) != 0 &&
        last.Type == MEM_PRIVATE && last.State != MEM_FREE &&
        first.AllocationBase == last.AllocationBase) {
        outAllocBase = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(first.AllocationBase));
        return true;
    }
    return false;
}

} // namespace

ScarlettWriteWatchJournal::ScarlettWriteWatchJournal(bool allowNativeFallback) noexcept
    : allowNativeFallback_(allowNativeFallback) {}

ScarlettWriteWatchJournal::~ScarlettWriteWatchJournal() {
    if (xmem_) {
        FreeLibrary(xmem_);
    }
}

ScarlettWriteWatchJournal& ScarlettWriteWatchJournal::SharedInstance() noexcept {
    // Intentionally leaked to avoid FreeLibrary/lock teardown inside DllMain.
    static auto* s_shared = new ScarlettWriteWatchJournal(/*allowNativeFallback=*/true);
    return *s_shared;
}

bool ScarlettWriteWatchJournal::BindXmem() {
    if (haveXmem_.load(std::memory_order_acquire)) {
        return true;
    }
    if (!GetModuleHandleW(L"xmem.dll")) {
        return false;
    }
    std::call_once(bindOnce_, [&] {
        // Hold a module reference while the function pointers are in use.
        if (!GetModuleHandleExW(0, L"xmem.dll", &xmem_)) {
            return;
        }
        has_ = std::bit_cast<PfnXMemCompatHasWriteWatch>(
            GetProcAddress(xmem_, "XMemCompatHasWriteWatch"));
        query_ = std::bit_cast<PfnXMemCompatQueryWriteWatch>(
            GetProcAddress(xmem_, "XMemCompatQueryWriteWatch"));
        drainAll_ = std::bit_cast<PfnXMemCompatDrainAllWriteWatch>(
            GetProcAddress(xmem_, "XMemCompatDrainAllWriteWatch"));
        const auto reset = std::bit_cast<PfnXMemCompatResetWriteWatch>(
            GetProcAddress(xmem_, "XMemCompatResetWriteWatch"));
        haveXmem_.store(has_ && query_ && reset, std::memory_order_release);
    });
    return haveXmem_.load(std::memory_order_acquire);
}

bool ScarlettWriteWatchJournal::SampleStripe(uintptr_t start, uintptr_t end, bool useXmem,
                                             WriteWatchPages& scratch, bool* outHadDirty) {
    if (outHadDirty) {
        *outHadDirty = false;
    }
    auto& stripe = stripes_[(start / kStripeBytes) % kStripeCount];
    const uintptr_t windowBase = AlignDown(start, kStripeBytes);
    auto probeCleanNoReset = [&](uintptr_t probeStart, uintptr_t probeEnd, bool probeUseXmem,
                                 ULONG_PTR& outCount) noexcept -> bool {
        void* probeOne = nullptr;
        outCount = 1u;
        auto* const probeAddr = reinterpret_cast<void*>(probeStart);
        const size_t probeBytes = probeEnd - probeStart;
        if (probeUseXmem) {
            return query_(probeAddr, probeBytes, &probeOne, &outCount, FALSE) != FALSE;
        }
        DWORD probeGranularity = 0u;
        return GetWriteWatch(0, probeAddr, probeBytes, &probeOne, &outCount,
                             &probeGranularity) == 0 &&
               probeGranularity == kSubPageBytes;
    };

    bool allowCoalesce = true;
    for (;;) {
        uintptr_t runStart = start;
        uintptr_t runEnd = end;
        bool runUseXmem = useXmem;
        uint64_t runBatchGen = 0ull;
        bool runIsMerged = false;

        AcquireSRWLockExclusive(&stripe.ask);
        if (stripe.probeInFlight) {
            uint64_t myBatchGen = 0ull;
            if (allowCoalesce) {
                if (!stripe.pendingActive) {
                    stripe.pendingActive = true;
                    stripe.pendingUseXmem = useXmem;
                    stripe.pendingStart = start;
                    stripe.pendingEnd = end;
                    ++stripe.pendingBatchGen;
                    myBatchGen = stripe.pendingBatchGen;
                } else if (stripe.pendingUseXmem == useXmem &&
                           AlignDown(stripe.pendingStart, kStripeBytes) == windowBase) {
                    stripe.pendingStart = (std::min)(stripe.pendingStart, start);
                    stripe.pendingEnd = (std::max)(stripe.pendingEnd, end);
                    myBatchGen = stripe.pendingBatchGen;
                }
            }
            ++stripe.waiters;
            while (stripe.probeInFlight) {
                SleepConditionVariableSRW(&stripe.probeCv, &stripe.ask, INFINITE, 0);
            }
            --stripe.waiters;
            if (myBatchGen != 0ull && stripe.completedBatchGen >= myBatchGen) {
                const bool clean =
                    (stripe.completedBatchGen == myBatchGen && stripe.completedBatchClean);
                ReleaseSRWLockExclusive(&stripe.ask);
                if (clean) {
                    return true;
                }
                allowCoalesce = false;
                continue;
            }
            if (myBatchGen != 0ull && stripe.pendingActive &&
                stripe.pendingBatchGen == myBatchGen) {
                runStart = stripe.pendingStart;
                runEnd = stripe.pendingEnd;
                runUseXmem = stripe.pendingUseXmem;
                runBatchGen = stripe.pendingBatchGen;
                runIsMerged = (runStart != start || runEnd != end || runUseXmem != useXmem);
                stripe.pendingActive = false;
            }
        }
        stripe.probeInFlight = true;
        ReleaseSRWLockExclusive(&stripe.ask);

        bool finishBatchClean = false;
        auto releaseInFlight = [&]() noexcept {
            AcquireSRWLockExclusive(&stripe.ask);
            if (runBatchGen != 0ull) {
                stripe.completedBatchGen = runBatchGen;
                stripe.completedBatchClean = finishBatchClean;
            }
            stripe.probeInFlight = false;
            const bool hasWaiters = (stripe.waiters != 0u);
            ReleaseSRWLockExclusive(&stripe.ask);
            if (hasWaiters) {
                WakeAllConditionVariable(&stripe.probeCv);
            }
        };

        ULONG_PTR probeCount = 0u;
        const bool probeOk = probeCleanNoReset(runStart, runEnd, runUseXmem, probeCount);
        if (probeOk && probeCount == 0u) {
            finishBatchClean = true;
            releaseInFlight();
            return true;
        }
        if (runIsMerged) {
            finishBatchClean = false;
            releaseInFlight();
            allowCoalesce = false;
            continue;
        }
        if (!probeOk) {
            finishBatchClean = false;
            releaseInFlight();
            return false;
        }

        // Dirty 4 KiB pages exist for [start, end): keep probeInFlight held across
        // atomic reset + radix/history publication without pre-allocating empty map nodes.
        struct InFlightGuard {
            decltype(releaseInFlight)& fn;
            ~InFlightGuard() noexcept { fn(); }
        } inFlightGuard{releaseInFlight};

        const auto bytes = end - start;
        auto* const address = reinterpret_cast<void*>(start);
        ULONG_PTR count = (end - start) / kSubPageBytes;
        bool queried = false;
        if (useXmem) {
            queried = query_(address, bytes, scratch.data(), &count, TRUE) != FALSE;
        } else {
            DWORD granularity = 0;
            queried = GetWriteWatch(WRITE_WATCH_FLAG_RESET, address, bytes, scratch.data(), &count,
                                    &granularity) == 0 && granularity == kSubPageBytes;
        }
        if (!queried) {
            return false;
        }
        if (count == 0) {
            finishBatchClean = true;
            return true;
        }
        if (outHadDirty) {
            *outHadDirty = true;
        }

        // Publish into the unified lock-free PageEpochs radix BEFORE releasing stripe
        // history so submission-grouped UMA consumers never miss bits reset here.
        auto& pageRadix = UmaPageEpochRadix::SharedInstance();
        uint64_t radixEpoch = 0ull;
        {
            UmaPageEpochRadix::ScopedStamp radixStamp(pageRadix);
            radixEpoch = radixStamp.Epoch();
            pageRadix.StampPagesBatch(scratch.data(), static_cast<size_t>(count), radixEpoch);
        }

        try {
            std::unique_lock history(stripe.history);
            const uint64_t epoch = askingSeq_.fetch_add(1, std::memory_order_acq_rel) + 1;
            uintptr_t lastLogicalPage = 0u;
            SubPageEpochs* lastSubEpochs = nullptr;
            for (ULONG_PTR i = 0; i < count; ++i) {
                const auto page = reinterpret_cast<uintptr_t>(scratch[i]);
                const auto logicalPage = AlignDown(page, kPageBytes);
                if (logicalPage != lastLogicalPage || !lastSubEpochs) {
                    lastLogicalPage = logicalPage;
                    lastSubEpochs = &stripe.pages[logicalPage];
                }
                (*lastSubEpochs)[(page - logicalPage) / kSubPageBytes] = epoch;
            }
            // Publish the actual global history watermark only after the dirty records
            // are installed. Per-stripe stamps remain monotonic for change detection.
            uint64_t curStripeEpoch = stripe.dirtyEpoch.load(std::memory_order_relaxed);
            while (curStripeEpoch < epoch &&
                   !stripe.dirtyEpoch.compare_exchange_weak(
                       curStripeEpoch, epoch,
                       std::memory_order_release, std::memory_order_relaxed)) {
            }
        } catch (...) {
            // Fail closed on OOM: bump global radix epoch so no dirty page can be missed.
            pageRadix.StampGlobal(radixEpoch);
        }
        return true;
    }
}

ScarlettWriteWatchJournal::CleanProbeStatus ScarlettWriteWatchJournal::ProbeXmemRangeCleanReadOnly(
    uintptr_t start, uintptr_t end) noexcept {
    if (!query_ || end <= start) {
        return CleanProbeStatus::Failed;
    }
    const size_t spanBytes = end - start;
    const uint32_t stripeMask = ComputeStripeMask(start, spanBytes);
    uint8_t acquiredStripes[kStripeCount]{};
    size_t acquiredCount = 0u;
    {
        uint32_t m = stripeMask;
        while (m != 0u) {
            const unsigned sIdx = static_cast<unsigned>(std::countr_zero(m));
            m &= (m - 1u);
            auto& stripe = stripes_[sIdx];
            AcquireSRWLockExclusive(&stripe.ask);
            ++stripe.waiters;
            while (stripe.probeInFlight) {
                SleepConditionVariableSRW(&stripe.probeCv, &stripe.ask, INFINITE, 0);
            }
            --stripe.waiters;
            stripe.probeInFlight = true;
            ReleaseSRWLockExclusive(&stripe.ask);
            acquiredStripes[acquiredCount++] = static_cast<uint8_t>(sIdx);
        }
    }
    auto releaseMultiInFlight = [&]() noexcept {
        for (size_t i = acquiredCount; i != 0u; --i) {
            auto& stripe = stripes_[acquiredStripes[i - 1u]];
            AcquireSRWLockExclusive(&stripe.ask);
            stripe.probeInFlight = false;
            const bool hasWaiters = (stripe.waiters != 0u);
            ReleaseSRWLockExclusive(&stripe.ask);
            if (hasWaiters) {
                WakeAllConditionVariable(&stripe.probeCv);
            }
        }
    };
    struct MultiGuard {
        decltype(releaseMultiInFlight)& fn;
        ~MultiGuard() noexcept { fn(); }
    } guard{releaseMultiInFlight};

    void* probeOne = nullptr;
    ULONG_PTR probeCount = 1u;
    const BOOL probeOk = query_(
        reinterpret_cast<const void*>(start),
        spanBytes,
        &probeOne,
        &probeCount,
        FALSE);
    if (!probeOk) {
        return CleanProbeStatus::Failed;
    }
    return (probeCount == 0u) ? CleanProbeStatus::AllClean : CleanProbeStatus::HasDirty;
}

bool ScarlettWriteWatchJournal::SampleMultiStripeXmem(
    uintptr_t start, uintptr_t end, uint64_t& ioSyscalls, bool* outHadDirty,
    bool skipInitialReadOnlyProbe) {
    if (outHadDirty) {
        *outHadDirty = false;
    }
    if (!query_ || end <= start) {
        return false;
    }
    constexpr size_t kChunkPages = 4096u;
    constexpr size_t kMaxChunkBytes = kStripeBytes * kStripeCount; // 64 MiB per dirty drain chunk
    constexpr size_t kMaxWholeCleanProbeBytes = kStripeBytes * kStripeCount; // 64 MiB whole-span read-only probe
    constexpr uint32_t kMaxDrainsPerChunk = 16u;

    // Fast path for clean >8 MiB spans: ONE read-only GetWriteWatch(0, count=1) syscall
    // proves up to 64 MiB clean without stripe lock round-trips.
    const size_t totalSpanBytes = end - start;
    if (!skipInitialReadOnlyProbe &&
        totalSpanBytes > (8u * 1024u * 1024u) && totalSpanBytes <= kMaxWholeCleanProbeBytes) {
        const CleanProbeStatus wholeStatus = ProbeXmemRangeCleanReadOnly(start, end);
        if (wholeStatus == CleanProbeStatus::AllClean) {
            ++ioSyscalls;
            return true;
        }
        if (wholeStatus == CleanProbeStatus::Failed) {
            return false;
        }
        ++ioSyscalls;
        skipInitialReadOnlyProbe = true;
    }

    static thread_local std::vector<void*> tlLargeDirtyBuf;
    static thread_local std::vector<void*> tlCollectedDirty;
    static thread_local std::array<std::vector<uintptr_t>, kStripeCount> tlByStripe;
    if (tlLargeDirtyBuf.size() < kChunkPages) {
        try {
            tlLargeDirtyBuf.resize(kChunkPages);
        } catch (...) {
            return false;
        }
    }

    auto& pageRadix = UmaPageEpochRadix::SharedInstance();
    bool anyDirty = false;

    for (uintptr_t chunkStart = start; chunkStart < end; ) {
        const size_t remBytes = end - chunkStart;
        const size_t chunkBytes = (std::min)(remBytes, kMaxChunkBytes);
        const uintptr_t chunkEnd = chunkStart + chunkBytes;

        // Acquire probeInFlight on every stripe touched by [chunkStart, chunkEnd) in
        // strictly ascending index order [0..31] to prevent deadlocks with concurrent callers.
        const uint32_t stripeMask = ComputeStripeMask(chunkStart, chunkBytes);
        uint8_t acquiredStripes[kStripeCount]{};
        size_t acquiredCount = 0u;
        {
            uint32_t m = stripeMask;
            while (m != 0u) {
                const unsigned sIdx = static_cast<unsigned>(std::countr_zero(m));
                m &= (m - 1u);
                auto& stripe = stripes_[sIdx];
                AcquireSRWLockExclusive(&stripe.ask);
                ++stripe.waiters;
                while (stripe.probeInFlight) {
                    SleepConditionVariableSRW(&stripe.probeCv, &stripe.ask, INFINITE, 0);
                }
                --stripe.waiters;
                stripe.probeInFlight = true;
                ReleaseSRWLockExclusive(&stripe.ask);
                acquiredStripes[acquiredCount++] = static_cast<uint8_t>(sIdx);
            }
        }
        auto releaseMultiInFlight = [&]() noexcept {
            for (size_t i = acquiredCount; i != 0u; --i) {
                auto& stripe = stripes_[acquiredStripes[i - 1u]];
                AcquireSRWLockExclusive(&stripe.ask);
                stripe.probeInFlight = false;
                const bool hasWaiters = (stripe.waiters != 0u);
                ReleaseSRWLockExclusive(&stripe.ask);
                if (hasWaiters) {
                    WakeAllConditionVariable(&stripe.probeCv);
                }
            }
        };
        struct MultiGuard {
            decltype(releaseMultiInFlight)& fn;
            ~MultiGuard() noexcept { fn(); }
        } guard{releaseMultiInFlight};

        // Read-only shared-lock clean probe FIRST (flags=0, outCount=1) unless a whole-span
        // probe covering this exact chunk already confirmed dirty pages exist.
        const bool skipChunkProbe =
            skipInitialReadOnlyProbe && (chunkStart == start) && (chunkEnd == end);
        if (!skipChunkProbe) {
            void* probeOne = nullptr;
            ULONG_PTR probeCount = 1u;
            const BOOL probeOk = query_(
                reinterpret_cast<const void*>(chunkStart),
                chunkBytes,
                &probeOne,
                &probeCount,
                FALSE);
            if (!probeOk) {
                return false;
            }
            if (probeCount == 0u) {
                ++ioSyscalls;
                chunkStart = chunkEnd;
                continue;
            }
        }

        tlCollectedDirty.clear();
        bool overflowed = false;
        bool countedChunk = false;
        for (uint32_t pass = 0u; pass < kMaxDrainsPerChunk; ++pass) {
            ULONG_PTR count = kChunkPages;
            const BOOL ok = query_(
                reinterpret_cast<const void*>(chunkStart),
                chunkBytes,
                tlLargeDirtyBuf.data(),
                &count,
                TRUE);
            if (!ok) {
                return false;
            }
            if (!countedChunk) {
                ++ioSyscalls;
                countedChunk = true;
            }
            if (count > 0u) {
                anyDirty = true;
                try {
                    tlCollectedDirty.insert(
                        tlCollectedDirty.end(), tlLargeDirtyBuf.data(), tlLargeDirtyBuf.data() + count);
                } catch (...) {
                    overflowed = true;
                }
            }
            if (count < kChunkPages) {
                break;
            }
            if (pass + 1u == kMaxDrainsPerChunk) {
                overflowed = true;
            }
        }

        if (overflowed) {
            UmaPageEpochRadix::ScopedStamp failStamp(pageRadix);
            pageRadix.StampGlobal(failStamp.Epoch());
        } else if (!tlCollectedDirty.empty()) {
            uint64_t radixEpoch = 0ull;
            {
                UmaPageEpochRadix::ScopedStamp radixStamp(pageRadix);
                radixEpoch = radixStamp.Epoch();
                pageRadix.StampPagesBatch(tlCollectedDirty.data(), tlCollectedDirty.size(), radixEpoch);
            }

            const uint64_t journalEpoch = askingSeq_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
            for (size_t i = 0u; i < acquiredCount; ++i) {
                tlByStripe[acquiredStripes[i]].clear();
            }
            try {
                for (void* p : tlCollectedDirty) {
                    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
                    if (addr < 0x10000u) {
                        continue;
                    }
                    tlByStripe[(addr / kStripeBytes) % kStripeCount].push_back(addr);
                }
                for (size_t i = 0u; i < acquiredCount; ++i) {
                    const size_t s = acquiredStripes[i];
                    if (tlByStripe[s].empty()) {
                        continue;
                    }
                    auto& stripe = stripes_[s];
                    std::unique_lock history(stripe.history);
                    uintptr_t lastLogical = 0u;
                    SubPageEpochs* lastSub = nullptr;
                    for (const uintptr_t page : tlByStripe[s]) {
                        const uintptr_t logicalPage = AlignDown(page, kPageBytes);
                        if (logicalPage != lastLogical || !lastSub) {
                            lastLogical = logicalPage;
                            lastSub = &stripe.pages[logicalPage];
                        }
                        (*lastSub)[(page - logicalPage) / kSubPageBytes] = journalEpoch;
                    }
                    uint64_t curStripeEpoch = stripe.dirtyEpoch.load(std::memory_order_relaxed);
                    while (curStripeEpoch < journalEpoch &&
                           !stripe.dirtyEpoch.compare_exchange_weak(
                               curStripeEpoch, journalEpoch,
                               std::memory_order_release, std::memory_order_relaxed)) {
                    }
                }
            } catch (...) {
                pageRadix.StampGlobal(radixEpoch);
            }
        }
        chunkStart = chunkEnd;
    }

    if (outHadDirty) {
        *outHadDirty = anyDirty;
    }
    return true;
}

void ScarlettWriteWatchJournal::AppendDirtyRanges(uintptr_t start, uintptr_t end,
    uintptr_t requestedStart, uintptr_t requestedEnd, uint64_t lastEpoch,
    std::vector<DirtyRange>& ranges) {
    auto& stripe = stripes_[(start / kStripeBytes) % kStripeCount];
    std::shared_lock history(stripe.history);
    // A different stripe can advance the global watermark. In that case an
    // unchanged stripe need not traverse any historical pages. Keep the check
    // under history lock so an in-flight reset cannot be missed.
    if (stripe.dirtyEpoch.load(std::memory_order_relaxed) <= lastEpoch) {
        return;
    }
    auto it = stripe.pages.lower_bound(AlignDown(start, kPageBytes));
    for (; it != stripe.pages.end() && it->first < end; ++it) {
        const auto page = it->first;
        for (size_t i = 0; i < it->second.size(); ++i) {
            const uintptr_t subPage = page + i * kSubPageBytes;
            if (subPage < start || subPage >= end || it->second[i] <= lastEpoch) {
                continue;
            }
            const auto offset = (std::max)(subPage, requestedStart) - requestedStart;
            const auto limit = (std::min)(subPage + kSubPageBytes, requestedEnd) - requestedStart;
            if (!ranges.empty() && ranges.back().offsetBytes + ranges.back().sizeBytes == offset) {
                ranges.back().sizeBytes = limit - ranges.back().offsetBytes;
            } else {
                ranges.push_back({offset, limit - offset});
            }
        }
    }
}

bool ScarlettWriteWatchJournal::QueryDirtySubPages(const void* address, size_t sizeBytes,
    uint64_t consumerLastEpoch, std::vector<DirtyRange>& outDirtyRanges, uint64_t& observedEpoch) {
    return QueryDirtySubPagesDetailed(
        address, sizeBytes, consumerLastEpoch, outDirtyRanges, observedEpoch, nullptr) ==
        QueryStatus::Ok;
}

bool ScarlettWriteWatchJournal::HasXmemWriteWatch(
    const void* address, size_t sizeBytes) noexcept {
    if (!address || sizeBytes == 0u) {
        return false;
    }
    return BindXmem() && has_(address, sizeBytes) != FALSE;
}

uint64_t ScarlettWriteWatchJournal::DrainAllXmemToRadix(
    uint64_t* outRegionsQueried,
    uint64_t* outDirtyPages) noexcept {
    if (outRegionsQueried) {
        *outRegionsQueried = 0ull;
    }
    if (outDirtyPages) {
        *outDirtyPages = 0ull;
    }
    if (!BindXmem() || !drainAll_) {
        return 0ull;
    }
    auto& pageRadix = UmaPageEpochRadix::SharedInstance();
    std::lock_guard<std::mutex> drainLock(bulkDrainMutex_);

    struct DrainContext {
        std::vector<void*>* collected = nullptr;
        bool overflowed = false;
        static void WINAPI OnBatch(void* ctx, void* const* pages, ULONG_PTR count) noexcept {
            auto* self = static_cast<DrainContext*>(ctx);
            if (!self || !self->collected || !pages || count == 0u) {
                return;
            }
            try {
                self->collected->insert(self->collected->end(), pages, pages + count);
            } catch (...) {
                self->overflowed = true;
            }
        }
    };

    thread_local std::vector<void*> tlCollected;
    tlCollected.clear();
    DrainContext drainCtx{&tlCollected, false};

    UINT64 regionsQueried = 0ull;
    UINT64 dirtyDrained = 0ull;
    if (drainAll_(&DrainContext::OnBatch, &drainCtx, &regionsQueried, &dirtyDrained) == FALSE) {
        return 0ull;
    }
    if (outRegionsQueried) {
        *outRegionsQueried = regionsQueried;
    }
    if (outDirtyPages) {
        *outDirtyPages = dirtyDrained;
    }

    if (drainCtx.overflowed) {
        UmaPageEpochRadix::ScopedStamp failStamp(pageRadix);
        const uint64_t radixEpoch = failStamp.Epoch();
        pageRadix.StampGlobal(radixEpoch);
        return radixEpoch;
    }

    if (!tlCollected.empty()) {
        uint64_t radixEpoch = 0ull;
        {
            UmaPageEpochRadix::ScopedStamp radixStamp(pageRadix);
            radixEpoch = radixStamp.Epoch();
            pageRadix.StampPagesBatch(tlCollected.data(), tlCollected.size(), radixEpoch);
        }

        // Mirror drained dirty pages into stripe history so any journal consumer
        // (flat-memory arenas, textures, gfx caches) querying after this bulk reset
        // still observes every dirty 4 KiB page under the shared askingSeq_ timeline.
        const uint64_t journalEpoch = askingSeq_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
        std::array<std::vector<uintptr_t>, kStripeCount> byStripe{};
        try {
            for (void* p : tlCollected) {
                const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
                if (addr < 0x10000u) {
                    continue;
                }
                const size_t stripeIdx = (addr / kStripeBytes) % kStripeCount;
                byStripe[stripeIdx].push_back(addr);
            }
            for (size_t s = 0u; s < kStripeCount; ++s) {
                if (byStripe[s].empty()) {
                    continue;
                }
                auto& stripe = stripes_[s];
                std::unique_lock history(stripe.history);
                for (const uintptr_t page : byStripe[s]) {
                    const uintptr_t logicalPage = AlignDown(page, kPageBytes);
                    auto& subEpochs = stripe.pages[logicalPage];
                    subEpochs[(page - logicalPage) / kSubPageBytes] = journalEpoch;
                }
                uint64_t curStripeEpoch = stripe.dirtyEpoch.load(std::memory_order_relaxed);
                while (curStripeEpoch < journalEpoch &&
                       !stripe.dirtyEpoch.compare_exchange_weak(
                           curStripeEpoch, journalEpoch,
                           std::memory_order_release, std::memory_order_relaxed)) {
                }
            }
        } catch (...) {
            // Fail closed on OOM: bump global radix epoch so no dirty page can be missed.
            pageRadix.StampGlobal(radixEpoch);
        }
        return radixEpoch;
    }
    return pageRadix.CurrentEpoch();
}

uint64_t ScarlettWriteWatchJournal::DrainXmemRangesToRadix(
    std::span<const XmemPageRange> ranges,
    uint64_t* outRangesQueried,
    uint64_t* outDirtyStripes,
    bool* outAllSucceeded,
    std::span<uint8_t> outSpanSucceeded) noexcept {
    if (outRangesQueried) {
        *outRangesQueried = 0ull;
    }
    if (outDirtyStripes) {
        *outDirtyStripes = 0ull;
    }
    if (outAllSucceeded) {
        *outAllSucceeded = false;
    }
    if (!outSpanSucceeded.empty()) {
        const size_t clearCount = (std::min)(outSpanSucceeded.size(), ranges.size());
        std::memset(outSpanSucceeded.data(), 0, clearCount);
    }
    if (!BindXmem() || !query_) {
        return 0ull;
    }
    auto& pageRadix = UmaPageEpochRadix::SharedInstance();
    if (ranges.empty()) {
        if (outAllSucceeded) {
            *outAllSucceeded = true;
        }
        return pageRadix.CurrentEpoch();
    }

    try {
        constexpr size_t kMaxSameVadGapBytes = kStripeBytes; // 2 MiB same-VAD gap coalescing
        struct NormalizedRange {
            uintptr_t start = 0u;
            uintptr_t end = 0u;
            uintptr_t vadBase = 0u;
            size_t origIdx = 0u;
        };
        struct MergedSpan {
            uintptr_t start = 0u;
            uintptr_t end = 0u;
            uintptr_t vadBase = 0u;
            size_t rawBegin = 0u;
            size_t rawEnd = 0u;
        };
        static thread_local std::vector<NormalizedRange> tlNormalized;
        static thread_local std::vector<MergedSpan> tlMerged;
        static thread_local std::unique_ptr<WriteWatchPages> tlRangeScratch;
        if (!tlRangeScratch) {
            tlRangeScratch = std::make_unique<WriteWatchPages>();
        }
        WriteWatchPages& scratch = *tlRangeScratch;
        tlNormalized.clear();
        tlNormalized.reserve(ranges.size());
        for (size_t idx = 0u; idx < ranges.size(); ++idx) {
            const auto& r = ranges[idx];
            if (r.start < 0x10000u || r.end <= r.start) {
                continue;
            }
            const uintptr_t alignedStart = AlignDown(r.start, kSubPageBytes);
            const uintptr_t rem = r.end & (kSubPageBytes - 1u);
            const uintptr_t alignedEnd = (rem == 0u)
                ? r.end
                : ((r.end <= (std::numeric_limits<uintptr_t>::max)() - (kSubPageBytes - rem))
                       ? (r.end + (kSubPageBytes - rem))
                       : AlignDown(r.end, kSubPageBytes));
            if (alignedEnd <= alignedStart) {
                continue;
            }
            tlNormalized.push_back(NormalizedRange{alignedStart, alignedEnd, r.vadBase, idx});
        }
        if (tlNormalized.empty()) {
            if (outAllSucceeded) {
                *outAllSucceeded = true;
            }
            return pageRadix.CurrentEpoch();
        }
        if (tlNormalized.size() > 1u) {
            std::sort(
                tlNormalized.begin(), tlNormalized.end(),
                [](const NormalizedRange& a, const NormalizedRange& b) noexcept {
                    return (a.start != b.start) ? (a.start < b.start) : (a.end < b.end);
                });
        }
        // Coalesce strictly overlapping ranges AND gaps (<= 2 MiB) inside the exact
        // same VirtualAlloc reservation (matching non-zero vadBase) so dozens of
        // buffers in one slab collapse into 1-2 kernel GetWriteWatch calls per submit.
        tlMerged.clear();
        tlMerged.reserve(tlNormalized.size());
        for (size_t i = 0u; i < tlNormalized.size(); ++i) {
            const auto& r = tlNormalized[i];
            if (!tlMerged.empty()) {
                auto& back = tlMerged.back();
                const bool overlaps = (r.start < back.end);
                const bool sameVadClose =
                    (r.vadBase != 0u && back.vadBase == r.vadBase &&
                     r.start >= back.end && (r.start - back.end) <= kMaxSameVadGapBytes);
                if (overlaps || sameVadClose) {
                    if (r.end > back.end) {
                        back.end = r.end;
                    }
                    if (back.vadBase == 0u && r.vadBase != 0u) {
                        back.vadBase = r.vadBase;
                    }
                    back.rawEnd = i + 1u;
                    continue;
                }
            }
            tlMerged.push_back(MergedSpan{r.start, r.end, r.vadBase, i, i + 1u});
        }

        uint64_t rangesQueried = 0ull;
        uint64_t dirtyStripes = 0ull;
        bool allOk = true;
        const auto sampleRange = [&](uintptr_t rangeStart, uintptr_t rangeEnd) -> bool {
            if (rangeEnd <= rangeStart) {
                return true;
            }
            const uintptr_t firstSliceEnd = SliceEnd(rangeStart, rangeEnd, kStripeBytes);
            if (firstSliceEnd < rangeEnd) {
                // Multi-stripe span (> 2 MiB or straddling a 2 MiB boundary): drain up to
                // 16 MiB per single kernel GetWriteWatch syscall instead of chopping into
                // dozens of 2 MiB stripe transitions.
                uint64_t syscalls = 0ull;
                bool hadDirty = false;
                if (SampleMultiStripeXmem(rangeStart, rangeEnd, syscalls, &hadDirty)) {
                    rangesQueried += syscalls;
                    if (hadDirty) {
                        ++dirtyStripes;
                    }
                    return true;
                }
            }
            bool rangeOk = true;
            for (uintptr_t cur = rangeStart; cur < rangeEnd; ) {
                const uintptr_t next = SliceEnd(cur, rangeEnd, kStripeBytes);
                bool hadDirty = false;
                if (SampleStripe(cur, next, /*useXmem=*/true, scratch, &hadDirty)) {
                    ++rangesQueried;
                    if (hadDirty) {
                        ++dirtyStripes;
                    }
                } else {
                    rangeOk = false;
                }
                if (next <= cur) {
                    break;
                }
                cur = next;
            }
            return rangeOk;
        };

        const auto markSpanOk = [&](size_t rawIdx) noexcept {
            const size_t orig = tlNormalized[rawIdx].origIdx;
            if (orig < outSpanSucceeded.size()) {
                outSpanSucceeded[orig] = 1u;
            }
        };

        constexpr size_t kMaxVadGroupProbeBytes = kStripeBytes * kStripeCount; // 64 MiB read-only VAD probe
        const auto drainSingleMerged = [&](const MergedSpan& m) {
            if (sampleRange(m.start, m.end)) {
                if (!outSpanSucceeded.empty()) {
                    for (size_t j = m.rawBegin; j < m.rawEnd; ++j) {
                        markSpanOk(j);
                    }
                }
            } else {
                // If a gap-merged multi-buffer span failed (e.g. one buffer was concurrently
                // VirtualFree'd or uncommitted hole in gap), retry each individual raw span
                // so healthy siblings still drain and keep their preDrained epoch.
                if (m.rawEnd > m.rawBegin + 1u) {
                    for (size_t j = m.rawBegin; j < m.rawEnd; ++j) {
                        if (sampleRange(tlNormalized[j].start, tlNormalized[j].end)) {
                            markSpanOk(j);
                        } else {
                            allOk = false;
                        }
                    }
                } else {
                    allOk = false;
                }
            }
        };
        for (size_t mi = 0u; mi < tlMerged.size(); ) {
            // If >= 2 disjoint merged spans share the exact same VirtualAlloc reservation
            // (non-zero vadBase) within 64 MiB, issue ONE read-only GetWriteWatch(0, count=1)
            // bounding probe first. When clean, ALL spans in the VAD are proved clean in 1
            // syscall. When dirty, drain [grpStart, grpEnd) in ONE multi-stripe reset pass
            // (stamping ALL dirty pages including unreferenced gaps into BOTH UmaPageEpochRadix
            // and journal stripe history) so subsequent submits return AllClean in 1 syscall
            // instead of O(N^2) re-probing across the VAD.
            if (tlMerged[mi].vadBase != 0u) {
                const uintptr_t vad = tlMerged[mi].vadBase;
                const uintptr_t grpStart = tlMerged[mi].start;
                size_t grpEndIdx = mi + 1u;
                uintptr_t grpEnd = tlMerged[mi].end;
                while (grpEndIdx < tlMerged.size() &&
                       tlMerged[grpEndIdx].vadBase == vad &&
                       tlMerged[grpEndIdx].end >= grpStart &&
                       (tlMerged[grpEndIdx].end - grpStart) <= kMaxVadGroupProbeBytes) {
                    if (tlMerged[grpEndIdx].end > grpEnd) {
                        grpEnd = tlMerged[grpEndIdx].end;
                    }
                    ++grpEndIdx;
                }
                if (grpEndIdx - mi >= 2u && grpEnd > grpStart) {
                    const CleanProbeStatus vadStatus = ProbeXmemRangeCleanReadOnly(grpStart, grpEnd);
                    if (vadStatus == CleanProbeStatus::AllClean) {
                        ++rangesQueried;
                        if (!outSpanSucceeded.empty()) {
                            for (size_t gi = mi; gi < grpEndIdx; ++gi) {
                                for (size_t j = tlMerged[gi].rawBegin; j < tlMerged[gi].rawEnd; ++j) {
                                    markSpanOk(j);
                                }
                            }
                        }
                        mi = grpEndIdx;
                        continue;
                    }
                    if (vadStatus == CleanProbeStatus::HasDirty) {
                        ++rangesQueried;
                        uint64_t groupSyscalls = 0ull;
                        bool groupHadDirty = false;
                        if (SampleMultiStripeXmem(
                                grpStart, grpEnd, groupSyscalls, &groupHadDirty,
                                /*skipInitialReadOnlyProbe=*/true)) {
                            rangesQueried += groupSyscalls;
                            if (groupHadDirty) {
                                ++dirtyStripes;
                            }
                            if (!outSpanSucceeded.empty()) {
                                for (size_t gi = mi; gi < grpEndIdx; ++gi) {
                                    for (size_t j = tlMerged[gi].rawBegin; j < tlMerged[gi].rawEnd; ++j) {
                                        markSpanOk(j);
                                    }
                                }
                            }
                            mi = grpEndIdx;
                            continue;
                        }
                        // Unmapped hole or failure inside [grpStart, grpEnd): drain each
                        // merged span in this group directly without O(N^2) re-probing.
                        for (size_t gi = mi; gi < grpEndIdx; ++gi) {
                            drainSingleMerged(tlMerged[gi]);
                        }
                        mi = grpEndIdx;
                        continue;
                    }
                }
            }

            drainSingleMerged(tlMerged[mi++]);
        }
        if (outRangesQueried) {
            *outRangesQueried = rangesQueried;
        }
        if (outDirtyStripes) {
            *outDirtyStripes = dirtyStripes;
        }
        if (outAllSucceeded) {
            *outAllSucceeded = allOk;
        }
        return pageRadix.CurrentEpoch();
    } catch (...) {
        UmaPageEpochRadix::ScopedStamp failStamp(pageRadix);
        const uint64_t failEpoch = failStamp.Epoch();
        pageRadix.StampGlobal(failEpoch);
        return failEpoch;
    }
}

ScarlettWriteWatchJournal::QueryStatus ScarlettWriteWatchJournal::QueryDirtySubPagesDetailed(
    const void* address, size_t sizeBytes,
    uint64_t consumerLastEpoch, std::vector<DirtyRange>& outDirtyRanges,
    uint64_t& observedEpoch, uint64_t* outAllocationBase) {
    if (outAllocationBase) {
        *outAllocationBase = 0ull;
    }
    outDirtyRanges.clear();
    uintptr_t start = 0;
    uintptr_t end = 0;
    if (!GetPageBounds(address, sizeBytes, start, end)) {
        return QueryStatus::InvalidArguments;
    }

    try {
        if (consumerLastEpoch > askingSeq_.load(std::memory_order_acquire)) {
            return QueryStatus::TransientFailure;
        }
        const bool singleStripe = (SliceEnd(start, end, kStripeBytes) == end);
        static thread_local std::unique_ptr<WriteWatchPages> s_wwScratch;
        if (!s_wwScratch) {
            s_wwScratch = std::make_unique<WriteWatchPages>();
        }
        WriteWatchPages& scratch = *s_wwScratch;

        const bool xmemBound = BindXmem();
        bool sampledAll = false;
        bool useXmem = false;
        if (xmemBound) {
            if (singleStripe && outAllocationBase == nullptr) {
                // Single-stripe XMem fast path: skip redundant XMemCompatHasWriteWatch
                // lock + lookup because XMemCompatQueryWriteWatch validates the region.
                if (SampleStripe(start, end, /*useXmem=*/true, scratch)) {
                    useXmem = true;
                    sampledAll = true;
                }
            } else if (has_(address, sizeBytes) != FALSE) {
                useXmem = true;
            }
        }

        if (!sampledAll && !useXmem) {
            if (!allowNativeFallback_) {
                return QueryStatus::NotApplicableNonPrivate;
            }
            const bool fastNativeTracked =
                (outAllocationBase == nullptr && consumerLastEpoch != 0ull);
            if (fastNativeTracked) {
                sampledAll = true;
                for (auto cursor = start; cursor < end;) {
                    const uintptr_t limit = SliceEnd(cursor, end, kStripeBytes);
                    if (!SampleStripe(cursor, limit, /*useXmem=*/false, scratch)) {
                        sampledAll = false;
                        break;
                    }
                    cursor = limit;
                }
            }
            if (!sampledAll) {
                // Pool A / Pool B placeholder pools are MEM_MAPPED views and can never
                // carry MEM_WRITE_WATCH; fast-reject before incurring VirtualQuery syscalls.
                if (IsAddressInStreamingPagePool(
                        static_cast<uint64_t>(start),
                        static_cast<uint64_t>(end - start))) {
                    return QueryStatus::NotApplicableNonPrivate;
                }
                uint64_t allocBase = 0ull;
                if (!QuerySingleNativePrivateReservation(start, end, allocBase)) {
                    return QueryStatus::NotApplicableNonPrivate;
                }
                if (outAllocationBase) {
                    *outAllocationBase = allocBase;
                }
                // Fast lock-free probe on the first 4 KiB sub-page before acquiring stripe
                // mutexes so non-MEM_WRITE_WATCH private reservations never contend on locks.
                void* probePage = nullptr;
                ULONG_PTR probeCount = 1u;
                DWORD probeGranularity = 0u;
                if (GetWriteWatch(0, reinterpret_cast<void*>(start), kSubPageBytes,
                                  &probePage, &probeCount, &probeGranularity) != 0) {
                    const DWORD err = GetLastError();
                    return (err == ERROR_INVALID_PARAMETER)
                        ? QueryStatus::NotApplicableNoWriteWatch
                        : QueryStatus::TransientFailure;
                }
                if (probeGranularity != kSubPageBytes) {
                    return QueryStatus::TransientFailure;
                }
                if (fastNativeTracked) {
                    // Already validated native MEM_WRITE_WATCH above, but SampleStripe failed.
                    return QueryStatus::TransientFailure;
                }
            }
        }

        uint64_t watermark = 0;
        {
            if (!sampledAll) {
                for (auto cursor = start; cursor < end;) {
                    const uintptr_t limit = SliceEnd(cursor, end, kStripeBytes);
                    if (!SampleStripe(cursor, limit, useXmem, scratch)) {
                        return QueryStatus::TransientFailure;
                    }
                    cursor = limit;
                }
            }
            // All overlapping observations finish publishing before we take
            // this watermark. Later observations may appear in the shared
            // read below and remain eligible for the next query as well.
            watermark = askingSeq_.load(std::memory_order_acquire);
        }
        if (watermark > consumerLastEpoch) {
            const auto first = reinterpret_cast<uintptr_t>(address);
            for (auto cursor = start; cursor < end;) {
                const uintptr_t limit = SliceEnd(cursor, end, kStripeBytes);
                AppendDirtyRanges(cursor, limit, first, first + sizeBytes,
                                  consumerLastEpoch, outDirtyRanges);
                cursor = limit;
            }
        }
        observedEpoch = watermark;
        return QueryStatus::Ok;
    } catch (const std::bad_alloc&) {
        outDirtyRanges.clear();
        return QueryStatus::TransientFailure;
    }
}

size_t ScarlettWriteWatchJournal::EstimatedMemoryBytes() const noexcept {
    size_t total = sizeof(*this);
    for (const auto& stripe : stripes_) {
        std::shared_lock history(stripe.history);
        total += stripe.pages.size() *
                 (sizeof(std::pair<const uintptr_t, SubPageEpochs>) + 32u);
    }
    return total;
}

namespace {

constexpr uint64_t kRoStateEmpty = 0ull;
constexpr uint64_t kRoStateArmed = 1ull;
constexpr uint64_t kRoStateFaulted = 2ull;
constexpr uint64_t kRoStateBackedOff = 3ull;
constexpr uint64_t kMaxArmedRoPages = 131072ull;
constexpr uint64_t kSubPageBytesRo = 4096ull;
// Bit 63 distinguishes explicit-disarm timestamps (protecting slots from
// immediate eviction while preserving zero re-arm cooldown) from real VEH
// write-fault timestamps (which drive kReArmCooldownMs / kFaultWindowMs).
constexpr uint64_t kExplicitDisarmTickFlag = uint64_t{1ull} << 63u;
constexpr uint64_t kSlotRecycleMinAgeMs = 5000ull;
constexpr uint64_t kInFlightDisarmWaitTimeoutMs = 5000ull;
std::atomic<uint32_t> g_roVehDisarmInFlight{0u};

constexpr bool IsRealFaultTick(uint64_t tick) noexcept {
    return tick != 0ull && (tick & kExplicitDisarmTickFlag) == 0ull;
}

constexpr uint64_t RawTickValue(uint64_t tick) noexcept {
    return tick & ~kExplicitDisarmTickFlag;
}

struct ScopedInFlightDisarm {
    ScopedInFlightDisarm() noexcept {
        g_roVehDisarmInFlight.fetch_add(1u, std::memory_order_acq_rel);
    }
    ~ScopedInFlightDisarm() noexcept {
        g_roVehDisarmInFlight.fetch_sub(1u, std::memory_order_release);
    }
    ScopedInFlightDisarm(const ScopedInFlightDisarm&) = delete;
    ScopedInFlightDisarm& operator=(const ScopedInFlightDisarm&) = delete;
};

void WaitForInFlightDisarms() noexcept {
    if (g_roVehDisarmInFlight.load(std::memory_order_acquire) == 0u) {
        return;
    }
    for (uint32_t spins = 0u; spins < 4096u; ++spins) {
        if (g_roVehDisarmInFlight.load(std::memory_order_acquire) == 0u) {
            return;
        }
        YieldProcessor();
    }
    const uint64_t startMs = GetTickCount64();
    while (g_roVehDisarmInFlight.load(std::memory_order_acquire) > 0u) {
        SwitchToThread();
        const uint64_t nowMs = GetTickCount64();
        if (nowMs >= startMs && (nowMs - startMs) >= kInFlightDisarmWaitTimeoutMs) {
            break;
        }
    }
}

bool QuerySubPageBaseProtection(uint64_t faultSubPage, DWORD& outBaseProt) noexcept {
    outBaseProt = 0u;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(faultSubPage)),
            &mbi, sizeof(mbi)) == 0u ||
        mbi.State != MEM_COMMIT ||
        (mbi.Protect & PAGE_GUARD) != 0u) {
        return false;
    }
    outBaseProt = mbi.Protect & 0xFFu;
    return true;
}
constexpr uint64_t kRoStateMask = 0x3ull;
constexpr unsigned kRoFaultShift = 2u;
constexpr uint64_t kRoFaultMask = 0xFFull;
constexpr unsigned kRoPfnShift = 10u;
constexpr uint64_t kRoPfnMask = 0x1FFFFFull;
constexpr unsigned kRoEpochShift = 31u;
constexpr uint64_t kRoEpochMask = 0x1FFFFFFFFull;

constexpr uint64_t PackRoMeta(
    uint64_t state,
    uint32_t faultCount,
    uint32_t pfnSlot,
    uint64_t epoch) noexcept {
    return (state & kRoStateMask) |
           ((static_cast<uint64_t>(faultCount) & kRoFaultMask) << kRoFaultShift) |
           ((static_cast<uint64_t>(pfnSlot) & kRoPfnMask) << kRoPfnShift) |
           ((epoch & kRoEpochMask) << kRoEpochShift);
}

constexpr uint64_t RoState(uint64_t meta) noexcept {
    return meta & kRoStateMask;
}

constexpr uint32_t RoFaults(uint64_t meta) noexcept {
    return static_cast<uint32_t>((meta >> kRoFaultShift) & kRoFaultMask);
}

constexpr uint32_t RoPfn(uint64_t meta) noexcept {
    return static_cast<uint32_t>((meta >> kRoPfnShift) & kRoPfnMask);
}

constexpr uint64_t RoEpoch(uint64_t meta) noexcept {
    return (meta >> kRoEpochShift) & kRoEpochMask;
}

uint64_t SplitMix64Ro(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31u);
}

uint64_t MixXmemProofDigest(
    uint64_t physicalId,
    uint64_t sectionMapEpoch,
    uint32_t aliasCount,
    uint64_t aliasSetHash) noexcept {
    uint64_t h = SplitMix64Ro(physicalId ^ 0xA0761D6478BD642Full);
    h = SplitMix64Ro(h ^ sectionMapEpoch);
    h = SplitMix64Ro(h ^ (aliasSetHash ^ (static_cast<uint64_t>(aliasCount) << 56u)));
    return (h != 0ull) ? h : 1ull;
}

bool IsPageExactlyReadWrite64K(uint64_t pageAddr, DWORD* outProtect = nullptr) noexcept {
    if (outProtect) {
        *outProtect = 0u;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(pageAddr)),
                     &mbi, sizeof(mbi)) == 0u) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) {
        return false;
    }
    // Reject PAGE_GUARD and PAGE_NOCACHE. PAGE_WRITECOMBINE is supported by
    // Windows on both PAGE_READONLY and PAGE_READWRITE and is preserved across
    // arming, VEH restore, and explicit disarm.
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
        (mbi.Protect & 0xFFu) != PAGE_READWRITE) {
        return false;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t addr = static_cast<uintptr_t>(pageAddr);
    if (addr < base || mbi.RegionSize < ScarlettReadOnlyPageGuard::kPageBytes) {
        return false;
    }
    if ((addr - base) > (mbi.RegionSize - ScarlettReadOnlyPageGuard::kPageBytes)) {
        return false;
    }
    if (outProtect) {
        *outProtect = mbi.Protect;
    }
    return true;
}

void RestorePageReadWriteIfReadOnly(uint64_t pageAddr) noexcept {
    // Walk the full 64 KiB page by VMA chunks so split sub-page protections
    // cannot leave any 4 KiB slice stuck PAGE_READONLY after disarm.
    const uint64_t endAddr = pageAddr + ScarlettReadOnlyPageGuard::kPageBytes;
    uint64_t cur = pageAddr;
    while (cur < endAddr) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(cur)),
                         &mbi, sizeof(mbi)) == 0u ||
            mbi.RegionSize == 0u) {
            break;
        }
        const uint64_t base = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
        const uint64_t regEnd = (base <= UINT64_MAX - mbi.RegionSize)
            ? (base + mbi.RegionSize)
            : UINT64_MAX;
        const uint64_t stepEnd = (std::min)(endAddr, (std::max)(regEnd, cur + kSubPageBytesRo));
        if (mbi.State == MEM_COMMIT &&
            (mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) == 0u &&
            (mbi.Protect & 0xFFu) == PAGE_READONLY) {
            const DWORD restoreProt = PAGE_READWRITE | (mbi.Protect & PAGE_WRITECOMBINE);
            DWORD oldProt = 0u;
            (void)VirtualProtect(
                reinterpret_cast<void*>(static_cast<uintptr_t>(cur)),
                static_cast<SIZE_T>(stepEnd - cur),
                restoreProt,
                &oldProt);
        }
        cur = stepEnd;
    }
}

void DecrementSaturating(std::atomic<uint64_t>& counter) noexcept {
    uint64_t cur = counter.load(std::memory_order_relaxed);
    while (cur > 0ull) {
        if (counter.compare_exchange_weak(
                cur, cur - 1ull, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return;
        }
    }
}

struct XMemCompatPageGuardBatchEntryAbi {
    UINT64 physicalId;
    UINT64 sectionMapEpoch;
    UINT32 writableAliasCount;
    UINT32 failReason;
};

struct XMemCompatPageGuardBatchEntryV2Abi {
    UINT64 physicalId;
    UINT64 sectionMapEpoch;
    UINT64 peerPageVa64k;
    UINT32 writableAliasCount;
    UINT32 failReason;
};

struct XmemPageGuardBridgeApi {
    using QueryPageGuardInfoBatchFn =
        BOOL(WINAPI*)(UINT64, UINT32, XMemCompatPageGuardBatchEntryAbi*, UINT32*, UINT64*);
    using QueryPageGuardInfoBatchV2Fn =
        BOOL(WINAPI*)(UINT64, UINT32, XMemCompatPageGuardBatchEntryV2Abi*, UINT32*, UINT64*);
    using QueryPageGuardInfoExFn =
        BOOL(WINAPI*)(UINT64, UINT64*, UINT64*, UINT32, UINT32*, UINT64*, UINT64*, UINT32*);
    using QueryPageGuardInfoFn = BOOL(WINAPI*)(UINT64, UINT64*, UINT64*, UINT32*, UINT64*, UINT64*);
    using MappingGenFn = UINT64(WINAPI*)();
    QueryPageGuardInfoBatchFn queryPageGuardInfoBatch = nullptr;
    QueryPageGuardInfoBatchV2Fn queryPageGuardInfoBatchV2 = nullptr;
    QueryPageGuardInfoExFn queryPageGuardInfoEx = nullptr;
    QueryPageGuardInfoFn queryPageGuardInfo = nullptr;
    MappingGenFn mappingGen = nullptr;
};

XmemPageGuardBridgeApi ResolveXmemPageGuardBridge() noexcept {
    static std::atomic<XmemPageGuardBridgeApi::QueryPageGuardInfoBatchFn> s_queryBatch{nullptr};
    static std::atomic<XmemPageGuardBridgeApi::QueryPageGuardInfoBatchV2Fn> s_queryBatchV2{nullptr};
    static std::atomic<XmemPageGuardBridgeApi::QueryPageGuardInfoExFn> s_queryEx{nullptr};
    static std::atomic<XmemPageGuardBridgeApi::QueryPageGuardInfoFn> s_query{nullptr};
    static std::atomic<XmemPageGuardBridgeApi::MappingGenFn> s_gen{nullptr};
    static std::atomic<HMODULE> s_checkedMod{nullptr};
    auto qb = s_queryBatch.load(std::memory_order_acquire);
    auto qb2 = s_queryBatchV2.load(std::memory_order_acquire);
    auto qx = s_queryEx.load(std::memory_order_acquire);
    auto q = s_query.load(std::memory_order_acquire);
    auto g = s_gen.load(std::memory_order_acquire);
    if (!qb || !qb2 || !qx || !q || !g) {
        if (const HMODULE mod = GetModuleHandleW(L"xmem.dll")) {
            if (mod != s_checkedMod.load(std::memory_order_acquire)) {
                if (!qb) {
                    qb = reinterpret_cast<XmemPageGuardBridgeApi::QueryPageGuardInfoBatchFn>(
                        GetProcAddress(mod, "XMemCompatQueryPageGuardInfoBatch"));
                    if (qb) {
                        s_queryBatch.store(qb, std::memory_order_release);
                    }
                }
                if (!qb2) {
                    qb2 = reinterpret_cast<XmemPageGuardBridgeApi::QueryPageGuardInfoBatchV2Fn>(
                        GetProcAddress(mod, "XMemCompatQueryPageGuardInfoBatchV2"));
                    if (qb2) {
                        s_queryBatchV2.store(qb2, std::memory_order_release);
                    }
                }
                if (!qx) {
                    qx = reinterpret_cast<XmemPageGuardBridgeApi::QueryPageGuardInfoExFn>(
                        GetProcAddress(mod, "XMemCompatQueryPageGuardInfoEx"));
                    if (qx) {
                        s_queryEx.store(qx, std::memory_order_release);
                    }
                }
                if (!q) {
                    q = reinterpret_cast<XmemPageGuardBridgeApi::QueryPageGuardInfoFn>(
                        GetProcAddress(mod, "XMemCompatQueryPageGuardInfo"));
                    if (q) {
                        s_query.store(q, std::memory_order_release);
                    }
                }
                if (!g) {
                    g = reinterpret_cast<XmemPageGuardBridgeApi::MappingGenFn>(
                        GetProcAddress(mod, "XMemCompatGetMappingGeneration"));
                    if (g) {
                        s_gen.store(g, std::memory_order_release);
                    }
                }
                s_checkedMod.store(mod, std::memory_order_release);
            }
        }
    }
    return {qb, qb2, qx, q, g};
}

} // namespace

bool ScarlettReadOnlyPageGuard::IsEnabled() noexcept {
    static const bool s_enabled = []() noexcept -> bool {
        char buf[16]{};
        const DWORD d3dLen = GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_RO_GUARD", buf, static_cast<DWORD>(sizeof(buf)));
        if (d3dLen == 1u && buf[0] == '0') {
            return false;
        }
        return true;
    }();
    return s_enabled;
}

ScarlettReadOnlyPageGuard& ScarlettReadOnlyPageGuard::SharedInstance() noexcept {
    static auto* s_instance = new ScarlettReadOnlyPageGuard();
    return *s_instance;
}

size_t ScarlettReadOnlyPageGuard::SetIndexForPage(uint64_t pageAddr) noexcept {
    return static_cast<size_t>(SplitMix64Ro(pageAddr >> 16u)) & (kSets - 1u);
}

size_t ScarlettReadOnlyPageGuard::ArmLockIndexForPage(uint64_t pageAddr) noexcept {
    return static_cast<size_t>(SplitMix64Ro(pageAddr >> 16u)) & (kArmLockStripes - 1u);
}

void ScarlettReadOnlyPageGuard::RecordFaultLogPage(uint64_t page64k) noexcept {
    // Wait-free, lock-free, zero-allocation, zero-syscall publication safe inside VEH.
    // Single 64-bit atomic slot eliminates torn reads and stalled-writer clobbering.
    const uint64_t ticket =
        faultLogWriteCursor_.value.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    FaultLogSlot& slot = faultLog_[static_cast<size_t>(ticket & (kFaultLogSize - 1u))];
    const uint64_t myTag = EncodeFaultLogTag(ticket);
    uint64_t pageIdx = 0ull;
    if (page64k >= 0x10000ull && (page64k & 0xFFFFull) == 0ull) {
        const uint64_t shifted = page64k >> 16u;
        if (shifted <= kFaultLogPageMask) {
            pageIdx = shifted;
        }
    }
    const uint64_t nextPacked = (myTag << kFaultLogPageBits) | pageIdx;
    uint64_t prevPacked = slot.packed.load(std::memory_order_acquire);
    for (;;) {
        const uint64_t existingTag = prevPacked >> kFaultLogPageBits;
        if (IsFaultLogTagNewer(existingTag, myTag)) {
            return;
        }
        if (slot.packed.compare_exchange_weak(
                prevPacked, nextPacked, std::memory_order_release, std::memory_order_acquire)) {
            break;
        }
    }
}

void ScarlettReadOnlyPageGuard::RecordFaultLogEntry(
    uint64_t primaryPage64k, uint64_t peerPage64k) noexcept {
    RecordFaultLogPage(primaryPage64k);
    if (peerPage64k != 0ull && peerPage64k != primaryPage64k) {
        RecordFaultLogPage(peerPage64k);
    }
}

bool ScarlettReadOnlyPageGuard::IsSetCommitted(size_t setIdx) const noexcept {
    const size_t pageIdx = setIdx / kSetsPerCommitPage;
    if (pageIdx >= kCommitPageCount) {
        return false;
    }
    const uint64_t word = committedPages_[pageIdx >> 6u].load(std::memory_order_acquire);
    return ((word >> (pageIdx & 63u)) & 1ull) != 0ull;
}

bool ScarlettReadOnlyPageGuard::EnsureSetCommitted(Slot* table, size_t setIdx) noexcept {
    if (!table) {
        return false;
    }
    const size_t pageIdx = setIdx / kSetsPerCommitPage;
    if (pageIdx >= kCommitPageCount) {
        return false;
    }
    const size_t wordIdx = pageIdx >> 6u;
    const uint64_t bit = uint64_t{1ull} << (pageIdx & 63u);
    if ((committedPages_[wordIdx].load(std::memory_order_acquire) & bit) != 0ull) {
        return true;
    }
    AcquireSRWLockExclusive(&commitLock_);
    bool ok = (committedPages_[wordIdx].load(std::memory_order_relaxed) & bit) != 0ull;
    if (!ok) {
        void* pagePtr = reinterpret_cast<uint8_t*>(table) + pageIdx * kCommitPageBytes;
        if (VirtualAlloc(pagePtr, kCommitPageBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr) {
            // Freshly committed Windows pages are zero-filled, matching default Slot state.
            committedPages_[wordIdx].fetch_or(bit, std::memory_order_release);
            ok = true;
        }
    }
    ReleaseSRWLockExclusive(&commitLock_);
    return ok;
}

ScarlettReadOnlyPageGuard::Slot* ScarlettReadOnlyPageGuard::FindSlotLockFree(
    Slot* table, uint64_t pageAddr) const noexcept {
    if (!table || pageAddr < 0x10000ull) {
        return nullptr;
    }
    const size_t setIdx = SetIndexForPage(pageAddr);
    if (!IsSetCommitted(setIdx)) {
        return nullptr;
    }
    const size_t base = setIdx * kWays;
    for (size_t w = 0u; w < kWays; ++w) {
        Slot& s = table[base + w];
        if (s.pageAddr.load(std::memory_order_acquire) == pageAddr) {
            return &s;
        }
    }
    return nullptr;
}

bool ScarlettReadOnlyPageGuard::EnsureInitialized() noexcept {
    if (slots_.load(std::memory_order_acquire) != nullptr) {
        return true;
    }
    std::call_once(initOnce_, [&]() noexcept {
        InitializeSRWLock(&commitLock_);
        for (auto& lock : armLocks_) {
            InitializeSRWLock(&lock);
        }
        // Reserve the 8 MiB slot table virtual address range only; individual
        // 4 KiB pages (32 sets each) are committed on demand in TryArmPage().
        void* mem = VirtualAlloc(
            nullptr,
            kTableBytes,
            MEM_RESERVE,
            PAGE_NOACCESS);
        if (!mem) {
            return;
        }
        vehHandle_ = AddVectoredExceptionHandler(1u, &ScarlettReadOnlyPageGuard::VehHandler);
        if (!vehHandle_) {
            VirtualFree(mem, 0u, MEM_RELEASE);
            return;
        }
        slots_.store(static_cast<Slot*>(mem), std::memory_order_release);
    });
    return slots_.load(std::memory_order_acquire) != nullptr;
}

LONG CALLBACK ScarlettReadOnlyPageGuard::VehHandler(EXCEPTION_POINTERS* exceptionInfo) noexcept {
    if (!exceptionInfo || !exceptionInfo->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const EXCEPTION_RECORD* rec = exceptionInfo->ExceptionRecord;
    if (rec->ExceptionCode != STATUS_ACCESS_VIOLATION ||
        rec->NumberParameters < 2u ||
        rec->ExceptionInformation[0] != 1u) {
        // Only handle write access violations.
        return EXCEPTION_CONTINUE_SEARCH;
    }
    auto& self = SharedInstance();
    Slot* table = self.slots_.load(std::memory_order_acquire);
    if (!table) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const uint64_t faultAddr = static_cast<uint64_t>(rec->ExceptionInformation[1]);
    const uint64_t faultSubPage = faultAddr & ~(kSubPageBytesRo - 1ull);
    const uint64_t faultPage = faultAddr & ~static_cast<uint64_t>(kPageBytes - 1u);
    if (faultPage < 0x10000ull) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    for (int vehAttempt = 0; vehAttempt < 64; ++vehAttempt) {
        Slot* slot = self.FindSlotLockFree(table, faultPage);
        if (!slot) {
            if (g_roVehDisarmInFlight.load(std::memory_order_acquire) > 0u) {
                WaitForInFlightDisarms();
                DWORD retryProt = 0u;
                if (QuerySubPageBaseProtection(faultSubPage, retryProt) &&
                    retryProt == PAGE_READWRITE) {
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
                if (self.FindSlotLockFree(table, faultPage) != nullptr) {
                    continue;
                }
            }
            return EXCEPTION_CONTINUE_SEARCH;
        }

        const auto resolveNonArmedOrLostRace = [&]() noexcept -> int {
            // Return: 1 = CONTINUE_EXECUTION, 0 = retry loop, -1 = CONTINUE_SEARCH.
            WaitForInFlightDisarms();
            DWORD retryProt = 0u;
            if (!QuerySubPageBaseProtection(faultSubPage, retryProt)) {
                return -1;
            }
            if (retryProt == PAGE_READWRITE) {
                return 1;
            }
            if (retryProt == PAGE_READONLY) {
                if (RoState(slot->meta.load(std::memory_order_acquire)) == kRoStateArmed ||
                    g_roVehDisarmInFlight.load(std::memory_order_acquire) > 0u) {
                    return 0;
                }
                // Re-query protection strictly after observing g_roVehDisarmInFlight == 0
                // (release/acquire happens-after VirtualProtect(RW)) to close the window
                // where a concurrent re-arm + fault finished restoring RW between our
                // first VirtualQuery and the atomic load above.
                if (QuerySubPageBaseProtection(faultSubPage, retryProt)) {
                    if (retryProt == PAGE_READWRITE) {
                        return 1;
                    }
                    if (retryProt == PAGE_READONLY &&
                        (RoState(slot->meta.load(std::memory_order_acquire)) == kRoStateArmed ||
                         g_roVehDisarmInFlight.load(std::memory_order_acquire) > 0u)) {
                        return 0;
                    }
                }
            }
            return -1;
        };

        const uint64_t initialMeta = slot->meta.load(std::memory_order_acquire);
        const uint64_t initialState = RoState(initialMeta);
        if (initialState != kRoStateArmed) {
            // Another thread may have already disarmed or rolled back this slot
            // while this hardware write fault was in transit to VehHandler.
            // Wait for any in-flight arm/disarm to finish, then continue if RW,
            // or retry if another thread concurrently re-armed or is disarming.
            if (initialState == kRoStateFaulted ||
                initialState == kRoStateBackedOff ||
                g_roVehDisarmInFlight.load(std::memory_order_acquire) > 0u) {
                const int action = resolveNonArmedOrLostRace();
                if (action > 0) {
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
                if (action == 0) {
                    continue;
                }
            }
            return EXCEPTION_CONTINUE_SEARCH;
        }

        // Query the faulting 4 KiB sub-page (not just the 64 KiB base) so split
        // sub-page protections cannot spin in an infinite AV loop.
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(faultSubPage)),
                         &mbi, sizeof(mbi)) == 0u ||
            mbi.State != MEM_COMMIT ||
            (mbi.Protect & PAGE_GUARD) != 0u) {
            return EXCEPTION_CONTINUE_SEARCH;
        }

        const DWORD baseProt = mbi.Protect & 0xFFu;
        const DWORD restoreProt = PAGE_READWRITE | (mbi.Protect & PAGE_WRITECOMBINE);
        if (baseProt != PAGE_READONLY && baseProt != PAGE_READWRITE) {
            return EXCEPTION_CONTINUE_SEARCH;
        }

        const uint64_t nowTick = GetTickCount64();
        const uint64_t realFaultTick = (nowTick != 0ull) ? nowTick : 1ull;
        const uint64_t newEpoch =
            (self.nextEpoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull) & kRoEpochMask;
        const uint64_t safeEpoch = (newEpoch != 0ull) ? newEpoch : 1ull;

        // Transition slot->meta out of kRoStateArmed BEFORE calling
        // VirtualProtect(PAGE_READWRITE) so a concurrent writer cannot race ahead
        // of a refresh thread's IsPageStillClean() check.
        g_roVehDisarmInFlight.fetch_add(1u, std::memory_order_acq_rel);

        bool transitionedFromArmed = false;
        uint32_t updatedFaults = 0u;
        uint64_t updatedState = kRoStateFaulted;
        const uint64_t prevFaultTick = slot->lastFaultTick.load(std::memory_order_relaxed);
        const bool withinFaultWindow =
            IsRealFaultTick(prevFaultTick) && nowTick >= prevFaultTick &&
            (nowTick - prevFaultTick) <= kFaultWindowMs;
        uint64_t curMeta = initialMeta;
        for (;;) {
            const uint64_t curState = RoState(curMeta);
            if (curState != kRoStateArmed) {
                // Another thread already disarmed this page concurrently.
                break;
            }
            // Sliding-window hot-page detection: reset burst counter once quiet beyond
            // kFaultWindowMs so sporadic post-load writes never permanently ban RO-guard.
            const uint32_t baseFaults = withinFaultWindow ? RoFaults(curMeta) : 0u;
            const uint32_t nextFaults = (std::min)(255u, baseFaults + 1u);
            const uint64_t nextState =
                (nextFaults >= kMaxFaultsBeforeBackoff) ? kRoStateBackedOff : kRoStateFaulted;
            const uint64_t nextMeta = PackRoMeta(nextState, nextFaults, RoPfn(curMeta), safeEpoch);
            if (slot->meta.compare_exchange_weak(
                    curMeta, nextMeta, std::memory_order_acq_rel, std::memory_order_acquire)) {
                transitionedFromArmed = true;
                updatedFaults = nextFaults;
                updatedState = nextState;
                slot->lastFaultTick.store(realFaultTick, std::memory_order_relaxed);
                slot->lastVehFaultEpoch.store(safeEpoch, std::memory_order_release);
                break;
            }
        }

        if (transitionedFromArmed) {
            // Walk the circular alias ring (1..kMaxXmemAliases), publish fault counts,
            // log ALL alias pages, and transition EVERY ring slot out of kRoStateArmed
            // BEFORE restoring PAGE_READWRITE on faultPage so no concurrent reader can
            // observe a clean primary slot after any CPU write lands on any alias.
            const uint64_t initialEpoch = RoEpoch(initialMeta);
            uint64_t ringPeers[kMaxXmemAliases]{};
            Slot* ringSlots[kMaxXmemAliases]{};
            bool peerTransitioned[kMaxXmemAliases]{};
            size_t ringPeerCount = 0u;
            uint64_t curPeer = slot->peerPageAddr.load(std::memory_order_acquire);
            while (curPeer >= 0x10000ull &&
                   curPeer != faultPage &&
                   ringPeerCount < (kMaxXmemAliases - 1u)) {
                bool dup = false;
                for (size_t i = 0u; i < ringPeerCount; ++i) {
                    if (ringPeers[i] == curPeer) {
                        dup = true;
                        break;
                    }
                }
                if (dup) {
                    break;
                }
                Slot* pSlot = self.FindSlotLockFree(table, curPeer);
                ringPeers[ringPeerCount] = curPeer;
                ringSlots[ringPeerCount] = pSlot;
                ++ringPeerCount;
                if (!pSlot) {
                    break;
                }
                curPeer = pSlot->peerPageAddr.load(std::memory_order_acquire);
            }

            self.faultCount_.fetch_add(1ull, std::memory_order_release);
            auto& pageRadix = UmaPageEpochRadix::SharedInstance();
            {
                UmaPageEpochRadix::ScopedStamp faultStamp(pageRadix);
                const uint64_t faultRadixEpoch = faultStamp.Epoch();
                pageRadix.StampRangeNoAlloc(faultPage, kPageBytes, faultRadixEpoch);
                for (size_t i = 0u; i < ringPeerCount; ++i) {
                    pageRadix.StampRangeNoAlloc(ringPeers[i], kPageBytes, faultRadixEpoch);
                }
            }
            self.RecordFaultLogPage(faultPage);
            for (size_t i = 0u; i < ringPeerCount; ++i) {
                self.RecordFaultLogPage(ringPeers[i]);
                if (Slot* peerSlot = ringSlots[i]) {
                    uint64_t peerMeta = peerSlot->meta.load(std::memory_order_acquire);
                    while (RoState(peerMeta) == kRoStateArmed &&
                           RoEpoch(peerMeta) == initialEpoch) {
                        const uint64_t nextPeerMeta = PackRoMeta(
                            updatedState, updatedFaults, RoPfn(peerMeta), safeEpoch);
                        if (peerSlot->meta.compare_exchange_weak(
                                peerMeta, nextPeerMeta,
                                std::memory_order_acq_rel, std::memory_order_acquire)) {
                            DecrementSaturating(self.armedCount_);
                            peerSlot->lastFaultTick.store(realFaultTick, std::memory_order_relaxed);
                            peerSlot->lastVehFaultEpoch.store(safeEpoch, std::memory_order_release);
                            peerTransitioned[i] = true;
                            break;
                        }
                    }
                }
            }

            bool protOk = true;
            if (baseProt == PAGE_READONLY) {
                DWORD oldProt = 0u;
                if (VirtualProtect(
                        reinterpret_cast<void*>(static_cast<uintptr_t>(faultPage)),
                        kPageBytes,
                        restoreProt,
                        &oldProt) == FALSE) {
                    protOk = VirtualProtect(
                        reinterpret_cast<void*>(static_cast<uintptr_t>(faultSubPage)),
                        static_cast<SIZE_T>(kSubPageBytesRo),
                        restoreProt,
                        &oldProt) != FALSE;
                }
            }
            DecrementSaturating(self.armedCount_);
            for (size_t i = 0u; i < ringPeerCount; ++i) {
                if (peerTransitioned[i]) {
                    RestorePageReadWriteIfReadOnly(ringPeers[i]);
                }
            }
            g_roVehDisarmInFlight.fetch_sub(1u, std::memory_order_release);
            return protOk ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
        }

        // Lost CAS race to another thread that was disarming this page: drop our
        // in-flight count, wait for the winner to finish VirtualProtect, then
        // continue if RW or retry if another thread concurrently re-armed/faulted.
        g_roVehDisarmInFlight.fetch_sub(1u, std::memory_order_release);
        const int action = resolveNonArmedOrLostRace();
        if (action > 0) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (action == 0) {
            continue;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

bool ScarlettReadOnlyPageGuard::TryArmPage(
    uint64_t primaryPage,
    uint64_t peerPage,
    uint32_t pfnSlot,
    uint64_t& outArmedEpoch) noexcept {
    outArmedEpoch = 0ull;
    if (!IsEnabled() || primaryPage < 0x10000ull || (primaryPage & (kPageBytes - 1u)) != 0ull) {
        return false;
    }
    if (!EnsureInitialized()) {
        return false;
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return false;
    }

    if (peerPage == primaryPage || peerPage < 0x10000ull || (peerPage & (kPageBytes - 1u)) != 0ull) {
        peerPage = 0ull;
    }
    const uint32_t maskedPfn = pfnSlot & static_cast<uint32_t>(kRoPfnMask);
    // An arbitrary mapped section may have additional writable VAs that
    // are invisible to this two-address guard. Unknown-PFN guards are
    // valid only for private memory, not guessed physical aliases.
    if (maskedPfn == kUnknownPfnSlot &&
        (peerPage != 0ull || QueryPrivateGuardableAllocationBase(primaryPage) == 0ull)) {
        return false;
    }

    // Lock arm stripe(s) in ascending index order to prevent deadlock.
    const size_t lockA = ArmLockIndexForPage(primaryPage);
    const size_t lockB = (peerPage != 0ull) ? ArmLockIndexForPage(peerPage) : lockA;
    const size_t firstLock = (std::min)(lockA, lockB);
    const size_t secondLock = (std::max)(lockA, lockB);
    AcquireSRWLockExclusive(&armLocks_[firstLock]);
    if (secondLock != firstLock) {
        AcquireSRWLockExclusive(&armLocks_[secondLock]);
    }
    auto releaseLocks = [&]() noexcept {
        if (secondLock != firstLock) {
            ReleaseSRWLockExclusive(&armLocks_[secondLock]);
        }
        ReleaseSRWLockExclusive(&armLocks_[firstLock]);
    };

    const uint64_t armNowTick = GetTickCount64();
    auto findOrClaimSlot = [&](uint64_t pageAddr, const Slot* excludeSlot) noexcept -> Slot* {
        const size_t setIdx = SetIndexForPage(pageAddr);
        if (!EnsureSetCommitted(table, setIdx)) {
            return nullptr;
        }
        const size_t base = setIdx * kWays;
        Slot* reusable = nullptr;
        for (size_t w = 0u; w < kWays; ++w) {
            Slot& s = table[base + w];
            if (&s == excludeSlot) {
                continue;
            }
            const uint64_t existing = s.pageAddr.load(std::memory_order_acquire);
            if (existing == pageAddr) {
                return &s;
            }
            if (!reusable) {
                const uint64_t st = RoState(s.meta.load(std::memory_order_acquire));
                if (existing == 0ull || st == kRoStateEmpty) {
                    reusable = &s;
                } else if (st == kRoStateFaulted &&
                           g_roVehDisarmInFlight.load(std::memory_order_acquire) == 0u) {
                    const uint64_t rawFt = RawTickValue(s.lastFaultTick.load(std::memory_order_relaxed));
                    if (rawFt != 0ull && armNowTick >= rawFt &&
                        (armNowTick - rawFt) >= kSlotRecycleMinAgeMs) {
                        reusable = &s;
                    }
                }
            }
        }
        if (reusable) {
            // Never overwrite an Armed slot; only recycle Empty/aged Faulted.
            reusable->meta.store(kRoStateEmpty, std::memory_order_release);
            reusable->peerPageAddr.store(0ull, std::memory_order_relaxed);
            reusable->lastFaultTick.store(0ull, std::memory_order_relaxed);
            reusable->xmemProofEpoch.store(0ull, std::memory_order_relaxed);
            reusable->xmemProofDigest.store(0ull, std::memory_order_relaxed);
            reusable->xmemVerifiedGen.store(0ull, std::memory_order_relaxed);
            reusable->lastVehFaultEpoch.store(0ull, std::memory_order_relaxed);
            reusable->pageAddr.store(pageAddr, std::memory_order_release);
        }
        return reusable;
    };

    Slot* primarySlot = findOrClaimSlot(primaryPage, nullptr);
    if (!primarySlot) {
        releaseLocks();
        return false;
    }

    const uint64_t curMeta = primarySlot->meta.load(std::memory_order_acquire);
    const uint64_t curState = RoState(curMeta);
    const uint32_t curPfn = RoPfn(curMeta);
    uint32_t carryFaults = 0u;
    if (curState != kRoStateEmpty && curPfn == maskedPfn) {
        if (curState == kRoStateArmed) {
            const uint64_t existingPeer = primarySlot->peerPageAddr.load(std::memory_order_acquire);
            bool needProtectPeer = false;
            if (peerPage != 0ull) {
                if (peerPage != existingPeer) {
                    needProtectPeer = true;
                } else {
                    Slot* curPeerSlot = FindSlotLockFree(table, peerPage);
                    needProtectPeer = !curPeerSlot ||
                        RoState(curPeerSlot->meta.load(std::memory_order_acquire)) != kRoStateArmed;
                }
            }
            DWORD existingPeerOrigProt = 0u;
            if (needProtectPeer && IsPageExactlyReadWrite64K(peerPage, &existingPeerOrigProt)) {
                if (armedCount_.load(std::memory_order_relaxed) >= kMaxArmedRoPages) {
                    DisarmSinglePageLocked(table, primaryPage, true);
                    if (existingPeer != 0ull && existingPeer != peerPage) {
                        DisarmSinglePageLocked(table, existingPeer, true);
                    }
                    releaseLocks();
                    return false;
                }
                Slot* newPeerSlot = findOrClaimSlot(peerPage, primarySlot);
                if (!newPeerSlot) {
                    DisarmSinglePageLocked(table, primaryPage, true);
                    if (existingPeer != 0ull && existingPeer != peerPage) {
                        DisarmSinglePageLocked(table, existingPeer, true);
                    }
                    releaseLocks();
                    return false;
                }
                const uint64_t peerMeta = newPeerSlot->meta.load(std::memory_order_acquire);
                if (RoState(peerMeta) == kRoStateBackedOff && RoPfn(peerMeta) == maskedPfn) {
                    const uint64_t peerLast = newPeerSlot->lastFaultTick.load(std::memory_order_relaxed);
                    const uint64_t nowTick = GetTickCount64();
                    if (IsRealFaultTick(peerLast) && nowTick >= peerLast &&
                        (nowTick - peerLast) < kBackedOffReArmCooldownMs) {
                        DisarmSinglePageLocked(table, primaryPage, true);
                        if (existingPeer != 0ull && existingPeer != peerPage) {
                            DisarmSinglePageLocked(table, existingPeer, true);
                        }
                        releaseLocks();
                        return false;
                    }
                }
                if (RoState(peerMeta) == kRoStateArmed) {
                    DisarmSinglePageLocked(table, peerPage, true);
                }
                if (existingPeer != 0ull && existingPeer != peerPage) {
                    DisarmSinglePageLocked(table, existingPeer, true);
                }
                UmaPageEpochRadix::SharedInstance().EnsureRangeAllocated(peerPage, kPageBytes);
                newPeerSlot->peerPageAddr.store(primaryPage, std::memory_order_relaxed);
                newPeerSlot->xmemProofEpoch.store(0ull, std::memory_order_relaxed);
                newPeerSlot->xmemProofDigest.store(0ull, std::memory_order_relaxed);
                newPeerSlot->xmemVerifiedGen.store(0ull, std::memory_order_relaxed);
                newPeerSlot->pageAddr.store(peerPage, std::memory_order_release);
                newPeerSlot->meta.store(curMeta, std::memory_order_release);
                armedCount_.fetch_add(1ull, std::memory_order_relaxed);
                primarySlot->peerPageAddr.store(peerPage, std::memory_order_release);

                bool peerProtApplied = false;
                {
                    ScopedInFlightDisarm inFlightGuard;
                    if (primarySlot->meta.load(std::memory_order_acquire) != curMeta ||
                        newPeerSlot->meta.load(std::memory_order_acquire) != curMeta) {
                        DisarmAndForceRestoreLocked(table, primaryPage, false, true);
                        DisarmAndForceRestoreLocked(table, peerPage, false, false);
                        releaseLocks();
                        return false;
                    }
                    const DWORD armPeerProt = PAGE_READONLY | (existingPeerOrigProt & PAGE_WRITECOMBINE);
                    DWORD oldPeerProt = 0u;
                    const BOOL protPeerOk = VirtualProtect(
                        reinterpret_cast<void*>(static_cast<uintptr_t>(peerPage)),
                        kPageBytes,
                        armPeerProt,
                        &oldPeerProt);
                    if (protPeerOk) {
                        peerProtApplied = true;
                    }
                    if (!protPeerOk ||
                        (oldPeerProt & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
                        (oldPeerProt & 0xFFu) != PAGE_READWRITE) {
                        if (protPeerOk && (oldPeerProt & 0xFFu) != PAGE_READONLY) {
                            DWORD dummy = 0u;
                            (void)VirtualProtect(
                                reinterpret_cast<void*>(static_cast<uintptr_t>(peerPage)),
                                kPageBytes,
                                oldPeerProt,
                                &dummy);
                        }
                        DisarmAndForceRestoreLocked(table, primaryPage, true, true);
                        DisarmAndForceRestoreLocked(table, peerPage, true, peerProtApplied);
                        releaseLocks();
                        return false;
                    }
                    if (primarySlot->meta.load(std::memory_order_acquire) != curMeta ||
                        newPeerSlot->meta.load(std::memory_order_acquire) != curMeta) {
                        DisarmAndForceRestoreLocked(table, primaryPage, false, true);
                        DisarmAndForceRestoreLocked(table, peerPage, false, peerProtApplied);
                        releaseLocks();
                        return false;
                    }
                }
            }
            outArmedEpoch = RoEpoch(curMeta);
            releaseLocks();
            return true;
        }
        if (curState == kRoStateBackedOff) {
            const uint64_t lastTick = primarySlot->lastFaultTick.load(std::memory_order_relaxed);
            const uint64_t nowTick = GetTickCount64();
            if (IsRealFaultTick(lastTick) && nowTick >= lastTick &&
                (nowTick - lastTick) < kBackedOffReArmCooldownMs) {
                releaseLocks();
                return false;
            }
            // Cooldown elapsed: clear burst counter so pages that went cold recover
            // RO-guard cleanly; genuinely hot pages re-enter backoff within the window.
            carryFaults = 0u;
        }
        if (curState == kRoStateFaulted) {
            const uint64_t lastTick = primarySlot->lastFaultTick.load(std::memory_order_relaxed);
            const uint64_t nowTick = GetTickCount64();
            if (IsRealFaultTick(lastTick) && nowTick >= lastTick &&
                (nowTick - lastTick) < kReArmCooldownMs) {
                releaseLocks();
                return false;
            }
            carryFaults = (IsRealFaultTick(lastTick) && nowTick >= lastTick &&
                           (nowTick - lastTick) <= kFaultWindowMs)
                ? RoFaults(curMeta)
                : 0u;
        }
    } else if (curState == kRoStateArmed) {
        // PFN changed while slot was armed: disarm old protection before re-arming.
        DisarmSinglePageLocked(table, primaryPage, true);
        if (peerPage != 0ull) {
            DisarmSinglePageLocked(table, peerPage, true);
        }
    }

    // Bound total 64 KiB PAGE_READONLY VAD splits so VirtualProtect granularity stays capped.
    if (armedCount_.load(std::memory_order_relaxed) >= kMaxArmedRoPages) {
        releaseLocks();
        return false;
    }

    DWORD primaryOrigProt = 0u;
    if (!IsPageExactlyReadWrite64K(primaryPage, &primaryOrigProt)) {
        releaseLocks();
        return false;
    }

    uint64_t activePeer = 0ull;
    Slot* peerSlot = nullptr;
    DWORD peerOrigProt = 0u;
    if (peerPage != 0ull) {
        if (Slot* existingPeerSlot = FindSlotLockFree(table, peerPage)) {
            if (RoState(existingPeerSlot->meta.load(std::memory_order_acquire)) == kRoStateArmed) {
                DisarmSinglePageLocked(table, peerPage, true);
            }
        }
        if (IsPageExactlyReadWrite64K(peerPage, &peerOrigProt)) {
            peerSlot = findOrClaimSlot(peerPage, primarySlot);
            if (!peerSlot) {
                // Peer alias is CPU-writable but we cannot guard it: fail-safe by skipping arm.
                releaseLocks();
                return false;
            }
            const uint64_t peerMeta = peerSlot->meta.load(std::memory_order_acquire);
            if (RoState(peerMeta) == kRoStateBackedOff && RoPfn(peerMeta) == maskedPfn) {
                const uint64_t peerLast = peerSlot->lastFaultTick.load(std::memory_order_relaxed);
                const uint64_t nowTick = GetTickCount64();
                if (IsRealFaultTick(peerLast) && nowTick >= peerLast &&
                    (nowTick - peerLast) < kBackedOffReArmCooldownMs) {
                    releaseLocks();
                    return false;
                }
            }
            if (RoState(peerMeta) == kRoStateArmed) {
                DisarmSinglePageLocked(table, peerPage, true);
            }
            activePeer = peerPage;
        }
    }

    const uint64_t rawEpoch =
        (nextEpoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull) & kRoEpochMask;
    const uint64_t armedEpoch = (rawEpoch != 0ull) ? rawEpoch : 1ull;
    const uint64_t armedMeta = PackRoMeta(kRoStateArmed, carryFaults, maskedPfn, armedEpoch);

    // Publish Armed slot metadata BEFORE calling VirtualProtect so any immediate
    // concurrent write fault on another core is caught by VehHandler.
    primarySlot->peerPageAddr.store(activePeer, std::memory_order_relaxed);
    primarySlot->xmemProofEpoch.store(0ull, std::memory_order_relaxed);
    primarySlot->xmemProofDigest.store(0ull, std::memory_order_relaxed);
    primarySlot->xmemVerifiedGen.store(0ull, std::memory_order_relaxed);
    // Pre-allocate radix leaves outside VEH so write faults stamp strictly wait-free.
    UmaPageEpochRadix::SharedInstance().EnsureRangeAllocated(primaryPage, kPageBytes);
    if (activePeer != 0ull) {
        UmaPageEpochRadix::SharedInstance().EnsureRangeAllocated(activePeer, kPageBytes);
    }

    primarySlot->pageAddr.store(primaryPage, std::memory_order_release);
    primarySlot->meta.store(armedMeta, std::memory_order_release);
    armedCount_.fetch_add(1ull, std::memory_order_relaxed);

    if (peerSlot && activePeer != 0ull) {
        peerSlot->peerPageAddr.store(primaryPage, std::memory_order_relaxed);
        peerSlot->xmemProofEpoch.store(0ull, std::memory_order_relaxed);
        peerSlot->xmemProofDigest.store(0ull, std::memory_order_relaxed);
        peerSlot->xmemVerifiedGen.store(0ull, std::memory_order_relaxed);
        peerSlot->pageAddr.store(activePeer, std::memory_order_release);
        peerSlot->meta.store(armedMeta, std::memory_order_release);
        armedCount_.fetch_add(1ull, std::memory_order_relaxed);
    }

    bool primaryProtApplied = false;
    bool peerProtApplied = false;
    {
        ScopedInFlightDisarm inFlightGuard;
        const DWORD armPrimaryProt = PAGE_READONLY | (primaryOrigProt & PAGE_WRITECOMBINE);
        DWORD oldPrimaryProt = 0u;
        const BOOL protPrimaryOk = VirtualProtect(
            reinterpret_cast<void*>(static_cast<uintptr_t>(primaryPage)),
            kPageBytes,
            armPrimaryProt,
            &oldPrimaryProt);
        if (protPrimaryOk) {
            primaryProtApplied = true;
        }
        if (!protPrimaryOk ||
            (oldPrimaryProt & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
            (oldPrimaryProt & 0xFFu) != PAGE_READWRITE) {
            if (protPrimaryOk && (oldPrimaryProt & 0xFFu) != PAGE_READONLY) {
                DWORD dummy = 0u;
                (void)VirtualProtect(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(primaryPage)),
                    kPageBytes,
                    oldPrimaryProt,
                    &dummy);
            }
            DisarmAndForceRestoreLocked(table, primaryPage, true, primaryProtApplied);
            if (activePeer != 0ull) {
                DisarmAndForceRestoreLocked(table, activePeer, true, false);
            }
            releaseLocks();
            return false;
        }

        if (activePeer != 0ull) {
            // Only protect peer if neither primary nor peer has already faulted.
            if (primarySlot->meta.load(std::memory_order_acquire) != armedMeta ||
                peerSlot->meta.load(std::memory_order_acquire) != armedMeta) {
                DisarmAndForceRestoreLocked(table, primaryPage, false, primaryProtApplied);
                DisarmAndForceRestoreLocked(table, activePeer, false, false);
                releaseLocks();
                return false;
            }
            const DWORD armPeerProt = PAGE_READONLY | (peerOrigProt & PAGE_WRITECOMBINE);
            DWORD oldPeerProt = 0u;
            const BOOL protPeerOk = VirtualProtect(
                reinterpret_cast<void*>(static_cast<uintptr_t>(activePeer)),
                kPageBytes,
                armPeerProt,
                &oldPeerProt);
            if (protPeerOk) {
                peerProtApplied = true;
            }
            if (!protPeerOk ||
                (oldPeerProt & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
                (oldPeerProt & 0xFFu) != PAGE_READWRITE) {
                if (protPeerOk && (oldPeerProt & 0xFFu) != PAGE_READONLY) {
                    DWORD dummy = 0u;
                    (void)VirtualProtect(
                        reinterpret_cast<void*>(static_cast<uintptr_t>(activePeer)),
                        kPageBytes,
                        oldPeerProt,
                        &dummy);
                }
                DisarmAndForceRestoreLocked(table, primaryPage, true, primaryProtApplied);
                DisarmAndForceRestoreLocked(table, activePeer, true, peerProtApplied);
                releaseLocks();
                return false;
            }
        }

        const bool primaryClean = (primarySlot->meta.load(std::memory_order_acquire) == armedMeta);
        const bool peerClean =
            (peerSlot == nullptr) || (peerSlot->meta.load(std::memory_order_acquire) == armedMeta);
        if (!primaryClean || !peerClean) {
            DisarmAndForceRestoreLocked(table, primaryPage, false, primaryProtApplied);
            if (activePeer != 0ull) {
                DisarmAndForceRestoreLocked(table, activePeer, false, peerProtApplied);
            }
            releaseLocks();
            return false;
        }
    }

    outArmedEpoch = armedEpoch;
    releaseLocks();
    return true;
}

bool ScarlettReadOnlyPageGuard::IsPageStillClean(
    uint64_t primaryPage,
    uint32_t expectedPfnSlot,
    uint64_t expectedEpoch) const noexcept {
    if (primaryPage < 0x10000ull || expectedEpoch == 0ull) {
        return false;
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return false;
    }
    Slot* slot = FindSlotLockFree(table, primaryPage);
    if (!slot) {
        return false;
    }
    const uint64_t meta = slot->meta.load(std::memory_order_acquire);
    return RoState(meta) == kRoStateArmed &&
           RoPfn(meta) == (expectedPfnSlot & static_cast<uint32_t>(kRoPfnMask)) &&
           RoEpoch(meta) == (expectedEpoch & kRoEpochMask);
}

uint64_t ScarlettReadOnlyPageGuard::QueryPrivateWritableAllocationBase(
    uint64_t primaryPage) noexcept {
    if (primaryPage < 0x10000ull || (primaryPage & (kPageBytes - 1u)) != 0ull) {
        return 0ull;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(primaryPage)),
                     &mbi, sizeof(mbi)) == 0u) {
        return 0ull;
    }
    if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
        (mbi.Protect & 0xFFu) != PAGE_READWRITE) {
        return 0ull;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t addr = static_cast<uintptr_t>(primaryPage);
    if (addr < base || mbi.RegionSize < kPageBytes ||
        (addr - base) > (mbi.RegionSize - kPageBytes)) {
        return 0ull;
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.AllocationBase));
}

uint64_t ScarlettReadOnlyPageGuard::QueryPrivateGuardableAllocationBase(
    uint64_t primaryPage) noexcept {
    if (primaryPage < 0x10000ull || (primaryPage & (kPageBytes - 1u)) != 0ull) {
        return 0ull;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(primaryPage)),
                     &mbi, sizeof(mbi)) == 0u) {
        return 0ull;
    }
    if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) != 0u) {
        return 0ull;
    }
    const DWORD baseProt = mbi.Protect & 0xFFu;
    if (baseProt == PAGE_READONLY) {
        if (!SharedInstance().QueryPageState(primaryPage).armed) {
            return 0ull;
        }
    } else if (baseProt != PAGE_READWRITE) {
        return 0ull;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t addr = static_cast<uintptr_t>(primaryPage);
    if (addr < base || mbi.RegionSize < kPageBytes ||
        (addr - base) > (mbi.RegionSize - kPageBytes)) {
        return 0ull;
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.AllocationBase));
}

bool ScarlettReadOnlyPageGuard::IsPrivatePageStillClean(
    uint64_t primaryPage,
    uint64_t expectedAllocationBase,
    uint64_t expectedEpoch) const noexcept {
    if (primaryPage < 0x10000ull || expectedAllocationBase == 0ull || expectedEpoch == 0ull) {
        return false;
    }
    if (!IsPageStillClean(primaryPage, kUnknownPfnSlot, expectedEpoch)) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(primaryPage)),
                     &mbi, sizeof(mbi)) == 0u) {
        return false;
    }
    if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE ||
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.AllocationBase)) != expectedAllocationBase ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
        (mbi.Protect & 0xFFu) != PAGE_READONLY) {
        return false;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t addr = static_cast<uintptr_t>(primaryPage);
    if (addr < base || mbi.RegionSize < kPageBytes ||
        (addr - base) > (mbi.RegionSize - kPageBytes)) {
        return false;
    }
    // Re-check lock-free epoch after VirtualQuery to close any concurrent VEH race.
    return IsPageStillClean(primaryPage, kUnknownPfnSlot, expectedEpoch);
}

uint64_t ScarlettReadOnlyPageGuard::ComputeAliasSetHash(
    const uint64_t* aliasPages, uint32_t aliasCount) noexcept {
    if (!aliasPages || aliasCount == 0u || aliasCount > kMaxXmemAliases) {
        return 0ull;
    }
    uint64_t sorted[kMaxXmemAliases]{};
    for (uint32_t i = 0u; i < aliasCount; ++i) {
        sorted[i] = aliasPages[i];
    }
    if (aliasCount > 1u) {
        std::sort(sorted, sorted + aliasCount);
    }
    uint64_t h = 0xCBF29CE484222325ull ^ static_cast<uint64_t>(aliasCount);
    h *= 0x100000001B3ull;
    for (uint32_t i = 0u; i < aliasCount; ++i) {
        h ^= sorted[i];
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    return (h != 0ull) ? h : 1ull;
}

ScarlettReadOnlyPageGuard::XmemRoDiagStats
ScarlettReadOnlyPageGuard::SnapshotXmemRoDiagStats() const noexcept {
    XmemRoDiagStats s{};
    s.okAlias1 = xmemDiag_.okAlias1.load(std::memory_order_relaxed);
    s.okAlias2 = xmemDiag_.okAlias2.load(std::memory_order_relaxed);
    s.okAlias3Plus = xmemDiag_.okAlias3Plus.load(std::memory_order_relaxed);
    s.failNoApi = xmemDiag_.failNoApi.load(std::memory_order_relaxed);
    s.failNoMap = xmemDiag_.failNoMap.load(std::memory_order_relaxed);
    s.failViewSz = xmemDiag_.failViewSz.load(std::memory_order_relaxed);
    s.failDefer = xmemDiag_.failDefer.load(std::memory_order_relaxed);
    s.failUncomm = xmemDiag_.failUncomm.load(std::memory_order_relaxed);
    s.failChunk = xmemDiag_.failChunk.load(std::memory_order_relaxed);
    s.failInvAlias = xmemDiag_.failInvAlias.load(std::memory_order_relaxed);
    s.failOverAlias = xmemDiag_.failOverAlias.load(std::memory_order_relaxed);
    s.failMaxArmed = xmemDiag_.failMaxArmed.load(std::memory_order_relaxed);
    s.failSlotFull = xmemDiag_.failSlotFull.load(std::memory_order_relaxed);
    s.failCooldown = xmemDiag_.failCooldown.load(std::memory_order_relaxed);
    s.failNotRw = xmemDiag_.failNotRw.load(std::memory_order_relaxed);
    s.failVprot = xmemDiag_.failVprot.load(std::memory_order_relaxed);
    s.failFaultedMid = xmemDiag_.failFaultedMid.load(std::memory_order_relaxed);
    s.failPostGen = xmemDiag_.failPostGen.load(std::memory_order_relaxed);
    return s;
}

void ScarlettReadOnlyPageGuard::ResetXmemRoDiagStats() noexcept {
    xmemDiag_.okAlias1.store(0ull, std::memory_order_relaxed);
    xmemDiag_.okAlias2.store(0ull, std::memory_order_relaxed);
    xmemDiag_.okAlias3Plus.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failNoApi.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failNoMap.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failViewSz.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failDefer.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failUncomm.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failChunk.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failInvAlias.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failOverAlias.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failMaxArmed.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failSlotFull.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failCooldown.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failNotRw.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failVprot.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failFaultedMid.store(0ull, std::memory_order_relaxed);
    xmemDiag_.failPostGen.store(0ull, std::memory_order_relaxed);
}

bool ScarlettReadOnlyPageGuard::TryArmPagesRing(
    const uint64_t* pages,
    size_t pageCount,
    uint32_t pfnSlot,
    uint64_t& outArmedEpoch,
    RingArmFail* outFail) noexcept {
    outArmedEpoch = 0ull;
    const auto fail = [&](RingArmFail reason) noexcept -> bool {
        if (outFail) {
            *outFail = reason;
        }
        return false;
    };
    if (outFail) {
        *outFail = RingArmFail::None;
    }
    if (!IsEnabled() || !pages || pageCount == 0u || pageCount > kMaxXmemAliases) {
        return fail(RingArmFail::InvalidArgs);
    }
    const uint32_t maskedPfn = pfnSlot & static_cast<uint32_t>(kRoPfnMask);
    if (maskedPfn == kUnknownPfnSlot) {
        return fail(RingArmFail::InvalidArgs);
    }
    for (size_t i = 0u; i < pageCount; ++i) {
        if (pages[i] < 0x10000ull || (pages[i] & (kPageBytes - 1u)) != 0ull) {
            return fail(RingArmFail::InvalidArgs);
        }
        for (size_t j = 0u; j < i; ++j) {
            if (pages[j] == pages[i]) {
                return fail(RingArmFail::InvalidArgs);
            }
        }
    }
    if (!EnsureInitialized()) {
        return fail(RingArmFail::SlotFull);
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return fail(RingArmFail::SlotFull);
    }

    size_t lockIndices[kMaxXmemAliases]{};
    size_t lockCount = 0u;
    for (size_t i = 0u; i < pageCount; ++i) {
        const size_t idx = ArmLockIndexForPage(pages[i]);
        bool dup = false;
        for (size_t k = 0u; k < lockCount; ++k) {
            if (lockIndices[k] == idx) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            lockIndices[lockCount++] = idx;
        }
    }
    if (lockCount > 1u) {
        std::sort(lockIndices, lockIndices + lockCount);
    }
    const auto holdsLockForPage = [&](uint64_t pageAddr) noexcept -> bool {
        const size_t idx = ArmLockIndexForPage(pageAddr);
        for (size_t k = 0u; k < lockCount; ++k) {
            if (lockIndices[k] == idx) {
                return true;
            }
        }
        return false;
    };

    for (int attempt = 0; attempt < 2; ++attempt) {
        for (size_t k = 0u; k < lockCount; ++k) {
            AcquireSRWLockExclusive(&armLocks_[lockIndices[k]]);
        }
        auto releaseLocks = [&]() noexcept {
            for (size_t k = lockCount; k != 0u; --k) {
                ReleaseSRWLockExclusive(&armLocks_[lockIndices[k - 1u]]);
            }
        };

        const uint64_t armNowTick = GetTickCount64();
        auto findOrClaimSlot = [&](uint64_t pageAddr, Slot* const* claimed, size_t claimedCount) noexcept -> Slot* {
            const size_t setIdx = SetIndexForPage(pageAddr);
            if (!EnsureSetCommitted(table, setIdx)) {
                return nullptr;
            }
            const size_t base = setIdx * kWays;
            Slot* reusable = nullptr;
            for (size_t w = 0u; w < kWays; ++w) {
                Slot& s = table[base + w];
                bool excluded = false;
                for (size_t c = 0u; c < claimedCount; ++c) {
                    if (claimed[c] == &s) {
                        excluded = true;
                        break;
                    }
                }
                if (excluded) {
                    continue;
                }
                const uint64_t existing = s.pageAddr.load(std::memory_order_acquire);
                if (existing == pageAddr) {
                    return &s;
                }
                if (!reusable) {
                    const uint64_t st = RoState(s.meta.load(std::memory_order_acquire));
                    if (existing == 0ull || st == kRoStateEmpty) {
                        reusable = &s;
                    } else if (st == kRoStateFaulted &&
                               g_roVehDisarmInFlight.load(std::memory_order_acquire) == 0u) {
                        const uint64_t rawFt = RawTickValue(s.lastFaultTick.load(std::memory_order_relaxed));
                        if (rawFt != 0ull && armNowTick >= rawFt &&
                            (armNowTick - rawFt) >= kSlotRecycleMinAgeMs) {
                            reusable = &s;
                        }
                    }
                }
            }
            if (reusable) {
                reusable->meta.store(kRoStateEmpty, std::memory_order_release);
                reusable->peerPageAddr.store(0ull, std::memory_order_relaxed);
                reusable->lastFaultTick.store(0ull, std::memory_order_relaxed);
                reusable->xmemProofEpoch.store(0ull, std::memory_order_relaxed);
                reusable->xmemProofDigest.store(0ull, std::memory_order_relaxed);
                reusable->xmemVerifiedGen.store(0ull, std::memory_order_relaxed);
                reusable->lastVehFaultEpoch.store(0ull, std::memory_order_relaxed);
                reusable->pageAddr.store(pageAddr, std::memory_order_release);
            }
            return reusable;
        };

        Slot* claimedSlots[kMaxXmemAliases]{};
        bool claimOk = true;
        for (size_t i = 0u; i < pageCount; ++i) {
            claimedSlots[i] = findOrClaimSlot(pages[i], claimedSlots, i);
            if (!claimedSlots[i]) {
                claimOk = false;
                break;
            }
        }
        if (!claimOk) {
            releaseLocks();
            return fail(RingArmFail::SlotFull);
        }

        uint64_t curMetas[kMaxXmemAliases]{};
        for (size_t i = 0u; i < pageCount; ++i) {
            curMetas[i] = claimedSlots[i]->meta.load(std::memory_order_acquire);
        }

        // Fast path: all pages are already cleanly armed together at the exact
        // same PFN slot and epoch and form a closed ring of the exact requested set.
        if (RoState(curMetas[0]) == kRoStateArmed && RoPfn(curMetas[0]) == maskedPfn) {
            const uint64_t ep0 = RoEpoch(curMetas[0]);
            bool allSameArmed = (ep0 != 0ull);
            for (size_t i = 1u; i < pageCount && allSameArmed; ++i) {
                if (RoState(curMetas[i]) != kRoStateArmed ||
                    RoPfn(curMetas[i]) != maskedPfn ||
                    RoEpoch(curMetas[i]) != ep0) {
                    allSameArmed = false;
                }
            }
            if (allSameArmed) {
                bool ringExact = false;
                if (pageCount == 1u) {
                    ringExact = (claimedSlots[0]->peerPageAddr.load(std::memory_order_acquire) == 0ull);
                } else {
                    bool visited[kMaxXmemAliases]{};
                    uint64_t cur = pages[0];
                    size_t visitedCount = 0u;
                    ringExact = true;
                    for (size_t step = 0u; step < pageCount; ++step) {
                        size_t matchIdx = pageCount;
                        for (size_t i = 0u; i < pageCount; ++i) {
                            if (pages[i] == cur) {
                                matchIdx = i;
                                break;
                            }
                        }
                        if (matchIdx == pageCount || visited[matchIdx]) {
                            ringExact = false;
                            break;
                        }
                        visited[matchIdx] = true;
                        ++visitedCount;
                        cur = claimedSlots[matchIdx]->peerPageAddr.load(std::memory_order_acquire);
                    }
                    if (ringExact && (visitedCount != pageCount || cur != pages[0])) {
                        ringExact = false;
                    }
                }
                if (ringExact) {
                    outArmedEpoch = ep0;
                    releaseLocks();
                    return true;
                }
            }
        }

        // Check fault/backoff cooldown across all aliases before touching protections.
        uint32_t carryFaults = 0u;
        for (size_t i = 0u; i < pageCount; ++i) {
            const uint64_t st = RoState(curMetas[i]);
            if (st == kRoStateEmpty || RoPfn(curMetas[i]) != maskedPfn) {
                continue;
            }
            if (st == kRoStateBackedOff) {
                const uint64_t lastTick = claimedSlots[i]->lastFaultTick.load(std::memory_order_relaxed);
                if (IsRealFaultTick(lastTick) && armNowTick >= lastTick &&
                    (armNowTick - lastTick) < kBackedOffReArmCooldownMs) {
                    releaseLocks();
                    return fail(RingArmFail::Cooldown);
                }
            } else if (st == kRoStateFaulted) {
                const uint64_t lastTick = claimedSlots[i]->lastFaultTick.load(std::memory_order_relaxed);
                if (IsRealFaultTick(lastTick) && armNowTick >= lastTick &&
                    (armNowTick - lastTick) < kReArmCooldownMs) {
                    releaseLocks();
                    return fail(RingArmFail::Cooldown);
                }
                if (IsRealFaultTick(lastTick) && armNowTick >= lastTick &&
                    (armNowTick - lastTick) <= kFaultWindowMs) {
                    const uint32_t f = RoFaults(curMetas[i]);
                    if (f > carryFaults) {
                        carryFaults = f;
                    }
                }
            }
        }

        // If any alias is already armed in a stale or partial ring (e.g. recycled from
        // streaming Pool A/B or an earlier alias set), disarm its full old ring first so
        // IsPageExactlyReadWrite64K observes PAGE_READWRITE instead of stale PAGE_READONLY.
        uint64_t staleDisarmPages[kMaxXmemAliases * 2u]{};
        size_t staleDisarmCount = 0u;
        bool needUnlockedRingDisarm = false;
        const auto addStalePage = [&](uint64_t p) noexcept {
            if (p < 0x10000ull) {
                return;
            }
            for (size_t j = 0u; j < staleDisarmCount; ++j) {
                if (staleDisarmPages[j] == p) {
                    return;
                }
            }
            if (staleDisarmCount < (kMaxXmemAliases * 2u)) {
                staleDisarmPages[staleDisarmCount++] = p;
            } else {
                needUnlockedRingDisarm = true;
            }
            if (!holdsLockForPage(p)) {
                needUnlockedRingDisarm = true;
            }
        };
        for (size_t i = 0u; i < pageCount; ++i) {
            if (RoState(curMetas[i]) != kRoStateArmed) {
                continue;
            }
            addStalePage(pages[i]);
            uint64_t cur = claimedSlots[i]->peerPageAddr.load(std::memory_order_acquire);
            for (size_t hop = 0u; hop < kMaxXmemAliases && cur >= 0x10000ull && cur != pages[i]; ++hop) {
                addStalePage(cur);
                Slot* pSlot = FindSlotLockFree(table, cur);
                if (!pSlot) {
                    break;
                }
                cur = pSlot->peerPageAddr.load(std::memory_order_acquire);
            }
        }
        if (staleDisarmCount > 0u) {
            if (needUnlockedRingDisarm) {
                releaseLocks();
                for (size_t i = 0u; i < pageCount; ++i) {
                    DisarmRingUnlocked(table, pages[i]);
                }
                continue;
            }
            for (size_t j = 0u; j < staleDisarmCount; ++j) {
                DisarmSinglePageLocked(table, staleDisarmPages[j], true);
            }
        }

        if (armedCount_.load(std::memory_order_relaxed) + pageCount > kMaxArmedRoPages) {
            releaseLocks();
            return fail(RingArmFail::MaxArmed);
        }

        DWORD origProts[kMaxXmemAliases]{};
        for (size_t i = 0u; i < pageCount; ++i) {
            if (!IsPageExactlyReadWrite64K(pages[i], &origProts[i])) {
                releaseLocks();
                return fail(RingArmFail::NotRw);
            }
        }

        const uint64_t rawEpoch =
            (nextEpoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull) & kRoEpochMask;
        const uint64_t armedEpoch = (rawEpoch != 0ull) ? rawEpoch : 1ull;
        const uint64_t armedMeta = PackRoMeta(kRoStateArmed, carryFaults, maskedPfn, armedEpoch);

        // Pre-allocate radix leaves outside VEH so write faults stamp strictly wait-free.
        for (size_t i = 0u; i < pageCount; ++i) {
            UmaPageEpochRadix::SharedInstance().EnsureRangeAllocated(pages[i], kPageBytes);
        }

        // Publish circular ring metadata on ALL aliases BEFORE any VirtualProtect.
        for (size_t i = 0u; i < pageCount; ++i) {
            const uint64_t nextPeer = (pageCount == 1u) ? 0ull : pages[(i + 1u) % pageCount];
            claimedSlots[i]->peerPageAddr.store(nextPeer, std::memory_order_relaxed);
            claimedSlots[i]->xmemProofEpoch.store(0ull, std::memory_order_relaxed);
            claimedSlots[i]->xmemProofDigest.store(0ull, std::memory_order_relaxed);
            claimedSlots[i]->xmemVerifiedGen.store(0ull, std::memory_order_relaxed);
            claimedSlots[i]->pageAddr.store(pages[i], std::memory_order_release);
            claimedSlots[i]->meta.store(armedMeta, std::memory_order_release);
        }
        armedCount_.fetch_add(pageCount, std::memory_order_relaxed);

        bool protApplied[kMaxXmemAliases]{};
        {
            ScopedInFlightDisarm inFlightGuard;
            for (size_t i = 0u; i < pageCount; ++i) {
                if (claimedSlots[0]->meta.load(std::memory_order_acquire) != armedMeta ||
                    claimedSlots[i]->meta.load(std::memory_order_acquire) != armedMeta) {
                    for (size_t j = 0u; j < pageCount; ++j) {
                        DisarmAndForceRestoreLocked(table, pages[j], false, protApplied[j]);
                    }
                    releaseLocks();
                    return fail(RingArmFail::FaultedMid);
                }
                const DWORD armProt = PAGE_READONLY | (origProts[i] & PAGE_WRITECOMBINE);
                DWORD oldProt = 0u;
                const BOOL protOk = VirtualProtect(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(pages[i])),
                    kPageBytes,
                    armProt,
                    &oldProt);
                if (protOk) {
                    protApplied[i] = true;
                }
                if (!protOk ||
                    (oldProt & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
                    (oldProt & 0xFFu) != PAGE_READWRITE) {
                    if (protOk && (oldProt & 0xFFu) != PAGE_READONLY) {
                        DWORD dummy = 0u;
                        (void)VirtualProtect(
                            reinterpret_cast<void*>(static_cast<uintptr_t>(pages[i])),
                            kPageBytes,
                            oldProt,
                            &dummy);
                    }
                    for (size_t j = 0u; j < pageCount; ++j) {
                        DisarmAndForceRestoreLocked(table, pages[j], true, protApplied[j]);
                    }
                    releaseLocks();
                    return fail(RingArmFail::VprotFail);
                }
            }

            bool allClean = true;
            for (size_t i = 0u; i < pageCount; ++i) {
                if (claimedSlots[i]->meta.load(std::memory_order_acquire) != armedMeta) {
                    allClean = false;
                    break;
                }
            }
            if (!allClean) {
                for (size_t j = 0u; j < pageCount; ++j) {
                    DisarmAndForceRestoreLocked(table, pages[j], false, protApplied[j]);
                }
                releaseLocks();
                return fail(RingArmFail::FaultedMid);
            }
        }

        outArmedEpoch = armedEpoch;
        releaseLocks();
        return true;
    }

    return fail(RingArmFail::FaultedMid);
}

bool ScarlettReadOnlyPageGuard::QueryXmemMappedPageGuardProof(
    uint64_t candidatePage64k,
    XmemMappedPageGuardProof& outProof,
    uint32_t* outFailReason) noexcept {
    outProof = {};
    if (outFailReason) {
        *outFailReason = 0u;
    }
    if (candidatePage64k < 0x10000ull || (candidatePage64k & (kPageBytes - 1u)) != 0ull) {
        if (outFailReason) {
            *outFailReason = 1u;
        }
        return false;
    }
    const auto api = ResolveXmemPageGuardBridge();
    if ((!api.queryPageGuardInfoEx && !api.queryPageGuardInfo) || !api.mappingGen) {
        if (outFailReason) {
            *outFailReason = 100u; // bridge unavailable
        }
        return false;
    }

    UINT64 physId = 0ull;
    UINT64 aliases[kMaxXmemAliases]{};
    UINT32 aliasCount = 0u;
    UINT64 secEpoch = 0ull;
    UINT64 mapGen = 0ull;
    UINT32 xmemReason = 0u;
    BOOL ok = FALSE;
    if (api.queryPageGuardInfoEx) {
        ok = api.queryPageGuardInfoEx(
            candidatePage64k, &physId, aliases, kMaxXmemAliases,
            &aliasCount, &secEpoch, &mapGen, &xmemReason);
    } else {
        UINT64 peerVa = 0ull;
        ok = api.queryPageGuardInfo(
            candidatePage64k, &physId, &peerVa, &aliasCount, &secEpoch, &mapGen);
        if (ok) {
            aliases[0] = candidatePage64k;
            if (aliasCount == 2u) {
                aliases[1] = peerVa;
            }
        }
    }
    if (!ok || physId == 0ull || aliasCount == 0u || secEpoch == 0ull || mapGen == 0ull) {
        if (outFailReason) {
            *outFailReason = (xmemReason != 0u) ? xmemReason : 2u;
        }
        return false;
    }

    outProof.primaryPage = candidatePage64k;
    const uint32_t storedAliases = (std::min)(aliasCount, kMaxXmemAliases);
    for (uint32_t i = 0u; i < storedAliases; ++i) {
        outProof.aliasPages[i] = aliases[i];
    }
    outProof.peerPage = (aliasCount == 2u) ? aliases[1] : 0ull;
    outProof.aliasSetHash = (aliasCount <= kMaxXmemAliases)
        ? ComputeAliasSetHash(outProof.aliasPages, aliasCount)
        : 0ull;
    outProof.physicalId = physId;
    outProof.sectionMapEpoch = secEpoch;
    outProof.observedGlobalMapGen = mapGen;
    outProof.pfnSlot = EncodeXmemPfnSlot(physId);
    outProof.writableAliasCount = aliasCount;
    return true;
}

bool ScarlettReadOnlyPageGuard::TryArmXmemMappedPage(
    uint64_t candidatePage64k,
    XmemMappedPageGuardProof& outProof,
    uint64_t& outArmedEpoch,
    XmemArmStatus* outStatus) noexcept {
    outProof = {};
    outArmedEpoch = 0ull;
    const auto setStatus = [&](XmemArmStatus st) noexcept {
        if (outStatus) {
            *outStatus = st;
        }
    };
    setStatus(XmemArmStatus::Failed);
    if (!IsEnabled()) {
        return false;
    }
    XmemMappedPageGuardProof proof{};
    uint32_t queryFailReason = 0u;
    if (!QueryXmemMappedPageGuardProof(candidatePage64k, proof, &queryFailReason)) {
        switch (queryFailReason) {
        case 100u:
            xmemDiag_.failNoApi.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case 2u:
            xmemDiag_.failNoMap.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case 1u:
        case 3u:
            xmemDiag_.failViewSz.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case 4u:
            xmemDiag_.failDefer.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case 5u:
            xmemDiag_.failUncomm.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case 6u:
            xmemDiag_.failChunk.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case 7u:
        case 9u:
        default:
            xmemDiag_.failInvAlias.fetch_add(1ull, std::memory_order_relaxed);
            break;
        }
        setStatus(XmemArmStatus::NotXmemMapped);
        return false;
    }
    if (proof.writableAliasCount == 0u || proof.pfnSlot == kUnknownPfnSlot) {
        xmemDiag_.failInvAlias.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    if (proof.writableAliasCount > kMaxXmemAliases || proof.aliasSetHash == 0ull) {
        xmemDiag_.failOverAlias.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const auto api = ResolveXmemPageGuardBridge();
    if (!api.queryPageGuardInfoEx && proof.writableAliasCount > 2u) {
        xmemDiag_.failOverAlias.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    for (uint32_t i = 0u; i < proof.writableAliasCount; ++i) {
        if (proof.aliasPages[i] < 0x10000ull ||
            (proof.aliasPages[i] & (kPageBytes - 1u)) != 0ull) {
            xmemDiag_.failInvAlias.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
    }

    uint64_t armedEpoch = 0ull;
    RingArmFail armFail = RingArmFail::None;
    if (!TryArmPagesRing(proof.aliasPages, proof.writableAliasCount, proof.pfnSlot, armedEpoch, &armFail)) {
        switch (armFail) {
        case RingArmFail::MaxArmed:
            xmemDiag_.failMaxArmed.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case RingArmFail::SlotFull:
            xmemDiag_.failSlotFull.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case RingArmFail::Cooldown:
            xmemDiag_.failCooldown.fetch_add(1ull, std::memory_order_relaxed);
            setStatus(XmemArmStatus::CooldownOrBackedOff);
            break;
        case RingArmFail::NotRw:
            xmemDiag_.failNotRw.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case RingArmFail::VprotFail:
            xmemDiag_.failVprot.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case RingArmFail::FaultedMid:
            xmemDiag_.failFaultedMid.fetch_add(1ull, std::memory_order_relaxed);
            break;
        default:
            xmemDiag_.failInvAlias.fetch_add(1ull, std::memory_order_relaxed);
            break;
        }
        return false;
    }

    const auto disarmAllAliases = [&]() noexcept {
        for (uint32_t i = 0u; i < proof.writableAliasCount; ++i) {
            DisarmRange(proof.aliasPages[i], kPageBytes);
        }
    };

    for (uint32_t i = 0u; i < proof.writableAliasCount; ++i) {
        if (!IsPageStillClean(proof.aliasPages[i], proof.pfnSlot, armedEpoch)) {
            disarmAllAliases();
            xmemDiag_.failFaultedMid.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
    }

    // Close any concurrent XMem mapping race during VirtualProtect.
    const uint64_t postGen = api.mappingGen ? static_cast<uint64_t>(api.mappingGen()) : 0ull;
    if (postGen == 0ull) {
        disarmAllAliases();
        xmemDiag_.failPostGen.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    if (postGen != proof.observedGlobalMapGen) {
        XmemMappedPageGuardProof postProof{};
        if (!QueryXmemMappedPageGuardProof(proof.primaryPage, postProof) ||
            postProof.physicalId != proof.physicalId ||
            postProof.sectionMapEpoch != proof.sectionMapEpoch ||
            postProof.writableAliasCount != proof.writableAliasCount ||
            postProof.aliasSetHash != proof.aliasSetHash) {
            disarmAllAliases();
            xmemDiag_.failPostGen.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        proof.observedGlobalMapGen = postProof.observedGlobalMapGen;
    }
    for (uint32_t i = 0u; i < proof.writableAliasCount; ++i) {
        if (!IsPageStillClean(proof.aliasPages[i], proof.pfnSlot, armedEpoch)) {
            disarmAllAliases();
            xmemDiag_.failFaultedMid.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
    }

    const uint64_t proofDigest = MixXmemProofDigest(
        proof.physicalId, proof.sectionMapEpoch, proof.writableAliasCount, proof.aliasSetHash);
    PublishXmemVerifiedProof(
        proof.primaryPage, proof.pfnSlot, armedEpoch, proofDigest, proof.observedGlobalMapGen);

    if (proof.writableAliasCount == 1u) {
        xmemDiag_.okAlias1.fetch_add(1ull, std::memory_order_relaxed);
    } else if (proof.writableAliasCount == 2u) {
        xmemDiag_.okAlias2.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        xmemDiag_.okAlias3Plus.fetch_add(1ull, std::memory_order_relaxed);
    }
    outProof = proof;
    outArmedEpoch = armedEpoch;
    setStatus(XmemArmStatus::Armed);
    return true;
}

size_t ScarlettReadOnlyPageGuard::TryArmContiguousSingleAliasCore(
    uint64_t startPage64k,
    size_t runPages,
    const uint32_t* pfnSlots,
    DWORD expectedMemoryType,
    DWORD expectedOrigProt,
    uint64_t expectedAllocBase,
    uint64_t& outArmedEpoch,
    uint8_t* outPageStillArmed) noexcept {
    outArmedEpoch = 0ull;
    if (!IsEnabled() || runPages < 2u || runPages > kMaxBatchArmPages ||
        startPage64k < 0x10000ull || (startPage64k & (kPageBytes - 1u)) != 0ull ||
        !pfnSlots || !outPageStillArmed ||
        !EnsureInitialized()) {
        return 0u;
    }
    const uint64_t maxSpanBytes = static_cast<uint64_t>(runPages) * kPageBytes;
    if (maxSpanBytes > (std::numeric_limits<uint64_t>::max)() - startPage64k) {
        return 0u;
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return 0u;
    }

    // Acquire all distinct stripe locks touched by [startPage64k, startPage64k + runPages*64K)
    // in strictly ascending stripe order [0..63] to match TryArmPage/TryArmPagesRing/DisarmAll.
    uint64_t lockMask = 0ull;
    for (size_t k = 0u; k < runPages; ++k) {
        const size_t stripeIdx = ArmLockIndexForPage(startPage64k + static_cast<uint64_t>(k) * kPageBytes);
        lockMask |= (uint64_t{1ull} << stripeIdx);
    }
    uint8_t lockedStripes[kArmLockStripes]{};
    size_t lockedCount = 0u;
    {
        uint64_t bits = lockMask;
        while (bits != 0ull) {
            const unsigned bitIdx = static_cast<unsigned>(std::countr_zero(bits));
            bits &= (bits - 1ull);
            AcquireSRWLockExclusive(&armLocks_[bitIdx]);
            lockedStripes[lockedCount++] = static_cast<uint8_t>(bitIdx);
        }
    }
    const auto releaseBatchLocks = [&]() noexcept {
        for (size_t idx = lockedCount; idx != 0u; --idx) {
            ReleaseSRWLockExclusive(&armLocks_[lockedStripes[idx - 1u]]);
        }
    };

    // Re-verify under armLocks_ that the contiguous region is STILL a single committed
    // PAGE_READWRITE VAD of the expected type/protection/allocation base.
    MEMORY_BASIC_INFORMATION lockedMbi{};
    if (VirtualQuery(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(startPage64k)),
            &lockedMbi, sizeof(lockedMbi)) != sizeof(lockedMbi) ||
        lockedMbi.State != MEM_COMMIT ||
        lockedMbi.Type != expectedMemoryType ||
        (lockedMbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
        (lockedMbi.Protect & 0xFFu) != PAGE_READWRITE ||
        (lockedMbi.Protect & PAGE_WRITECOMBINE) != (expectedOrigProt & PAGE_WRITECOMBINE) ||
        (expectedAllocBase != 0ull &&
         static_cast<uint64_t>(reinterpret_cast<uintptr_t>(lockedMbi.AllocationBase)) != expectedAllocBase)) {
        releaseBatchLocks();
        return 0u;
    }
    const uint64_t mbiBase = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(lockedMbi.BaseAddress));
    const uint64_t mbiSize = static_cast<uint64_t>(lockedMbi.RegionSize);
    if (startPage64k < mbiBase || mbiSize <= (startPage64k - mbiBase)) {
        releaseBatchLocks();
        return 0u;
    }
    const uint64_t availBytes = mbiSize - (startPage64k - mbiBase);
    size_t effPages = (std::min)(runPages, static_cast<size_t>(availBytes >> 16u));
    const uint64_t curArmed = armedCount_.load(std::memory_order_relaxed);
    if (curArmed >= kMaxArmedRoPages) {
        releaseBatchLocks();
        return 0u;
    }
    effPages = (std::min)(effPages, static_cast<size_t>(kMaxArmedRoPages - curArmed));
    if (effPages < 2u) {
        releaseBatchLocks();
        return 0u;
    }

    const uint64_t armNowTick = GetTickCount64();
    Slot* claimedSlots[kMaxBatchArmPages]{};
    uint32_t carryFaults[kMaxBatchArmPages]{};
    uint32_t maskedPfns[kMaxBatchArmPages]{};
    uint64_t expectedMetas[kMaxBatchArmPages]{};
    size_t claimedCount = 0u;

    for (size_t k = 0u; k < effPages; ++k) {
        const uint64_t pageAddr = startPage64k + static_cast<uint64_t>(k) * kPageBytes;
        const size_t setIdx = SetIndexForPage(pageAddr);
        if (!EnsureSetCommitted(table, setIdx)) {
            break;
        }
        const size_t base = setIdx * kWays;
        Slot* found = nullptr;
        Slot* reusable = nullptr;
        for (size_t w = 0u; w < kWays; ++w) {
            Slot& s = table[base + w];
            bool usedInBatch = false;
            for (size_t prev = 0u; prev < claimedCount; ++prev) {
                if (claimedSlots[prev] == &s) {
                    usedInBatch = true;
                    break;
                }
            }
            if (usedInBatch) {
                continue;
            }
            const uint64_t existing = s.pageAddr.load(std::memory_order_acquire);
            if (existing == pageAddr) {
                found = &s;
                break;
            }
            if (!reusable) {
                const uint64_t st = RoState(s.meta.load(std::memory_order_acquire));
                if (existing == 0ull || st == kRoStateEmpty) {
                    reusable = &s;
                } else if (st == kRoStateFaulted &&
                           g_roVehDisarmInFlight.load(std::memory_order_acquire) == 0u) {
                    const uint64_t rawFt = RawTickValue(s.lastFaultTick.load(std::memory_order_relaxed));
                    if (rawFt != 0ull && armNowTick >= rawFt &&
                        (armNowTick - rawFt) >= kSlotRecycleMinAgeMs) {
                        reusable = &s;
                    }
                }
            }
        }
        Slot* slot = found ? found : reusable;
        if (!slot) {
            break;
        }
        const uint32_t maskedPfn = pfnSlots[k] & static_cast<uint32_t>(kRoPfnMask);
        uint32_t pageCarry = 0u;
        if (found) {
            const uint64_t curMeta = slot->meta.load(std::memory_order_acquire);
            const uint64_t curState = RoState(curMeta);
            if (curState == kRoStateArmed) {
                // Stop batch before an already-armed page so the single VirtualProtect
                // never touches already-RO pages.
                break;
            }
            if (curState != kRoStateEmpty && RoPfn(curMeta) == maskedPfn) {
                const uint64_t lastTick = slot->lastFaultTick.load(std::memory_order_relaxed);
                if (curState == kRoStateBackedOff) {
                    if (IsRealFaultTick(lastTick) && armNowTick >= lastTick &&
                        (armNowTick - lastTick) < kBackedOffReArmCooldownMs) {
                        break;
                    }
                    pageCarry = 0u;
                } else if (curState == kRoStateFaulted) {
                    if (IsRealFaultTick(lastTick) && armNowTick >= lastTick &&
                        (armNowTick - lastTick) < kReArmCooldownMs) {
                        break;
                    }
                    pageCarry = (IsRealFaultTick(lastTick) && armNowTick >= lastTick &&
                                 (armNowTick - lastTick) <= kFaultWindowMs)
                        ? RoFaults(curMeta)
                        : 0u;
                }
            }
        }
        claimedSlots[claimedCount] = slot;
        carryFaults[claimedCount] = pageCarry;
        maskedPfns[claimedCount] = maskedPfn;
        ++claimedCount;
    }

    if (claimedCount < 2u) {
        releaseBatchLocks();
        return 0u;
    }

    const uint64_t rawEpoch =
        (nextEpoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull) & kRoEpochMask;
    const uint64_t armedEpoch = (rawEpoch != 0ull) ? rawEpoch : 1ull;

    // Pre-allocate radix leaves for the entire run outside VEH.
    UmaPageEpochRadix::SharedInstance().EnsureRangeAllocated(
        startPage64k, static_cast<uint64_t>(claimedCount) * kPageBytes);

    // Publish Armed metadata on ALL slots in the run BEFORE calling VirtualProtect
    // so any immediate concurrent write fault on any page in the run is caught by VEH.
    for (size_t k = 0u; k < claimedCount; ++k) {
        const uint64_t pageAddr = startPage64k + static_cast<uint64_t>(k) * kPageBytes;
        Slot* slot = claimedSlots[k];
        if (slot->pageAddr.load(std::memory_order_acquire) != pageAddr) {
            slot->meta.store(kRoStateEmpty, std::memory_order_release);
            slot->lastFaultTick.store(0ull, std::memory_order_relaxed);
            slot->lastVehFaultEpoch.store(0ull, std::memory_order_relaxed);
        }
        slot->peerPageAddr.store(0ull, std::memory_order_relaxed);
        slot->xmemProofEpoch.store(0ull, std::memory_order_relaxed);
        slot->xmemProofDigest.store(0ull, std::memory_order_relaxed);
        slot->xmemVerifiedGen.store(0ull, std::memory_order_relaxed);
        const uint64_t armedMeta = PackRoMeta(kRoStateArmed, carryFaults[k], maskedPfns[k], armedEpoch);
        expectedMetas[k] = armedMeta;
        slot->pageAddr.store(pageAddr, std::memory_order_release);
        slot->meta.store(armedMeta, std::memory_order_release);
    }
    armedCount_.fetch_add(static_cast<uint64_t>(claimedCount), std::memory_order_relaxed);

    const DWORD armProt = PAGE_READONLY | (expectedOrigProt & PAGE_WRITECOMBINE);
    const SIZE_T batchBytes = static_cast<SIZE_T>(claimedCount) * kPageBytes;
    bool batchProtOk = false;
    {
        ScopedInFlightDisarm inFlightGuard;
        DWORD oldProt = 0u;
        const BOOL vprotRes = VirtualProtect(
            reinterpret_cast<void*>(static_cast<uintptr_t>(startPage64k)),
            batchBytes,
            armProt,
            &oldProt);
        batchProtOk = (vprotRes != FALSE) &&
                      ((oldProt & (PAGE_GUARD | PAGE_NOCACHE)) == 0u) &&
                      ((oldProt & 0xFFu) == PAGE_READWRITE);
        if (!batchProtOk) {
            if (vprotRes != FALSE && (oldProt & 0xFFu) != PAGE_READONLY) {
                DWORD dummy = 0u;
                (void)VirtualProtect(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(startPage64k)),
                    batchBytes,
                    oldProt,
                    &dummy);
            }
            for (size_t k = 0u; k < claimedCount; ++k) {
                DisarmAndForceRestoreLocked(
                    table, startPage64k + static_cast<uint64_t>(k) * kPageBytes, true, vprotRes != FALSE);
            }
            releaseBatchLocks();
            return 0u;
        }
    }

    for (size_t k = 0u; k < claimedCount; ++k) {
        outPageStillArmed[k] =
            (claimedSlots[k]->meta.load(std::memory_order_acquire) == expectedMetas[k]) ? 1u : 0u;
    }
    releaseBatchLocks();
    outArmedEpoch = armedEpoch;
    return claimedCount;
}

size_t ScarlettReadOnlyPageGuard::TryArmContiguousXmemSingleAliasRun(
    uint64_t startPage64k,
    size_t maxPages,
    std::span<XmemMappedPageGuardProof> outProofs,
    uint64_t& outArmedEpoch,
    bool* outSawPrivateMemory,
    size_t* outSkipUnarmablePages) noexcept {
    outArmedEpoch = 0ull;
    if (outSawPrivateMemory) {
        *outSawPrivateMemory = false;
    }
    if (outSkipUnarmablePages) {
        *outSkipUnarmablePages = 0u;
    }
    const size_t limit = (std::min)(maxPages, (std::min)(outProofs.size(), kMaxBatchArmPages));
    if (!IsEnabled() || limit < 2u ||
        startPage64k < 0x10000ull || (startPage64k & (kPageBytes - 1u)) != 0ull) {
        return 0u;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(startPage64k)),
            &mbi, sizeof(mbi)) != sizeof(mbi)) {
        if (outSkipUnarmablePages) {
            *outSkipUnarmablePages = 1u;
        }
        return 0u;
    }
    const uint64_t mbiBase = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
    const uint64_t mbiSize = static_cast<uint64_t>(mbi.RegionSize);
    const size_t mbiPages = (startPage64k >= mbiBase && mbiSize > (startPage64k - mbiBase))
        ? (std::max<size_t>)(1u, (std::min)(limit, static_cast<size_t>((mbiSize - (startPage64k - mbiBase)) >> 16u)))
        : 1u;
    if (mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
        (mbi.Protect & 0xFFu) != PAGE_READWRITE) {
        if (outSkipUnarmablePages) {
            const DWORD baseProt = mbi.Protect & 0xFFu;
            const bool alreadyArmedByUs =
                (mbi.State == MEM_COMMIT && baseProt == PAGE_READONLY &&
                 QueryPageState(startPage64k).armed);
            if (!alreadyArmedByUs) {
                *outSkipUnarmablePages = mbiPages;
            }
        }
        return 0u;
    }
    if (mbi.Type == MEM_PRIVATE) {
        if (outSawPrivateMemory) {
            *outSawPrivateMemory = true;
        }
        return 0u;
    }
    if (mbi.Type != MEM_MAPPED) {
        if (outSkipUnarmablePages) {
            *outSkipUnarmablePages = mbiPages;
        }
        return 0u;
    }
    if (startPage64k < mbiBase || mbiSize <= (startPage64k - mbiBase)) {
        return 0u;
    }
    const size_t availPages = (std::min)(
        limit, static_cast<size_t>((mbiSize - (startPage64k - mbiBase)) >> 16u));
    if (availPages < 2u) {
        return 0u;
    }

    uint32_t pfnSlots[kMaxBatchArmPages]{};
    size_t candidatePages = 0u;
    const auto api = ResolveXmemPageGuardBridge();
    if (api.queryPageGuardInfoBatch) {
        size_t readyPages = 0u;
        for (size_t k = 0u; k < availPages; ++k) {
            const uint64_t page = startPage64k + static_cast<uint64_t>(k) * kPageBytes;
            const auto st = QueryPageState(page);
            if (st.armed || st.faultCooldownActive || (st.backedOff && !st.backoffCooldownElapsed)) {
                break;
            }
            ++readyPages;
        }
        if (readyPages < 2u) {
            return 0u;
        }
        XMemCompatPageGuardBatchEntryAbi batchEntries[kMaxBatchArmPages]{};
        UINT32 batchCount = 0u;
        UINT64 batchMapGen = 0ull;
        if (api.queryPageGuardInfoBatch(
                startPage64k, static_cast<UINT32>(readyPages),
                batchEntries, &batchCount, &batchMapGen) &&
            batchMapGen != 0ull && batchCount >= 1u) {
            const size_t usable = (std::min)(readyPages, static_cast<size_t>(batchCount));
            if (batchEntries[0].writableAliasCount > 2u) {
                if (outSkipUnarmablePages) {
                    size_t skip = 1u;
                    while (skip < usable && batchEntries[skip].writableAliasCount > 2u) {
                        ++skip;
                    }
                    *outSkipUnarmablePages = skip;
                }
                return 0u;
            }
            if (usable >= 2u) {
                for (size_t k = 0u; k < usable; ++k) {
                    const auto& be = batchEntries[k];
                    if (be.writableAliasCount != 1u || be.physicalId == 0ull || be.sectionMapEpoch == 0ull) {
                        break;
                    }
                    const uint64_t page = startPage64k + static_cast<uint64_t>(k) * kPageBytes;
                    const uint32_t pfnSlot = EncodeXmemPfnSlot(be.physicalId);
                    if (pfnSlot == kUnknownPfnSlot) {
                        break;
                    }
                    XmemMappedPageGuardProof proof{};
                    proof.primaryPage = page;
                    proof.aliasPages[0] = page;
                    proof.peerPage = 0ull;
                    proof.aliasSetHash = ComputeAliasSetHash(&page, 1u);
                    if (proof.aliasSetHash == 0ull) {
                        break;
                    }
                    proof.physicalId = be.physicalId;
                    proof.sectionMapEpoch = be.sectionMapEpoch;
                    proof.observedGlobalMapGen = batchMapGen;
                    proof.pfnSlot = pfnSlot;
                    proof.writableAliasCount = 1u;
                    outProofs[k] = proof;
                    pfnSlots[k] = pfnSlot;
                    ++candidatePages;
                }
            }
        } else if (outSkipUnarmablePages && batchCount == 0u &&
                   (batchEntries[0].failReason == 2u || batchEntries[0].failReason == 4u ||
                    batchEntries[0].failReason == 5u || batchEntries[0].failReason == 6u ||
                    batchEntries[0].failReason == 7u)) {
            *outSkipUnarmablePages = 1u;
        }
    } else {
        for (size_t k = 0u; k < availPages; ++k) {
            const uint64_t page = startPage64k + static_cast<uint64_t>(k) * kPageBytes;
            const auto st = QueryPageState(page);
            if (st.armed || st.faultCooldownActive || (st.backedOff && !st.backoffCooldownElapsed)) {
                break;
            }
            XmemMappedPageGuardProof proof{};
            if (!QueryXmemMappedPageGuardProof(page, proof) ||
                proof.writableAliasCount != 1u ||
                proof.aliasPages[0] != page ||
                proof.pfnSlot == kUnknownPfnSlot ||
                proof.aliasSetHash == 0ull) {
                break;
            }
            outProofs[k] = proof;
            pfnSlots[k] = proof.pfnSlot;
            ++candidatePages;
        }
    }
    if (candidatePages < 2u) {
        return 0u;
    }

    uint8_t stillArmed[kMaxBatchArmPages]{};
    uint64_t armedEpoch = 0ull;
    const size_t armedCount = TryArmContiguousSingleAliasCore(
        startPage64k, candidatePages, pfnSlots, MEM_MAPPED, mbi.Protect, 0ull, armedEpoch, stillArmed);
    if (armedCount == 0u) {
        return 0u;
    }

    const uint64_t postGen = api.mappingGen ? static_cast<uint64_t>(api.mappingGen()) : 0ull;
    if (postGen == 0ull) {
        DisarmRange(startPage64k, static_cast<uint64_t>(armedCount) * kPageBytes);
        xmemDiag_.failPostGen.fetch_add(static_cast<uint64_t>(armedCount), std::memory_order_relaxed);
        return 0u;
    }

    bool anyNeedPostCheck = false;
    for (size_t k = 0u; k < armedCount; ++k) {
        if (stillArmed[k] != 0u && postGen != outProofs[k].observedGlobalMapGen) {
            anyNeedPostCheck = true;
            break;
        }
    }
    XMemCompatPageGuardBatchEntryAbi postEntries[kMaxBatchArmPages]{};
    UINT32 postBatchCount = 0u;
    UINT64 postBatchGen = 0ull;
    const bool havePostBatch = anyNeedPostCheck && api.queryPageGuardInfoBatch &&
        api.queryPageGuardInfoBatch(
            startPage64k, static_cast<UINT32>(armedCount),
            postEntries, &postBatchCount, &postBatchGen) &&
        postBatchGen != 0ull;

    uint64_t verifiedPages = 0ull;
    for (size_t k = 0u; k < armedCount; ++k) {
        auto& proof = outProofs[k];
        const uint64_t page = startPage64k + static_cast<uint64_t>(k) * kPageBytes;
        if (stillArmed[k] == 0u || !IsPageStillClean(page, proof.pfnSlot, armedEpoch)) {
            proof.primaryPage = 0ull;
            xmemDiag_.failFaultedMid.fetch_add(1ull, std::memory_order_relaxed);
            continue;
        }
        if (postGen != proof.observedGlobalMapGen) {
            bool postMatched = false;
            if (havePostBatch && k < static_cast<size_t>(postBatchCount)) {
                const auto& pe = postEntries[k];
                if (pe.writableAliasCount == 1u &&
                    pe.physicalId == proof.physicalId &&
                    pe.sectionMapEpoch == proof.sectionMapEpoch) {
                    proof.observedGlobalMapGen = postBatchGen;
                    postMatched = true;
                }
            } else {
                XmemMappedPageGuardProof postProof{};
                if (QueryXmemMappedPageGuardProof(page, postProof) &&
                    postProof.physicalId == proof.physicalId &&
                    postProof.sectionMapEpoch == proof.sectionMapEpoch &&
                    postProof.writableAliasCount == proof.writableAliasCount &&
                    postProof.aliasSetHash == proof.aliasSetHash) {
                    proof.observedGlobalMapGen = postProof.observedGlobalMapGen;
                    postMatched = true;
                }
            }
            if (!postMatched) {
                DisarmRange(page, kPageBytes);
                proof.primaryPage = 0ull;
                xmemDiag_.failPostGen.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
        }
        if (!IsPageStillClean(page, proof.pfnSlot, armedEpoch)) {
            DisarmRange(page, kPageBytes);
            proof.primaryPage = 0ull;
            xmemDiag_.failFaultedMid.fetch_add(1ull, std::memory_order_relaxed);
            continue;
        }
        const uint64_t proofDigest = MixXmemProofDigest(
            proof.physicalId, proof.sectionMapEpoch, proof.writableAliasCount, proof.aliasSetHash);
        PublishXmemVerifiedProof(
            proof.primaryPage, proof.pfnSlot, armedEpoch, proofDigest, proof.observedGlobalMapGen);
        ++verifiedPages;
    }
    if (verifiedPages != 0ull) {
        xmemDiag_.okAlias1.fetch_add(verifiedPages, std::memory_order_relaxed);
    }
    outArmedEpoch = armedEpoch;
    return armedCount;
}

size_t ScarlettReadOnlyPageGuard::TryArmContiguousPrivateRun(
    uint64_t startPage64k,
    size_t maxPages,
    uint64_t& outAllocationBase,
    uint64_t& outArmedEpoch) noexcept {
    outAllocationBase = 0ull;
    outArmedEpoch = 0ull;
    const size_t limit = (std::min)(maxPages, kMaxBatchArmPages);
    if (!IsEnabled() || limit < 2u ||
        startPage64k < 0x10000ull || (startPage64k & (kPageBytes - 1u)) != 0ull) {
        return 0u;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(startPage64k)),
            &mbi, sizeof(mbi)) != sizeof(mbi) ||
        mbi.State != MEM_COMMIT ||
        mbi.Type != MEM_PRIVATE ||
        mbi.AllocationBase == nullptr ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE)) != 0u ||
        (mbi.Protect & 0xFFu) != PAGE_READWRITE) {
        return 0u;
    }
    const uint64_t mbiBase = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
    const uint64_t mbiSize = static_cast<uint64_t>(mbi.RegionSize);
    if (startPage64k < mbiBase || mbiSize <= (startPage64k - mbiBase)) {
        return 0u;
    }
    const size_t availPages = (std::min)(
        limit, static_cast<size_t>((mbiSize - (startPage64k - mbiBase)) >> 16u));
    if (availPages < 2u) {
        return 0u;
    }

    uint32_t pfnSlots[kMaxBatchArmPages]{};
    size_t candidatePages = 0u;
    for (size_t k = 0u; k < availPages; ++k) {
        const uint64_t page = startPage64k + static_cast<uint64_t>(k) * kPageBytes;
        const auto st = QueryPageState(page);
        if (st.armed || st.faultCooldownActive || (st.backedOff && !st.backoffCooldownElapsed)) {
            break;
        }
        pfnSlots[k] = kUnknownPfnSlot;
        ++candidatePages;
    }
    if (candidatePages < 2u) {
        return 0u;
    }

    const uint64_t allocBase = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.AllocationBase));
    uint8_t stillArmed[kMaxBatchArmPages]{};
    uint64_t armedEpoch = 0ull;
    const size_t armedCount = TryArmContiguousSingleAliasCore(
        startPage64k, candidatePages, pfnSlots, MEM_PRIVATE, mbi.Protect, allocBase, armedEpoch, stillArmed);
    if (armedCount == 0u) {
        return 0u;
    }
    outAllocationBase = allocBase;
    outArmedEpoch = armedEpoch;
    return armedCount;
}

bool ScarlettReadOnlyPageGuard::TryVerifyXmemMappedPageLockFree(
    uint64_t primaryPage,
    uint32_t expectedPfnSlot,
    uint64_t expectedEpoch,
    uint64_t expectedPhysicalId,
    uint64_t expectedSectionMapEpoch,
    uint32_t expectedAliasCount,
    uint64_t expectedAliasSetHash,
    uint64_t curGen,
    uint64_t& outVerifiedGen) const noexcept {
    outVerifiedGen = 0ull;
    if (curGen == 0ull || primaryPage < 0x10000ull || expectedEpoch == 0ull ||
        expectedPhysicalId == 0ull || expectedSectionMapEpoch == 0ull ||
        expectedPfnSlot == kUnknownPfnSlot ||
        expectedAliasCount == 0u || expectedAliasCount > kMaxXmemAliases ||
        expectedAliasSetHash == 0ull) {
        return false;
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return false;
    }
    Slot* slot = FindSlotLockFree(table, primaryPage);
    if (!slot) {
        return false;
    }
    const uint32_t maskedPfn = expectedPfnSlot & static_cast<uint32_t>(kRoPfnMask);
    const uint64_t meta1 = slot->meta.load(std::memory_order_acquire);
    if (RoState(meta1) != kRoStateArmed ||
        RoPfn(meta1) != maskedPfn ||
        RoEpoch(meta1) != expectedEpoch) {
        return false;
    }
    const uint64_t slotGen = slot->xmemVerifiedGen.load(std::memory_order_acquire);
    if (slotGen < curGen ||
        slot->xmemProofEpoch.load(std::memory_order_acquire) != expectedEpoch) {
        return false;
    }
    const uint64_t expectedDigest = MixXmemProofDigest(
        expectedPhysicalId, expectedSectionMapEpoch, expectedAliasCount, expectedAliasSetHash);
    if (slot->xmemProofDigest.load(std::memory_order_relaxed) != expectedDigest ||
        slot->meta.load(std::memory_order_acquire) != meta1) {
        return false;
    }
    outVerifiedGen = slotGen;
    return true;
}

void ScarlettReadOnlyPageGuard::PublishXmemVerifiedProof(
    uint64_t primaryPage,
    uint32_t expectedPfnSlot,
    uint64_t expectedEpoch,
    uint64_t proofDigest,
    uint64_t verifiedGen) const noexcept {
    if (primaryPage < 0x10000ull || expectedEpoch == 0ull || proofDigest == 0ull || verifiedGen == 0ull) {
        return;
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return;
    }
    const uint32_t maskedPfn = expectedPfnSlot & static_cast<uint32_t>(kRoPfnMask);
    if (Slot* fastSlot = FindSlotLockFree(table, primaryPage)) {
        const uint64_t curMeta = fastSlot->meta.load(std::memory_order_acquire);
        if (RoState(curMeta) == kRoStateArmed &&
            RoPfn(curMeta) == maskedPfn &&
            RoEpoch(curMeta) == expectedEpoch &&
            fastSlot->xmemProofEpoch.load(std::memory_order_acquire) == expectedEpoch &&
            fastSlot->xmemProofDigest.load(std::memory_order_relaxed) == proofDigest &&
            fastSlot->xmemVerifiedGen.load(std::memory_order_acquire) >= verifiedGen) {
            return;
        }
    }
    const size_t lockIdx = ArmLockIndexForPage(primaryPage);
    AcquireSRWLockExclusive(&armLocks_[lockIdx]);
    if (Slot* slot = FindSlotLockFree(table, primaryPage)) {
        const uint64_t curMeta = slot->meta.load(std::memory_order_acquire);
        if (slot->pageAddr.load(std::memory_order_acquire) == primaryPage &&
            RoState(curMeta) == kRoStateArmed &&
            RoPfn(curMeta) == maskedPfn &&
            RoEpoch(curMeta) == expectedEpoch) {
            if (slot->xmemProofEpoch.load(std::memory_order_relaxed) != expectedEpoch) {
                slot->xmemVerifiedGen.store(0ull, std::memory_order_relaxed);
                slot->xmemProofDigest.store(proofDigest, std::memory_order_relaxed);
                slot->xmemProofEpoch.store(expectedEpoch, std::memory_order_release);
            }
            if (slot->xmemProofDigest.load(std::memory_order_relaxed) == proofDigest) {
                const uint64_t prevGen = slot->xmemVerifiedGen.load(std::memory_order_relaxed);
                if (verifiedGen > prevGen) {
                    slot->xmemVerifiedGen.store(verifiedGen, std::memory_order_release);
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&armLocks_[lockIdx]);
}

bool ScarlettReadOnlyPageGuard::IsXmemMappedPageStillClean(
    uint64_t primaryPage,
    uint32_t expectedPfnSlot,
    uint64_t expectedEpoch,
    uint64_t expectedPhysicalId,
    uint64_t expectedSectionMapEpoch,
    uint32_t expectedAliasCount,
    uint64_t expectedAliasSetHash,
    uint64_t& inOutObservedGlobalMapGen) const noexcept {
    if (primaryPage < 0x10000ull ||
        expectedEpoch == 0ull ||
        expectedPhysicalId == 0ull ||
        expectedSectionMapEpoch == 0ull ||
        expectedPfnSlot == kUnknownPfnSlot ||
        expectedAliasCount == 0u ||
        expectedAliasCount > kMaxXmemAliases ||
        expectedAliasSetHash == 0ull) {
        return false;
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return false;
    }
    Slot* slot = FindSlotLockFree(table, primaryPage);
    if (!slot) {
        return false;
    }
    const uint32_t maskedPfn = expectedPfnSlot & static_cast<uint32_t>(kRoPfnMask);
    const uint64_t meta1 = slot->meta.load(std::memory_order_acquire);
    if (RoState(meta1) != kRoStateArmed ||
        RoPfn(meta1) != maskedPfn ||
        RoEpoch(meta1) != expectedEpoch) {
        return false;
    }
    const auto api = ResolveXmemPageGuardBridge();
    if (!api.mappingGen) {
        return false;
    }
    const uint64_t curGen = static_cast<uint64_t>(api.mappingGen());
    if (curGen == 0ull) {
        return false;
    }
    if (curGen == inOutObservedGlobalMapGen) {
        return true;
    }
    const uint64_t expectedDigest = MixXmemProofDigest(
        expectedPhysicalId, expectedSectionMapEpoch, expectedAliasCount, expectedAliasSetHash);
    // Lock-free cross-buffer/cross-thread proof reuse: if another caller already
    // verified this exact (page, armedEpoch, proofDigest) at >= curGen, reuse it.
    const uint64_t slotGen = slot->xmemVerifiedGen.load(std::memory_order_acquire);
    if (slotGen >= curGen &&
        slot->xmemProofEpoch.load(std::memory_order_acquire) == expectedEpoch &&
        slot->xmemProofDigest.load(std::memory_order_relaxed) == expectedDigest &&
        slot->meta.load(std::memory_order_acquire) == meta1) {
        inOutObservedGlobalMapGen = slotGen;
        return true;
    }
    XmemMappedPageGuardProof curProof{};
    if (!QueryXmemMappedPageGuardProof(primaryPage, curProof)) {
        return false;
    }
    if (curProof.physicalId != expectedPhysicalId ||
        curProof.sectionMapEpoch != expectedSectionMapEpoch ||
        curProof.writableAliasCount != expectedAliasCount ||
        curProof.aliasSetHash != expectedAliasSetHash) {
        return false;
    }
    for (uint32_t i = 0u; i < expectedAliasCount; ++i) {
        if (!IsPageStillClean(curProof.aliasPages[i], expectedPfnSlot, expectedEpoch)) {
            return false;
        }
    }
    PublishXmemVerifiedProof(
        primaryPage, expectedPfnSlot, expectedEpoch, expectedDigest, curProof.observedGlobalMapGen);
    inOutObservedGlobalMapGen = curProof.observedGlobalMapGen;
    return true;
}

bool ScarlettReadOnlyPageGuard::IsXmemMappedPageStillClean(
    uint64_t primaryPage,
    uint32_t expectedPfnSlot,
    uint64_t expectedEpoch,
    uint64_t expectedPhysicalId,
    uint64_t expectedSectionMapEpoch,
    uint64_t expectedPeerPage,
    uint64_t& inOutObservedGlobalMapGen) const noexcept {
    if (expectedPeerPage != 0ull &&
        !IsPageStillClean(expectedPeerPage, expectedPfnSlot, expectedEpoch)) {
        return false;
    }
    uint64_t aliases[2]{primaryPage, expectedPeerPage};
    const uint32_t expectedAliasCount = (expectedPeerPage != 0ull) ? 2u : 1u;
    const uint64_t expectedHash = ComputeAliasSetHash(aliases, expectedAliasCount);
    return IsXmemMappedPageStillClean(
        primaryPage,
        expectedPfnSlot,
        expectedEpoch,
        expectedPhysicalId,
        expectedSectionMapEpoch,
        expectedAliasCount,
        expectedHash,
        inOutObservedGlobalMapGen);
}

size_t ScarlettReadOnlyPageGuard::VerifyContiguousXmemSingleAliasRunClean(
    std::span<const ContiguousXmemCheckBlock> blocks,
    uint64_t curXmemGen,
    std::span<uint8_t> outStillClean,
    std::span<uint64_t> outNewObservedGen) const noexcept {
    const size_t n = (std::min)(
        blocks.size(), (std::min)(outStillClean.size(), (std::min)(outNewObservedGen.size(), kMaxBatchArmPages)));
    if (n == 0u || curXmemGen == 0ull) {
        return 0u;
    }
    for (size_t k = 0u; k < n; ++k) {
        outStillClean[k] = 0u;
        outNewObservedGen[k] = blocks[k].observedGlobalMapGen;
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return n;
    }

    // Pass 1: Fast lock-free slot check (and already-published cross-buffer proof reuse).
    uint8_t needBatch[kMaxBatchArmPages]{};
    size_t firstNeedBatch = n;
    size_t lastNeedBatch = 0u;
    for (size_t k = 0u; k < n; ++k) {
        const auto& b = blocks[k];
        const uint32_t aliasCnt = (b.aliasCount != 0u) ? b.aliasCount : 1u;
        if (b.primaryPage < 0x10000ull || (b.primaryPage & (kPageBytes - 1u)) != 0ull ||
            b.roEpoch == 0ull || b.physicalId == 0ull || b.sectionMapEpoch == 0ull ||
            b.pfnSlot == kUnknownPfnSlot || b.aliasSetHash == 0ull ||
            (aliasCnt != 1u && aliasCnt != 2u) ||
            (aliasCnt == 2u && (b.peerPage < 0x10000ull || (b.peerPage & (kPageBytes - 1u)) != 0ull))) {
            continue;
        }
        Slot* slot = FindSlotLockFree(table, b.primaryPage);
        if (!slot) {
            continue;
        }
        const uint32_t maskedPfn = b.pfnSlot & static_cast<uint32_t>(kRoPfnMask);
        const uint64_t meta1 = slot->meta.load(std::memory_order_acquire);
        if (RoState(meta1) != kRoStateArmed ||
            RoPfn(meta1) != maskedPfn ||
            RoEpoch(meta1) != b.roEpoch) {
            continue;
        }
        if (aliasCnt == 2u && !IsPageStillClean(b.peerPage, b.pfnSlot, b.roEpoch)) {
            continue;
        }
        if (b.observedGlobalMapGen >= curXmemGen) {
            outStillClean[k] = 1u;
            outNewObservedGen[k] = b.observedGlobalMapGen;
            continue;
        }
        uint64_t verifiedGen = 0ull;
        if (TryVerifyXmemMappedPageLockFree(
                b.primaryPage, b.pfnSlot, b.roEpoch,
                b.physicalId, b.sectionMapEpoch, aliasCnt, b.aliasSetHash,
                curXmemGen, verifiedGen)) {
            outStillClean[k] = 1u;
            outNewObservedGen[k] = verifiedGen;
            continue;
        }
        needBatch[k] = 1u;
        if (firstNeedBatch == n) {
            firstNeedBatch = k;
        }
        lastNeedBatch = k;
    }
    if (firstNeedBatch == n) {
        return n;
    }

    const auto api = ResolveXmemPageGuardBridge();
    if (!api.queryPageGuardInfoBatchV2 && !api.queryPageGuardInfoBatch) {
        for (size_t k = firstNeedBatch; k <= lastNeedBatch; ++k) {
            if (needBatch[k] == 0u) {
                continue;
            }
            const auto& b = blocks[k];
            const uint32_t aliasCnt = (b.aliasCount != 0u) ? b.aliasCount : 1u;
            uint64_t obsGen = b.observedGlobalMapGen;
            if (IsXmemMappedPageStillClean(
                    b.primaryPage, b.pfnSlot, b.roEpoch,
                    b.physicalId, b.sectionMapEpoch, aliasCnt, b.aliasSetHash, obsGen)) {
                outStillClean[k] = 1u;
                outNewObservedGen[k] = obsGen;
            }
        }
        return n;
    }

    // Pass 2: Validate remaining contiguous runs via ONE single-lock XMem batch query per run,
    // publishing each verified page's proof so sibling buffers reuse it lock-free in Pass 1.
    size_t idx = firstNeedBatch;
    while (idx <= lastNeedBatch) {
        if (needBatch[idx] == 0u) {
            ++idx;
            continue;
        }
        const uint64_t runStart = blocks[idx].primaryPage;
        size_t runLen = 1u;
        while (idx + runLen <= lastNeedBatch &&
               needBatch[idx + runLen] != 0u &&
               blocks[idx + runLen].primaryPage == runStart + static_cast<uint64_t>(runLen) * kPageBytes) {
            ++runLen;
        }
        if (api.queryPageGuardInfoBatchV2) {
            XMemCompatPageGuardBatchEntryV2Abi batchEntries[kMaxBatchArmPages]{};
            UINT32 batchCount = 0u;
            UINT64 batchGen = 0ull;
            if (api.queryPageGuardInfoBatchV2(
                    runStart, static_cast<UINT32>(runLen),
                    batchEntries, &batchCount, &batchGen) &&
                batchGen != 0ull) {
                const size_t usable = (std::min)(runLen, static_cast<size_t>(batchCount));
                for (size_t j = 0u; j < usable; ++j) {
                    const size_t k = idx + j;
                    const auto& b = blocks[k];
                    const auto& be = batchEntries[j];
                    const uint32_t aliasCnt = (b.aliasCount != 0u) ? b.aliasCount : 1u;
                    bool matched = false;
                    if (be.writableAliasCount == aliasCnt &&
                        be.physicalId == b.physicalId &&
                        be.sectionMapEpoch == b.sectionMapEpoch &&
                        IsPageStillClean(b.primaryPage, b.pfnSlot, b.roEpoch)) {
                        if (aliasCnt == 1u) {
                            matched = (ComputeAliasSetHash(&b.primaryPage, 1u) == b.aliasSetHash);
                        } else if (aliasCnt == 2u && be.peerPageVa64k == b.peerPage &&
                                   IsPageStillClean(b.peerPage, b.pfnSlot, b.roEpoch)) {
                            const uint64_t aliases[2]{b.primaryPage, be.peerPageVa64k};
                            matched = (ComputeAliasSetHash(aliases, 2u) == b.aliasSetHash);
                        }
                    }
                    if (matched) {
                        const uint64_t digest = MixXmemProofDigest(
                            b.physicalId, b.sectionMapEpoch, aliasCnt, b.aliasSetHash);
                        PublishXmemVerifiedProof(b.primaryPage, b.pfnSlot, b.roEpoch, digest, batchGen);
                        outStillClean[k] = 1u;
                        outNewObservedGen[k] = batchGen;
                    }
                }
            }
        } else {
            XMemCompatPageGuardBatchEntryAbi batchEntries[kMaxBatchArmPages]{};
            UINT32 batchCount = 0u;
            UINT64 batchGen = 0ull;
            if (api.queryPageGuardInfoBatch(
                    runStart, static_cast<UINT32>(runLen),
                    batchEntries, &batchCount, &batchGen) &&
                batchGen != 0ull) {
                const size_t usable = (std::min)(runLen, static_cast<size_t>(batchCount));
                for (size_t j = 0u; j < usable; ++j) {
                    const size_t k = idx + j;
                    const auto& b = blocks[k];
                    const auto& be = batchEntries[j];
                    const uint32_t aliasCnt = (b.aliasCount != 0u) ? b.aliasCount : 1u;
                    if (aliasCnt == 1u &&
                        be.writableAliasCount == 1u &&
                        be.physicalId == b.physicalId &&
                        be.sectionMapEpoch == b.sectionMapEpoch &&
                        ComputeAliasSetHash(&b.primaryPage, 1u) == b.aliasSetHash &&
                        IsPageStillClean(b.primaryPage, b.pfnSlot, b.roEpoch)) {
                        const uint64_t digest = MixXmemProofDigest(
                            b.physicalId, b.sectionMapEpoch, 1u, b.aliasSetHash);
                        PublishXmemVerifiedProof(b.primaryPage, b.pfnSlot, b.roEpoch, digest, batchGen);
                        outStillClean[k] = 1u;
                        outNewObservedGen[k] = batchGen;
                    } else if (aliasCnt == 2u) {
                        uint64_t obsGen = b.observedGlobalMapGen;
                        if (IsXmemMappedPageStillClean(
                                b.primaryPage, b.pfnSlot, b.roEpoch,
                                b.physicalId, b.sectionMapEpoch, 2u, b.aliasSetHash, obsGen)) {
                            outStillClean[k] = 1u;
                            outNewObservedGen[k] = obsGen;
                        }
                    }
                }
            }
        }
        idx += runLen;
    }
    return n;
}

ScarlettReadOnlyPageGuard::PageGuardState ScarlettReadOnlyPageGuard::QueryPageState(
    uint64_t primaryPage) const noexcept {
    PageGuardState out{};
    if (primaryPage < 0x10000ull) {
        return out;
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return out;
    }
    Slot* slot = FindSlotLockFree(table, primaryPage);
    if (!slot) {
        return out;
    }
    const uint64_t meta = slot->meta.load(std::memory_order_acquire);
    const uint64_t state = RoState(meta);
    out.armed = (state == kRoStateArmed);
    out.faulted = (state == kRoStateFaulted);
    out.backedOff = (state == kRoStateBackedOff);
    if (out.faulted) {
        const uint64_t lastTick = slot->lastFaultTick.load(std::memory_order_relaxed);
        const uint64_t nowTick = GetTickCount64();
        out.faultCooldownActive =
            IsRealFaultTick(lastTick) && nowTick >= lastTick &&
            (nowTick - lastTick) < kReArmCooldownMs;
    }
    if (out.backedOff) {
        const uint64_t lastTick = slot->lastFaultTick.load(std::memory_order_relaxed);
        const uint64_t nowTick = GetTickCount64();
        out.backoffCooldownElapsed =
            !IsRealFaultTick(lastTick) ||
            (nowTick >= lastTick && (nowTick - lastTick) >= kBackedOffReArmCooldownMs);
    }
    out.faultCount = RoFaults(meta);
    out.pfnSlot = RoPfn(meta);
    out.epoch = RoEpoch(meta);
    out.lastVehFaultEpoch = slot->lastVehFaultEpoch.load(std::memory_order_acquire);
    return out;
}

void ScarlettReadOnlyPageGuard::DisarmSinglePageLocked(
    Slot* table, uint64_t pageAddr, bool bumpEpoch, bool applyCooldown) noexcept {
    if (!table || pageAddr < 0x10000ull) {
        return;
    }
    Slot* slot = FindSlotLockFree(table, pageAddr);
    if (!slot) {
        return;
    }
    uint64_t curMeta = slot->meta.load(std::memory_order_acquire);
    const uint64_t newEpoch = bumpEpoch
        ? ((nextEpoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull) & kRoEpochMask)
        : RoEpoch(curMeta);
    const uint64_t safeEpoch = (newEpoch != 0ull) ? newEpoch : 1ull;
    const uint64_t nowTick = GetTickCount64();
    const uint64_t safeTick = (nowTick != 0ull) ? (nowTick & ~kExplicitDisarmTickFlag) : 1ull;
    const uint64_t prevFaultTick = slot->lastFaultTick.load(std::memory_order_relaxed);
    const bool withinFaultWindow =
        IsRealFaultTick(prevFaultTick) && nowTick >= prevFaultTick &&
        (nowTick - prevFaultTick) <= kFaultWindowMs;
    while (RoState(curMeta) == kRoStateArmed) {
        uint64_t nextState = kRoStateFaulted;
        uint32_t nextFaults = RoFaults(curMeta);
        if (applyCooldown) {
            // Escalate repeated readback disarms on the same 64 KiB page within
            // kFaultWindowMs directly to kRoStateBackedOff on the 2nd+ hit (keeping
            // 1st hit at kRoStateFaulted / kReArmCooldownMs for 1-shot callers).
            const uint32_t baseFaults = withinFaultWindow ? RoFaults(curMeta) : 0u;
            nextFaults = (std::min)(255u, baseFaults + 1u);
            nextState = (nextFaults >= 2u) ? kRoStateBackedOff : kRoStateFaulted;
        }
        const uint64_t nextMeta = PackRoMeta(
            nextState, nextFaults, RoPfn(curMeta), safeEpoch);
        // Publish in-flight disarm BEFORE transitioning meta so any concurrent
        // writer faulting before VirtualProtect completes waits and sees RW.
        g_roVehDisarmInFlight.fetch_add(1u, std::memory_order_acq_rel);
        if (slot->meta.compare_exchange_weak(
                curMeta, nextMeta, std::memory_order_acq_rel, std::memory_order_acquire)) {
            DecrementSaturating(armedCount_);
            slot->xmemProofEpoch.store(0ull, std::memory_order_relaxed);
            slot->xmemVerifiedGen.store(0ull, std::memory_order_relaxed);
            if (applyCooldown) {
                // Real write-target cooldown prevents immediate RO re-arm ping-pong
                // on active GPU readback destination pages.
                slot->lastFaultTick.store(safeTick, std::memory_order_relaxed);
            } else {
                // Stamp explicit-disarm tick (bit 63 set) so findOrClaimSlot never
                // evicts this slot immediately while hardware AVs may still be in flight,
                // without imposing any kReArmCooldownMs delay on explicit re-arming.
                const uint64_t curTick = slot->lastFaultTick.load(std::memory_order_relaxed);
                if (!IsRealFaultTick(curTick) || nowTick < curTick ||
                    (nowTick - curTick) >= kBackedOffReArmCooldownMs) {
                    slot->lastFaultTick.store(safeTick | kExplicitDisarmTickFlag, std::memory_order_relaxed);
                }
            }
            if (bumpEpoch) {
                const uint64_t peerPage = slot->peerPageAddr.load(std::memory_order_acquire);
                RecordFaultLogEntry(pageAddr, (peerPage != pageAddr) ? peerPage : 0ull);
            }
            RestorePageReadWriteIfReadOnly(pageAddr);
            g_roVehDisarmInFlight.fetch_sub(1u, std::memory_order_release);
            return;
        }
        g_roVehDisarmInFlight.fetch_sub(1u, std::memory_order_release);
    }
}

void ScarlettReadOnlyPageGuard::DisarmAndForceRestoreLocked(
    Slot* table, uint64_t pageAddr, bool bumpEpoch, bool forceRestoreRw) noexcept {
    DisarmSinglePageLocked(table, pageAddr, bumpEpoch, false);
    if (forceRestoreRw && pageAddr >= 0x10000ull) {
        RestorePageReadWriteIfReadOnly(pageAddr);
    }
}

void ScarlettReadOnlyPageGuard::DisarmRingUnlocked(
    Slot* table, uint64_t startPage, bool applyCooldown) noexcept {
    if (!table || startPage < 0x10000ull) {
        return;
    }
    uint64_t visited[kMaxXmemAliases]{};
    size_t visitedCount = 0u;
    uint64_t cur = startPage;
    while (cur >= 0x10000ull && visitedCount < kMaxXmemAliases) {
        bool dup = false;
        for (size_t i = 0u; i < visitedCount; ++i) {
            if (visited[i] == cur) {
                dup = true;
                break;
            }
        }
        if (dup) {
            break;
        }
        visited[visitedCount++] = cur;
        Slot* slot = FindSlotLockFree(table, cur);
        if (!slot) {
            break;
        }
        const uint64_t nextPeer = slot->peerPageAddr.load(std::memory_order_acquire);
        const uint64_t curState = RoState(slot->meta.load(std::memory_order_acquire));
        if (curState == kRoStateArmed) {
            const size_t lockIdx = ArmLockIndexForPage(cur);
            AcquireSRWLockExclusive(&armLocks_[lockIdx]);
            DisarmSinglePageLocked(table, cur, true, applyCooldown);
            ReleaseSRWLockExclusive(&armLocks_[lockIdx]);
        } else if (applyCooldown && (curState == kRoStateBackedOff || curState == kRoStateFaulted)) {
            // Keep active readback destination pages cooled/backed off across consecutive
            // submits and slow frames with zero locks and zero VirtualProtect syscalls.
            const uint64_t nowTick = GetTickCount64();
            const uint64_t safeTick = (nowTick != 0ull) ? (nowTick & ~kExplicitDisarmTickFlag) : 1ull;
            slot->lastFaultTick.store(safeTick, std::memory_order_relaxed);
        }
        cur = nextPeer;
    }
}

void ScarlettReadOnlyPageGuard::DisarmRange(
    uint64_t titleOrCpuVa, uint64_t sizeBytes, bool applyCooldown) noexcept {
    if (titleOrCpuVa < 0x10000ull || sizeBytes == 0ull ||
        armedCount_.load(std::memory_order_acquire) == 0ull) {
        return;
    }
    Slot* table = slots_.load(std::memory_order_acquire);
    if (!table) {
        return;
    }
    const uint64_t end = (sizeBytes <= (std::numeric_limits<uint64_t>::max)() - titleOrCpuVa)
        ? (titleOrCpuVa + sizeBytes)
        : (std::numeric_limits<uint64_t>::max)();
    const uint64_t firstPage = titleOrCpuVa & ~static_cast<uint64_t>(kPageBytes - 1u);
    const uint64_t lastPage = (end - 1ull) & ~static_cast<uint64_t>(kPageBytes - 1u);

    for (uint64_t page = firstPage; ; ) {
        uint64_t poolAPage = 0ull;
        uint64_t poolBPage = 0ull;
        if (ResolveStreamingPoolPeerPages(page, poolAPage, poolBPage)) {
            DisarmRingUnlocked(table, poolAPage, applyCooldown);
            if (poolBPage != poolAPage) {
                DisarmRingUnlocked(table, poolBPage, applyCooldown);
            }
        } else {
            DisarmRingUnlocked(table, page, applyCooldown);
        }
        if (page >= lastPage || page > (std::numeric_limits<uint64_t>::max)() - kPageBytes) {
            break;
        }
        page += kPageBytes;
    }
}

void ScarlettReadOnlyPageGuard::DisarmAll() noexcept {
    // Rare overflow/reconnect path. Freeze arming in the same ascending lock
    // order as TryArmPage; the VEH can still resolve writes lock-free.
    for (auto& lock : armLocks_) {
        AcquireSRWLockExclusive(&lock);
    }
    if (Slot* table = slots_.load(std::memory_order_acquire)) {
        for (size_t wordIdx = 0u; wordIdx < kCommitWordCount; ++wordIdx) {
            uint64_t mask = committedPages_[wordIdx].load(std::memory_order_acquire);
            while (mask != 0ull) {
                const size_t bitIdx = static_cast<size_t>(std::countr_zero(mask));
                mask &= (mask - 1ull);
                const size_t pageIdx = (wordIdx << 6u) + bitIdx;
                const size_t slotBegin = pageIdx * kSlotsPerCommitPage;
                const size_t slotEnd = slotBegin + kSlotsPerCommitPage;
                for (size_t i = slotBegin; i < slotEnd; ++i) {
                    Slot& slot = table[i];
                    if (RoState(slot.meta.load(std::memory_order_acquire)) == kRoStateArmed) {
                        DisarmSinglePageLocked(table, slot.pageAddr.load(std::memory_order_acquire), true);
                    }
                }
            }
        }
    }
    // Also invalidate FaultLogRing range proofs that are not per-slot checks.
    RecordFaultLogPage(0ull);
    for (size_t i = kArmLockStripes; i != 0u; --i) {
        ReleaseSRWLockExclusive(&armLocks_[i - 1u]);
    }
}

uint64_t ScarlettReadOnlyPageGuard::FaultCount() const noexcept {
    return faultCount_.load(std::memory_order_acquire);
}

uint64_t ScarlettReadOnlyPageGuard::CurrentFaultLogSeq() const noexcept {
    return faultLogWriteCursor_.value.load(std::memory_order_acquire);
}

bool ScarlettReadOnlyPageGuard::HasFaultOverlapRangesSince(
    uint64_t sinceSeq,
    uint64_t firstPage64k,
    uint64_t lastPage64k,
    uint64_t altFirstPage64k,
    uint64_t altLastPage64k,
    uint64_t* outObservedSeq) const noexcept {
    if (outObservedSeq) {
        *outObservedSeq = sinceSeq;
    }
    const uint64_t cur = faultLogWriteCursor_.value.load(std::memory_order_acquire);
    if (cur <= sinceSeq) {
        if (outObservedSeq) {
            *outObservedSeq = sinceSeq;
        }
        return false;
    }
    if (firstPage64k > lastPage64k) {
        return true;
    }
    if ((cur - sinceSeq) > (kFaultLogSize - kFaultLogSafetyMargin)) {
        return true;
    }
    const bool hasAlt = (altFirstPage64k != 0ull && altFirstPage64k <= altLastPage64k);
    for (uint64_t t = sinceSeq + 1ull; t <= cur; ++t) {
        const uint64_t packed =
            faultLog_[static_cast<size_t>(t & (kFaultLogSize - 1u))].packed.load(
                std::memory_order_acquire);
        const uint64_t expectedTag = EncodeFaultLogTag(t);
        const uint64_t slotTag = packed >> kFaultLogPageBits;
        const uint64_t pageIdx = packed & kFaultLogPageMask;
        if (slotTag != expectedTag || pageIdx == 0ull) {
            return true;
        }
        const uint64_t p0 = pageIdx << 16u;
        if (p0 >= firstPage64k && p0 <= lastPage64k) {
            return true;
        }
        if (hasAlt && p0 >= altFirstPage64k && p0 <= altLastPage64k) {
            return true;
        }
    }
    const uint64_t afterCur = faultLogWriteCursor_.value.load(std::memory_order_acquire);
    if ((afterCur - sinceSeq) > (kFaultLogSize - kFaultLogSafetyMargin)) {
        return true;
    }
    if (outObservedSeq) {
        *outObservedSeq = cur;
    }
    return false;
}

uint64_t ScarlettReadOnlyPageGuard::FaultOverlapMaskSince(
    uint64_t sinceSeq,
    const FaultPageRange* ranges,
    size_t rangeCount,
    uint64_t* outObservedSeq) const noexcept {
    if (outObservedSeq) {
        *outObservedSeq = sinceSeq;
    }
    const size_t clampedCount = (rangeCount <= 64u) ? rangeCount : 64u;
    if (!ranges || clampedCount == 0u) {
        const uint64_t curEmpty = faultLogWriteCursor_.value.load(std::memory_order_acquire);
        if (outObservedSeq) {
            *outObservedSeq = (curEmpty >= sinceSeq) ? curEmpty : sinceSeq;
        }
        return 0ull;
    }
    const uint64_t allMask = (clampedCount == 64u)
        ? ~uint64_t{0ull}
        : ((uint64_t{1ull} << clampedCount) - 1ull);
    const uint64_t cur = faultLogWriteCursor_.value.load(std::memory_order_acquire);
    if (cur <= sinceSeq) {
        if (outObservedSeq) {
            *outObservedSeq = sinceSeq;
        }
        return 0ull;
    }
    if ((cur - sinceSeq) > (kFaultLogSize - kFaultLogSafetyMargin)) {
        return allMask;
    }
    uint64_t overlapMask = 0ull;
    for (uint64_t t = sinceSeq + 1ull; t <= cur; ++t) {
        const uint64_t packed =
            faultLog_[static_cast<size_t>(t & (kFaultLogSize - 1u))].packed.load(
                std::memory_order_acquire);
        const uint64_t expectedTag = EncodeFaultLogTag(t);
        const uint64_t slotTag = packed >> kFaultLogPageBits;
        const uint64_t pageIdx = packed & kFaultLogPageMask;
        if (slotTag != expectedTag || pageIdx == 0ull) {
            return allMask;
        }
        const uint64_t p0 = pageIdx << 16u;
        for (size_t i = 0u; i < clampedCount; ++i) {
            const uint64_t bit = uint64_t{1ull} << i;
            if ((overlapMask & bit) != 0ull) {
                continue;
            }
            const FaultPageRange& r = ranges[i];
            if (r.firstPage64k > r.lastPage64k ||
                (p0 >= r.firstPage64k && p0 <= r.lastPage64k) ||
                (r.altFirstPage64k != 0ull && r.altFirstPage64k <= r.altLastPage64k &&
                 p0 >= r.altFirstPage64k && p0 <= r.altLastPage64k)) {
                overlapMask |= bit;
            }
        }
    }
    const uint64_t afterCur = faultLogWriteCursor_.value.load(std::memory_order_acquire);
    if ((afterCur - sinceSeq) > (kFaultLogSize - kFaultLogSafetyMargin)) {
        return allMask;
    }
    if (outObservedSeq) {
        *outObservedSeq = cur;
    }
    return overlapMask;
}

bool ScarlettReadOnlyPageGuard::CollectFaultPagesSince(
    uint64_t sinceSeq,
    uint64_t firstPage64k,
    uint64_t lastPage64k,
    uint64_t altFirstPage64k,
    uint64_t altLastPage64k,
    uint64_t primaryFirst64k,
    uint64_t primaryLast64k,
    uint64_t* outPrimaryPages64k,
    size_t maxOut,
    size_t& outCount,
    uint64_t* outObservedSeq) const noexcept {
    outCount = 0u;
    if (outObservedSeq) {
        *outObservedSeq = sinceSeq;
    }
    if (!outPrimaryPages64k || maxOut == 0u ||
        firstPage64k > lastPage64k || primaryFirst64k > primaryLast64k) {
        return false;
    }
    const bool hasAlt = (altFirstPage64k != 0ull && altFirstPage64k <= altLastPage64k);
    if (hasAlt && altFirstPage64k == 1ull && altLastPage64k == (std::numeric_limits<uint64_t>::max)()) {
        return false;
    }
    const uint64_t cur = faultLogWriteCursor_.value.load(std::memory_order_acquire);
    if (cur <= sinceSeq) {
        if (outObservedSeq) {
            *outObservedSeq = sinceSeq;
        }
        return true;
    }
    if ((cur - sinceSeq) > (kFaultLogSize - kFaultLogSafetyMargin)) {
        return false;
    }
    const uint64_t primarySpan = primaryLast64k - primaryFirst64k;
    const bool canonLinear = (lastPage64k - firstPage64k) == primarySpan;
    const bool altLinear = hasAlt && ((altLastPage64k - altFirstPage64k) == primarySpan);
    for (uint64_t t = sinceSeq + 1ull; t <= cur; ++t) {
        const uint64_t packed =
            faultLog_[static_cast<size_t>(t & (kFaultLogSize - 1u))].packed.load(
                std::memory_order_acquire);
        const uint64_t expectedTag = EncodeFaultLogTag(t);
        const uint64_t slotTag = packed >> kFaultLogPageBits;
        const uint64_t pageIdx = packed & kFaultLogPageMask;
        if (slotTag != expectedTag || pageIdx == 0ull) {
            outCount = 0u;
            return false;
        }
        const uint64_t p0 = pageIdx << 16u;
        uint64_t mappedPrimary = 0ull;
        if (p0 >= primaryFirst64k && p0 <= primaryLast64k) {
            mappedPrimary = p0;
        } else if (p0 >= firstPage64k && p0 <= lastPage64k) {
            if (!canonLinear) {
                outCount = 0u;
                return false;
            }
            mappedPrimary = primaryFirst64k + (p0 - firstPage64k);
        } else if (hasAlt && p0 >= altFirstPage64k && p0 <= altLastPage64k) {
            if (!altLinear) {
                outCount = 0u;
                return false;
            }
            mappedPrimary = primaryFirst64k + (p0 - altFirstPage64k);
        } else {
            continue;
        }
        bool dup = false;
        for (size_t i = 0u; i < outCount; ++i) {
            if (outPrimaryPages64k[i] == mappedPrimary) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            if (outCount >= maxOut) {
                outCount = 0u;
                return false;
            }
            outPrimaryPages64k[outCount++] = mappedPrimary;
        }
    }
    const uint64_t afterCur = faultLogWriteCursor_.value.load(std::memory_order_acquire);
    if ((afterCur - sinceSeq) > (kFaultLogSize - kFaultLogSafetyMargin)) {
        outCount = 0u;
        return false;
    }
    if (outObservedSeq) {
        *outObservedSeq = cur;
    }
    return true;
}

} // namespace pc_compat
