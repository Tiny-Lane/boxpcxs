#include "memory/scarlett_fault_backlog.h"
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
    uint32_t resident = 0;
    bool arena = false;
    ok &= ChargeScarlettFaultArenaPage(arena, resident) && resident == 1;
    ok &= !ChargeScarlettFaultArenaPage(arena, resident) && resident == 1;
    std::printf("%s: 4095 faults, deduplication, frame budget, FIFO retry, resident charging\n", ok?"PASS":"FAIL");
    return ok ? 0 : 1;
}
