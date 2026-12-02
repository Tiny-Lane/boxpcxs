#include "scarlett_write_watch_journal.h"

#include "scarlett_memory_domains.h"

#include <algorithm>
#include <bit>
#include <limits>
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
        const auto reset = std::bit_cast<PfnXMemCompatResetWriteWatch>(
            GetProcAddress(xmem_, "XMemCompatResetWriteWatch"));
        haveXmem_.store(has_ && query_ && reset, std::memory_order_release);
    });
    return haveXmem_.load(std::memory_order_acquire);
}

bool ScarlettWriteWatchJournal::SampleStripe(uintptr_t start, uintptr_t end, bool useXmem,
                                             WriteWatchPages& scratch) {
    auto& stripe = stripes_[(start / kStripeBytes) % kStripeCount];
    const uintptr_t firstPage = AlignDown(start, kPageBytes);
    const auto bytes = end - start;
    auto* address = reinterpret_cast<void*>(start);
    // Fast concurrent clean probe under shared stripe lock: never serializes
    // readers across threads or holds multiple stripes simultaneously.
    {
        std::shared_lock<std::shared_mutex> askRead(stripe.ask);
        if (useXmem) {
            ULONG_PTR probeCount = (end - start) / kSubPageBytes;
            if (query_(address, bytes, scratch.data(), &probeCount, FALSE) == FALSE) {
                return false;
            }
            if (probeCount == 0) {
                return true;
            }
        } else {
            ULONG_PTR probeCount = (end - start) / kSubPageBytes;
            DWORD probeGranularity = 0;
            if (GetWriteWatch(0, address, bytes, scratch.data(), &probeCount,
                              &probeGranularity) != 0 ||
                probeGranularity != kSubPageBytes) {
                return false;
            }
            if (probeCount == 0) {
                return true;
            }
        }
    }

    // Exclusive lock only when dirty 4 KiB pages must be atomically reset and
    // published to stripe.pages before advancing askingSeq_.
    std::unique_lock<std::shared_mutex> askWrite(stripe.ask);
    // Allocate journal slots before resetting the OS bits. Publishing an
    // observation after reset requires no allocation.
    {
        std::unique_lock history(stripe.history);
        auto entry = stripe.pages.lower_bound(firstPage);
        for (uintptr_t page = firstPage; page < end; page += kPageBytes) {
            if (entry == stripe.pages.end() || entry->first != page) {
                entry = stripe.pages.emplace_hint(entry, page, SubPageEpochs{});
            }
            ++entry;
            if (end - page <= kPageBytes) {
                break;
            }
        }
    }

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
        std::unique_lock history(stripe.history);
        auto entry = stripe.pages.lower_bound(firstPage);
        while (entry != stripe.pages.end() && entry->first < end) {
            if (std::ranges::all_of(entry->second, [](uint64_t epoch) { return epoch == 0; })) {
                entry = stripe.pages.erase(entry);
            } else {
                ++entry;
            }
        }
        return false;
    }
    if (count == 0) {
        return true;
    }

    std::unique_lock history(stripe.history);
    const uint64_t epoch = askingSeq_.fetch_add(1, std::memory_order_acq_rel) + 1;
    stripe.dirtyEpoch.fetch_add(1ull, std::memory_order_release);
    for (ULONG_PTR i = 0; i < count; ++i) {
        const auto page = reinterpret_cast<uintptr_t>(scratch[i]);
        const auto logicalPage = AlignDown(page, kPageBytes);
        if (const auto found = stripe.pages.find(logicalPage); found != stripe.pages.end()) {
            found->second[(page - logicalPage) / kSubPageBytes] = epoch;
        }
    }
    return true;
}

void ScarlettWriteWatchJournal::AppendDirtyRanges(uintptr_t start, uintptr_t end,
    uintptr_t requestedStart, uintptr_t requestedEnd, uint64_t lastEpoch,
    std::vector<DirtyRange>& ranges) {
    auto& stripe = stripes_[(start / kStripeBytes) % kStripeCount];
    std::shared_lock history(stripe.history);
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
        const bool useXmem = BindXmem() && has_(address, sizeBytes) != FALSE;
        if (!useXmem) {
            if (!allowNativeFallback_) {
                return QueryStatus::NotApplicableNonPrivate;
            }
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
        }

        uint64_t watermark = 0;
        {
            if (consumerLastEpoch > askingSeq_.load(std::memory_order_acquire)) {
                return QueryStatus::TransientFailure;
            }
            WriteWatchPages scratch;
            for (auto cursor = start; cursor < end;) {
                const uintptr_t limit = SliceEnd(cursor, end, kStripeBytes);
                if (!SampleStripe(cursor, limit, useXmem, scratch)) {
                    return QueryStatus::TransientFailure;
                }
                cursor = limit;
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
constexpr uint64_t kMaxArmedRoPages = 65536ull;
constexpr uint64_t kSubPageBytesRo = 4096ull;
std::atomic<uint32_t> g_roVehDisarmInFlight{0u};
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

size_t ScarlettReadOnlyPageGuard::FaultStripeIndexForPage(uint64_t pageAddr) noexcept {
    return static_cast<size_t>((pageAddr / kFaultStripeBytes) % kFaultStripeCount);
}

void ScarlettReadOnlyPageGuard::BumpFaultStripeForPage(uint64_t pageAddr) noexcept {
    faultStripes_[FaultStripeIndexForPage(pageAddr)].epoch.fetch_add(
        1ull, std::memory_order_release);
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

ScarlettReadOnlyPageGuard::Slot* ScarlettReadOnlyPageGuard::FindSlotLockFree(
    Slot* table, uint64_t pageAddr) noexcept {
    if (!table || pageAddr < 0x10000ull) {
        return nullptr;
    }
    const size_t base = SetIndexForPage(pageAddr) * kWays;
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
        for (auto& lock : armLocks_) {
            InitializeSRWLock(&lock);
        }
        void* mem = VirtualAlloc(
            nullptr,
            kTotalSlots * sizeof(Slot),
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE);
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

    Slot* slot = FindSlotLockFree(table, faultPage);
    if (!slot) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const uint64_t initialMeta = slot->meta.load(std::memory_order_acquire);
    const uint64_t initialState = RoState(initialMeta);
    if (initialState != kRoStateArmed) {
        // Another thread may have already disarmed this slot (either right now
        // or microseconds earlier before this thread's hardware fault reached
        // VehHandler). Wait for any in-flight disarm to finish, then always
        // check whether the faulting 4 KiB sub-page is now PAGE_READWRITE.
        if (initialState == kRoStateFaulted || initialState == kRoStateBackedOff) {
            for (uint32_t spins = 0u;
                 spins < 100000u && g_roVehDisarmInFlight.load(std::memory_order_acquire) > 0u;
                 ++spins) {
                YieldProcessor();
            }
            MEMORY_BASIC_INFORMATION retryMbi{};
            if (VirtualQuery(
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(faultSubPage)),
                    &retryMbi, sizeof(retryMbi)) != 0u &&
                retryMbi.State == MEM_COMMIT &&
                (retryMbi.Protect & PAGE_GUARD) == 0u &&
                (retryMbi.Protect & 0xFFu) == PAGE_READWRITE) {
                return EXCEPTION_CONTINUE_EXECUTION;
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
        (prevFaultTick != 0ull && nowTick >= prevFaultTick &&
         (nowTick - prevFaultTick) <= kFaultWindowMs);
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
            slot->lastFaultTick.store(nowTick, std::memory_order_relaxed);
            break;
        }
    }

    if (transitionedFromArmed) {
        // Publish fault counts and striped fault/disarm epochs BEFORE restoring
        // PAGE_READWRITE so any thread observing a subsequent CPU write is
        // guaranteed to observe the advanced epoch.
        const uint64_t peerPage = slot->peerPageAddr.load(std::memory_order_acquire);
        self.faultCount_.fetch_add(1ull, std::memory_order_release);
        self.BumpFaultStripeForPage(faultPage);
        if (peerPage != 0ull && peerPage != faultPage) {
            self.BumpFaultStripeForPage(peerPage);
        }
        self.RecordFaultLogEntry(faultPage, (peerPage != faultPage) ? peerPage : 0ull);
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
        if (peerPage != 0ull && peerPage != faultPage) {
            if (Slot* peerSlot = FindSlotLockFree(table, peerPage)) {
                uint64_t peerMeta = peerSlot->meta.load(std::memory_order_acquire);
                while (RoState(peerMeta) == kRoStateArmed) {
                    const uint64_t nextPeerMeta = PackRoMeta(
                        updatedState, updatedFaults, RoPfn(peerMeta), safeEpoch);
                    if (peerSlot->meta.compare_exchange_weak(
                            peerMeta, nextPeerMeta,
                            std::memory_order_acq_rel, std::memory_order_acquire)) {
                        DecrementSaturating(self.armedCount_);
                        peerSlot->lastFaultTick.store(nowTick, std::memory_order_relaxed);
                        break;
                    }
                }
            }
            RestorePageReadWriteIfReadOnly(peerPage);
        }
        g_roVehDisarmInFlight.fetch_sub(1u, std::memory_order_release);
        return protOk ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }

    // Lost CAS race to another thread that was disarming this page: drop our
    // in-flight count, wait for the winner to finish VirtualProtect, then
    // continue only if the faulting 4 KiB sub-page is now PAGE_READWRITE.
    g_roVehDisarmInFlight.fetch_sub(1u, std::memory_order_release);
    for (uint32_t spins = 0u;
         spins < 100000u && g_roVehDisarmInFlight.load(std::memory_order_acquire) > 0u;
         ++spins) {
        YieldProcessor();
    }
    MEMORY_BASIC_INFORMATION postMbi{};
    if (VirtualQuery(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(faultSubPage)),
            &postMbi, sizeof(postMbi)) != 0u &&
        postMbi.State == MEM_COMMIT &&
        (postMbi.Protect & PAGE_GUARD) == 0u &&
        (postMbi.Protect & 0xFFu) == PAGE_READWRITE) {
        return EXCEPTION_CONTINUE_EXECUTION;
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
        const size_t base = SetIndexForPage(pageAddr) * kWays;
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
                } else if (st == kRoStateFaulted) {
                    const uint64_t ft = s.lastFaultTick.load(std::memory_order_relaxed);
                    if (armNowTick >= ft && (armNowTick - ft) >= 1000ull) {
                        reusable = &s;
                    }
                }
            }
        }
        if (reusable) {
            // Never overwrite an Armed slot; only recycle Empty/Faulted.
            reusable->meta.store(kRoStateEmpty, std::memory_order_release);
            reusable->peerPageAddr.store(0ull, std::memory_order_relaxed);
            reusable->lastFaultTick.store(0ull, std::memory_order_relaxed);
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
                    if (nowTick >= peerLast && (nowTick - peerLast) < kBackedOffReArmCooldownMs) {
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
                newPeerSlot->peerPageAddr.store(primaryPage, std::memory_order_relaxed);
                newPeerSlot->pageAddr.store(peerPage, std::memory_order_release);
                newPeerSlot->meta.store(curMeta, std::memory_order_release);
                armedCount_.fetch_add(1ull, std::memory_order_relaxed);
                primarySlot->peerPageAddr.store(peerPage, std::memory_order_release);

                const DWORD armPeerProt = PAGE_READONLY | (existingPeerOrigProt & PAGE_WRITECOMBINE);
                DWORD oldPeerProt = 0u;
                const BOOL protPeerOk = VirtualProtect(
                    reinterpret_cast<void*>(static_cast<uintptr_t>(peerPage)),
                    kPageBytes,
                    armPeerProt,
                    &oldPeerProt);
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
                    DisarmSinglePageLocked(table, primaryPage, true);
                    DisarmSinglePageLocked(table, peerPage, true);
                    releaseLocks();
                    return false;
                }
                if (primarySlot->meta.load(std::memory_order_acquire) != curMeta ||
                    newPeerSlot->meta.load(std::memory_order_acquire) != curMeta) {
                    DisarmSinglePageLocked(table, primaryPage, false);
                    DisarmSinglePageLocked(table, peerPage, false);
                    releaseLocks();
                    return false;
                }
            }
            outArmedEpoch = RoEpoch(curMeta);
            releaseLocks();
            return true;
        }
        if (curState == kRoStateBackedOff) {
            const uint64_t lastTick = primarySlot->lastFaultTick.load(std::memory_order_relaxed);
            const uint64_t nowTick = GetTickCount64();
            if (nowTick >= lastTick && (nowTick - lastTick) < kBackedOffReArmCooldownMs) {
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
            if (nowTick >= lastTick && (nowTick - lastTick) < kReArmCooldownMs) {
                releaseLocks();
                return false;
            }
            carryFaults = (lastTick != 0ull && nowTick >= lastTick &&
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
    if (peerPage != 0ull && IsPageExactlyReadWrite64K(peerPage, &peerOrigProt)) {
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
            if (nowTick >= peerLast && (nowTick - peerLast) < kBackedOffReArmCooldownMs) {
                releaseLocks();
                return false;
            }
        }
        if (RoState(peerMeta) == kRoStateArmed) {
            DisarmSinglePageLocked(table, peerPage, true);
        }
        activePeer = peerPage;
    }

    const uint64_t rawEpoch =
        (nextEpoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull) & kRoEpochMask;
    const uint64_t armedEpoch = (rawEpoch != 0ull) ? rawEpoch : 1ull;
    const uint64_t armedMeta = PackRoMeta(kRoStateArmed, carryFaults, maskedPfn, armedEpoch);

    // Publish Armed slot metadata BEFORE calling VirtualProtect so any immediate
    // concurrent write fault on another core is caught by VehHandler.
    primarySlot->peerPageAddr.store(activePeer, std::memory_order_relaxed);
    primarySlot->pageAddr.store(primaryPage, std::memory_order_release);
    primarySlot->meta.store(armedMeta, std::memory_order_release);
    armedCount_.fetch_add(1ull, std::memory_order_relaxed);

    if (peerSlot && activePeer != 0ull) {
        peerSlot->peerPageAddr.store(primaryPage, std::memory_order_relaxed);
        peerSlot->pageAddr.store(activePeer, std::memory_order_release);
        peerSlot->meta.store(armedMeta, std::memory_order_release);
        armedCount_.fetch_add(1ull, std::memory_order_relaxed);
    }

    const DWORD armPrimaryProt = PAGE_READONLY | (primaryOrigProt & PAGE_WRITECOMBINE);
    DWORD oldPrimaryProt = 0u;
    const BOOL protPrimaryOk = VirtualProtect(
        reinterpret_cast<void*>(static_cast<uintptr_t>(primaryPage)),
        kPageBytes,
        armPrimaryProt,
        &oldPrimaryProt);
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
        DisarmSinglePageLocked(table, primaryPage, true);
        if (activePeer != 0ull) {
            DisarmSinglePageLocked(table, activePeer, true);
        }
        releaseLocks();
        return false;
    }

    if (activePeer != 0ull) {
        // Only protect peer if primary has not already faulted.
        if (primarySlot->meta.load(std::memory_order_acquire) != armedMeta) {
            DisarmSinglePageLocked(table, activePeer, true);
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
            DisarmSinglePageLocked(table, primaryPage, true);
            DisarmSinglePageLocked(table, activePeer, true);
            releaseLocks();
            return false;
        }
    }

    const bool primaryClean = (primarySlot->meta.load(std::memory_order_acquire) == armedMeta);
    const bool peerClean =
        (peerSlot == nullptr) || (peerSlot->meta.load(std::memory_order_acquire) == armedMeta);
    if (!primaryClean || !peerClean) {
        DisarmSinglePageLocked(table, primaryPage, false);
        if (activePeer != 0ull) {
            DisarmSinglePageLocked(table, activePeer, false);
        }
        releaseLocks();
        return false;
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
            (nowTick >= lastTick && (nowTick - lastTick) < kReArmCooldownMs);
    }
    if (out.backedOff) {
        const uint64_t lastTick = slot->lastFaultTick.load(std::memory_order_relaxed);
        const uint64_t nowTick = GetTickCount64();
        out.backoffCooldownElapsed =
            (nowTick >= lastTick && (nowTick - lastTick) >= kBackedOffReArmCooldownMs);
    }
    out.faultCount = RoFaults(meta);
    out.pfnSlot = RoPfn(meta);
    out.epoch = RoEpoch(meta);
    return out;
}

void ScarlettReadOnlyPageGuard::DisarmSinglePageLocked(
    Slot* table, uint64_t pageAddr, bool bumpEpoch) noexcept {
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
    while (RoState(curMeta) == kRoStateArmed) {
        const uint64_t nextMeta = PackRoMeta(
            kRoStateFaulted, RoFaults(curMeta), RoPfn(curMeta), safeEpoch);
        // Publish in-flight disarm BEFORE transitioning meta so any concurrent
        // writer faulting before VirtualProtect completes waits and sees RW.
        g_roVehDisarmInFlight.fetch_add(1u, std::memory_order_acq_rel);
        if (slot->meta.compare_exchange_weak(
                curMeta, nextMeta, std::memory_order_acq_rel, std::memory_order_acquire)) {
            DecrementSaturating(armedCount_);
            if (bumpEpoch) {
                const uint64_t peerPage = slot->peerPageAddr.load(std::memory_order_acquire);
                BumpFaultStripeForPage(pageAddr);
                RecordFaultLogEntry(pageAddr, (peerPage != pageAddr) ? peerPage : 0ull);
            }
            RestorePageReadWriteIfReadOnly(pageAddr);
            g_roVehDisarmInFlight.fetch_sub(1u, std::memory_order_release);
            return;
        }
        g_roVehDisarmInFlight.fetch_sub(1u, std::memory_order_release);
    }
}

void ScarlettReadOnlyPageGuard::DisarmRange(uint64_t titleOrCpuVa, uint64_t sizeBytes) noexcept {
    if (titleOrCpuVa < 0x10000ull || sizeBytes == 0ull) {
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

    auto disarmOne = [&](uint64_t page) noexcept -> uint64_t {
        if (page < 0x10000ull) {
            return 0ull;
        }
        Slot* slot = FindSlotLockFree(table, page);
        if (!slot) {
            return 0ull;
        }
        const uint64_t peer = slot->peerPageAddr.load(std::memory_order_acquire);
        const size_t lockIdx = ArmLockIndexForPage(page);
        AcquireSRWLockExclusive(&armLocks_[lockIdx]);
        DisarmSinglePageLocked(table, page, true);
        ReleaseSRWLockExclusive(&armLocks_[lockIdx]);
        return peer;
    };

    for (uint64_t page = firstPage; ; ) {
        uint64_t poolAPage = 0ull;
        uint64_t poolBPage = 0ull;
        if (ResolveStreamingPoolPeerPages(page, poolAPage, poolBPage)) {
            (void)disarmOne(poolAPage);
            if (poolBPage != poolAPage) {
                (void)disarmOne(poolBPage);
            }
        } else {
            const uint64_t peer = disarmOne(page);
            if (peer >= 0x10000ull && peer != page) {
                (void)disarmOne(peer);
            }
        }
        if (page >= lastPage || page > (std::numeric_limits<uint64_t>::max)() - kPageBytes) {
            break;
        }
        page += kPageBytes;
    }
}

uint64_t ScarlettReadOnlyPageGuard::FaultCount() const noexcept {
    return faultCount_.load(std::memory_order_acquire);
}

uint64_t ScarlettReadOnlyPageGuard::ComputeFaultStripeMask(
    uint64_t startAddr, uint64_t sizeBytes) noexcept {
    if (!startAddr || sizeBytes == 0ull) {
        return 0ull;
    }
    if (sizeBytes >= uint64_t{kFaultStripeBytes} * kFaultStripeCount) {
        return ~uint64_t{0ull};
    }
    const uint64_t endAddr = (sizeBytes > ((std::numeric_limits<uint64_t>::max)() - startAddr))
        ? (std::numeric_limits<uint64_t>::max)()
        : (startAddr + sizeBytes);
    if (endAddr <= startAddr) {
        return 0ull;
    }
    const uint64_t first = startAddr / kFaultStripeBytes;
    const uint64_t last = (endAddr - 1ull) / kFaultStripeBytes;
    const uint64_t count = (last >= first) ? (last - first + 1ull) : 1ull;
    if (count >= kFaultStripeCount) {
        return ~uint64_t{0ull};
    }
    uint64_t mask = 0ull;
    for (uint64_t i = 0ull; i < count; ++i) {
        mask |= (uint64_t{1ull} << static_cast<uint32_t>((first + i) % kFaultStripeCount));
    }
    return mask;
}

uint64_t ScarlettReadOnlyPageGuard::FaultStripeEpochSum(uint64_t stripeMask) const noexcept {
    uint64_t sum = 0ull;
    uint64_t m = stripeMask;
    while (m != 0ull) {
        const unsigned idx = static_cast<unsigned>(std::countr_zero(m));
        m &= m - 1ull;
        sum += faultStripes_[idx].epoch.load(std::memory_order_acquire);
    }
    return sum;
}

uint64_t ScarlettReadOnlyPageGuard::PageFaultEpoch(uint64_t pageAddr) const noexcept {
    return faultStripes_[FaultStripeIndexForPage(pageAddr)].epoch.load(std::memory_order_acquire);
}

uint64_t ScarlettReadOnlyPageGuard::CurrentFaultLogSeq() const noexcept {
    return faultLogWriteCursor_.value.load(std::memory_order_acquire);
}

bool ScarlettReadOnlyPageGuard::HasFaultOverlapSince(
    uint64_t sinceSeq,
    uint64_t firstPage64k,
    uint64_t lastPage64k,
    uint64_t* outObservedSeq) const noexcept {
    return HasFaultOverlapRangesSince(
        sinceSeq, firstPage64k, lastPage64k, 0ull, 0ull, outObservedSeq);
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

} // namespace pc_compat
