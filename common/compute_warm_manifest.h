#pragma once
#include <array>
#include <cstddef>
#include <utility>
#include <cstdint>
#include <istream>
#include <string>
#include <vector>
#include <algorithm>

namespace pc_compat::compute_warm {

// A worker owns a bounded set of exact source identities. Parse the entire
// manifest before creating any PSO; malformed or duplicate entries must not
// produce a partially successful batch.
inline constexpr size_t kMaxTargets = 40;
struct TargetIdentity {
    std::string hex;
    std::array<uint8_t, 32> sha{};
};

inline bool ParseManifest(std::istream& input, std::vector<TargetIdentity>& output)
{
    output.clear();
    std::vector<TargetIdentity> parsed;
    // At most 64 lowercase hex digits, optional CR, and a terminator.
    char line[67]{};
    while (input.getline(line, sizeof(line))) {
        std::string hex(line);
        // gcount includes the newline if one was extracted. Reject embedded
        // NUL bytes rather than silently truncating them in std::string.
        const auto count = static_cast<size_t>(input.gcount()) - (input.eof() ? 0u : 1u);
        if (hex.size() != count) return false;
        if (!hex.empty() && hex.back() == '\r') hex.pop_back();
        if (hex.size() != 64 || parsed.size() == kMaxTargets ||
            std::any_of(parsed.begin(), parsed.end(),
                [&](const auto& item) { return item.hex == hex; })) return false;
        TargetIdentity target{std::move(hex)};
        const auto digit = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return -1;
        };
        for (size_t i = 0; i < target.sha.size(); ++i) {
            const int hi = digit(target.hex[2 * i]), lo = digit(target.hex[2 * i + 1]);
            if (hi < 0 || lo < 0) return false;
            target.sha[i] = static_cast<uint8_t>((hi << 4) | lo);
        }
        parsed.push_back(std::move(target));
    }
    if (!input.eof() || input.bad() || input.gcount() != 0 || parsed.empty()) return false;
    output = std::move(parsed);
    return true;
}

} // namespace pc_compat::compute_warm
