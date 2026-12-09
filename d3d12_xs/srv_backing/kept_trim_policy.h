#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace pc_compat::srv_backing {

enum class KeptTrimMode : std::uint8_t { BudgetMaintenance, ForcedPurge };

struct KeptTrimPolicy {
    bool forced = false;
    std::size_t maxScan = 0;
    std::size_t maxCandidates = 0;
    std::uint64_t minSafeDropAgeFrames = 0;
    std::uint64_t minUploaderIdleMs = 0;
};

[[nodiscard]] constexpr KeptTrimPolicy GetKeptTrimPolicy(KeptTrimMode mode) noexcept
{
    if (mode == KeptTrimMode::ForcedPurge) {
        return {true, (std::numeric_limits<std::size_t>::max)(), 2048u, 0u, 0u};
    }
    return {false, 4096u, 512u, 4u, 5000u};
}

} // namespace pc_compat::srv_backing
