// Standalone CPU regression for journal history across stripes and consumers.
// Agent 09: register with the shared build/test script at integration.
#include "memory/scarlett_write_watch_journal.h"

#include <atomic>
#include <barrier>
#include <cstdio>
#include <thread>

using pc_compat::ScarlettWriteWatchJournal;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

int main()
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
    CHECK(journal.QueryDirtySubPages(left, subPage * 2u, 0u, dirty, initial));
    CHECK(initial != 0u && dirty.size() == 1u && dirty[0].offsetBytes == 0u &&
          dirty[0].sizeBytes == subPage * 2u);

    // Another consumer resets only the left stripe; the right stripe's older
    // history must not appear for a consumer that already accepted initial.
    left[0] = 3;
    uint64_t leftEpoch = 0;
    CHECK(journal.QueryDirtySubPages(left, subPage, initial, dirty, leftEpoch));
    CHECK(leftEpoch > initial && dirty.size() == 1u && dirty[0].offsetBytes == 0u &&
          dirty[0].sizeBytes == subPage);
    uint64_t bothEpoch = 0;
    CHECK(journal.QueryDirtySubPages(left, subPage * 2u, initial, dirty, bothEpoch));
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
            pass[i] = journal.QueryDirtySubPages(left, subPage * 2u, bothEpoch, local, epoch) &&
                epoch > bothEpoch && local.size() == 1u &&
                local[0].offsetBytes == subPage && local[0].sizeBytes == subPage;
        });
    }
    for (auto& reader : readers) reader.join();
    CHECK(pass[0] && pass[1]);
    uint64_t clean = 0;
    CHECK(journal.QueryDirtySubPages(left, subPage * 2u, journal.CurrentEpoch(), dirty, clean));
    CHECK(dirty.empty());

    // Multi-threaded single-flight coalescing stress: 8 threads hammer overlapping and
    // disjoint sub-ranges in the same 2 MiB stripe across clean and dirty rounds.
    {
        unsigned char* const stripeBase = reinterpret_cast<unsigned char*>(boundary);
        uint64_t baseEp = 0ull;
        CHECK(journal.QueryDirtySubPages(stripeBase, subPage * 16u, 0ull, dirty, baseEp));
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
                    const bool ok = journal.QueryDirtySubPages(
                        stripeBase + subPage * myPage, subPage * 2u, myEpoch, local, obs);
                    if (!ok) {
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

    // Simulate loss of Storage notification ranges. Both per-page guard
    // consumers (Arena) and the existing fault-ring consumers must invalidate.
    auto& guard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    if (!guard.IsEnabled()) {
        std::puts("SKIP: RO guard disabled by configuration");
        return 0;
    }
    constexpr size_t guardPage = pc_compat::ScarlettReadOnlyPageGuard::kPageBytes;
    const uint64_t first = reinterpret_cast<uint64_t>(memory.ptr);
    const uint64_t second = first + guardPage;
    uint64_t firstEpoch = 0, secondEpoch = 0;
    const auto unknown = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    CHECK(guard.TryArmPage(first, 0u, unknown, firstEpoch));
    CHECK(guard.TryArmPage(second, 0u, unknown, secondEpoch));
    CHECK(guard.IsPrivatePageStillClean(first, first, firstEpoch));
    CHECK(guard.IsPrivatePageStillClean(second, first, secondEpoch));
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
        CHECK(journal.QueryDirtySubPages(coolPage, guardPage, 0ull, dirty, wwBaseEpoch));
        CHECK(wwBaseEpoch != 0ull);
        // Unchanged re-query during cooldown must report clean (zero dirty ranges).
        uint64_t wwCleanEpoch = 0ull;
        CHECK(journal.QueryDirtySubPages(coolPage, guardPage, wwBaseEpoch, dirty, wwCleanEpoch));
        CHECK(dirty.empty());
        // Write to a single 4 KiB sub-page (offset 3 * 4 KiB) while still in cooldown.
        coolPage[subPage * 3u] = 0xA5u;
        uint64_t wwDirtyEpoch = 0ull;
        CHECK(journal.QueryDirtySubPages(coolPage, guardPage, wwCleanEpoch, dirty, wwDirtyEpoch));
        CHECK(wwDirtyEpoch > wwCleanEpoch && dirty.size() == 1u &&
              dirty[0].offsetBytes == subPage * 3u && dirty[0].sizeBytes == subPage);
        // Subsequent query at wwDirtyEpoch is clean again.
        uint64_t wwAfterEpoch = 0ull;
        CHECK(journal.QueryDirtySubPages(coolPage, guardPage, wwDirtyEpoch, dirty, wwAfterEpoch));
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
        CHECK(journal.QueryDirtySubPages(tail, subPage, 0ull, dirty, tailEpoch));
        const uint64_t seqBeforeTail = guard.CurrentFaultLogSeq();
        const uint64_t prefixPage64k = prefixAddr;

        // Write ONLY to the unaligned tail page.
        tail[17] = 0x3Cu;
        CHECK(guard.IsPageStillClean(prefixAddr, unknown, prefixEpoch));
        CHECK(!guard.HasFaultOverlapRangesSince(seqBeforeTail, prefixPage64k, prefixPage64k, 0u, 0u));
        uint64_t tailDirtyEpoch = 0ull;
        CHECK(journal.QueryDirtySubPages(tail, subPage, tailEpoch, dirty, tailDirtyEpoch));
        CHECK(dirty.size() == 1u && dirty[0].offsetBytes == 0u && dirty[0].sizeBytes == subPage);

        // Now write ONLY to the RO-guarded prefix; tail WW must remain clean.
        prefix[128] = 0xC3u;
        CHECK(!guard.IsPageStillClean(prefixAddr, unknown, prefixEpoch));
        CHECK(guard.HasFaultOverlapRangesSince(seqBeforeTail, prefixPage64k, prefixPage64k, 0u, 0u));
        uint64_t tailCleanEpoch = 0ull;
        CHECK(journal.QueryDirtySubPages(tail, subPage, tailDirtyEpoch, dirty, tailCleanEpoch));
        CHECK(dirty.empty());
        std::puts("PASS: mixed RO-guarded 64 KiB prefix + WriteWatch tail coherency");
    }

    // 3. Partial-span FaultOverlapMaskSince (Layer 3 partial TableMemo invariant):
    //    Faulting only span 1 must leave span 0 clean in the overlap bitmask.
    {
        unsigned char* const span0 = memory.ptr + guardPage * 8u;
        unsigned char* const span1 = memory.ptr + guardPage * 10u;
        const uint64_t addr0 = reinterpret_cast<uint64_t>(span0);
        const uint64_t addr1 = reinterpret_cast<uint64_t>(span1);
        uint64_t ep0 = 0ull;
        uint64_t ep1 = 0ull;
        CHECK(guard.TryArmPage(addr0, 0u, unknown, ep0));
        CHECK(guard.TryArmPage(addr1, 0u, unknown, ep1));
        const pc_compat::ScarlettReadOnlyPageGuard::FaultPageRange ranges[2] = {
            {addr0, addr0, 0ull, 0ull},
            {addr1, addr1, 0ull, 0ull},
        };
        const uint64_t seq0 = guard.CurrentFaultLogSeq();
        uint64_t obsSeq = 0ull;
        CHECK(guard.FaultOverlapMaskSince(seq0, ranges, 2u, &obsSeq) == 0ull);
        span1[0] = 0x77u;
        const uint64_t mask = guard.FaultOverlapMaskSince(seq0, ranges, 2u, &obsSeq);
        CHECK((mask & 1ull) == 0ull && (mask & 2ull) != 0ull);
        CHECK(guard.IsPageStillClean(addr0, unknown, ep0));
        guard.DisarmRange(addr0, guardPage);
        std::puts("PASS: partial-span RO-guard FaultOverlapMaskSince invariant");
    }

    // 4. EncodeXmemPfnSlot must never collide with kUnknownPfnSlot.
    {
        using Guard = pc_compat::ScarlettReadOnlyPageGuard;
        CHECK(Guard::EncodeXmemPfnSlot(0ull) != Guard::kUnknownPfnSlot);
        CHECK(Guard::EncodeXmemPfnSlot(1ull) != Guard::kUnknownPfnSlot);
        CHECK(Guard::EncodeXmemPfnSlot(Guard::kUnknownPfnSlot) != Guard::kUnknownPfnSlot);
        CHECK(Guard::EncodeXmemPfnSlot(UINT64_MAX) != Guard::kUnknownPfnSlot);
        std::puts("PASS: EncodeXmemPfnSlot never collides with kUnknownPfnSlot");
    }

    // 4b. Dispatch-scoped WriteWatch clean batch coalescing & coherency:
    //     - Clean multi-span window serves siblings from pre-probe without missing
    //       earlier history for consumers lagging behind the current epoch.
    //     - Dirty sub-page in one sibling forces fallback and reports exact dirty range.
    //     - Scope exit immediately clears batch cache so next dispatch sees fresh writes.
    {
        constexpr size_t kRegionBytes = 256u * 1024u;
        auto* const region = static_cast<unsigned char*>(
            VirtualAlloc(nullptr, kRegionBytes, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
        CHECK(region != nullptr);
        std::memset(region, 0, kRegionBytes);

        pc_compat::ScarlettWriteWatchJournal batchJournal(/*allowNativeFallback=*/true);
        std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange> batchDirty;
        uint64_t epA = 0ull;
        uint64_t epB = 0ull;
        auto* const bufA = region;
        auto* const bufB = region + 64u * 1024u;
        constexpr size_t kBufBytes = 16u * 1024u;
        // Prime confirmedWw and baseline epochs for both buffers.
        CHECK(batchJournal.QueryDirtySubPages(bufA, kBufBytes, 0ull, batchDirty, epA));
        CHECK(batchJournal.QueryDirtySubPages(bufB, kBufBytes, 0ull, batchDirty, epB));
        CHECK(epA > 0ull && epB > 0ull);

        // Write bufA and drain only bufA's stripe through a separate consumer epoch,
        // leaving consumerA lagging behind epB so we verify history delivery under batch.
        const uint64_t staleEpA = epA;
        bufA[4096u + 16u] = 0x5Au;
        uint64_t drainEp = 0ull;
        CHECK(batchJournal.QueryDirtySubPages(bufA, kBufBytes, epA, batchDirty, drainEp));
        CHECK(batchDirty.size() == 1u && batchDirty[0].offsetBytes == 4096u && batchDirty[0].sizeBytes == 4096u);
        CHECK(drainEp > staleEpA);

        {
            pc_compat::ScarlettWriteWatchJournal::ScopedDispatchCleanBatch batch(batchJournal);
            batch.PreProbeWindow(
                reinterpret_cast<uintptr_t>(bufA),
                reinterpret_cast<uintptr_t>(bufB) + kBufBytes);

            // Lagging consumer on bufA MUST still receive the historical dirty sub-page!
            uint64_t obsA = 0ull;
            CHECK(batchJournal.QueryDirtySubPages(bufA, kBufBytes, staleEpA, batchDirty, obsA));
            CHECK(batchDirty.size() == 1u && batchDirty[0].offsetBytes == 4096u && batchDirty[0].sizeBytes == 4096u);
            CHECK(obsA >= drainEp);
            epA = obsA;

            // Clean sibling bufB hits batch cleanly with zero dirty ranges.
            uint64_t obsB = 0ull;
            CHECK(batchJournal.QueryDirtySubPages(bufB, kBufBytes, epB, batchDirty, obsB));
            CHECK(batchDirty.empty());
            epB = obsB;
        }

        // Dirty bufB before entering a new dispatch batch: PreProbeWindow must NOT
        // suppress detection; bufB catches the exact dirty 4 KiB sub-page while bufA stays clean.
        bufB[8192u + 8u] = 0xA5u;
        {
            pc_compat::ScarlettWriteWatchJournal::ScopedDispatchCleanBatch batch(batchJournal);
            batch.PreProbeWindow(
                reinterpret_cast<uintptr_t>(bufA),
                reinterpret_cast<uintptr_t>(bufB) + kBufBytes);
            uint64_t obsA = 0ull;
            uint64_t obsB = 0ull;
            CHECK(batchJournal.QueryDirtySubPages(bufA, kBufBytes, epA, batchDirty, obsA));
            CHECK(batchDirty.empty());
            CHECK(batchJournal.QueryDirtySubPages(bufB, kBufBytes, epB, batchDirty, obsB));
            CHECK(batchDirty.size() == 1u && batchDirty[0].offsetBytes == 8192u && batchDirty[0].sizeBytes == 4096u);
            epA = obsA;
            epB = obsB;
        }

        // Post-scope write MUST be caught immediately on the next dispatch.
        bufA[12288u] = 0x77u;
        uint64_t postEpA = 0ull;
        CHECK(batchJournal.QueryDirtySubPages(bufA, kBufBytes, epA, batchDirty, postEpA));
        CHECK(batchDirty.size() == 1u && batchDirty[0].offsetBytes == 12288u && batchDirty[0].sizeBytes == 4096u);

        CHECK(VirtualFree(region, 0, MEM_RELEASE));
        std::puts("PASS: ScopedDispatchCleanBatch coalescing, lagging history, dirty fallback, and scope isolation");
    }

    // 5. Certified XMem MEM_MAPPED RO-guard (401fc27 multi-alias + A-B-A section epoch):
    //    - 1-alias and 2-alias XMem pages arm and catch peer writes.
    //    - Unrelated XMem remaps advance observedGlobalMapGen without invalidating.
    //    - 3+ aliases fail closed (never arm).
    //    - A-B-A map-write-unmap on a 2nd alias permanently invalidates via sectionMapEpoch.
    {
        HMODULE xmem = GetModuleHandleW(L"xmem.dll");
        bool loadedHere = false;
        if (!xmem) {
            const wchar_t* const candidates[] = {
                L"xmem.dll",
                L"..\\..\\xmem\\build\\xmem.dll",
                L"..\\xmem\\build\\xmem.dll",
            };
            for (const wchar_t* path : candidates) {
                xmem = LoadLibraryW(path);
                if (xmem) {
                    loadedHere = true;
                    break;
                }
            }
        }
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
            CHECK(proof1.writableAliasCount == 1u && proof1.peerPage == 0ull && ep1 != 0ull);
            uint64_t obsGen1 = proof1.observedGlobalMapGen;
            CHECK(guard.IsXmemMappedPageStillClean(
                proof1.primaryPage, proof1.pfnSlot, ep1,
                proof1.physicalId, proof1.sectionMapEpoch, proof1.peerPage, obsGen1));

            // (b) Unrelated XMem mapping bumps global gen but preserves vaA proof.
            CHECK(mapPhys(vaUnrelated, 1u, &pfns[1]) == vaUnrelated);
            const uint64_t genBeforeUnrelated = obsGen1;
            CHECK(guard.IsXmemMappedPageStillClean(
                proof1.primaryPage, proof1.pfnSlot, ep1,
                proof1.physicalId, proof1.sectionMapEpoch, proof1.peerPage, obsGen1));
            CHECK(obsGen1 > genBeforeUnrelated);

            // (c) Mapping 2nd alias invalidates 1-alias proof; 2-alias guard catches peer write.
            CHECK(mapPhys(vaB, 1u, &pfns[0]) == vaB);
            CHECK(!guard.IsXmemMappedPageStillClean(
                proof1.primaryPage, proof1.pfnSlot, ep1,
                proof1.physicalId, proof1.sectionMapEpoch, proof1.peerPage, obsGen1));
            guard.DisarmRange(addrA, guardPage);
            Guard::XmemMappedPageGuardProof proof2{};
            uint64_t ep2 = 0ull;
            CHECK(guard.TryArmXmemMappedPage(addrA, proof2, ep2));
            CHECK(proof2.writableAliasCount == 2u && proof2.peerPage == addrB);
            uint64_t obsGen2 = proof2.observedGlobalMapGen;
            CHECK(guard.IsXmemMappedPageStillClean(
                proof2.primaryPage, proof2.pfnSlot, ep2,
                proof2.physicalId, proof2.sectionMapEpoch, proof2.peerPage, obsGen2));
            vaB[0] = 0x22u;
            CHECK(!guard.IsPageStillClean(addrA, proof2.pfnSlot, ep2));
            CHECK(!guard.IsPageStillClean(addrB, proof2.pfnSlot, ep2));
            CHECK(!guard.IsXmemMappedPageStillClean(
                proof2.primaryPage, proof2.pfnSlot, ep2,
                proof2.physicalId, proof2.sectionMapEpoch, proof2.peerPage, obsGen2));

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
            const uint64_t overFailBefore = guard.SnapshotXmemRoDiagStats().failOverAlias;
            Guard::XmemMappedPageGuardProof proofOver{};
            uint64_t epOver = 0ull;
            CHECK(!guard.TryArmXmemMappedPage(addrA, proofOver, epOver));
            CHECK(guard.SnapshotXmemRoDiagStats().failOverAlias > overFailBefore);

            // (f) A-B-A map-write-unmap on a 2nd alias invalidates via sectionMapEpoch.
            for (size_t i = 0u; i < kOverAliases; ++i) {
                CHECK(mapPhys(aliasVas[i], 1u, nullptr) == aliasVas[i]);
            }
            const uint64_t addrUnrel = reinterpret_cast<uint64_t>(vaUnrelated);
            Guard::XmemMappedPageGuardProof proofAba{};
            uint64_t epAba = 0ull;
            CHECK(guard.TryArmXmemMappedPage(addrUnrel, proofAba, epAba));
            CHECK(proofAba.writableAliasCount == 1u && proofAba.peerPage == 0ull);
            CHECK(mapPhys(vaB, 1u, &pfns[1]) == vaB);
            vaB[4] = 0xEEu;
            CHECK(mapPhys(vaB, 1u, nullptr) == vaB);
            uint64_t obsGenAba = proofAba.observedGlobalMapGen;
            CHECK(!guard.IsXmemMappedPageStillClean(
                proofAba.primaryPage, proofAba.pfnSlot, epAba,
                proofAba.physicalId, proofAba.sectionMapEpoch, proofAba.peerPage, obsGenAba));
            guard.DisarmRange(addrUnrel, guardPage);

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
        if (loadedHere) {
            FreeLibrary(xmem);
        }
    }
    return 0;
}
