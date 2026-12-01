#pragma once

#include <d3d12.h>
#include <algorithm>

namespace pc_compat::binding_common {

// Zero backingBytes means the registry does not know a more restrictive span.
// A known span must never be widened to the native allocation.
[[nodiscard]] inline UINT64 RootBufferRemaining(
    const D3D12_RESOURCE_DESC& desc, UINT64 offset, UINT64 backingBytes) noexcept
{
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return 0ull;
    const UINT64 limit = backingBytes ? (std::min)(desc.Width, backingBytes) : desc.Width;
    return offset < limit ? limit - offset : 0ull;
}

[[nodiscard]] inline bool CanBindRootBuffer(
    D3D12_ROOT_PARAMETER_TYPE type, const D3D12_RESOURCE_DESC& desc,
    UINT64 offset, UINT64 backingBytes, UINT64 minCbvBytes) noexcept
{
    const UINT64 remaining = RootBufferRemaining(desc, offset, backingBytes);
    switch (type) {
    case D3D12_ROOT_PARAMETER_TYPE_CBV:
        return remaining != 0ull && remaining >= minCbvBytes &&
            offset % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT == 0ull;
    case D3D12_ROOT_PARAMETER_TYPE_SRV:
        return remaining >= sizeof(UINT) && offset % sizeof(UINT) == 0ull &&
            (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0;
    case D3D12_ROOT_PARAMETER_TYPE_UAV:
        return remaining >= sizeof(UINT) && offset % sizeof(UINT) == 0ull &&
            (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    default:
        return false;
    }
}

} // namespace pc_compat::binding_common
