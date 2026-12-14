#pragma once

#include <d3d12.h>

namespace pc_compat::scarlett_compute {

// Xbox indirect conversion accepts X group counts up to 2^20 (see
// translated_indirect_shader.h kMaxGroupsAxisX); the host limit is 65535
// per axis, so wide X extents decompose into host-legal segments. Segment
// bases feed the group-offset ABI word (docs/audit/WIDE_DISPATCH_PLAN).
inline constexpr UINT kXboxMaxGroupsAxisX = 1048576u;

[[nodiscard]] inline constexpr UINT WideDispatchSegmentCountX(UINT groupsX) noexcept
{
    if (groupsX == 0u) {
        return 0u;
    }
    constexpr UINT kHostMax = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    // Division form: (groupsX + kHostMax - 1) would wrap near UINT_MAX.
    return (groupsX - 1u) / kHostMax + 1u;
}

[[nodiscard]] inline constexpr UINT WideDispatchSegmentBaseX(UINT segmentIndex) noexcept
{
    // In-contract indices (< 17) never reach the saturation bound; an
    // out-of-contract index saturates instead of wrapping to a small base
    // that would alias an earlier segment.
    constexpr UINT64 kHostMax = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    const UINT64 base = static_cast<UINT64>(segmentIndex) * kHostMax;
    return base > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<UINT>(base);
}

[[nodiscard]] inline constexpr UINT WideDispatchSegmentSizeX(UINT groupsX, UINT segmentIndex) noexcept
{
    constexpr UINT64 kHostMax = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    const UINT64 base = static_cast<UINT64>(segmentIndex) * kHostMax;
    if (static_cast<UINT64>(groupsX) <= base) {
        return 0u;
    }
    const UINT64 remaining = static_cast<UINT64>(groupsX) - base;
    return remaining < kHostMax ? static_cast<UINT>(remaining) : static_cast<UINT>(kHostMax);
}

static_assert(WideDispatchSegmentCountX(kXboxMaxGroupsAxisX) == 17u);
static_assert(WideDispatchSegmentSizeX(kXboxMaxGroupsAxisX, 16u) == 16u);
static_assert(WideDispatchSegmentCountX(0xFFFFFFFFu) == 65537u);

// Segmentation applies only when the program carries the group-offset word
// (its presence in lowered user data is the capability gate); Y/Z remain
// host-limited in all cases.
[[nodiscard]] inline constexpr bool WideDispatchSegmentationApplies(
    UINT x, UINT y, UINT z, bool capable) noexcept
{
    constexpr UINT kHostMax = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    return capable && x > kHostMax && x <= kXboxMaxGroupsAxisX &&
        y >= 1u && y <= kHostMax && z >= 1u && z <= kHostMax;
}

// Shared validation for both translated recorders. Never truncate the grid:
// a partial producer leaves the next pass with incomplete output.
inline constexpr const char* ValidateTranslatedDispatchGroups(UINT x, UINT y, UINT z) noexcept
{
    if (x == 0u || y == 0u || z == 0u) {
        return "translated-zero-thread-groups";
    }
    if (x > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
        y > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
        z > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION) {
        return "translated-group-dimension-limit";
    }
    return nullptr;
}

} // namespace pc_compat::scarlett_compute
