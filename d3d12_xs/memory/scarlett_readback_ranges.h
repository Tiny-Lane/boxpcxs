#pragma once

#include <cstdint>
#include <vector>

namespace pc_compat {

struct ReadbackPublicationRange {
    uint64_t begin = 0;
    uint64_t end = 0; // exclusive
    [[nodiscard]] bool Overlaps(const ReadbackPublicationRange& other) const noexcept {
        return begin < other.end && other.begin < end;
    }
};

// Windows user VAs occupy the low half. Reserve the high half of this
// ordering key space for xmem physical byte identities, not host GPU VAs.
// This keeps the existing sorted interval merge valid across both domains.
inline constexpr uint64_t kReadbackPhysicalKey = uint64_t{1} << 63;
inline constexpr uint64_t kReadbackPfnBytes = 4096;

inline void AppendReadbackPhysicalRange(std::vector<ReadbackPublicationRange>& out,
    uint64_t firstPfn, uint64_t cpuVa, uint64_t bytes)
{
    if (!firstPfn || !bytes) return;
    const uint64_t offset = cpuVa & (kReadbackPfnBytes - 1);
    // PFNs are monotonically allocated by xmem. If an identity ever exceeds
    // the key space, conservatively conflict with every physical interval.
    constexpr uint64_t limit = UINT64_MAX - kReadbackPhysicalKey;
    if (firstPfn > (limit - offset) / kReadbackPfnBytes) {
        out.push_back({kReadbackPhysicalKey, UINT64_MAX});
        return;
    }
    const uint64_t start = firstPfn * kReadbackPfnBytes + offset;
    if (bytes > limit - start) {
        out.push_back({kReadbackPhysicalKey, UINT64_MAX});
        return;
    }
    out.push_back({kReadbackPhysicalKey + start, kReadbackPhysicalKey + start + bytes});
}

} // namespace pc_compat
