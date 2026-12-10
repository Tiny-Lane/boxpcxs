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
    return (groupsX + kHostMax - 1u) / kHostMax;
}

[[nodiscard]] inline constexpr UINT WideDispatchSegmentBaseX(UINT segmentIndex) noexcept
{
    return segmentIndex * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
}

[[nodiscard]] inline constexpr UINT WideDispatchSegmentSizeX(UINT groupsX, UINT segmentIndex) noexcept
{
    constexpr UINT kHostMax = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    const UINT base = WideDispatchSegmentBaseX(segmentIndex);
    if (groupsX <= base) {
        return 0u;
    }
    const UINT remaining = groupsX - base;
    return remaining < kHostMax ? remaining : kHostMax;
}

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
