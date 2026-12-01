#pragma once

#include <d3d12.h>

namespace pc_compat::scarlett_compute {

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
