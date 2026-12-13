#include "../common/runtime_context.h"

#include <cstdio>

namespace {
unsigned failures = 0;
void Check(bool passed, const char* name)
{
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", name);
    failures += !passed;
}
}

int main()
{
    using namespace pc_compat::runtime_context;

    const auto process = ProcessModule();
    const auto range = TitleImageRange();
    Check(!HostQuery() && TitleModule() == process && IsTestProcess(),
          "standalone process identity");
    Check(range && range.Contains(range.base) &&
          range.Contains(range.base + range.size - 1) &&
          !range.Contains(range.base + range.size) &&
          !range.Contains(range.base - 1) && !ImageRange{}.Contains(0),
          "exact image boundaries");
    Check(!QueryImageRange(nullptr) && !QueryImageRange(reinterpret_cast<HMODULE>(1)),
          "null and invalid image handles");
    auto* privatePage = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    Check(privatePage && !QueryImageRange(static_cast<HMODULE>(privatePage)),
          "non-image allocation rejected");
    if (privatePage) VirtualFree(privatePage, 0, MEM_RELEASE);

    return failures ? 1 : 0;
}
