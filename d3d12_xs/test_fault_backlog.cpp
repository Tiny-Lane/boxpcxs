#include "memory/scarlett_fault_backlog.h"
#include "memory/scarlett_arena_refresh_mask.h"
#include "memory/scarlett_readback_ranges.h"
#include <cstdio>

using namespace pc_compat;

int main() {
    ScarlettFaultBacklog backlog;
    constexpr uint64_t first = 0x10000, sentinel = 0x1fffff;
    constexpr uint32_t batch = 256, count = 4095;
    bool ok = !backlog.Push(first-1, first, sentinel) &&
              !backlog.Push(sentinel, first, sentinel);
    for (uint64_t p = first; p < first+count; ++p) {
        ok &= backlog.Push(p, first, sentinel);
        ok &= !backlog.Push(p, first, sentinel);
    }
    uint64_t expected = first;
    uint32_t received = 0;
    while (backlog.Size()) {
        std::vector<uint64_t> out;
        // Some pages were independently mapped while waiting.
        auto mapped = [&](uint64_t p) { return (p-first)%7 == 0; };
        auto n = backlog.Drain(out, batch, mapped);
        ok &= n == out.size() && n <= batch;
        for (auto p : out) {
            while (mapped(expected)) ++expected;
            ok &= p == expected++;
            ++received;
        }
    }
    ok &= received == count - (count+6)/7;
    ok &= backlog.Push(first, first, sentinel);
    std::vector<uint64_t> retry;
    ok &= backlog.Drain(retry, 1, [](uint64_t){return false;}) == 1;
    ok &= retry[0] == first && backlog.Size() == 0;
    // A retry at the full budget goes behind later faults, not ahead of them.
    backlog.Push(first, first, sentinel);
    backlog.Push(first+1, first, sentinel);
    retry.clear();
    backlog.Drain(retry, 1, [](uint64_t){return false;});
    backlog.Push(retry[0], first, sentinel);
    retry.clear();
    backlog.Drain(retry, 2, [](uint64_t){return false;});
    ok &= retry.size() == 2 && retry[0] == first+1 && retry[1] == first;
    backlog.Push(first, first, sentinel);
    backlog.Clear();
    ok &= backlog.Size() == 0 && backlog.Push(first, first, sentinel);
    // A mapped arena fault is actionable even when a mapping appeared
    // while the request was queued. A directly backed buffer is different.
    backlog.Clear();
    for (uint64_t p = first; p < first + 3; ++p) backlog.Push(p, first, sentinel);
    retry.clear();
    const auto noService = [&](uint64_t p) {
        return !ScarlettFaultNeedsService(p != first, p == first + 1);
    };
    ok &= backlog.Drain(retry, 3, noService) == 2;
    ok &= retry.size() == 2 && retry[0] == first && retry[1] == first + 1;
    // A temporarily unallocatable page remains queued behind new work.
    ok &= backlog.Push(first, first, sentinel);
    ok &= backlog.Push(first+3, first, sentinel);
    retry.clear();
    backlog.Drain(retry, 1, noService);
    ok &= retry.size() == 1 && retry[0] == first;
    ok &= backlog.Push(first, first, sentinel);
    retry.clear();
    backlog.Drain(retry, 2, [](uint64_t){ return false; });
    ok &= retry.size() == 2 && retry[0] == first+3 && retry[1] == first;
    uint32_t resident = 0;
    bool arena = false;
    ok &= ChargeScarlettFaultArenaPage(arena, resident) && resident == 1;
    ok &= !ChargeScarlettFaultArenaPage(arena, resident) && resident == 1;
    ScarlettArenaRefreshMask mask{};
    mask.Add(4096, 4096);
    mask.Add(8191, 2);
    mask.Add(65535, SIZE_MAX);
    mask.Add(65536, 4096);
    mask.Add(0, 0);
    ok &= mask.bits == ((1u << 1) | (1u << 2) | (1u << 15));
    ok &= !mask.Contains(0) && mask.Contains(4096) &&
          mask.Contains(8192) && mask.Contains(65535) && !mask.Contains(65536);
    ScarlettArenaRefreshMask full{};
    full.Add(0, SIZE_MAX);
    ok &= full.bits == ScarlettArenaRefreshMask::kAll;
    for (size_t offset = 0; offset < 65536; offset += 4096) {
        ScarlettArenaRefreshMask single{};
        single.Add(offset, 4096);
        ok &= single.bits == (1u << (offset / 4096));
    }
    // Two distinct title/CPU VAs can share a physical allocation. A
    // cross-queue publication must conflict only on overlapping bytes.
    std::vector<ReadbackPublicationRange> physical;
    constexpr uint64_t pfn = 0x10000;
    AppendReadbackPhysicalRange(physical, pfn, 0x10000ff0, 32);
    AppendReadbackPhysicalRange(physical, pfn + 1, 0x20000000, 16);
    AppendReadbackPhysicalRange(physical, pfn + 1, 0x30000010, 16);
    AppendReadbackPhysicalRange(physical, pfn + 2, 0x40000000, 16);
    AppendReadbackPhysicalRange(physical, 0, 0x50000000, 16);
    AppendReadbackPhysicalRange(physical, pfn, 0x60000000, 0);
    ok &= physical.size() == 4;
    if (physical.size() == 4) {
        ok &= physical[0].Overlaps(physical[1]);
        ok &= !physical[0].Overlaps(physical[2]);
        ok &= !physical[0].Overlaps(physical[3]);
        ok &= !physical[0].Overlaps({0x10000ff0, 0x10001010});
        ok &= physical[0].end - physical[0].begin == 32;
    }
    AppendReadbackPhysicalRange(physical, UINT64_MAX, 0x10000, 4);
    ok &= physical.back().Overlaps(physical.front());
    std::printf("%s: 4095 faults, deduplication, frame budget, FIFO retry, resident charging, dirty masks and physical alias hazards\n", ok?"PASS":"FAIL");
    return ok ? 0 : 1;
}
