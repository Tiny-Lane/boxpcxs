#include "../common/runtime_context.h"
#include "../common/compute_warm_manifest.h"

#include <cstdio>
#include <sstream>
#include <string>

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
    using namespace pc_compat::compute_warm;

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

    std::vector<TargetIdentity> targets;
    const std::string a(64, 'a'), b(64, 'b');
    const auto parse = [&](const std::string& value, bool expected, size_t count, const char* label) {
        std::istringstream in(value);
        const bool ok = ParseManifest(in, targets);
        Check(ok == expected && targets.size() == count, label);
    };
    parse(a + "\n" + b + "\r\n", true, 2, "LF and CRLF");
    Check(targets.size() == 2 && targets[0].sha[0] == 0xaa && targets[1].sha[31] == 0xbb,
          "exact binary shader identities");
    parse(a, true, 1, "last line without newline");
    parse("", false, 0, "empty manifest");
    parse(a + "\n" + a, false, 0, "duplicate manifest");
    parse(a + "\n\n", false, 0, "blank line");
    parse(std::string(64, 'A'), false, 0, "uppercase identity");
    parse(std::string(63, 'a'), false, 0, "short identity");
    parse(a + "0", false, 0, "long identity");
    parse(a + "\n" + std::string(100000, 'b'), false, 0, "bounded oversized line");
    auto nul = a;
    nul[5] = '\0';
    parse(nul, false, 0, "embedded NUL");
    std::string maximum;
    for (size_t i = 0; i < kMaxTargets; ++i) {
        auto sha = a;
        constexpr char digits[] = "0123456789abcdef";
        sha[0] = digits[i / 16];
        sha[1] = digits[i % 16];
        maximum += sha + "\n";
    }
    parse(maximum, true, kMaxTargets, "maximum supported batch");
    parse(maximum + b, false, 0, "oversized batch");
    std::istringstream persistent(maximum + b);
    Check(ParseManifest(persistent, targets, kMaxPersistentTargets) &&
        targets.size() == kMaxTargets + 1, "single library writer accepts a full stage");
    std::istringstream duplicate(maximum + b + "\n" + b);
    Check(!ParseManifest(duplicate, targets, kMaxPersistentTargets) && targets.empty(),
        "full stage rejects duplicate identities beyond the driver batch boundary");
    return failures ? 1 : 0;
}
