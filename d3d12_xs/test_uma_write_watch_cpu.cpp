// Standalone CPU regression for journal history across stripes and consumers.
// Agent 09: register with the shared build/test script at integration.
#include "memory/scarlett_write_watch_journal.h"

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
    std::puts("PASS: write-watch cross-stripe history and concurrent consumers");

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
    return 0;
}
