// Standalone CPU memory/journal/RO-guard/fault-backlog regression suite.
#include "memory/scarlett_arena_refresh_mask.h"
#include "memory/scarlett_fault_backlog.h"
#include "memory/scarlett_page_epochs.h"
#include "memory/scarlett_readback_ranges.h"
#include "memory/scarlett_write_watch_journal.h"
#include "test_common_runner.h"
#include "tests/fixtures/xmem_module_fixture.h"

#include <array>
#include <atomic>
#include <barrier>
#include <bit>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using pc_compat::ScarlettWriteWatchJournal;
using QueryStatus = ScarlettWriteWatchJournal::QueryStatus;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

namespace pc_compat {
struct ScarlettWriteWatchJournalTestAccess {
    static void BindQuery(ScarlettWriteWatchJournal& journal, PfnXMemCompatQueryWriteWatch query) noexcept
    {
        journal.query_ = query;
        journal.haveXmem_.store(true, std::memory_order_release);
    }
};
} // namespace pc_compat

namespace {

constexpr SIZE_T kFusedResetPrefixBytes = 4096u * ScarlettWriteWatchJournal::kSubPageBytes;
constexpr SIZE_T kFusedResetBytes = kFusedResetPrefixBytes + ScarlettWriteWatchJournal::kSubPageBytes;
thread_local const void* g_fusedResetTestBase = nullptr;
thread_local unsigned g_fusedResetCalls = 0u;

BOOL WINAPI QueryWriteWatchWithPartialResetFailure(
    const void* address, SIZE_T bytes, void** pages, ULONG_PTR* count, BOOL reset)
{
    if (address == g_fusedResetTestBase && bytes == kFusedResetBytes) {
        if (reset) {
            if (++g_fusedResetCalls == 2u) {
                *count = 0u;
                return FALSE;
            }
            // Fill the first RESET batch using the kernel API. Leave the final
            // dirty page outside that RESET so it still needs the fallback.
            bytes = kFusedResetPrefixBytes;
        } else {
            // The fused probe only consumes the dirty/clean result.
            bytes = ScarlettWriteWatchJournal::kSubPageBytes;
        }
    }
    DWORD granularity = 0u;
    return GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0u,
        const_cast<void*>(address), bytes, pages, count, &granularity) == 0u &&
        granularity == ScarlettWriteWatchJournal::kSubPageBytes;
}

int TestFusedWriteWatchPartialResetFailure()
{
    struct WatchedRange {
        unsigned char* address = static_cast<unsigned char*>(VirtualAlloc(nullptr, kFusedResetBytes,
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
        ~WatchedRange() { if (address) VirtualFree(address, 0u, MEM_RELEASE); }
    } backing;
    CHECK(backing.address);
    for (SIZE_T offset = 0u; offset < kFusedResetBytes; offset += ScarlettWriteWatchJournal::kSubPageBytes) {
        backing.address[offset] = 1u;
    }
    g_fusedResetTestBase = backing.address;
    g_fusedResetCalls = 0u;
    ScarlettWriteWatchJournal journal;
    pc_compat::ScarlettWriteWatchJournalTestAccess::BindQuery(journal, QueryWriteWatchWithPartialResetFailure);
    auto& radix = pc_compat::UmaPageEpochRadix::SharedInstance();
    const auto beforeRadix = radix.CurrentEpoch();
    const auto beforeJournal = journal.CurrentEpoch();
    const auto start = reinterpret_cast<uintptr_t>(backing.address);
    const ScarlettWriteWatchJournal::XmemPageRange span{start, start + kFusedResetBytes, start};
    bool allSucceeded = false;
    uint8_t spanSucceeded = 0u;
    (void)journal.DrainXmemRangesToRadix(std::span(&span, 1u), nullptr, nullptr, &allSucceeded,
        std::span(&spanSucceeded, 1u));
    CHECK(g_fusedResetCalls == 2u && allSucceeded && spanSucceeded == 1u);

    // Fallback can see the last page directly. The first page can only be
    // found through publications from the successful part of the fused drain.
    for (const SIZE_T offset : {SIZE_T{0u}, kFusedResetPrefixBytes}) {
        constexpr auto pageBytes = ScarlettWriteWatchJournal::kSubPageBytes;
        CHECK(radix.RangeMaxEpoch(start + offset, pageBytes) > beforeRadix);
        std::vector<ScarlettWriteWatchJournal::DirtyRange> dirty;
        uint64_t observed = 0ull;
        CHECK(journal.QueryDirtySubPagesDetailed(backing.address + offset, pageBytes, beforeJournal, dirty, observed) ==
              QueryStatus::Ok);
        CHECK(observed > beforeJournal && dirty.size() == 1u &&
            dirty[0].offsetBytes == 0u && dirty[0].sizeBytes == pageBytes);
    }
    g_fusedResetTestBase = nullptr;
    std::puts("PASS: fused WriteWatch publishes reset pages before fallback");
    return 0;
}

constexpr int kTestSkip = 2;

HMODULE LoadXMemDllCached(std::string_view explicitPath = {}) noexcept
{
    if (!explicitPath.empty()) {
        static std::string s_explicitKey;
        static HMODULE s_explicitMod = nullptr;
        if (s_explicitMod && s_explicitKey == explicitPath) {
            return s_explicitMod;
        }
        const std::wstring wpath = pc_compat::test_runner::Utf8ToWide(explicitPath);
        HMODULE loaded = LoadLibraryW(wpath.c_str());
        if (loaded) {
            s_explicitKey.assign(explicitPath);
            s_explicitMod = loaded;
        }
        return loaded;
    }
    static HMODULE s_xmem = []() noexcept -> HMODULE {
        HMODULE gateModule = nullptr;
        if (pc_compat::test_fixtures::TryLoadGateXMemModule(gateModule)) return gateModule;
        if (HMODULE existing = GetModuleHandleW(L"xmem.dll")) {
            return existing;
        }
        const wchar_t* const candidates[] = {
            L"xmem.dll",
            L"..\\bin\\xmem.dll",
            L"..\\..\\xmem\\build\\xmem.dll",
            L"..\\xmem\\build\\xmem.dll",
        };
        for (const wchar_t* path : candidates) {
            if (HMODULE loaded = LoadLibraryW(path)) {
                return loaded;
            }
        }
        return nullptr;
    }();
    return s_xmem;
}

int TestWriteWatchCrossStripeConcurrent()
{
    constexpr size_t subPage = ScarlettWriteWatchJournal::kSubPageBytes;
    constexpr size_t stripe = 2u * 1024u * 1024u;
    struct Allocation {
        unsigned char* ptr = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, stripe * 2u, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
        ~Allocation() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
    } memory;
    CHECK(memory.ptr);
    // Select adjacent pages on opposite sides of a real journal stripe boundary.
    const uintptr_t base = reinterpret_cast<uintptr_t>(memory.ptr);
    const uintptr_t boundary = (base + stripe) & ~(uintptr_t{stripe} - 1u);
    auto* left = reinterpret_cast<unsigned char*>(boundary - subPage);
    auto* right = reinterpret_cast<unsigned char*>(boundary);
    CHECK(left >= memory.ptr && right + subPage <= memory.ptr + stripe * 2u);
    left[0] = 1;
    right[0] = 2;

    ScarlettWriteWatchJournal journal(true);
    using Range = ScarlettWriteWatchJournal::DirtyRange;
    std::vector<Range> dirty;
    uint64_t initial = 0;
    CHECK(journal.QueryDirtySubPagesDetailed(left, subPage * 2u, 0u, dirty, initial) == QueryStatus::Ok);
    CHECK(initial != 0u && dirty.size() == 1u && dirty[0].offsetBytes == 0u &&
          dirty[0].sizeBytes == subPage * 2u);

    // Failures clear ranges but never advance the caller's accepted watermark.
    uint64_t rejectedEpoch = initial;
    uint64_t allocationBase = 1ull;
    CHECK(journal.QueryDirtySubPagesDetailed(nullptr, subPage, initial, dirty,
              rejectedEpoch, &allocationBase) == QueryStatus::InvalidArguments);
    CHECK(dirty.empty() && rejectedEpoch == initial && allocationBase == 0ull);
    dirty.push_back({0u, subPage});
    allocationBase = 1ull;
    CHECK(journal.QueryDirtySubPagesDetailed(left, subPage, journal.CurrentEpoch() + 1ull,
              dirty, rejectedEpoch, &allocationBase) == QueryStatus::TransientFailure);
    CHECK(dirty.empty() && rejectedEpoch == initial && allocationBase == 0ull);

    // Another consumer resets only the left stripe; the right stripe's older
    // history must not appear for a consumer that already accepted initial.
    left[0] = 3;
    uint64_t leftEpoch = 0;
    CHECK(journal.QueryDirtySubPagesDetailed(left, subPage, initial, dirty, leftEpoch) == QueryStatus::Ok);
    CHECK(leftEpoch > initial && dirty.size() == 1u && dirty[0].offsetBytes == 0u &&
          dirty[0].sizeBytes == subPage);
    uint64_t bothEpoch = 0;
    CHECK(journal.QueryDirtySubPagesDetailed(left, subPage * 2u, initial, dirty, bothEpoch) == QueryStatus::Ok);
    CHECK(bothEpoch >= leftEpoch && dirty.size() == 1u && dirty[0].offsetBytes == 0u &&
          dirty[0].sizeBytes == subPage);

    // Two readers racing a reset must both see the same newly dirty right page.
    right[0] = 4;
    std::barrier start(2);
    bool pass[2]{};
    std::thread readers[2];
    for (size_t i = 0; i < 2u; ++i) {
        readers[i] = std::thread([&, i] {
            std::vector<Range> local;
            uint64_t epoch = 0;
            start.arrive_and_wait();
            pass[i] = journal.QueryDirtySubPagesDetailed(left, subPage * 2u, bothEpoch, local, epoch) ==
                QueryStatus::Ok &&
                epoch > bothEpoch && local.size() == 1u &&
                local[0].offsetBytes == subPage && local[0].sizeBytes == subPage;
        });
    }
    for (auto& reader : readers) reader.join();
    CHECK(pass[0] && pass[1]);
    uint64_t clean = 0;
    CHECK(journal.QueryDirtySubPagesDetailed(left, subPage * 2u, journal.CurrentEpoch(), dirty, clean) ==
          QueryStatus::Ok);
    CHECK(dirty.empty());

    // Multi-threaded single-flight coalescing stress: 8 threads hammer overlapping and
    // disjoint sub-ranges in the same 2 MiB stripe across clean and dirty rounds.
    {
        unsigned char* const stripeBase = reinterpret_cast<unsigned char*>(boundary);
        uint64_t baseEp = 0ull;
        CHECK(journal.QueryDirtySubPagesDetailed(stripeBase, subPage * 16u, 0ull, dirty, baseEp) == QueryStatus::Ok);
        constexpr size_t kThreads = 8u;
        constexpr int kRounds = 40;
        std::barrier roundSync(static_cast<std::ptrdiff_t>(kThreads));
        std::atomic<bool> failed{false};
        std::thread workers[kThreads];
        for (size_t t = 0u; t < kThreads; ++t) {
            workers[t] = std::thread([&, t] {
                std::vector<Range> local;
                uint64_t myEpoch = baseEp;
                for (int r = 0; r < kRounds; ++r) {
                    const size_t myPage = (t & 3u) * 2u;
                    const bool dirtyRound = ((r & 3) == 1);
                    if (dirtyRound && t == 0u) {
                        stripeBase[0] = static_cast<unsigned char>(r + 1);
                        stripeBase[subPage * 6u] = static_cast<unsigned char>(r + 2);
                    }
                    roundSync.arrive_and_wait();
                    uint64_t obs = 0ull;
                    const auto status = journal.QueryDirtySubPagesDetailed(
                        stripeBase + subPage * myPage, subPage * 2u, myEpoch, local, obs);
                    if (status != QueryStatus::Ok) {
                        failed.store(true, std::memory_order_relaxed);
                    } else if (dirtyRound && (myPage == 0u || myPage == 6u)) {
                        if (local.size() != 1u || local[0].offsetBytes != 0u || local[0].sizeBytes != subPage) {
                            failed.store(true, std::memory_order_relaxed);
                        }
                    } else if (!dirtyRound && !local.empty()) {
                        failed.store(true, std::memory_order_relaxed);
                    }
                    myEpoch = obs;
                    roundSync.arrive_and_wait();
                }
            });
        }
        for (auto& w : workers) w.join();
        CHECK(!failed.load(std::memory_order_acquire));
    }
    std::puts("PASS: write-watch cross-stripe history, single-flight coalescing, and concurrent consumers");
    return 0;
}

int TestRoGuardDisarmAndCoherency()
{
    auto& guard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    if (!guard.IsEnabled()) {
        std::puts("SKIP: RO guard disabled by configuration");
        return kTestSkip;
    }
    constexpr size_t subPage = ScarlettWriteWatchJournal::kSubPageBytes;
    constexpr size_t guardPage = pc_compat::ScarlettReadOnlyPageGuard::kPageBytes;
    struct Allocation {
        unsigned char* ptr = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, guardPage * 16u, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
        ~Allocation() { if (ptr) VirtualFree(ptr, 0u, MEM_RELEASE); }
    } memory;
    CHECK(memory.ptr);
    ScarlettWriteWatchJournal journal(true);
    using Range = ScarlettWriteWatchJournal::DirtyRange;
    std::vector<Range> dirty;

    // Simulate loss of Storage notification ranges. Both per-page guard
    // consumers (Arena) and the existing fault-ring consumers must invalidate.
    const uint64_t first = reinterpret_cast<uint64_t>(memory.ptr);
    const uint64_t second = first + guardPage;
    uint64_t firstEpoch = 0, secondEpoch = 0;
    const auto unknown = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    CHECK(guard.TryArmPage(first, 0u, unknown, firstEpoch));
    CHECK(guard.TryArmPage(second, 0u, unknown, secondEpoch));
    CHECK(guard.IsPrivatePageStillClean(first, first, firstEpoch));
    CHECK(guard.IsPrivatePageStillClean(second, first, secondEpoch));

    // Removing OS protection without a VEH fault leaves the old metadata
    // behind. Re-arming the same allocation must protect it with a new epoch.
    DWORD oldProtection = 0u;
    CHECK(VirtualProtect(memory.ptr, guardPage, PAGE_READWRITE, &oldProtection));
    CHECK((oldProtection & 0xFFu) == PAGE_READONLY);
    CHECK(!guard.IsPrivatePageStillClean(first, first, firstEpoch));
    memory.ptr[0] = 7;
    uint64_t rearmedEpoch = 0ull;
    CHECK(guard.TryArmPage(first, 0u, unknown, rearmedEpoch));
    CHECK(rearmedEpoch != firstEpoch);
    CHECK(!guard.IsPageStillClean(first, unknown, firstEpoch));
    CHECK(guard.IsPrivatePageStillClean(first, first, rearmedEpoch));
    firstEpoch = rearmedEpoch;

    const uint64_t oldFaultSeq = guard.CurrentFaultLogSeq();
    guard.DisarmAll();
    CHECK(!guard.IsPageStillClean(first, unknown, firstEpoch));
    CHECK(!guard.IsPageStillClean(second, unknown, secondEpoch));
    const uint64_t unrelated = (second + guardPage) / guardPage;
    CHECK(guard.HasFaultOverlapRangesSince(oldFaultSeq, unrelated, unrelated, 0u, 0u));
    // Protection is restored, not left in a stale armed state.
    MEMORY_BASIC_INFORMATION mbi{};
    CHECK(VirtualQuery(memory.ptr, &mbi, sizeof(mbi)) == sizeof(mbi));
    CHECK((mbi.Protect & 0xFFu) == PAGE_READWRITE);
    memory.ptr[0] = 9;
    std::puts("PASS: lost Storage notifications invalidate arena and ring guard proofs");

    // 1. RO-guard fault cooldown + WriteWatch fallback coherency:
    //    After a CPU write faults an armed 64 KiB page into faultCooldownActive,
    //    WriteWatch fallback must skip clean re-reads without hashing and still
    //    detect exact 4 KiB sub-page CPU writes during the cooldown window.
    {
        unsigned char* const coolPage = memory.ptr + guardPage * 4u;
        const uint64_t coolAddr = reinterpret_cast<uint64_t>(coolPage);
        uint64_t armEpoch = 0ull;
        CHECK(guard.TryArmPage(coolAddr, 0u, unknown, armEpoch));
        CHECK(guard.IsPageStillClean(coolAddr, unknown, armEpoch));
        // Fault the armed page via a normal CPU write -> triggers VEH and enters faultCooldownActive.
        coolPage[0] = 0x5Au;
        const auto postFaultState = guard.QueryPageState(coolAddr);
        CHECK(!guard.IsPageStillClean(coolAddr, unknown, armEpoch));
        CHECK(postFaultState.faulted && postFaultState.faultCooldownActive);
        // Establish WriteWatch baseline right after fault, simulating fallback sampling.
        uint64_t wwBaseEpoch = 0ull;
        CHECK(journal.QueryDirtySubPagesDetailed(coolPage, guardPage, 0ull, dirty, wwBaseEpoch) == QueryStatus::Ok);
        CHECK(wwBaseEpoch != 0ull);
        // Unchanged re-query during cooldown must report clean (zero dirty ranges).
        uint64_t wwCleanEpoch = 0ull;
        CHECK(journal.QueryDirtySubPagesDetailed(coolPage, guardPage, wwBaseEpoch, dirty, wwCleanEpoch) ==
              QueryStatus::Ok);
        CHECK(dirty.empty());
        // Write to a single 4 KiB sub-page (offset 3 * 4 KiB) while still in cooldown.
        coolPage[subPage * 3u] = 0xA5u;
        uint64_t wwDirtyEpoch = 0ull;
        CHECK(journal.QueryDirtySubPagesDetailed(coolPage, guardPage, wwCleanEpoch, dirty, wwDirtyEpoch) ==
              QueryStatus::Ok);
        CHECK(wwDirtyEpoch > wwCleanEpoch && dirty.size() == 1u &&
              dirty[0].offsetBytes == subPage * 3u && dirty[0].sizeBytes == subPage);
        // Subsequent query at wwDirtyEpoch is clean again.
        uint64_t wwAfterEpoch = 0ull;
        CHECK(journal.QueryDirtySubPagesDetailed(coolPage, guardPage, wwDirtyEpoch, dirty, wwAfterEpoch) ==
              QueryStatus::Ok);
        CHECK(dirty.empty());
        std::puts("PASS: RO-guard fault cooldown WriteWatch fallback coherency");
    }

    // 2. Mixed aligned 64 KiB prefix (RO-guard) + unaligned 4 KiB tail (WriteWatch):
    //    Writes to the unaligned tail must be caught by WriteWatch without disturbing
    //    the RO-guarded prefix; writes to the prefix must fault RO-guard independently.
    {
        unsigned char* const prefix = memory.ptr + guardPage * 6u;
        unsigned char* const tail = prefix + guardPage;
        const uint64_t prefixAddr = reinterpret_cast<uint64_t>(prefix);
        uint64_t prefixEpoch = 0ull;
        CHECK(guard.TryArmPage(prefixAddr, 0u, unknown, prefixEpoch));
        uint64_t tailEpoch = 0ull;
        CHECK(journal.QueryDirtySubPagesDetailed(tail, subPage, 0ull, dirty, tailEpoch) == QueryStatus::Ok);
        const uint64_t seqBeforeTail = guard.CurrentFaultLogSeq();
        const uint64_t prefixPage64k = prefixAddr;

        // Write ONLY to the unaligned tail page.
        tail[17] = 0x3Cu;
        CHECK(guard.IsPageStillClean(prefixAddr, unknown, prefixEpoch));
        CHECK(!guard.HasFaultOverlapRangesSince(seqBeforeTail, prefixPage64k, prefixPage64k, 0u, 0u));
        uint64_t tailDirtyEpoch = 0ull;
        CHECK(journal.QueryDirtySubPagesDetailed(tail, subPage, tailEpoch, dirty, tailDirtyEpoch) == QueryStatus::Ok);
        CHECK(dirty.size() == 1u && dirty[0].offsetBytes == 0u && dirty[0].sizeBytes == subPage);

        // Now write ONLY to the RO-guarded prefix; tail WW must remain clean.
        prefix[128] = 0xC3u;
        CHECK(!guard.IsPageStillClean(prefixAddr, unknown, prefixEpoch));
        CHECK(guard.HasFaultOverlapRangesSince(seqBeforeTail, prefixPage64k, prefixPage64k, 0u, 0u));
        uint64_t tailCleanEpoch = 0ull;
        CHECK(journal.QueryDirtySubPagesDetailed(tail, subPage, tailDirtyEpoch, dirty, tailCleanEpoch) ==
              QueryStatus::Ok);
        CHECK(dirty.empty());
        std::puts("PASS: mixed RO-guarded 64 KiB prefix + WriteWatch tail coherency");
    }

    // 3. EncodeXmemPfnSlot must never collide with kUnknownPfnSlot.
    {
        using Guard = pc_compat::ScarlettReadOnlyPageGuard;
        CHECK(Guard::EncodeXmemPfnSlot(0ull) != Guard::kUnknownPfnSlot);
        CHECK(Guard::EncodeXmemPfnSlot(1ull) != Guard::kUnknownPfnSlot);
        CHECK(Guard::EncodeXmemPfnSlot(Guard::kUnknownPfnSlot) != Guard::kUnknownPfnSlot);
        CHECK(Guard::EncodeXmemPfnSlot(UINT64_MAX) != Guard::kUnknownPfnSlot);
        std::puts("PASS: EncodeXmemPfnSlot never collides with kUnknownPfnSlot");
    }
    return 0;
}

int TestXmemRoGuardMultiAlias(std::string_view xmemPath)
{
    auto& guard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    if (!guard.IsEnabled()) {
        std::puts("SKIP: RO guard disabled by configuration");
        return kTestSkip;
    }
    constexpr size_t guardPage = pc_compat::ScarlettReadOnlyPageGuard::kPageBytes;

    // 4. Certified XMem MEM_MAPPED RO-guard (multi-alias + A-B-A section epoch):
    //    - 1-alias and 2-alias XMem pages arm and catch peer writes.
    //    - Unrelated XMem remaps advance observedGlobalMapGen without invalidating.
    //    - >8 aliases fail closed (never arm).
    //    - A-B-A map-write-unmap on a 2nd alias permanently invalidates via sectionMapEpoch.
    HMODULE const xmem = LoadXMemDllCached(xmemPath);
    using ReserveFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, ULONG64, DWORD);
    using AllocPhysFn = BOOL(WINAPI*)(ULONG64, PULONG_PTR, PULONG_PTR);
    using FreePhysFn = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    using MapPhysFn = LPVOID(WINAPI*)(LPVOID, ULONG_PTR, PULONG_PTR);
    const auto reserve = xmem
        ? reinterpret_cast<ReserveFn>(GetProcAddress(xmem, "XMemVirtualAlloc"))
        : nullptr;
    const auto allocPhys = xmem
        ? reinterpret_cast<AllocPhysFn>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"))
        : nullptr;
    const auto freePhys = xmem
        ? reinterpret_cast<FreePhysFn>(GetProcAddress(xmem, "XMemFreePhysicalPages"))
        : nullptr;
    const auto mapPhys = xmem
        ? reinterpret_cast<MapPhysFn>(GetProcAddress(xmem, "XMemMapPhysicalPages"))
        : nullptr;
    CHECK(xmem && reserve && allocPhys && freePhys && mapPhys);
    {
        using Guard = pc_compat::ScarlettReadOnlyPageGuard;
        constexpr DWORD mem64k = 0x20400000u;
        constexpr size_t kOverAliases = Guard::kMaxXmemAliases + 1u;
        unsigned char* aliasVas[kOverAliases]{};
        for (size_t i = 0u; i < kOverAliases; ++i) {
            aliasVas[i] = static_cast<unsigned char*>(
                reserve(nullptr, guardPage, MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
            CHECK(aliasVas[i] != nullptr);
        }
        auto* vaA = aliasVas[0];
        auto* vaB = aliasVas[1];
        auto* vaC = aliasVas[2];
        auto* vaUnrelated = static_cast<unsigned char*>(
            reserve(nullptr, guardPage, MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
        ULONG_PTR pfns[3]{};
        ULONG_PTR pfnCount = 3u;
        CHECK(vaUnrelated && allocPhys(0x180ull, &pfnCount, pfns) && pfnCount == 3u);

        // (a) Single-alias arm & clean verification.
        CHECK(mapPhys(vaA, 1u, &pfns[0]) == vaA);
        vaA[0] = 0x11u;
        const uint64_t addrA = reinterpret_cast<uint64_t>(vaA);
        const uint64_t addrB = reinterpret_cast<uint64_t>(vaB);
        const uint64_t addrC = reinterpret_cast<uint64_t>(vaC);
        Guard::XmemMappedPageGuardProof proof1{};
        uint64_t ep1 = 0ull;
        CHECK(guard.TryArmXmemMappedPage(addrA, proof1, ep1));
        CHECK(proof1.writableAliasCount == 1u && proof1.peerPage == 0ull && proof1.aliasSetHash != 0ull && ep1 != 0ull);
        uint64_t obsGen1 = proof1.observedGlobalMapGen;
        CHECK(guard.IsXmemMappedPageStillClean(
            proof1.primaryPage, proof1.pfnSlot, ep1,
            proof1.physicalId, proof1.sectionMapEpoch,
            proof1.writableAliasCount, proof1.aliasSetHash, obsGen1));

        // (b) Unrelated XMem mapping bumps global gen but preserves vaA proof.
        CHECK(mapPhys(vaUnrelated, 1u, &pfns[1]) == vaUnrelated);
        const uint64_t genBeforeUnrelated = obsGen1;
        CHECK(guard.IsXmemMappedPageStillClean(
            proof1.primaryPage, proof1.pfnSlot, ep1,
            proof1.physicalId, proof1.sectionMapEpoch,
            proof1.writableAliasCount, proof1.aliasSetHash, obsGen1));
        CHECK(obsGen1 > genBeforeUnrelated);

        // (c) Mapping 2nd alias invalidates 1-alias proof; 2-alias guard catches peer write.
        CHECK(mapPhys(vaB, 1u, &pfns[0]) == vaB);
        CHECK(!guard.IsXmemMappedPageStillClean(
            proof1.primaryPage, proof1.pfnSlot, ep1,
            proof1.physicalId, proof1.sectionMapEpoch,
            proof1.writableAliasCount, proof1.aliasSetHash, obsGen1));
        guard.DisarmRange(addrA, guardPage);
        Guard::XmemMappedPageGuardProof proof2{};
        uint64_t ep2 = 0ull;
        CHECK(guard.TryArmXmemMappedPage(addrA, proof2, ep2));
        CHECK(proof2.writableAliasCount == 2u && proof2.peerPage == addrB && proof2.aliasSetHash != 0ull);
        uint64_t obsGen2 = proof2.observedGlobalMapGen;
        CHECK(guard.IsXmemMappedPageStillClean(
            proof2.primaryPage, proof2.pfnSlot, ep2,
            proof2.physicalId, proof2.sectionMapEpoch,
            proof2.writableAliasCount, proof2.aliasSetHash, obsGen2));
        vaB[0] = 0x22u;
        CHECK(!guard.IsPageStillClean(addrA, proof2.pfnSlot, ep2));
        CHECK(!guard.IsPageStillClean(addrB, proof2.pfnSlot, ep2));
        CHECK(!guard.IsXmemMappedPageStillClean(
            proof2.primaryPage, proof2.pfnSlot, ep2,
            proof2.physicalId, proof2.sectionMapEpoch,
            proof2.writableAliasCount, proof2.aliasSetHash, obsGen2));

        // (d) 3-alias circular ring (Pool C + Pool A + Pool B pattern) arms all 3 aliases,
        //     fast-reuses across any alias, and catches writes on alias #3.
        CHECK(mapPhys(vaA, 1u, &pfns[2]) == vaA);
        CHECK(mapPhys(vaB, 1u, &pfns[2]) == vaB);
        CHECK(mapPhys(vaC, 1u, &pfns[2]) == vaC);
        vaA[0] = 0x33u;
        // Pre-arm vaA under a different PFN slot to verify stale-armed peer disarming.
        uint64_t staleEp = 0ull;
        CHECK(guard.TryArmPage(addrA, 0ull, 0x12345u, staleEp));
        Guard::XmemMappedPageGuardProof proof3{};
        uint64_t ep3 = 0ull;
        CHECK(guard.TryArmXmemMappedPage(addrB, proof3, ep3));
        CHECK(proof3.writableAliasCount == 3u && proof3.aliasSetHash != 0ull && ep3 != 0ull);
        Guard::XmemMappedPageGuardProof proof3Reuse{};
        uint64_t ep3Reuse = 0ull;
        CHECK(guard.TryArmXmemMappedPage(addrC, proof3Reuse, ep3Reuse));
        CHECK(ep3Reuse == ep3 && proof3Reuse.aliasSetHash == proof3.aliasSetHash);
        uint64_t obsGen3 = proof3.observedGlobalMapGen;
        CHECK(guard.IsXmemMappedPageStillClean(
            proof3.primaryPage, proof3.pfnSlot, ep3,
            proof3.physicalId, proof3.sectionMapEpoch,
            proof3.writableAliasCount, proof3.aliasSetHash, obsGen3));
        vaC[4] = 0x44u;
        CHECK(!guard.IsPageStillClean(addrA, proof3.pfnSlot, ep3));
        CHECK(!guard.IsPageStillClean(addrB, proof3.pfnSlot, ep3));
        CHECK(!guard.IsPageStillClean(addrC, proof3.pfnSlot, ep3));
        CHECK(!guard.IsXmemMappedPageStillClean(
            proof3.primaryPage, proof3.pfnSlot, ep3,
            proof3.physicalId, proof3.sectionMapEpoch,
            proof3.writableAliasCount, proof3.aliasSetHash, obsGen3));

        // (e) >kMaxXmemAliases (9 writable aliases) must fail closed (401fc27 invariant).
        for (size_t i = 3u; i < kOverAliases; ++i) {
            CHECK(mapPhys(aliasVas[i], 1u, &pfns[2]) == aliasVas[i]);
        }
        Guard::XmemMappedPageGuardProof qOver{};
        CHECK(Guard::QueryXmemMappedPageGuardProof(addrA, qOver) &&
              qOver.writableAliasCount == static_cast<uint32_t>(kOverAliases));
        Guard::XmemMappedPageGuardProof proofOver{};
        uint64_t epOver = 0ull;
        CHECK(!guard.TryArmXmemMappedPage(addrA, proofOver, epOver));

        // (f) A-B-A map-write-unmap on a 2nd alias invalidates via sectionMapEpoch.
        for (size_t i = 0u; i < kOverAliases; ++i) {
            CHECK(mapPhys(aliasVas[i], 1u, nullptr) == aliasVas[i]);
        }
        const uint64_t addrUnrel = reinterpret_cast<uint64_t>(vaUnrelated);
        Guard::XmemMappedPageGuardProof proofAba{};
        uint64_t epAba = 0ull;
        CHECK(guard.TryArmXmemMappedPage(addrUnrel, proofAba, epAba));
        CHECK(proofAba.writableAliasCount == 1u && proofAba.peerPage == 0ull && proofAba.aliasSetHash != 0ull);
        CHECK(mapPhys(vaB, 1u, &pfns[1]) == vaB);
        vaB[4] = 0xEEu;
        CHECK(mapPhys(vaB, 1u, nullptr) == vaB);
        uint64_t obsGenAba = proofAba.observedGlobalMapGen;
        CHECK(!guard.IsXmemMappedPageStillClean(
            proofAba.primaryPage, proofAba.pfnSlot, epAba,
            proofAba.physicalId, proofAba.sectionMapEpoch,
            proofAba.writableAliasCount, proofAba.aliasSetHash, obsGenAba));
        guard.DisarmRange(addrUnrel, guardPage);

        // (f2) Phase 8.5A: DisarmRange(..., applyCooldown=true) applies real fault-style
        //      re-arm cooldown (suppressing Disarm(RW)<->Arm(RO) ping-pong on readback targets),
        //      whereas default applyCooldown=false permits immediate re-arm.
        {
            const auto stAfterDefaultDisarm = guard.QueryPageState(addrUnrel);
            CHECK(!stAfterDefaultDisarm.armed && !stAfterDefaultDisarm.faultCooldownActive);
            Guard::XmemMappedPageGuardProof proofCd{};
            uint64_t epCd = 0ull;
            CHECK(guard.TryArmXmemMappedPage(addrUnrel, proofCd, epCd));
            CHECK(guard.QueryPageState(addrUnrel).armed);

            guard.DisarmRange(addrUnrel, guardPage, /*applyCooldown=*/true);
            const auto stAfterCooldownDisarm = guard.QueryPageState(addrUnrel);
            CHECK(!stAfterCooldownDisarm.armed && stAfterCooldownDisarm.faultCooldownActive);

            Guard::XmemMappedPageGuardProof proofCdRetry{};
            uint64_t epCdRetry = 0ull;
            Guard::XmemArmStatus retryStatus = Guard::XmemArmStatus::Armed;
            CHECK(!guard.TryArmXmemMappedPage(addrUnrel, proofCdRetry, epCdRetry, &retryStatus));
            CHECK(retryStatus == Guard::XmemArmStatus::CooldownOrBackedOff);

            vaUnrelated[8] = 0xABu;
        }

        // (f3) Phase 9A: Batched contiguous single-alias VirtualProtect arming for BOTH
        //      XMem MEM_MAPPED runs and MEM_PRIVATE runs (1 syscall for N pages, isolating
        //      VEH faults to the single written page while siblings remain armed & clean).
        {
            constexpr size_t kBatchRunPages = 4u;
            ULONG_PTR batchPfns[kBatchRunPages]{};
            ULONG_PTR batchPfnCount = kBatchRunPages;
            CHECK(allocPhys(0x180ull, &batchPfnCount, batchPfns) && batchPfnCount == kBatchRunPages);
            auto* const batchXmemVa = static_cast<unsigned char*>(
                reserve(nullptr, kBatchRunPages * guardPage, MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
            CHECK(batchXmemVa != nullptr);
            CHECK(mapPhys(batchXmemVa, kBatchRunPages, batchPfns) == batchXmemVa);
            for (size_t k = 0u; k < kBatchRunPages; ++k) {
                batchXmemVa[k * guardPage] = static_cast<unsigned char>(0x10u + k);
            }

            const uint64_t batchXmemBase = reinterpret_cast<uint64_t>(batchXmemVa);
            Guard::XmemMappedPageGuardProof batchProofs[kBatchRunPages]{};
            uint64_t batchXmemEpoch = 0ull;
            bool batchSawPrivate = true;
            const size_t xmemArmedCount = guard.TryArmContiguousXmemSingleAliasRun(
                batchXmemBase, kBatchRunPages, batchProofs, batchXmemEpoch, &batchSawPrivate);
            CHECK(!batchSawPrivate && xmemArmedCount == kBatchRunPages && batchXmemEpoch != 0ull);
            for (size_t k = 0u; k < kBatchRunPages; ++k) {
                const uint64_t pg = batchXmemBase + k * guardPage;
                CHECK(batchProofs[k].primaryPage == pg && batchProofs[k].writableAliasCount == 1u);
                uint64_t obsBatchGen = batchProofs[k].observedGlobalMapGen;
                CHECK(guard.IsXmemMappedPageStillClean(
                    batchProofs[k].primaryPage, batchProofs[k].pfnSlot, batchXmemEpoch,
                    batchProofs[k].physicalId, batchProofs[k].sectionMapEpoch,
                    batchProofs[k].writableAliasCount, batchProofs[k].aliasSetHash, obsBatchGen));
            }
            // Fault ONLY page 2 via CPU write; pages 0, 1, 3 must remain armed & clean.
            batchXmemVa[2u * guardPage + 16u] = 0xFEu;
            CHECK(!guard.IsPageStillClean(batchXmemBase + 2u * guardPage, batchProofs[2].pfnSlot, batchXmemEpoch));
            CHECK(guard.IsPageStillClean(batchXmemBase + 0u * guardPage, batchProofs[0].pfnSlot, batchXmemEpoch));
            CHECK(guard.IsPageStillClean(batchXmemBase + 1u * guardPage, batchProofs[1].pfnSlot, batchXmemEpoch));
            CHECK(guard.IsPageStillClean(batchXmemBase + 3u * guardPage, batchProofs[3].pfnSlot, batchXmemEpoch));
            guard.DisarmRange(batchXmemBase, kBatchRunPages * guardPage);
            CHECK(mapPhys(batchXmemVa, kBatchRunPages, nullptr) == batchXmemVa);
            CHECK(VirtualFree(batchXmemVa, 0, MEM_RELEASE));
            CHECK(freePhys(kBatchRunPages, batchPfns));

            // MEM_PRIVATE contiguous batch arming (1 VirtualProtect for 4 private 64 KiB pages).
            auto* const batchPrivVa = static_cast<unsigned char*>(
                VirtualAlloc(nullptr, kBatchRunPages * guardPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            CHECK(batchPrivVa != nullptr);
            for (size_t k = 0u; k < kBatchRunPages; ++k) {
                batchPrivVa[k * guardPage] = static_cast<unsigned char>(0x20u + k);
            }
            const uint64_t batchPrivBase = reinterpret_cast<uint64_t>(batchPrivVa);
            uint64_t privAllocOut = 0ull;
            uint64_t privBatchEpoch = 0ull;
            const size_t privArmedCount = guard.TryArmContiguousPrivateRun(
                batchPrivBase, kBatchRunPages, privAllocOut, privBatchEpoch);
            CHECK(privArmedCount == kBatchRunPages && privAllocOut != 0ull && privBatchEpoch != 0ull);
            for (size_t k = 0u; k < kBatchRunPages; ++k) {
                CHECK(guard.IsPrivatePageStillClean(
                    batchPrivBase + k * guardPage, privAllocOut, privBatchEpoch));
            }
            // Fault ONLY page 1; pages 0, 2, 3 remain armed & clean.
            batchPrivVa[1u * guardPage + 32u] = 0xEDu;
            CHECK(!guard.IsPrivatePageStillClean(batchPrivBase + 1u * guardPage, privAllocOut, privBatchEpoch));
            CHECK(guard.IsPrivatePageStillClean(batchPrivBase + 0u * guardPage, privAllocOut, privBatchEpoch));
            CHECK(guard.IsPrivatePageStillClean(batchPrivBase + 2u * guardPage, privAllocOut, privBatchEpoch));
            CHECK(guard.IsPrivatePageStillClean(batchPrivBase + 3u * guardPage, privAllocOut, privBatchEpoch));
            guard.DisarmRange(batchPrivBase, kBatchRunPages * guardPage);
            CHECK(VirtualFree(batchPrivVa, 0, MEM_RELEASE));
            std::puts("PASS: Phase 9A batched contiguous VirtualProtect RO-guard arming (XMem & MEM_PRIVATE)");
        }

        // (g) Multi-threaded concurrent writer + 3-alias XMem arm/disarm race stress:
        //     Verifies zero orphaned PAGE_READONLY pages and zero unhandled 0xC0000005
        //     when writers hammer all 3 aliases simultaneously during mid-arm faults,
        //     rollbacks, explicit DisarmRange, and rapid disarm->re-arm transitions.
        {
            constexpr size_t kStressPages = 4u;
            constexpr size_t kStressAliases = 3u;
            ULONG_PTR stressPfns[kStressPages]{};
            ULONG_PTR stressPfnCount = kStressPages;
            CHECK(allocPhys(0x180ull, &stressPfnCount, stressPfns) && stressPfnCount == kStressPages);
            unsigned char* stressViews[kStressPages][kStressAliases]{};
            for (size_t p = 0u; p < kStressPages; ++p) {
                for (size_t a = 0u; a < kStressAliases; ++a) {
                    stressViews[p][a] = static_cast<unsigned char*>(
                        reserve(nullptr, guardPage, MEM_RESERVE | mem64k, 0x21ull, PAGE_READWRITE));
                    CHECK(stressViews[p][a] != nullptr);
                    CHECK(mapPhys(stressViews[p][a], 1u, &stressPfns[p]) == stressViews[p][a]);
                    stressViews[p][a][0] = 0x01u;
                }
            }
            std::atomic<bool> stopStress{false};
            std::atomic<uint64_t> totalWrites{0ull};
            std::atomic<uint64_t> totalArms{0ull};
            std::atomic<uint64_t> totalDisarms{0ull};
            std::barrier stressStart(6);
            std::thread writers[4];
            for (size_t w = 0u; w < 4u; ++w) {
                writers[w] = std::thread([&, w]() {
                    stressStart.arrive_and_wait();
                    uint64_t localWrites = 0ull;
                    uint32_t rng = static_cast<uint32_t>(0x9E3779B9u * (w + 1u));
                    while (!stopStress.load(std::memory_order_relaxed)) {
                        rng ^= rng << 13u;
                        rng ^= rng >> 17u;
                        rng ^= rng << 5u;
                        const size_t p = static_cast<size_t>(rng % kStressPages);
                        const size_t a = static_cast<size_t>((rng >> 4u) % kStressAliases);
                        const size_t off = static_cast<size_t>((rng >> 8u) & 0xFFFCu);
                        stressViews[p][a][off] = static_cast<unsigned char>(localWrites & 0xFFu);
                        ++localWrites;
                    }
                    totalWrites.fetch_add(localWrites, std::memory_order_relaxed);
                });
            }
            std::thread armers[2];
            for (size_t t = 0u; t < 2u; ++t) {
                armers[t] = std::thread([&, t]() {
                    stressStart.arrive_and_wait();
                    uint64_t localArms = 0ull;
                    uint64_t localDisarms = 0ull;
                    uint32_t step = static_cast<uint32_t>(t);
                    while (!stopStress.load(std::memory_order_relaxed)) {
                        const size_t p = static_cast<size_t>(step % kStressPages);
                        const size_t a = static_cast<size_t>((step / kStressPages) % kStressAliases);
                        const uint64_t va = reinterpret_cast<uint64_t>(stressViews[p][a]);
                        Guard::XmemMappedPageGuardProof proof{};
                        uint64_t ep = 0ull;
                        if (guard.TryArmXmemMappedPage(va, proof, ep)) {
                            ++localArms;
                            uint64_t obsGen = proof.observedGlobalMapGen;
                            (void)guard.IsXmemMappedPageStillClean(
                                proof.primaryPage, proof.pfnSlot, ep,
                                proof.physicalId, proof.sectionMapEpoch,
                                proof.writableAliasCount, proof.aliasSetHash, obsGen);
                        }
                        if ((step & 3u) == 0u) {
                            guard.DisarmRange(va, guardPage);
                            ++localDisarms;
                        }
                        ++step;
                    }
                    totalArms.fetch_add(localArms, std::memory_order_relaxed);
                    totalDisarms.fetch_add(localDisarms, std::memory_order_relaxed);
                });
            }
            Sleep(300);
            stopStress.store(true, std::memory_order_release);
            for (auto& th : armers) th.join();
            for (auto& th : writers) th.join();

            for (size_t p = 0u; p < kStressPages; ++p) {
                for (size_t a = 0u; a < kStressAliases; ++a) {
                    guard.DisarmRange(reinterpret_cast<uint64_t>(stressViews[p][a]), guardPage);
                }
            }
            // Verify zero orphaned PAGE_READONLY pages remain across all 3 aliases.
            for (size_t p = 0u; p < kStressPages; ++p) {
                for (size_t a = 0u; a < kStressAliases; ++a) {
                    MEMORY_BASIC_INFORMATION postMbi{};
                    CHECK(VirtualQuery(stressViews[p][a], &postMbi, sizeof(postMbi)) == sizeof(postMbi));
                    CHECK((postMbi.Protect & 0xFFu) == PAGE_READWRITE);
                    stressViews[p][a][128] = 0xCCu;
                }
            }
            CHECK(totalWrites.load(std::memory_order_relaxed) > 0ull);
            CHECK(totalDisarms.load(std::memory_order_relaxed) > 0ull);

            for (size_t p = 0u; p < kStressPages; ++p) {
                for (size_t a = 0u; a < kStressAliases; ++a) {
                    CHECK(mapPhys(stressViews[p][a], 1u, nullptr) == stressViews[p][a]);
                    CHECK(VirtualFree(stressViews[p][a], 0, MEM_RELEASE));
                }
            }
            CHECK(freePhys(kStressPages, stressPfns));
            std::puts("PASS: multi-threaded concurrent writer + 3-alias XMem RO-guard arm/disarm stress");
        }

        CHECK(mapPhys(vaUnrelated, 1u, nullptr) == vaUnrelated);
        for (size_t i = 0u; i < kOverAliases; ++i) {
            CHECK(VirtualFree(aliasVas[i], 0, MEM_RELEASE));
        }
        CHECK(VirtualFree(vaUnrelated, 0, MEM_RELEASE));
        CHECK(freePhys(3u, pfns));
        std::puts("PASS: certified XMem MEM_MAPPED RO-guard 1/2/3-alias ring, stale-peer disarm, >8-alias fail-closed, unrelated-remap, and A-B-A epoch");
    }
    return 0;
}

int TestXmemRadixDrainMultiConsumer(std::string_view xmemPath)
{
    constexpr size_t subPage = ScarlettWriteWatchJournal::kSubPageBytes;
    using Range = ScarlettWriteWatchJournal::DirtyRange;

    HMODULE const xmem = LoadXMemDllCached(xmemPath);
    using PfnXMemVirtAlloc = PVOID (WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    const auto xmemVirtAlloc = xmem
        ? std::bit_cast<PfnXMemVirtAlloc>(GetProcAddress(xmem, "XMemVirtualAlloc"))
        : nullptr;
    CHECK(xmem && xmemVirtAlloc);

    constexpr SIZE_T kShareBytes = 128u * 1024u;
    constexpr DWORD kXbox64kPages = 0x20000000u;
    constexpr ULONGLONG kXboxGraphics40Bit = 0x3ull;
    auto* const bufA = static_cast<unsigned char*>(
        xmemVirtAlloc(nullptr, kShareBytes, MEM_RESERVE | MEM_COMMIT | kXbox64kPages,
                      kXboxGraphics40Bit, PAGE_READWRITE));
    auto* const bufB = static_cast<unsigned char*>(
        xmemVirtAlloc(nullptr, kShareBytes, MEM_RESERVE | MEM_COMMIT | kXbox64kPages,
                      kXboxGraphics40Bit, PAGE_READWRITE));
    CHECK(bufA != nullptr && bufB != nullptr);
    bufA[0] = 0x11u;
    bufB[0] = 0x22u;
    const uint64_t shareVaA = reinterpret_cast<uint64_t>(bufA);
    const uint64_t shareVaB = reinterpret_cast<uint64_t>(bufB);
    const pc_compat::ScarlettWriteWatchJournal::XmemPageRange bothRanges[2] = {
        {static_cast<uintptr_t>(shareVaA), static_cast<uintptr_t>(shareVaA + kShareBytes)},
        {static_cast<uintptr_t>(shareVaB), static_cast<uintptr_t>(shareVaB + kShareBytes)},
    };
    auto& sharedJournal = ScarlettWriteWatchJournal::SharedInstance();
    auto& sharedRadix = pc_compat::UmaPageEpochRadix::SharedInstance();
    const uint64_t baseRadixEp = sharedJournal.DrainXmemRangesToRadix(bothRanges);
    CHECK(baseRadixEp != 0ull);
    const uint64_t baseJournalEp = sharedJournal.CurrentEpoch();

    // Mutate page 0 of bufA and page 3 of bufB.
    bufA[0] = 0x33u;
    bufB[3u * subPage] = 0x44u;

    uint64_t drainedRanges = 0ull;
    uint64_t drainedStripes = 0ull;
    const uint64_t postRadixEp = sharedJournal.DrainXmemRangesToRadix(
        bothRanges, &drainedRanges, &drainedStripes);
    CHECK(postRadixEp > baseRadixEp);
    CHECK(drainedRanges >= 2ull && drainedStripes >= 2ull);

    // Consumer 1 (UMA buffers): observes exact dirty 4 KiB pages in UmaPageEpochRadix.
    CHECK(sharedRadix.RangeMaxEpoch(shareVaA, subPage) > baseRadixEp);
    CHECK(sharedRadix.RangeMaxEpoch(shareVaA + subPage, kShareBytes - subPage) <= baseRadixEp);
    CHECK(sharedRadix.RangeMaxEpoch(shareVaB + 3u * subPage, subPage) > baseRadixEp);
    CHECK(sharedRadix.RangeMaxEpoch(shareVaB, 3u * subPage) <= baseRadixEp);

    // Consumer 2 (flat-memory arena / texture journal): STILL observes every dirty page
    // after DrainXmemRangesToRadix already reset OS WriteWatch bits!
    std::vector<Range> dirtyA;
    std::vector<Range> dirtyB;
    uint64_t obsA = 0ull;
    uint64_t obsB = 0ull;
    CHECK(sharedJournal.QueryDirtySubPagesDetailed(bufA, kShareBytes, baseJournalEp, dirtyA, obsA) == QueryStatus::Ok);
    CHECK(sharedJournal.QueryDirtySubPagesDetailed(bufB, kShareBytes, baseJournalEp, dirtyB, obsB) == QueryStatus::Ok);
    bool foundA0 = false;
    for (const auto& r : dirtyA) {
        if (r.offsetBytes == 0u && r.sizeBytes >= subPage) foundA0 = true;
    }
    bool foundB3 = false;
    for (const auto& r : dirtyB) {
        if (r.offsetBytes <= 3u * subPage && r.offsetBytes + r.sizeBytes >= 4u * subPage) foundB3 = true;
    }
    CHECK(foundA0 && foundB3);

    // Subsequent drain with no new writes resets cleanly with 0 dirty stripes.
    uint64_t cleanStripes = 999ull;
    const uint64_t cleanEp = sharedJournal.DrainXmemRangesToRadix(
        bothRanges, nullptr, &cleanStripes);
    CHECK(cleanEp >= postRadixEp && cleanStripes == 0ull);

    // Phase 8A: Range-scoped DrainXmemRangesToRadix drains ONLY requested spans,
    // coalesces overlapping spans, leaves unrelated regions untouched, and mirrors
    // dirty pages into both UmaPageEpochRadix and journal stripe history.
    const uint64_t rangeBaseRadixEp = sharedRadix.CurrentEpoch();
    const uint64_t rangeBaseJournalEp = sharedJournal.CurrentEpoch();
    bufA[subPage] = 0x55u;
    bufB[2u * subPage] = 0x66u;

    const pc_compat::ScarlettWriteWatchJournal::XmemPageRange rangeA[2] = {
        {static_cast<uintptr_t>(shareVaA), static_cast<uintptr_t>(shareVaA + 2u * subPage)},
        {static_cast<uintptr_t>(shareVaA + subPage), static_cast<uintptr_t>(shareVaA + kShareBytes)},
    };
    uint64_t rangesQueriedA = 0ull;
    uint64_t dirtyStripesA = 0ull;
    const uint64_t postRangeAEp = sharedJournal.DrainXmemRangesToRadix(
        rangeA, &rangesQueriedA, &dirtyStripesA);
    CHECK(postRangeAEp > rangeBaseRadixEp);
    CHECK(rangesQueriedA == 1ull && dirtyStripesA == 1ull);
    CHECK(sharedRadix.RangeMaxEpoch(shareVaA + subPage, subPage) > rangeBaseRadixEp);
    CHECK(sharedRadix.RangeMaxEpoch(shareVaA, subPage) <= rangeBaseRadixEp);
    // bufB was outside rangeA and must not have been scanned/stamped yet.
    CHECK(sharedRadix.RangeMaxEpoch(shareVaB + 2u * subPage, subPage) <= rangeBaseRadixEp);

    std::vector<Range> dirtyRangeA;
    uint64_t obsRangeA = 0ull;
    CHECK(sharedJournal.QueryDirtySubPagesDetailed(bufA, kShareBytes, rangeBaseJournalEp, dirtyRangeA, obsRangeA) ==
          QueryStatus::Ok);
    bool foundA1 = false;
    for (const auto& r : dirtyRangeA) {
        if (r.offsetBytes <= subPage && r.offsetBytes + r.sizeBytes >= 2u * subPage) foundA1 = true;
    }
    CHECK(foundA1);

    // Clean re-drain of rangeA performs zero dirty resets.
    uint64_t rangesQueriedClean = 0ull;
    uint64_t dirtyStripesClean = 99ull;
    static_cast<void>(sharedJournal.DrainXmemRangesToRadix(
        rangeA, &rangesQueriedClean, &dirtyStripesClean));
    CHECK(rangesQueriedClean == 1ull && dirtyStripesClean == 0ull);

    // Now drain rangeB and confirm bufB page 2 is captured.
    const pc_compat::ScarlettWriteWatchJournal::XmemPageRange rangeB[1] = {
        {static_cast<uintptr_t>(shareVaB), static_cast<uintptr_t>(shareVaB + kShareBytes)},
    };
    uint64_t rangesQueriedB = 0ull;
    uint64_t dirtyStripesB = 0ull;
    const uint64_t postRangeBEp = sharedJournal.DrainXmemRangesToRadix(
        rangeB, &rangesQueriedB, &dirtyStripesB);
    CHECK(postRangeBEp > postRangeAEp);
    CHECK(rangesQueriedB == 1ull && dirtyStripesB == 1ull);
    CHECK(sharedRadix.RangeMaxEpoch(shareVaB + 2u * subPage, subPage) > rangeBaseRadixEp);

    // Empty range list performs 0 queries.
    uint64_t rangesQueriedEmpty = 99ull;
    uint64_t dirtyStripesEmpty = 99ull;
    bool emptyAllOk = false;
    static_cast<void>(sharedJournal.DrainXmemRangesToRadix(
        {}, &rangesQueriedEmpty, &dirtyStripesEmpty, &emptyAllOk));
    CHECK(rangesQueriedEmpty == 0ull && dirtyStripesEmpty == 0ull && emptyAllOk);

    // Phase 8.5A: Same-VAD compact gap (<= 256 KiB) coalescing merges disjoint
    // buffers inside one XMemVirtualAlloc allocation into a single GetWriteWatch
    // query, while distinct VAD allocations never merge.
    {
        constexpr SIZE_T kCoalesceVadBytes = 512u * 1024u;
        constexpr uintptr_t kStripeSize2M = 2u * 1024u * 1024u;
        auto* const vadBuf = static_cast<unsigned char*>(
            xmemVirtAlloc(nullptr, kCoalesceVadBytes, MEM_RESERVE | MEM_COMMIT | kXbox64kPages,
                          kXboxGraphics40Bit, PAGE_READWRITE));
        CHECK(vadBuf != nullptr);
        const uintptr_t vadAllocVa = reinterpret_cast<uintptr_t>(vadBuf);
        // Pick a 256 KiB half guaranteed not to straddle a 2 MiB journal stripe boundary.
        const SIZE_T halfOff =
            ((vadAllocVa / kStripeSize2M) == ((vadAllocVa + 256u * 1024u - 1u) / kStripeSize2M))
                ? 0u
                : (256u * 1024u);
        unsigned char* const halfBuf = vadBuf + halfOff;
        const uintptr_t halfVa = vadAllocVa + halfOff;
        halfBuf[0] = 0x01u;
        halfBuf[192u * 1024u] = 0x02u;

        MEMORY_BASIC_INFORMATION vadMbi{};
        CHECK(VirtualQuery(halfBuf, &vadMbi, sizeof(vadMbi)) == sizeof(vadMbi));
        const uintptr_t vadBase = reinterpret_cast<uintptr_t>(vadMbi.AllocationBase);
        CHECK(vadBase != 0u);

        // Prime-drain the 256 KiB window so it starts clean.
        const pc_compat::ScarlettWriteWatchJournal::XmemPageRange primeVad[1] = {
            {halfVa, halfVa + 256u * 1024u, vadBase},
        };
        bool primeOk = false;
        const uint64_t preVadEp = sharedJournal.DrainXmemRangesToRadix(
            primeVad, nullptr, nullptr, &primeOk);
        CHECK(primeOk && preVadEp != 0ull);

        // Dirty two disjoint 4 KiB slices separated by 188 KiB (<= 256 KiB).
        halfBuf[0] = 0x77u;
        halfBuf[192u * 1024u] = 0x88u;
        const pc_compat::ScarlettWriteWatchJournal::XmemPageRange sameVadSpans[2] = {
            {halfVa, halfVa + subPage, vadBase},
            {halfVa + 192u * 1024u, halfVa + 192u * 1024u + subPage, vadBase},
        };
        uint64_t sameVadQueried = 0ull;
        uint64_t sameVadDirty = 0ull;
        bool sameVadAllOk = false;
        const uint64_t postVadEp = sharedJournal.DrainXmemRangesToRadix(
            sameVadSpans, &sameVadQueried, &sameVadDirty, &sameVadAllOk);
        CHECK(sameVadAllOk && postVadEp > preVadEp);
        CHECK(sameVadQueried == 1ull && sameVadDirty == 1ull);
        CHECK(sharedRadix.RangeMaxEpoch(static_cast<uint64_t>(halfVa), subPage) > preVadEp);
        CHECK(sharedRadix.RangeMaxEpoch(
            static_cast<uint64_t>(halfVa + 192u * 1024u), subPage) > preVadEp);
        CHECK(sharedRadix.RangeMaxEpoch(
            static_cast<uint64_t>(halfVa + subPage), 192u * 1024u - subPage) <= preVadEp);

        // Distinct VAD allocations (bufA vs bufB) must NOT coalesce even when nearby.
        MEMORY_BASIC_INFORMATION mbiA{};
        MEMORY_BASIC_INFORMATION mbiB{};
        CHECK(VirtualQuery(bufA, &mbiA, sizeof(mbiA)) == sizeof(mbiA));
        CHECK(VirtualQuery(bufB, &mbiB, sizeof(mbiB)) == sizeof(mbiB));
        const uintptr_t vadBaseA = reinterpret_cast<uintptr_t>(mbiA.AllocationBase);
        const uintptr_t vadBaseB = reinterpret_cast<uintptr_t>(mbiB.AllocationBase);
        CHECK(vadBaseA != 0u && vadBaseB != 0u && vadBaseA != vadBaseB);
        const pc_compat::ScarlettWriteWatchJournal::XmemPageRange diffVadSpans[2] = {
            {static_cast<uintptr_t>(shareVaA), static_cast<uintptr_t>(shareVaA + subPage), vadBaseA},
            {static_cast<uintptr_t>(shareVaB), static_cast<uintptr_t>(shareVaB + subPage), vadBaseB},
        };
        uint64_t diffVadQueried = 0ull;
        bool diffVadAllOk = false;
        uint8_t diffVadSpanOk[2]{0u, 0u};
        static_cast<void>(sharedJournal.DrainXmemRangesToRadix(
            diffVadSpans, &diffVadQueried, nullptr, &diffVadAllOk, diffVadSpanOk));
        CHECK(diffVadAllOk && diffVadQueried == 2ull &&
              diffVadSpanOk[0] == 1u && diffVadSpanOk[1] == 1u);

        // Phase 9A: Per-span success mask isolates a freed/invalid span so
        // healthy sibling spans in the same submit batch keep preDrained.
        void* const plainNoWw = VirtualAlloc(nullptr, subPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        CHECK(plainNoWw != nullptr);
        const uintptr_t plainNoWwVa = reinterpret_cast<uintptr_t>(plainNoWw);
        const pc_compat::ScarlettWriteWatchJournal::XmemPageRange mixedSpans[2] = {
            {static_cast<uintptr_t>(shareVaA), static_cast<uintptr_t>(shareVaA + subPage), vadBaseA},
            {plainNoWwVa, plainNoWwVa + subPage, plainNoWwVa},
        };
        bool mixedAllOk = true;
        uint8_t mixedSpanOk[2]{0u, 0u};
        static_cast<void>(sharedJournal.DrainXmemRangesToRadix(
            mixedSpans, nullptr, nullptr, &mixedAllOk, mixedSpanOk));
        CHECK(!mixedAllOk && mixedSpanOk[0] == 1u && mixedSpanOk[1] == 0u);
        CHECK(VirtualFree(plainNoWw, 0, MEM_RELEASE));

        CHECK(VirtualFree(vadBuf, 0, MEM_RELEASE));
    }

    // Phase 10A: Multi-stripe (> 2 MiB) DrainXmemRangesToRadix collapses a 6 MiB
    // XMem WriteWatch span into ONE single kernel GetWriteWatch syscall while
    // stamping exact dirty pages in both UmaPageEpochRadix and stripe history.
    {
        constexpr SIZE_T kMultiBytes = 6u * 1024u * 1024u;
        auto* const multiBuf = static_cast<unsigned char*>(
            xmemVirtAlloc(nullptr, kMultiBytes, MEM_RESERVE | MEM_COMMIT | kXbox64kPages,
                          kXboxGraphics40Bit, PAGE_READWRITE));
        CHECK(multiBuf != nullptr);
        const uintptr_t multiVa = reinterpret_cast<uintptr_t>(multiBuf);
        MEMORY_BASIC_INFORMATION multiMbi{};
        CHECK(VirtualQuery(multiBuf, &multiMbi, sizeof(multiMbi)) == sizeof(multiMbi));
        const uintptr_t multiVad = reinterpret_cast<uintptr_t>(multiMbi.AllocationBase);
        const pc_compat::ScarlettWriteWatchJournal::XmemPageRange multiSpan[1] = {
            {multiVa, multiVa + kMultiBytes, multiVad},
        };
        bool multiPrimeOk = false;
        const uint64_t multiPreRadix = sharedJournal.DrainXmemRangesToRadix(
            multiSpan, nullptr, nullptr, &multiPrimeOk);
        CHECK(multiPrimeOk && multiPreRadix != 0ull);
        const uint64_t multiPreJournal = sharedJournal.CurrentEpoch();

        multiBuf[0] = 0xA1u;
        multiBuf[4u * 1024u * 1024u + subPage] = 0xB2u;
        uint64_t multiQueried = 0ull;
        uint64_t multiDirty = 0ull;
        bool multiAllOk = false;
        const uint64_t multiPostRadix = sharedJournal.DrainXmemRangesToRadix(
            multiSpan, &multiQueried, &multiDirty, &multiAllOk);
        CHECK(multiAllOk && multiQueried == 1ull && multiDirty == 1ull &&
              multiPostRadix > multiPreRadix);
        CHECK(sharedRadix.RangeMaxEpoch(static_cast<uint64_t>(multiVa), subPage) > multiPreRadix);
        CHECK(sharedRadix.RangeMaxEpoch(
            static_cast<uint64_t>(multiVa + 4u * 1024u * 1024u + subPage), subPage) > multiPreRadix);
        CHECK(sharedRadix.RangeMaxEpoch(
            static_cast<uint64_t>(multiVa + 2u * 1024u * 1024u), 64u * 1024u) <= multiPreRadix);

        std::vector<Range> multiJournalDirty;
        uint64_t multiObs = 0ull;
        CHECK(sharedJournal.QueryDirtySubPagesDetailed(
            multiBuf, kMultiBytes, multiPreJournal, multiJournalDirty, multiObs) ==
              QueryStatus::Ok);
        bool sawStart = false;
        bool sawTail = false;
        for (const auto& r : multiJournalDirty) {
            if (r.offsetBytes == 0u && r.sizeBytes >= subPage) sawStart = true;
            if (r.offsetBytes <= 4u * 1024u * 1024u + subPage &&
                r.offsetBytes + r.sizeBytes >= 4u * 1024u * 1024u + 2u * subPage) {
                sawTail = true;
            }
        }
        CHECK(sawStart && sawTail);

        // Phase 10.5A: Subsequent clean 6 MiB probe completes in 1 read-only syscall (0 dirty).
        uint64_t cleanQueried = 0ull;
        uint64_t cleanDirty = 0ull;
        bool cleanOk = false;
        const uint64_t cleanPostRadix = sharedJournal.DrainXmemRangesToRadix(
            multiSpan, &cleanQueried, &cleanDirty, &cleanOk);
        CHECK(cleanOk && cleanQueried == 1ull && cleanDirty == 0ull &&
              cleanPostRadix >= multiPostRadix);
        CHECK(VirtualFree(multiBuf, 0, MEM_RELEASE));

        // Phase 11A: Same-VAD bounding read-only clean probe across >= 2 disjoint
        // (> 2 MiB kMaxSameVadGapBytes) spans proves all clean in 1 syscall AND
        // never falsely resets dirty pages in unqueried gaps.
        constexpr SIZE_T kVadTotalBytes = 6u * 1024u * 1024u;
        auto* const vadBoundBuf = static_cast<unsigned char*>(
            xmemVirtAlloc(nullptr, kVadTotalBytes, MEM_RESERVE | MEM_COMMIT | kXbox64kPages,
                          kXboxGraphics40Bit, PAGE_READWRITE));
        CHECK(vadBoundBuf != nullptr);
        const uintptr_t vadBoundVa = reinterpret_cast<uintptr_t>(vadBoundBuf);
        MEMORY_BASIC_INFORMATION vadBoundMbi{};
        CHECK(VirtualQuery(vadBoundBuf, &vadBoundMbi, sizeof(vadBoundMbi)) == sizeof(vadBoundMbi));
        const uintptr_t vadBoundBase = reinterpret_cast<uintptr_t>(vadBoundMbi.AllocationBase);
        CHECK(ResetWriteWatch(vadBoundBuf, kVadTotalBytes) == 0u);
        constexpr SIZE_T kSpanSz = 64u * 1024u;
        constexpr SIZE_T kStrideSz = 2560u * 1024u; // 2.4375 MiB gap (> 2 MiB merge threshold)
        const std::array<pc_compat::ScarlettWriteWatchJournal::XmemPageRange, 3u> vadSpans{{
            {vadBoundVa + 0u * kStrideSz, vadBoundVa + 0u * kStrideSz + kSpanSz, vadBoundBase},
            {vadBoundVa + 1u * kStrideSz, vadBoundVa + 1u * kStrideSz + kSpanSz, vadBoundBase},
            {vadBoundVa + 2u * kStrideSz, vadBoundVa + 2u * kStrideSz + kSpanSz, vadBoundBase},
        }};
        // All clean: bounding probe handles all 3 disjoint spans in 1 read-only syscall.
        uint64_t vadQueried = 0ull, vadDirty = 0ull;
        bool vadOk = false;
        (void)sharedJournal.DrainXmemRangesToRadix(vadSpans, &vadQueried, &vadDirty, &vadOk);
        CHECK(vadOk && vadQueried == 1ull && vadDirty == 0ull);

        // Phase 12A/13A: Write inside the unqueried >2 MiB gap (+1 MiB):
        // Fused SampleMultiStripeXmem probes and drains [grpStart, grpEnd) under
        // ONE stripe-lock acquisition (vadQueried == 1) stamping the gap page into
        // BOTH UmaPageEpochRadix AND journal stripe history (zero lost dirty writes),
        // so the subsequent submit returns AllClean in 1 read-only syscall!
        constexpr SIZE_T kGapOff = 1024u * 1024u;
        const uint64_t radixBeforeGap =
            pc_compat::UmaPageEpochRadix::SharedInstance().CurrentEpoch();
        const uint64_t journalBeforeGap = sharedJournal.CurrentEpoch();
        vadBoundBuf[kGapOff + 16u] = 0x5Au;
        vadQueried = 0ull;
        vadDirty = 0ull;
        vadOk = false;
        (void)sharedJournal.DrainXmemRangesToRadix(vadSpans, &vadQueried, &vadDirty, &vadOk);
        CHECK(vadOk && vadQueried == 1ull && vadDirty >= 1ull);
        CHECK(pc_compat::UmaPageEpochRadix::SharedInstance().RangeMaxEpoch(
            static_cast<uint64_t>(vadBoundVa + kGapOff), 4096ull) > radixBeforeGap);
        std::vector<Range> gapJournalDirty;
        uint64_t gapObs = 0ull;
        CHECK(sharedJournal.QueryDirtySubPagesDetailed(
            vadBoundBuf + kGapOff, kSpanSz, journalBeforeGap, gapJournalDirty, gapObs) ==
              QueryStatus::Ok);
        CHECK(!gapJournalDirty.empty() && gapJournalDirty[0].offsetBytes == 0u);
        // Subsequent clean drain completes in 1 read-only syscall (no O(N^2) re-probe!).
        vadQueried = 0ull;
        vadDirty = 0ull;
        vadOk = false;
        (void)sharedJournal.DrainXmemRangesToRadix(vadSpans, &vadQueried, &vadDirty, &vadOk);
        CHECK(vadOk && vadQueried == 1ull && vadDirty == 0ull);

        // Write inside queried span 1 (+2.5 MiB + 4 KiB): must be detected and stamped!
        vadBoundBuf[kStrideSz + 4096u] = 0xA5u;
        const uint64_t radixBeforeSpanDirty =
            pc_compat::UmaPageEpochRadix::SharedInstance().CurrentEpoch();
        vadQueried = 0ull;
        vadDirty = 0ull;
        vadOk = false;
        (void)sharedJournal.DrainXmemRangesToRadix(vadSpans, &vadQueried, &vadDirty, &vadOk);
        CHECK(vadOk && vadDirty >= 1ull &&
              pc_compat::UmaPageEpochRadix::SharedInstance().RangeMaxEpoch(
                  static_cast<uint64_t>(vadBoundVa + kStrideSz + 4096u), 4096ull) > radixBeforeSpanDirty);
        CHECK(VirtualFree(vadBoundBuf, 0, MEM_RELEASE));
        std::puts("PASS: Phase 11A DrainXmemRangesToRadix same-VAD bounding clean probe preserves unqueried gaps");

        // Phase 10.5A: Uncommitted MEM_RESERVE pages report outSkipUnarmablePages in one shot.
        if (pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
            constexpr SIZE_T kResPages = 4u;
            auto* const resBuf = VirtualAlloc(
                nullptr, kResPages * 65536u, MEM_RESERVE, PAGE_NOACCESS);
            CHECK(resBuf != nullptr);
            std::array<pc_compat::ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof, kResPages> resProofs{};
            uint64_t resEpoch = 0ull;
            bool resSawPriv = false;
            size_t resSkipUnarmable = 0u;
            const size_t resArmed =
                pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().TryArmContiguousXmemSingleAliasRun(
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resBuf)),
                    kResPages,
                    resProofs,
                    resEpoch,
                    &resSawPriv,
                    &resSkipUnarmable);
            CHECK(resArmed == 0u && !resSawPriv && resSkipUnarmable == kResPages);
            CHECK(VirtualFree(resBuf, 0, MEM_RELEASE));
        }
    }

    CHECK(VirtualFree(bufA, 0, MEM_RELEASE));
    CHECK(VirtualFree(bufB, 0, MEM_RELEASE));
    std::puts("PASS: Phase 7A/8A/8.5A/9A/10A DrainXmemRangesToRadix multi-consumer, multi-stripe & per-span mask");
    return 0;
}

int TestUmaPageEpochRadixAndStress()
{
    using Radix = pc_compat::UmaPageEpochRadix;
    using Stamp = Radix::ScopedStamp;
    auto radixPtr = std::make_unique<Radix>();
    auto& radix = *radixPtr;
    const uint64_t ep0 = radix.CurrentEpoch();
    CHECK(ep0 >= 1ull);

    // Verify 40-bit XMem VA, >40-bit host VA, and >47-bit overflow fail-closed.
    constexpr uint64_t kLowVa = 0x100000000ull;       // 4 GiB (inside 128 GiB cap)
    constexpr uint64_t kHighVa = 0x7FF612340000ull;   // >40-bit host VA
    constexpr uint64_t kOverVa = 0x800000000000ull;   // >= 128 TiB (overflow domain)
    CHECK(radix.RangeMaxEpoch(kLowVa, 65536ull) == 0ull);
    CHECK(radix.RangeMaxEpoch(kHighVa, 65536ull) == 0ull);

    constexpr uint64_t kLeafBoundary = kLowVa + Radix::kLeafBytes;
    uint64_t ep1 = 0ull;
    {
        const Stamp stamp(radix);
        ep1 = stamp.Epoch();
        void* const pages[] = {
            reinterpret_cast<void*>(kLowVa + 4096ull),
            reinterpret_cast<void*>(kLeafBoundary - 4096ull),
            reinterpret_cast<void*>(kLeafBoundary),
            reinterpret_cast<void*>(kHighVa + 8192ull),
        };
        radix.StampPagesBatch(pages, std::size(pages), ep1);
    }
    CHECK(radix.RangeMaxEpoch(kLowVa, 4096ull) == 0ull);
    CHECK(radix.RangeMaxEpoch(kLowVa + 4096ull, 4096ull) == ep1);
    CHECK(radix.RangeMaxEpoch(kLowVa, 65536ull) == ep1);
    CHECK(radix.RangeMaxEpoch(kLeafBoundary - 65536ull, 65536ull) == ep1);
    CHECK(radix.RangeMaxEpoch(kLeafBoundary, 65536ull) == ep1);
    CHECK(radix.RangeMaxEpoch(kLeafBoundary - 4096ull, 8192ull) == ep1);
    CHECK(radix.RangeMaxEpoch(kLeafBoundary - 8192ull, 4096ull) == 0ull);
    CHECK(radix.RangeMaxEpoch(kLeafBoundary + 4096ull, 4096ull) == 0ull);
    CHECK(radix.RangeMaxEpoch(kHighVa + 8192ull, 4096ull) == ep1);

    std::vector<uint64_t> dirtyVisited;
    radix.ForEachDirtyPageSince(kLowVa, 65536ull, ep0, [&](uint64_t pageVa, uint64_t) noexcept {
        dirtyVisited.push_back(pageVa);
    });
    CHECK(dirtyVisited.size() == 1u && dirtyVisited[0] == kLowVa + 4096ull);

    // Wait-free VEH StampRangeNoAlloc: pre-allocated leaf stamps directly without global bump;
    // unallocated leaf fails closed via globalEpoch_.
    constexpr uint64_t kPreAllocVa = 0x200000000ull;
    constexpr uint64_t kUnallocVa = 0x300000000ull;
    CHECK(radix.EnsureRangeAllocated(kPreAllocVa, 65536ull));
    const uint64_t globalBefore = radix.GlobalEpoch();
    {
        const Stamp stamp(radix);
        radix.StampRangeNoAlloc(kPreAllocVa, 65536ull, stamp.Epoch());
        CHECK(radix.GlobalEpoch() == globalBefore);
        CHECK(radix.RangeMaxEpoch(kPreAllocVa, 65536ull) == stamp.Epoch());
    }
    {
        const Stamp stamp(radix);
        radix.StampRangeNoAlloc(kUnallocVa, 4096ull, stamp.Epoch());
        CHECK(radix.GlobalEpoch() == stamp.Epoch());
        CHECK(radix.RangeMaxEpoch(kUnallocVa, 4096ull) == stamp.Epoch());
    }

    // Phase 8A: StampRangeExistingLeavesOnly allocates zero memory for untracked
    // DirectStorage/asset ranges and never bumps globalEpoch_, while stamping
    // already-pre-allocated buffer leaves accurately.
    {
        auto existRadixPtr = std::make_unique<pc_compat::UmaPageEpochRadix>();
        auto& existRadix = *existRadixPtr;
        constexpr uint64_t kTrackedVa = 0x500000000ull;
        constexpr uint64_t kUntrackedVa = 0x900000000ull; // different L0/L1 subtree
        CHECK(existRadix.EnsureRangeAllocated(kTrackedVa, 65536ull));
        const size_t bytesBefore = existRadix.EstimatedMemoryBytes();
        const uint64_t gBefore = existRadix.GlobalEpoch();

        {
            const Stamp stamp(existRadix);
            existRadix.StampRangeExistingLeavesOnly(
                kUntrackedVa, Radix::kMaxDirectStampRangeBytes, stamp.Epoch());
            CHECK(existRadix.EstimatedMemoryBytes() == bytesBefore);
            CHECK(existRadix.GlobalEpoch() == gBefore);
            CHECK(existRadix.RangeMaxEpoch(kTrackedVa, 65536ull) == 0ull);
        }
        {
            const Stamp stamp(existRadix);
            existRadix.StampRangeExistingLeavesOnly(kTrackedVa - 4096ull, 128ull * 1024ull, stamp.Epoch());
            CHECK(existRadix.EstimatedMemoryBytes() == bytesBefore);
            CHECK(existRadix.GlobalEpoch() == gBefore);
            CHECK(existRadix.RangeMaxEpoch(kTrackedVa, 65536ull) == stamp.Epoch());
        }
        // The next byte beyond the direct stamp limit cannot be silently ignored.
        {
            const Stamp stamp(existRadix);
            existRadix.StampRangeExistingLeavesOnly(
                kUntrackedVa, Radix::kMaxDirectStampRangeBytes + 1ull, stamp.Epoch());
            CHECK(existRadix.EstimatedMemoryBytes() == bytesBefore);
            CHECK(existRadix.GlobalEpoch() == stamp.Epoch());
        }
        std::puts("PASS: Phase 8A UmaPageEpochRadix::StampRangeExistingLeavesOnly zero-alloc");
    }

    // Injected leaf-allocation failures: a real nothrow failure at either
    // EnsureLeaf allocation point must fail closed (global epoch), retain
    // leaves allocated earlier in the same batch, and succeed on retry once
    // the injection is closed. Each scenario uses a fresh instance so the
    // allocation sequence counted by the seam is deterministic.
    {
        // StampPagesBatch, fresh scattered page: injected L1 failure.
        auto failRadixPtr = std::make_unique<Radix>();
        auto& failRadix = *failRadixPtr;
        constexpr uint64_t kFailVa = 0x600000000ull;
        const size_t failBytesBefore = failRadix.EstimatedMemoryBytes();
        uint64_t failEpoch = 0ull;
        {
            const Stamp stamp(failRadix);
            failEpoch = stamp.Epoch();
            failRadix.SetInjectedLeafAllocFailureForTest(0);
            void* const page = reinterpret_cast<void*>(kFailVa + 4096ull);
            failRadix.StampPagesBatch(&page, 1u, failEpoch);
        }
        failRadix.SetInjectedLeafAllocFailureForTest(-1);
        CHECK(failRadix.GlobalEpoch() == failEpoch);
        CHECK(failRadix.RangeMaxEpoch(kFailVa + 4096ull, 4096ull) == failEpoch);
        CHECK(failRadix.EstimatedMemoryBytes() == failBytesBefore);

        uint64_t failRetryEpoch = 0ull;
        {
            const Stamp stamp(failRadix);
            failRetryEpoch = stamp.Epoch();
            void* const page = reinterpret_cast<void*>(kFailVa + 4096ull);
            failRadix.StampPagesBatch(&page, 1u, failRetryEpoch);
        }
        CHECK(failRetryEpoch > failEpoch);
        CHECK(failRadix.RangeMaxEpoch(kFailVa + 4096ull, 4096ull) == failRetryEpoch);
        CHECK(failRadix.GlobalEpoch() == failEpoch);
    }
    {
        // StampPagesBatch across a leaf boundary: allow the L1 and first-leaf
        // allocations, fail the second leaf's L2 allocation mid-batch.
        auto crossRadixPtr = std::make_unique<Radix>();
        auto& crossRadix = *crossRadixPtr;
        constexpr uint64_t kCrossVa = 0x700000000ull; // leaf aligned
        constexpr uint64_t kCrossSecondVa = kCrossVa + Radix::kLeafBytes + 4096ull;
        const size_t crossBytesBefore = crossRadix.EstimatedMemoryBytes();
        uint64_t crossFailEpoch = 0ull;
        {
            const Stamp stamp(crossRadix);
            crossFailEpoch = stamp.Epoch();
            crossRadix.SetInjectedLeafAllocFailureForTest(2);
            void* const pages[] = {
                reinterpret_cast<void*>(kCrossVa + 4096ull),
                reinterpret_cast<void*>(kCrossSecondVa),
            };
            crossRadix.StampPagesBatch(pages, std::size(pages), crossFailEpoch);
        }
        crossRadix.SetInjectedLeafAllocFailureForTest(-1);
        CHECK(crossRadix.GlobalEpoch() == crossFailEpoch);
        CHECK(crossRadix.RangeMaxEpoch(kCrossVa + 4096ull, 4096ull) == crossFailEpoch);
        CHECK(crossRadix.RangeMaxEpoch(kCrossSecondVa, 4096ull) == crossFailEpoch);
        CHECK(crossRadix.EstimatedMemoryBytes() > crossBytesBefore);

        // The first leaf was retained and the second leaf is still absent:
        // stamping existing leaves reaches only the first page and does not
        // bump the global epoch, so the second page still reads the old epoch.
        uint64_t crossExistingEpoch = 0ull;
        {
            const Stamp stamp(crossRadix);
            crossExistingEpoch = stamp.Epoch();
            crossRadix.StampRangeExistingLeavesOnly(kCrossVa + 4096ull, 4096ull, crossExistingEpoch);
        }
        CHECK(crossExistingEpoch > crossFailEpoch);
        CHECK(crossRadix.GlobalEpoch() == crossFailEpoch);
        CHECK(crossRadix.RangeMaxEpoch(kCrossVa + 4096ull, 4096ull) == crossExistingEpoch);
        CHECK(crossRadix.RangeMaxEpoch(kCrossSecondVa, 4096ull) == crossFailEpoch);

        uint64_t crossRetryEpoch = 0ull;
        {
            const Stamp stamp(crossRadix);
            crossRetryEpoch = stamp.Epoch();
            void* const page = reinterpret_cast<void*>(kCrossSecondVa);
            crossRadix.StampPagesBatch(&page, 1u, crossRetryEpoch);
        }
        CHECK(crossRetryEpoch > crossExistingEpoch);
        CHECK(crossRadix.RangeMaxEpoch(kCrossSecondVa, 4096ull) == crossRetryEpoch);
        CHECK(crossRadix.RangeMaxEpoch(kCrossVa + 4096ull, 4096ull) == crossExistingEpoch);
        CHECK(crossRadix.GlobalEpoch() == crossFailEpoch);
    }
    {
        // EnsureRangeAllocated over three leaves: allow the L1 and first-leaf
        // allocations, fail the middle leaf, and retain the last leaf.
        auto bulkRadixPtr = std::make_unique<Radix>();
        auto& bulkRadix = *bulkRadixPtr;
        constexpr uint64_t kBulkVa = 0x800000000ull; // leaf aligned
        constexpr uint64_t kBulkBytes = Radix::kLeafBytes * 3ull;
        const size_t bulkBytesBefore = bulkRadix.EstimatedMemoryBytes();
        bulkRadix.SetInjectedLeafAllocFailureForTest(2);
        CHECK(!bulkRadix.EnsureRangeAllocated(kBulkVa, kBulkBytes));
        bulkRadix.SetInjectedLeafAllocFailureForTest(-1);
        CHECK(bulkRadix.EstimatedMemoryBytes() > bulkBytesBefore);
        CHECK(bulkRadix.GlobalEpoch() == 0ull);

        uint64_t bulkPartialEpoch = 0ull;
        {
            const Stamp stamp(bulkRadix);
            bulkPartialEpoch = stamp.Epoch();
            bulkRadix.StampRangeExistingLeavesOnly(kBulkVa, kBulkBytes, bulkPartialEpoch);
        }
        CHECK(bulkRadix.GlobalEpoch() == 0ull);
        CHECK(bulkRadix.RangeMaxEpoch(kBulkVa + 4096ull, 4096ull) == bulkPartialEpoch);
        CHECK(bulkRadix.RangeMaxEpoch(kBulkVa + Radix::kLeafBytes, 4096ull) == 0ull);
        CHECK(bulkRadix.RangeMaxEpoch(kBulkVa + Radix::kLeafBytes * 2ull, 4096ull) == bulkPartialEpoch);

        // The missing middle leaf fails closed through the global epoch.
        uint64_t bulkMissingEpoch = 0ull;
        {
            const Stamp stamp(bulkRadix);
            bulkMissingEpoch = stamp.Epoch();
            bulkRadix.StampRangeNoAlloc(kBulkVa + Radix::kLeafBytes, 4096ull, bulkMissingEpoch);
        }
        CHECK(bulkMissingEpoch > bulkPartialEpoch);
        CHECK(bulkRadix.GlobalEpoch() == bulkMissingEpoch);
        CHECK(bulkRadix.RangeMaxEpoch(kBulkVa + Radix::kLeafBytes, 4096ull) == bulkMissingEpoch);

        // Retry after closing the injection allocates the missing leaf, and
        // the wait-free stamp then covers the whole range without a global bump.
        CHECK(bulkRadix.EnsureRangeAllocated(kBulkVa, kBulkBytes));
        uint64_t bulkRetryEpoch = 0ull;
        {
            const Stamp stamp(bulkRadix);
            bulkRetryEpoch = stamp.Epoch();
            bulkRadix.StampRangeNoAlloc(kBulkVa, kBulkBytes, bulkRetryEpoch);
        }
        CHECK(bulkRetryEpoch > bulkMissingEpoch);
        CHECK(bulkRadix.GlobalEpoch() == bulkMissingEpoch);
        CHECK(bulkRadix.RangeMaxEpoch(kBulkVa + Radix::kLeafBytes, 4096ull) == bulkRetryEpoch);
        CHECK(bulkRadix.RangeMaxEpoch(kBulkVa, kBulkBytes) == bulkRetryEpoch);
    }
    std::puts("PASS: UmaPageEpochRadix injected L1/L2 allocation failures fail closed and retry");

    // >47-bit overflow stamps fail closed on overflow queries without crashing.
    {
        const Stamp stamp(radix);
        void* const page = reinterpret_cast<void*>(kOverVa);
        const uint64_t before = radix.GlobalEpoch();
        radix.StampPagesBatch(&page, 1u, stamp.Epoch());
        CHECK(radix.RangeMaxEpoch(kOverVa, 4096ull) == stamp.Epoch());
        CHECK(radix.GlobalEpoch() == before);
    }

    // 8-thread concurrent writer/reader stress test.
    auto stressRadixPtr = std::make_unique<pc_compat::UmaPageEpochRadix>();
    auto& stressRadix = *stressRadixPtr;
    constexpr uint64_t kStressBase = 0x400000000ull;
    constexpr uint64_t kPagesPerWriter = 128ull;
    std::atomic<bool> stopRadix{false};
    std::atomic<bool> radixError{false};
    std::barrier radixStart(8);
    std::thread rWriters[4];
    std::thread rReaders[4];
    for (size_t w = 0u; w < 4u; ++w) {
        rWriters[w] = std::thread([&, w]() {
            radixStart.arrive_and_wait();
            const uint64_t myBase = kStressBase + (static_cast<uint64_t>(w) << 20u);
            std::array<void*, 17u> pages{};
            for (size_t i = 1u; i < pages.size(); ++i) {
                pages[i] = reinterpret_cast<void*>(myBase + (i - 1u) * Radix::kPageBytes);
            }
            uint32_t iter = 0u;
            while (!stopRadix.load(std::memory_order_relaxed)) {
                const Stamp stamp(stressRadix);
                const uint64_t pageOff = (static_cast<uint64_t>(iter) % kPagesPerWriter) << 12u;
                pages[0] = reinterpret_cast<void*>(myBase + pageOff);
                const size_t count = ((iter & 7u) == 0u) ? pages.size() : 1u;
                stressRadix.StampPagesBatch(pages.data(), count, stamp.Epoch());
                ++iter;
            }
        });
    }
    for (size_t r = 0u; r < 4u; ++r) {
        rReaders[r] = std::thread([&, r]() {
            radixStart.arrive_and_wait();
            const uint64_t targetBase = kStressBase + (static_cast<uint64_t>(r) << 20u);
            uint64_t prevMax = 0ull;
            while (!stopRadix.load(std::memory_order_relaxed)) {
                const uint64_t curMax = stressRadix.RangeMaxEpoch(targetBase, kPagesPerWriter << 12u);
                if (curMax < prevMax) {
                    radixError.store(true, std::memory_order_relaxed);
                }
                prevMax = curMax;
                uint64_t visitedCount = 0ull;
                stressRadix.ForEachDirtyPageSince(
                    targetBase, 65536ull, 0ull,
                    [&](uint64_t, uint64_t) noexcept { ++visitedCount; });
                if (visitedCount > 16ull) {
                    radixError.store(true, std::memory_order_relaxed);
                }
            }
        });
    }
    Sleep(200);
    stopRadix.store(true, std::memory_order_release);
    for (auto& th : rWriters) th.join();
    for (auto& th : rReaders) th.join();
    CHECK(!radixError.load(std::memory_order_acquire));
    CHECK(stressRadix.EstimatedMemoryBytes() > 0u);

    // Phase 12A: ScopedStamp + TrySnapshotQuiescentEpoch linearizability check.
    {
        uint64_t qEp = 0ull;
        CHECK(radix.TrySnapshotQuiescentEpoch(qEp) && qEp == radix.CurrentEpoch());
        {
            const Stamp activeStamp(radix);
            uint64_t blockedEp = 0ull;
            CHECK(!radix.TrySnapshotQuiescentEpoch(blockedEp));
            void* const page = reinterpret_cast<void*>(kLowVa);
            radix.StampPagesBatch(&page, 1u, activeStamp.Epoch());
            CHECK(!radix.TrySnapshotQuiescentEpoch(blockedEp));
        }
        uint64_t qEpAfter = 0ull;
        CHECK(radix.TrySnapshotQuiescentEpoch(qEpAfter) && qEpAfter > qEp);
        CHECK(radix.RangeMaxEpoch(kLowVa, 4096ull) == qEpAfter);
    }
    std::puts("PASS: UmaPageEpochRadix 47-bit VA, quiescent epochs, and 8-thread stress");
    return 0;
}

int TestRoGuardBackoffAndFaultCollection()
{
    if (!pc_compat::ScarlettReadOnlyPageGuard::IsEnabled()) {
        std::puts("SKIP: RO guard disabled by configuration");
        return kTestSkip;
    }
    auto& roGuard12a = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    void* roMem = VirtualAlloc(nullptr, 2u * 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(roMem != nullptr);
    const uint64_t pg0 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(roMem));
    const uint64_t pg1 = pg0 + 65536ull;
    uint64_t ep0Arm = 0ull;
    CHECK(roGuard12a.TryArmPage(pg0, 0ull, pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot, ep0Arm));
    roGuard12a.DisarmRange(pg0, 65536ull, /*applyCooldown=*/true);
    const auto stAfter1 = roGuard12a.QueryPageState(pg0);
    CHECK(!stAfter1.armed && stAfter1.faultCooldownActive && !stAfter1.backedOff &&
          stAfter1.lastVehFaultEpoch <= ep0Arm);
    Sleep(static_cast<DWORD>(pc_compat::ScarlettReadOnlyPageGuard::kReArmCooldownMs + 60ull));
    uint64_t ep0Arm2 = 0ull;
    CHECK(roGuard12a.TryArmPage(pg0, 0ull, pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot, ep0Arm2));
    roGuard12a.DisarmRange(pg0, 65536ull, /*applyCooldown=*/true);
    const auto stAfter2 = roGuard12a.QueryPageState(pg0);
    CHECK(!stAfter2.armed && stAfter2.backedOff && stAfter2.lastVehFaultEpoch <= ep0Arm2);

    uint64_t ep1Arm = 0ull;
    CHECK(roGuard12a.TryArmPage(pg1, 0ull, pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot, ep1Arm));
    *static_cast<volatile uint32_t*>(reinterpret_cast<void*>(static_cast<uintptr_t>(pg1))) = 0x12345678u;
    const auto stVeh = roGuard12a.QueryPageState(pg1);
    CHECK(!stVeh.armed && stVeh.lastVehFaultEpoch > ep1Arm);
    roGuard12a.DisarmRange(pg0, 2u * 65536ull);
    // Phase 22: verify flat 15s backed-off cooldown, 4-fault cap, and exact fault page collection.
    CHECK(pc_compat::ScarlettReadOnlyPageGuard::kBackedOffReArmCooldownMs == 15000ull);
    CHECK(pc_compat::ScarlettReadOnlyPageGuard::kMaxFaultsBeforeBackoff == 4u);
    // Allocate roCol BEFORE freeing roMem so Windows cannot recycle roMem's backed-off VA.
    void* roCol = VirtualAlloc(nullptr, 2u * 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(VirtualFree(roMem, 0, MEM_RELEASE));
    CHECK(roCol != nullptr);
    const uint64_t cp0 = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(roCol));
    const uint64_t cp1 = cp0 + 65536ull;
    uint64_t epC0 = 0ull, epC1 = 0ull;
    CHECK(roGuard12a.TryArmPage(cp0, 0ull, pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot, epC0));
    CHECK(roGuard12a.TryArmPage(cp1, 0ull, pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot, epC1));
    const uint64_t seqBefore = roGuard12a.CurrentFaultLogSeq();
    *static_cast<volatile uint32_t*>(reinterpret_cast<void*>(static_cast<uintptr_t>(cp1))) = 0xCAFEBABEu;
    uint64_t fPages[8]{};
    size_t fCount = 0u;
    uint64_t obsSeq = 0ull;
    CHECK(roGuard12a.CollectFaultPagesOverlapRangesSince(
        seqBefore, cp0, cp1, 0ull, 0ull, fPages, fCount, &obsSeq));
    CHECK(fCount == 1u && fPages[0] == cp1 && obsSeq > seqBefore);
    CHECK(roGuard12a.QueryPageState(cp0).armed && !roGuard12a.QueryPageState(cp1).armed);
    roGuard12a.DisarmRange(cp0, 2u * 65536ull);
    CHECK(VirtualFree(roCol, 0, MEM_RELEASE));
    std::puts("PASS: RO-guard flat 15s backoff, lastVehFaultEpoch isolation & exact fault collection");
    return 0;
}

int TestFaultBacklogContract()
{
    pc_compat::ScarlettFaultBacklog backlog;
    constexpr uint64_t first = 0x10000;
    constexpr uint64_t sentinel = 0x1fffff;
    constexpr uint32_t batch = 256;
    constexpr uint32_t count = 4095;
    bool ok = !backlog.Push(first - 1, first, sentinel) &&
              !backlog.Push(sentinel, first, sentinel);
    for (uint64_t p = first; p < first + count; ++p) {
        ok &= backlog.Push(p, first, sentinel);
        ok &= !backlog.Push(p, first, sentinel);
    }
    uint64_t expected = first;
    uint32_t received = 0;
    while (backlog.Size()) {
        std::vector<uint64_t> out;
        // Some pages were independently mapped while waiting.
        auto mapped = [&](uint64_t p) { return (p - first) % 7 == 0; };
        const auto n = backlog.Drain(out, batch, mapped);
        ok &= n == out.size() && n <= batch;
        for (const auto p : out) {
            while (mapped(expected)) {
                ++expected;
            }
            ok &= p == expected++;
            ++received;
        }
    }
    ok &= received == count - (count + 6) / 7;
    ok &= backlog.Push(first, first, sentinel);
    std::vector<uint64_t> retry;
    ok &= backlog.Drain(retry, 1, [](uint64_t) { return false; }) == 1;
    ok &= retry[0] == first && backlog.Size() == 0;

    // A retry at the full budget goes behind later faults, not ahead of them.
    backlog.Push(first, first, sentinel);
    backlog.Push(first + 1, first, sentinel);
    retry.clear();
    backlog.Drain(retry, 1, [](uint64_t) { return false; });
    backlog.Push(retry[0], first, sentinel);
    retry.clear();
    backlog.Drain(retry, 2, [](uint64_t) { return false; });
    ok &= retry.size() == 2 && retry[0] == first + 1 && retry[1] == first;

    backlog.Push(first, first, sentinel);
    backlog.Clear();
    ok &= backlog.Size() == 0 && backlog.Push(first, first, sentinel);

    // A mapped arena fault is actionable even when a mapping appeared
    // while the request was queued. A directly backed buffer is different.
    backlog.Clear();
    for (uint64_t p = first; p < first + 3; ++p) {
        backlog.Push(p, first, sentinel);
    }
    retry.clear();
    const auto noService = [&](uint64_t p) {
        return !pc_compat::ScarlettFaultNeedsService(p != first, p == first + 1);
    };
    ok &= backlog.Drain(retry, 3, noService) == 2;
    ok &= retry.size() == 2 && retry[0] == first && retry[1] == first + 1;

    // A temporarily unallocatable page remains queued behind new work.
    ok &= backlog.Push(first, first, sentinel);
    ok &= backlog.Push(first + 3, first, sentinel);
    retry.clear();
    backlog.Drain(retry, 1, noService);
    ok &= retry.size() == 1 && retry[0] == first;
    ok &= backlog.Push(first, first, sentinel);
    retry.clear();
    backlog.Drain(retry, 2, [](uint64_t) { return false; });
    ok &= retry.size() == 2 && retry[0] == first + 3 && retry[1] == first;

    uint32_t resident = 0;
    bool arena = false;
    ok &= pc_compat::ChargeScarlettFaultArenaPage(arena, resident) && resident == 1;
    ok &= !pc_compat::ChargeScarlettFaultArenaPage(arena, resident) && resident == 1;
    return ok ? 0 : 1;
}

int TestArenaRefreshMaskContract()
{
    bool ok = true;
    pc_compat::ScarlettArenaRefreshMask mask{};
    mask.Add(4096, 4096);
    mask.Add(8191, 2);
    mask.Add(65535, SIZE_MAX);
    mask.Add(65536, 4096);
    mask.Add(0, 0);
    ok &= mask.bits == ((1u << 1) | (1u << 2) | (1u << 15));
    ok &= !mask.Contains(0) && mask.Contains(4096) &&
          mask.Contains(8192) && mask.Contains(65535) && !mask.Contains(65536);

    pc_compat::ScarlettArenaRefreshMask full{};
    full.Add(0, SIZE_MAX);
    ok &= full.bits == pc_compat::ScarlettArenaRefreshMask::kAll;

    for (size_t offset = 0; offset < 65536; offset += 4096) {
        pc_compat::ScarlettArenaRefreshMask single{};
        single.Add(offset, 4096);
        ok &= single.bits == (1u << (offset / 4096));
    }
    return ok ? 0 : 1;
}

int TestPhysicalReadbackRangeContract()
{
    // Two distinct title/CPU VAs can share a physical allocation. A
    // cross-queue publication must conflict only on overlapping bytes.
    bool ok = true;
    std::vector<pc_compat::ReadbackPublicationRange> physical;
    constexpr uint64_t pfn = 0x10000;
    pc_compat::AppendReadbackPhysicalRange(physical, pfn, 0x10000ff0, 32);
    pc_compat::AppendReadbackPhysicalRange(physical, pfn + 1, 0x20000000, 16);
    pc_compat::AppendReadbackPhysicalRange(physical, pfn + 1, 0x30000010, 16);
    pc_compat::AppendReadbackPhysicalRange(physical, pfn + 2, 0x40000000, 16);
    pc_compat::AppendReadbackPhysicalRange(physical, 0, 0x50000000, 16);
    pc_compat::AppendReadbackPhysicalRange(physical, pfn, 0x60000000, 0);
    ok &= physical.size() == 4;
    if (physical.size() == 4) {
        ok &= physical[0].Overlaps(physical[1]);
        ok &= !physical[0].Overlaps(physical[2]);
        ok &= !physical[0].Overlaps(physical[3]);
        ok &= !physical[0].Overlaps({0x10000ff0, 0x10001010});
        ok &= physical[0].end - physical[0].begin == 32;
    }
    pc_compat::AppendReadbackPhysicalRange(physical, UINT64_MAX, 0x10000, 4);
    ok &= physical.back().Overlaps(physical.front());
    return ok ? 0 : 1;
}

pc_compat::test_runner::CaseResult WrapRc(int rc, const char* skipReason = "skipped")
{
    using pc_compat::test_runner::CaseResult;
    if (rc == 0) return CaseResult::Pass();
    if (rc == kTestSkip) return CaseResult::Skip(skipReason);
    return CaseResult::Fail();
}

} // namespace

int main(int argc, char** argv)
{
    using namespace pc_compat::test_runner;

    RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_uma_write_watch_cpu_test";
    cfg.acceptXmemFlag = true;

    const std::vector<CaseSpec> cases = {
        {
            "fused_reset_partial_failure", "journal", nullptr, kDepCpu, true, true, false,
            "fused WriteWatch publishes reset pages before fallback",
            [](const CaseContext&) { return WrapRc(TestFusedWriteWatchPartialResetFailure()); }
        },
        {
            "write_watch_cross_stripe_concurrent", "journal", nullptr, kDepCpu, true, true, false,
            "write-watch cross-stripe history, single-flight coalescing, and concurrent consumers",
            [](const CaseContext&) { return WrapRc(TestWriteWatchCrossStripeConcurrent()); }
        },
        {
            "ro_guard_disarm_and_coherency", "ro-guard", nullptr, kDepCpu, true, false, false,
            "RO-guard DisarmAll, fault cooldown WriteWatch fallback, mixed prefix/tail, EncodeXmemPfnSlot",
            [](const CaseContext&) { return WrapRc(TestRoGuardDisarmAndCoherency(), "RO guard disabled by configuration"); }
        },
        {
            "xmem_ro_guard_multi_alias", "xmem", "ro-guard", kDepXmem, true, true, false,
            "certified XMem MEM_MAPPED RO-guard 1/2/3-alias ring, >8-alias fail-closed, A-B-A epoch, batch & stress",
            [](const CaseContext& ctx) {
                const std::string_view xp = ctx.options ? std::string_view(ctx.options->xmemPath) : std::string_view{};
                if (!LoadXMemDllCached(xp)) {
                    return CaseResult::Skip("xmem.dll unavailable");
                }
                return WrapRc(TestXmemRoGuardMultiAlias(xp), "RO guard disabled by configuration");
            }
        },
        {
            "xmem_radix_drain_multi_consumer", "xmem", nullptr, kDepXmem, true, true, false,
            "DrainXmemRangesToRadix multi-consumer, range-scoped, same-VAD coalescing, multi-stripe & per-span mask",
            [](const CaseContext& ctx) {
                const std::string_view xp = ctx.options ? std::string_view(ctx.options->xmemPath) : std::string_view{};
                if (!LoadXMemDllCached(xp)) {
                    return CaseResult::Skip("xmem.dll unavailable");
                }
                return WrapRc(TestXmemRadixDrainMultiConsumer(xp));
            }
        },
        {
            "uma_page_epoch_radix_and_stress", "radix", nullptr, kDepCpu, true, true, false,
            "UmaPageEpochRadix 47-bit VA, StampRangeNoAlloc/ExistingLeavesOnly, quiescent epochs, and 8-thread stress",
            [](const CaseContext&) { return WrapRc(TestUmaPageEpochRadixAndStress()); }
        },
        {
            "ro_guard_backoff_and_fault_collection", "ro-guard", nullptr, kDepCpu, true, false, false,
            "RO-guard flat 15s backoff, lastVehFaultEpoch isolation, and exact fault collection",
            [](const CaseContext&) { return WrapRc(TestRoGuardBackoffAndFaultCollection(), "RO guard disabled by configuration"); }
        },
        {
            "fault_backlog", "memory", nullptr, kDepCpu, true, true, false,
            "4095 faults, deduplication, frame budget, FIFO retry, resident charging",
            [](const CaseContext&) { return WrapRc(TestFaultBacklogContract()); }
        },
        {
            "arena_refresh_mask", "memory", nullptr, kDepCpu, true, true, false,
            "64 KiB arena 4 KiB page dirty mask bitfield and boundary saturation",
            [](const CaseContext&) { return WrapRc(TestArenaRefreshMaskContract()); }
        },
        {
            "physical_readback_range", "memory", nullptr, kDepCpu, true, true, false,
            "cross-VA physical PFN publication overlap and overflow hazards",
            [](const CaseContext&) { return WrapRc(TestPhysicalReadbackRangeContract()); }
        },
    };

    return RunSuite(cfg, cases, argc, argv);
}
